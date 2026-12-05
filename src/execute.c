#include "ash.h"

#include <errno.h>
#include <fcntl.h>
#include <signal.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <unistd.h>

extern char **environ;

static bool executable(const char *file, int *failure)
{
    struct stat st;
    if (stat(file, &st) == 0) {
        if (S_ISREG(st.st_mode) && access(file, X_OK) == 0)
            return true;
        *failure = EACCES;
    } else if (errno != ENOENT && errno != ENOTDIR) {
        *failure = errno;
    }
    return false;
}

char *find_executable(const char *path, const char *name, int *failure)
{
    *failure = ENOENT;
    if (!*name)
        return NULL;
    if (strchr(name, '/'))
        return executable(name, failure) ? copy_string(name) : NULL;
    if (!path)
        path = "/usr/bin:/bin";
    Buffer file = {0};
    for (;;) {
        const char *end = strchr(path, ':');
        size_t n = end ? (size_t)(end - path) : strlen(path);
        buf_reset(&file);
        if (n) {
            buf_add(&file, path, n);
            buf_char(&file, '/');
        } else {
            buf_add(&file, "./", 2);
        }
        buf_add(&file, name, strlen(name));
        if (executable(file.data, failure))
            return buf_take(&file);
        if (!end)
            break;
        path = end + 1;
    }
    free(file.data);
    return NULL;
}

void exec_native(const Shell *sh, char **argv)
{
    int failure;
    char *path = find_executable(shell_get(sh, "PATH"), argv[0], &failure);
    if (path) {
        execve(path, argv, environ);
        failure = errno;
        syserror(path);
        free(path);
        _exit(failure == ENOENT ? 127 : 126);
    }
    if (failure == ENOENT && !strchr(argv[0], '/')) {
        errorf("command not found: %s", argv[0]);
    } else {
        errno = failure;
        syserror(argv[0]);
    }
    _exit(failure == ENOENT ? 127 : 126);
}

typedef struct {
    TokenKind kind;
    int fd;
    char *path;
    int source;
} Action;

typedef struct {
    Strings args, assignments;
    Action *actions;
    size_t n_actions;
    size_t skip;
} Invocation;

static char **arguments(Invocation *call)
{
    return call->args.len > call->skip ? call->args.items + call->skip : NULL;
}

static bool expand_redirect(const Shell *sh, const Redirect *redirect, Action *action)
{
    Strings target = {0};
    bool dup = redirect->kind == DUP_IN || redirect->kind == DUP_OUT;
    bool ok = expand_word(sh, redirect->word, dup ? SCALAR : ARGUMENT, &target);
    if (ok && target.len != 1) {
        errorf("ambiguous redirect: %s", redirect->word);
        ok = false;
    }
    if (ok) {
        *action = (Action){.kind = redirect->kind, .fd = redirect->fd, .source = -1};
        if (!dup) {
            action->path = target.items[0];
            target.len = 0;
        } else if (strcmp(target.items[0], "-") != 0) {
            long fd;
            ok = parse_number(target.items[0], &fd) && fd >= 0 && fd <= USER_FD_MAX;
            if (ok)
                action->source = (int)fd;
            else
                errorf("invalid descriptor: %s", target.items[0]);
        }
    }
    strings_free(&target);
    return ok;
}

static bool plan_command(const Shell *sh, const Command *cmd, Invocation *call)
{
    Strings words = {0};
    bool ok = expand_alias(sh, cmd, &words);
    size_t count = words.items ? words.len : cmd->nwords;
    bool prefix = true;
    for (size_t i = 0; i < count && ok; ++i) {
        const char *word = words.items ? words.items[i] : cmd->words[i];
        if (prefix && assignment_length(word)) {
            strings_add(&call->assignments, copy_string(word));
        } else {
            prefix = false;
            ok = expand_word(sh, word, ARGUMENT, &call->args);
        }
    }
    strings_free(&words);
    if (!ok)
        return false;
    while (call->args.len > call->skip && strcmp(call->args.items[call->skip], "command") == 0) {
        const char *next = call->args.items[call->skip + 1];
        if (next && next[0] == '-' && next[1] && strcmp(next, "--") != 0)
            break;
        ++call->skip;
        if (next && strcmp(next, "--") == 0)
            ++call->skip;
    }
    if (cmd->nredirs)
        call->actions = resize_array(NULL, cmd->nredirs, sizeof(*call->actions));
    for (size_t i = 0; i < cmd->nredirs; ++i) {
        if (!expand_redirect(sh, &cmd->redirs[i], &call->actions[i]))
            return false;
        ++call->n_actions;
    }
    return true;
}

static void invocations_free(Invocation *calls, size_t count)
{
    for (size_t i = 0; i < count; ++i) {
        strings_free(&calls[i].args);
        strings_free(&calls[i].assignments);
        for (size_t r = 0; r < calls[i].n_actions; ++r)
            free(calls[i].actions[r].path);
        free(calls[i].actions);
    }
    free(calls);
}

static bool redirect_one(const Action *a)
{
    int flags;
    switch (a->kind) {
    case DUP_IN:
    case DUP_OUT:
        if (a->source < 0) {
            if (close(a->fd) == 0 || errno == EBADF)
                return true;
        } else if (dup2(a->source, a->fd) >= 0) {
            return true;
        }
        syserror("descriptor redirection");
        return false;
    case INPUT:
        flags = O_RDONLY;
        break;
    case READ_WRITE:
        flags = O_RDWR | O_CREAT;
        break;
    case APPEND:
        flags = O_WRONLY | O_CREAT | O_APPEND;
        break;
    default:
        flags = O_WRONLY | O_CREAT | O_TRUNC;
        break;
    }
    int fd = open(a->path, flags | O_CLOEXEC, 0666);
    if (fd >= 0) {
        if (fd == a->fd) {
            if (fcntl(fd, F_SETFD, 0) == 0)
                return true;
        } else if (dup2(fd, a->fd) >= 0) {
            close(fd);
            return true;
        }
        int saved = errno;
        close(fd);
        errno = saved;
    }
    syserror(a->path);
    return false;
}

static bool apply_actions(const Invocation *call)
{
    for (size_t i = 0; i < call->n_actions; ++i)
        if (!redirect_one(&call->actions[i]))
            return false;
    return true;
}

typedef struct {
    int fd, flags;
    bool saved;
} SavedFd;

static bool save_actions(const Invocation *call, SavedFd saved[])
{
    for (size_t i = 0; i < call->n_actions; ++i) {
        int fd = call->actions[i].fd;
        if (saved[fd].saved)
            continue;
        int flags = fcntl(fd, F_GETFD);
        if (flags < 0 && errno != EBADF) {
            syserror("save redirection");
            return false;
        }
        int copy = flags >= 0 ? fcntl(fd, F_DUPFD_CLOEXEC, INTERNAL_FD_MIN) : -1;
        if (flags >= 0 && copy < 0) {
            syserror("save redirection");
            return false;
        }
        saved[fd] = (SavedFd){copy, flags, true};
    }
    return true;
}

static bool restore_actions(SavedFd saved[])
{
    bool ok = true;
    for (int fd = 0; fd <= USER_FD_MAX; ++fd) {
        if (!saved[fd].saved)
            continue;
        if (saved[fd].fd < 0) {
            close(fd);
        } else {
            int result;
            do {
                result = dup2(saved[fd].fd, fd);
            } while (result < 0 && errno == EINTR);
            if (result < 0 || fcntl(fd, F_SETFD, saved[fd].flags) < 0) {
                syserror("restore redirection");
                ok = false;
            }
            close(saved[fd].fd);
        }
    }
    return ok;
}

typedef struct {
    Names exported, local, touched;
} Overlay;

static bool assign(Shell *sh, const Strings *assignments, bool exported, Overlay *overlay)
{
    for (size_t i = 0; i < assignments->len; ++i) {
        const char *raw = assignments->items[i];
        size_t n = assignment_length(raw);
        char *name = copy_bytes(raw, n);
        Strings value = {0};
        bool ok = expand_word(sh, raw + n + 1, SCALAR, &value);
        if (ok && overlay && !names_get(&overlay->touched, name)) {
            const char *env = getenv(name);
            const char *local = names_get(&sh->variables, name);
            if (env)
                names_set(&overlay->exported, name, env);
            if (local)
                names_set(&overlay->local, name, local);
            names_set(&overlay->touched, name, "");
        }
        if (ok && exported) {
            if (setenv(name, value.items[0], 1) < 0) {
                syserror(name);
                ok = false;
            } else {
                names_unset(&sh->variables, name);
            }
        } else if (ok) {
            ok = shell_set(sh, name, value.items[0]);
        }
        strings_free(&value);
        free(name);
        if (!ok)
            return false;
    }
    return true;
}

static bool restore_overlay(Shell *sh, Overlay *overlay)
{
    bool ok = true;
    for (size_t i = 0; i < overlay->touched.len; ++i) {
        const char *name = overlay->touched.items[i].name;
        const char *env = names_get(&overlay->exported, name);
        const char *local = names_get(&overlay->local, name);
        if ((env ? setenv(name, env, 1) : unsetenv(name)) < 0) {
            syserror(name);
            ok = false;
        }
        if (local)
            names_set(&sh->variables, name, local);
        else
            names_unset(&sh->variables, name);
    }
    names_free(&overlay->exported);
    names_free(&overlay->local);
    names_free(&overlay->touched);
    return ok;
}

static bool persistent_assignment(char **argv)
{
    static const char *const names[] = {"export", "unset", "source", "exit"};
    if (!argv)
        return true;
    for (size_t i = 0; i < sizeof(names) / sizeof(*names); ++i)
        if (strcmp(argv[0], names[i]) == 0)
            return true;
    return false;
}

static int run_parent(Shell *sh, Invocation *call)
{
    SavedFd saved[USER_FD_MAX + 1] = {0};
    Overlay overlay = {0};
    char **argv = arguments(call);
    bool temporary = !persistent_assignment(argv);
    int result = 1;
    if (call->n_actions)
        (void)fflush(NULL);
    if (save_actions(call, saved) && apply_actions(call) &&
        assign(sh, &call->assignments, temporary, temporary ? &overlay : NULL)) {
        result = argv ? run_builtin(sh, argv) : 0;
    }
    bool restored_fds = restore_actions(saved);
    bool restored_env = restore_overlay(sh, &overlay);
    if (!restored_fds || !restored_env) {
        sh->exiting = true;
        sh->exit_status = 125;
        return 125;
    }
    return result;
}

static void close_if_open(int fd)
{
    if (fd >= 0)
        close(fd);
}

static bool move_fd(int fd, int target) { return fd < 0 || dup2(fd, target) >= 0; }

static bool null_input(void)
{
    int fd = open("/dev/null", O_RDONLY);
    if (fd < 0)
        return false;
    if (fd == STDIN_FILENO)
        return true;
    bool ok = move_fd(fd, STDIN_FILENO);
    int saved = errno;
    close(fd);
    errno = saved;
    return ok;
}

static void child_start(Shell *sh, pid_t group, bool grouped, int gate[], const sigset_t *mask)
{
    close(gate[1]);
    if (grouped && setpgid(0, group) < 0) {
        syserror("setpgid");
        _exit(125);
    }
    sh->inherited_group = grouped ? getpgrp() : 0;
    reset_child_signals(sh);
    sigprocmask(SIG_SETMASK, mask, NULL);
    char byte;
    ssize_t n;
    do {
        n = read(gate[0], &byte, 1);
    } while (n < 0 && errno == EINTR);
    close(gate[0]);
    if (n != 0)
        _exit(125);
}

static void child_command(Shell *sh, Invocation *call, int previous, int next[], bool discard_input)
{
    if ((!move_fd(previous, STDIN_FILENO) || !move_fd(next[1], STDOUT_FILENO)) ||
        (discard_input && previous < 0 && !null_input())) {
        syserror("pipeline descriptors");
        _exit(125);
    }
    close_if_open(previous);
    close_if_open(next[0]);
    close_if_open(next[1]);
    if (!apply_actions(call))
        _exit(1);
    char **argv = arguments(call);
    if (!assign(sh, &call->assignments, argv != NULL, NULL))
        _exit(1);
    if (!argv)
        _exit(0);
    if (!is_builtin(argv[0]))
        exec_native(sh, argv);
    if (strcmp(argv[0], "source") == 0) {
        sh->jobs = (Jobs){0};
        if (!setup_signals(sh))
            _exit(125);
    }
    _exit(run_builtin(sh, argv));
}

static int run_chain(Shell *sh, const Chain *chain, const char *input);

static void stop_launch(Shell *sh, Job *job, size_t spawned)
{
    for (size_t i = 0; i < spawned; ++i)
        (void)kill(job->processes[i].pid, SIGKILL);
    for (size_t i = 0; i < spawned; ++i)
        while (waitpid(job->processes[i].pid, NULL, 0) < 0 && errno == EINTR)
            continue;
    jobs_remove(sh, job);
    restore_terminal(sh);
}

/* Children start together after process groups and terminal ownership are set. */
static int launch(Shell *sh, Invocation *calls, size_t count, const Chain *supervisor,
                  const char *input, const char *label, bool background)
{
    int gate[2];
    if (internal_pipe(gate) < 0) {
        syserror("pipeline gate");
        return 125;
    }
    Job *job = jobs_add(sh, count, label);
    pid_t group = sh->inherited_group;
    bool grouped = group > 0 || sh->job_control || background;
    bool discard_input = background && !sh->job_control;
    int previous = -1;
    size_t spawned = 0;
    sigset_t all_signals, mask;
    sigfillset(&all_signals);
    sigprocmask(SIG_BLOCK, &all_signals, &mask);
    for (size_t i = 0; i < count; ++i) {
        int next[2] = {-1, -1};
        if (i + 1 < count && internal_pipe(next) < 0) {
            syserror("pipe");
            break;
        }
        pid_t pid = fork();
        if (pid == 0) {
            child_start(sh, group, grouped, gate, &mask);
            if (supervisor) {
                if (discard_input && !null_input())
                    _exit(125);
                sh->jobs = (Jobs){0};
                if (!setup_signals(sh))
                    _exit(125);
                int result = run_chain(sh, supervisor, input);
                jobs_destroy(sh, shell_signal() != 0);
                _exit(result);
            }
            child_command(sh, &calls[i], previous, next, discard_input);
        }
        close_if_open(previous);
        close_if_open(next[1]);
        previous = next[0];
        if (pid < 0) {
            syserror("fork");
            break;
        }
        job->processes[i].pid = pid;
        ++spawned;
        if (grouped) {
            if (!group)
                group = pid;
            if (setpgid(pid, group) < 0) {
                syserror("setpgid");
                break;
            }
        }
    }
    close_if_open(previous);
    close(gate[0]);
    job->pgid = group;
    bool ok = spawned == count;
    if (ok && grouped && getpgid(job->processes[count - 1].pid) != group)
        ok = false;
    if (ok && sh->job_control && !background && tcsetpgrp(sh->tty, group) < 0) {
        syserror("terminal handoff");
        ok = false;
    }
    if (!ok)
        stop_launch(sh, job, spawned);
    close(gate[1]);
    sigprocmask(SIG_SETMASK, &mask, NULL);
    if (!ok)
        return 125;
    if (background) {
        jobs_started(sh, job);
        return 0;
    }
    return job_foreground(sh, job, false);
}

static char *pipeline_label(const char *input, size_t start, size_t end)
{
    size_t length = end - start;
    char *raw = copy_bytes(input + start, length > 240 ? 240 : length);
    Buffer label = {0};
    safe_text(&label, raw);
    free(raw);
    if (length > 240)
        buf_add(&label, "...", 3);
    return buf_take(&label);
}

static int run_pipeline(Shell *sh, const Pipeline *pipeline, const char *input, bool background)
{
    size_t count = pipeline->len;
    Invocation *calls = resize_array(NULL, count, sizeof(*calls));
    memset(calls, 0, count * sizeof(*calls));
    bool ok = true;
    for (size_t i = 0; i < count && ok; ++i)
        ok = plan_command(sh, &pipeline->commands[i], &calls[i]);
    int result = 1;
    if (ok) {
        char **argv = arguments(&calls[0]);
        if (!background && count == 1 &&
            (!argv || (is_builtin(argv[0]) && strcmp(argv[0], "env") != 0))) {
            result = run_parent(sh, &calls[0]);
        } else {
            char *label = background || sh->job_control
                              ? pipeline_label(input, pipeline->start, pipeline->end)
                              : copy_string("");
            result = launch(sh, calls, count, NULL, input, label, background);
            free(label);
        }
    }
    invocations_free(calls, count);
    return result;
}

static int run_chain(Shell *sh, const Chain *chain, const char *input)
{
    TokenKind previous = END;
    for (size_t i = 0; i < chain->len && !sh->exiting && !shell_signal(); ++i) {
        const Pipeline *pipeline = &chain->pipes[i];
        if (!((previous == AND && sh->status != 0) || (previous == OR && sh->status == 0)))
            sh->status = run_pipeline(sh, pipeline, input, false);
        previous = pipeline->next;
    }
    return shell_signal() ? 128 + shell_signal() : sh->status;
}

int execute_program(Shell *sh, const Program *program, const char *input)
{
    for (size_t i = 0; i < program->len && !sh->exiting && !shell_signal(); ++i) {
        jobs_reap(sh);
        const Chain *chain = &program->chains[i];
        if (!chain->background) {
            sh->status = run_chain(sh, chain, input);
        } else if (chain->len == 1) {
            sh->status = run_pipeline(sh, chain->pipes, input, true);
        } else {
            char *label =
                pipeline_label(input, chain->pipes[0].start, chain->pipes[chain->len - 1].end);
            sh->status = launch(sh, NULL, 1, chain, input, label, true);
            free(label);
        }
    }
    return sh->status;
}

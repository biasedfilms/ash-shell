#include "ash.h"

#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <poll.h>
#include <signal.h>
#include <stdlib.h>
#include <string.h>
#include <sys/wait.h>
#include <unistd.h>

static volatile sig_atomic_t wake_fd = -1;
static volatile sig_atomic_t resize_pending;

static const int watched[] = {SIGCHLD, SIGINT, SIGQUIT, SIGHUP, SIGTERM, SIGWINCH};
static const int terminal_signals[] = {SIGTTIN, SIGTTOU, SIGTSTP};

static void on_signal(int signo)
{
    int saved = errno;
    if (signo == SIGWINCH)
        resize_pending = 1;
    else if (signo != SIGCHLD && (signo == SIGTERM || signo == SIGHUP ||
                                  (shell_signal() != SIGTERM && shell_signal() != SIGHUP)))
        set_shell_signal(signo);
    unsigned char byte = 0;
    if (wake_fd >= 0) {
        ssize_t n;
        do {
            n = write((int)wake_fd, &byte, 1);
        } while (n < 0 && errno == EINTR);
    }
    errno = saved;
}

static int disposition(int signo, void (*handler)(int))
{
    struct sigaction action = {.sa_handler = handler};
    sigfillset(&action.sa_mask);
    return sigaction(signo, &action, NULL);
}

bool setup_signals(Shell *sh)
{
    if (internal_pipe(sh->event) < 0)
        goto failed;
    if (fcntl(sh->event[0], F_SETFL, O_NONBLOCK) < 0 ||
        fcntl(sh->event[1], F_SETFL, O_NONBLOCK) < 0)
        goto failed;
    wake_fd = sh->event[1];
    if (disposition(SIGPIPE, SIG_IGN) < 0)
        goto failed;
    for (size_t i = 0; i < sizeof(watched) / sizeof(*watched); ++i)
        if (disposition(watched[i], on_signal) < 0)
            goto failed;
    return true;

failed:
    syserror("signal setup");
    wake_fd = -1;
    if (sh->event[0] >= 0)
        close(sh->event[0]);
    if (sh->event[1] >= 0)
        close(sh->event[1]);
    sh->event[0] = sh->event[1] = -1;
    return false;
}

static void event_discard_in_child(Shell *sh)
{
    wake_fd = -1;
    set_shell_signal(0);
    resize_pending = 0;
    if (sh->event[0] >= 0)
        close(sh->event[0]);
    if (sh->event[1] >= 0)
        close(sh->event[1]);
    sh->event[0] = sh->event[1] = -1;
    if (sh->tty >= 0)
        close(sh->tty);
    sh->tty = -1;
    sh->have_modes = sh->job_control = sh->interactive = sh->bracketed_paste = false;
    sh->in_child = true;
}

void reset_child_signals(Shell *sh)
{
    event_discard_in_child(sh);
    for (size_t i = 0; i < sizeof(watched) / sizeof(*watched); ++i)
        (void)disposition(watched[i], SIG_DFL);
    for (size_t i = 0; i < sizeof(terminal_signals) / sizeof(*terminal_signals); ++i)
        (void)disposition(terminal_signals[i], SIG_DFL);
    (void)disposition(SIGPIPE, SIG_DFL);
}

bool setup_terminal(Shell *sh)
{
    int tty = internal_fd(open("/dev/tty", O_RDWR | O_CLOEXEC));
    if (tty < 0)
        return false;
    pid_t group = getpgrp();
    pid_t foreground;
    while ((foreground = tcgetpgrp(tty)) >= 0 && foreground != group) {
        if (disposition(SIGTTIN, SIG_DFL) < 0 || kill(-group, SIGTTIN) < 0)
            goto failed;
        if (shell_signal())
            goto failed;
        group = getpgrp();
    }
    if (foreground < 0)
        goto failed;
#ifdef __APPLE__
    /* Darwin poll(2) rejects the /dev/tty proxy. Open the underlying tty. */
    int device = -1;
    for (int fd = STDIN_FILENO; fd <= STDERR_FILENO && device < 0; ++fd) {
        if (tcgetpgrp(fd) == foreground) {
            const char *path = ttyname(fd);
            if (path)
                device = internal_fd(open(path, O_RDWR | O_CLOEXEC | O_NOCTTY));
        }
    }
    if (device < 0) {
        errno = ENOTTY;
        goto failed;
    }
    close(tty);
    tty = device;
#endif

    for (size_t i = 0; i < sizeof(terminal_signals) / sizeof(*terminal_signals); ++i)
        if (disposition(terminal_signals[i], SIG_IGN) < 0)
            goto failed;
    if (group != sh->pid && setpgid(0, sh->pid) < 0)
        goto failed;
    if (tcgetattr(tty, &sh->modes) < 0 || tcsetpgrp(tty, sh->pid) < 0)
        goto failed;
    sh->previous_group = foreground;
    sh->tty = tty;
    sh->have_modes = sh->job_control = true;
    return true;

failed:
    syserror("controlling terminal");
    close(tty);
    return false;
}

/* A notice during signal cleanup must not depend on the pending signal flag. */
static void terminal_notice(int fd, const char *text, size_t size)
{
    struct pollfd output = {.fd = fd, .events = POLLOUT};
    if (poll(&output, 1, 0) <= 0 || !(output.revents & POLLOUT))
        return;
    ssize_t n;
    do {
        n = write(fd, text, size);
    } while (n < 0 && errno == EINTR);
}

void restore_terminal(Shell *sh)
{
    if (sh->tty < 0)
        return;
    while (tcsetpgrp(sh->tty, sh->pid) < 0 && errno == EINTR)
        continue;
    if (sh->have_modes)
        while (tcsetattr(sh->tty, TCSANOW, &sh->modes) < 0 && errno == EINTR)
            continue;
    if (sh->bracketed_paste) {
        terminal_notice(sh->tty, "\033[?2004l", 8);
        sh->bracketed_paste = false;
    }
}

void release_terminal(Shell *sh)
{
    if (sh->tty >= 0) {
        restore_terminal(sh);
        if (sh->previous_group > 0 && sh->previous_group != sh->pid)
            (void)tcsetpgrp(sh->tty, sh->previous_group);
        close(sh->tty);
        sh->tty = -1;
    }
}

static void drain_events(const Shell *sh)
{
    if (sh->event[0] >= 0) {
        char data[128];
        while (read(sh->event[0], data, sizeof(data)) > 0)
            continue;
    }
}

int event_take(Shell *sh)
{
    sigset_t set, old;
    sigfillset(&set);
    sigprocmask(SIG_BLOCK, &set, &old);
    int signum = shell_signal();
    set_shell_signal(0);
    drain_events(sh);
    sigprocmask(SIG_SETMASK, &old, NULL);
    return signum;
}

bool shell_resized(void)
{
    sigset_t set, old;
    sigemptyset(&set);
    sigaddset(&set, SIGWINCH);
    sigprocmask(SIG_BLOCK, &set, &old);
    bool result = resize_pending != 0;
    resize_pending = 0;
    sigprocmask(SIG_SETMASK, &old, NULL);
    return result;
}

int wait_event(Shell *sh, int input_fd, int timeout, bool *input_ready)
{
    struct pollfd fds[] = {{.fd = sh->event[0], .events = POLLIN},
                           {.fd = input_fd, .events = POLLIN}};
    int result = poll(fds, 2, timeout);
    if (result < 0 && errno != EINTR)
        return -1;
    if ((fds[0].revents | fds[1].revents) & POLLNVAL) {
        errno = EBADF;
        return -1;
    }
    if (fds[0].revents & POLLIN)
        drain_events(sh);
    if (input_ready)
        *input_ready = (fds[1].revents & (POLLIN | POLLHUP | POLLERR)) != 0;
    return result < 0 ? 1 : result;
}

static int job_state(const Job *job)
{
    bool stopped = false;
    for (size_t i = 0; i < job->count; ++i) {
        if (job->processes[i].state == RUNNING)
            return RUNNING;
        if (job->processes[i].state == STOPPED)
            stopped = true;
    }
    return stopped ? STOPPED : DONE;
}

int job_status(const Job *job)
{
    if (job_state(job) == STOPPED) {
        for (size_t i = job->count; i > 0; --i)
            if (job->processes[i - 1].state == STOPPED)
                return 128 + WSTOPSIG(job->processes[i - 1].status);
    }
    int status = job->processes[job->count - 1].status;
    if (WIFEXITED(status))
        return WEXITSTATUS(status);
    if (WIFSIGNALED(status))
        return 128 + WTERMSIG(status);
    return 1;
}

static void job_free(Job *job)
{
    free(job->processes);
    free(job->label);
}

Job *jobs_add(Shell *sh, size_t count, const char *label)
{
    Jobs *jobs = &sh->jobs;
    size_t completed = 0;
    for (size_t i = jobs->len; i > 0; --i)
        if (job_state(&jobs->items[i - 1]) == DONE && ++completed > 128)
            jobs_remove(sh, &jobs->items[i - 1]);
    jobs->items = grow_array(jobs->items, &jobs->cap, jobs->len + 1, sizeof(*jobs->items));
    Process *processes = resize_array(NULL, count, sizeof(*processes));
    memset(processes, 0, count * sizeof(*processes));
    Job *job = &jobs->items[jobs->len++];
    *job = (Job){.count = count, .processes = processes, .label = copy_string(label)};
    return job;
}

static void assign_id(Shell *sh, Job *job)
{
    if (!job->id)
        job->id = ++sh->jobs.next_id;
}

void jobs_remove(Shell *sh, Job *job)
{
    Jobs *jobs = &sh->jobs;
    size_t i = (size_t)(job - jobs->items);
    job_free(job);
    --jobs->len;
    memmove(jobs->items + i, jobs->items + i + 1, (jobs->len - i) * sizeof(*job));
}

static void record_status(Shell *sh, pid_t pid, int status)
{
    for (size_t j = 0; j < sh->jobs.len; ++j) {
        Job *job = &sh->jobs.items[j];
        for (size_t i = 0; i < job->count; ++i) {
            Process *proc = &job->processes[i];
            if (proc->pid != pid || proc->state == DONE)
                continue;
            int old = job_state(job);
            if (WIFCONTINUED(status)) {
                proc->state = RUNNING;
            } else {
                proc->status = status;
                proc->state = WIFSTOPPED(status) ? STOPPED : DONE;
            }
            if (old != job_state(job))
                job->announced = false;
            return;
        }
    }
}

void jobs_reap(Shell *sh)
{
    if (!sh->jobs.len)
        return;
    int status;
    for (;;) {
        pid_t pid = waitpid(-1, &status, WNOHANG | WUNTRACED | WCONTINUED);
        if (pid > 0)
            record_status(sh, pid, status);
        else if (pid == 0 || errno != EINTR)
            break;
    }
}

static const char *state_name(int state)
{
    return state == RUNNING ? "Running" : state == STOPPED ? "Stopped" : "Done";
}

bool jobs_notify(Shell *sh)
{
    jobs_reap(sh);
    if (!sh->interactive)
        return false;
    for (size_t i = 0; i < sh->jobs.len; ++i) {
        const Job *job = &sh->jobs.items[i];
        if (job->background && !job->announced && job_state(job) != RUNNING)
            return true;
    }
    return false;
}

void jobs_print_notifications(Shell *sh)
{
    for (size_t i = 0; i < sh->jobs.len; ++i) {
        Job *job = &sh->jobs.items[i];
        int state = job_state(job);
        if (job->background && !job->announced && state != RUNNING) {
            (void)fd_print(sh->tty, "[%u] %s  %s\r\n", job->id, state_name(state), job->label);
            job->announced = true;
        }
    }
}

static int signal_job(const Shell *sh, const Job *job, int signo)
{
    if (job->pgid > 0 && job->pgid != sh->inherited_group)
        return kill(-job->pgid, signo);
    int result = 0;
    for (size_t i = 0; i < job->count; ++i) {
        const Process *proc = &job->processes[i];
        if (proc->state != DONE && kill(proc->pid, signo) < 0 && errno != ESRCH)
            result = -1;
    }
    return result;
}

void jobs_started(Shell *sh, Job *job)
{
    assign_id(sh, job);
    job->background = job->asynchronous = true;
    sh->last_background = job->processes[job->count - 1].pid;
    if (sh->interactive)
        (void)fd_print(sh->tty, "[%u] %ld\n", job->id, (long)sh->last_background);
}

static int wait_for(Shell *sh, Job *job, bool foreground)
{
    int forwarded = 0;
    for (;;) {
        jobs_reap(sh);
        if (job_state(job) != RUNNING)
            return job_status(job);
        int signo = shell_signal();
        if (signo) {
            if (!foreground)
                return 128 + signo;
            if (signo != forwarded) {
                (void)signal_job(sh, job, signo);
                forwarded = signo;
            }
            if (signo == SIGHUP || signo == SIGTERM)
                return 128 + signo;
        }
        if (wait_event(sh, -1, -1, NULL) < 0) {
            syserror("wait");
            return 1;
        }
    }
}

static int resume_job(Shell *sh, Job *job)
{
    if (signal_job(sh, job, SIGCONT) < 0) {
        syserror("SIGCONT");
        return -1;
    }
    for (size_t i = 0; i < job->count; ++i)
        if (job->processes[i].state == STOPPED)
            job->processes[i].state = RUNNING;
    job->announced = false;
    return 0;
}

int job_foreground(Shell *sh, Job *job, bool resume)
{
    if (resume && sh->job_control) {
        if (tcsetpgrp(sh->tty, job->pgid) < 0) {
            syserror("fg: terminal");
            return 1;
        }
        if (job->have_modes)
            (void)tcsetattr(sh->tty, TCSANOW, &job->modes);
    }
    if (resume && resume_job(sh, job) < 0) {
        restore_terminal(sh);
        return 1;
    }
    job->background = false;
    int result = wait_for(sh, job, true);
    int state = job_state(job);
    while (state == STOPPED && sh->inherited_group > 0 && !shell_signal()) {
        /* The outer shell tracks this interpreter as the job's process. */
        raise(SIGSTOP);
        if (resume_job(sh, job) < 0)
            break;
        result = wait_for(sh, job, true);
        state = job_state(job);
    }
    if (state == STOPPED && sh->job_control)
        job->have_modes = tcgetattr(sh->tty, &job->modes) == 0;
    restore_terminal(sh);
    if (state == STOPPED) {
        assign_id(sh, job);
        job->background = true;
        if (sh->interactive)
            (void)fd_print(sh->tty, "\n[%u] Stopped  %s\n", job->id, job->label);
        job->announced = true;
    } else if (state == DONE) {
        int status = job->processes[job->count - 1].status;
        if (WIFSIGNALED(status) && WTERMSIG(status) == SIGINT)
            on_signal(SIGINT);
        if (sh->interactive && WIFSIGNALED(status) &&
            (WTERMSIG(status) == SIGINT || WTERMSIG(status) == SIGQUIT))
            terminal_notice(sh->tty, "\n", 1);
        jobs_remove(sh, job);
    }
    return result;
}

static Job *select_job(Shell *sh, const char *arg, bool allow_done, bool allow_pid)
{
    long n = 0;
    bool by_id = !arg || *arg == '%';
    if (arg && ((!by_id && !allow_pid) || !parse_number(arg + by_id, &n) || n <= 0))
        return NULL;
    for (size_t i = sh->jobs.len; i > 0; --i) {
        Job *job = &sh->jobs.items[i - 1];
        if (!job->id || (!allow_done && job_state(job) == DONE))
            continue;
        if (!arg || (by_id && (unsigned long)n == job->id))
            return job;
        if (!by_id)
            for (size_t p = 0; p < job->count; ++p)
                if (job->processes[p].pid == n)
                    return job;
    }
    return NULL;
}

int jobs_builtin(Shell *sh, char **argv)
{
    const char *name = argv[0], *arg = argv[1];
    jobs_reap(sh);
    if (strcmp(name, "jobs") == 0) {
        if (arg) {
            errorf("usage: jobs");
            return 2;
        }
        for (size_t i = 0; i < sh->jobs.len; ++i) {
            const Job *job = &sh->jobs.items[i];
            if (job->id && (job_state(job) != DONE || !job->announced))
                outf("[%u] %s  %s\n", job->id, state_name(job_state(job)), job->label);
        }
        return 0;
    }
    if (sh->in_child && sh->event[0] < 0) {
        errorf("%s: unavailable in a pipeline or background builtin", name);
        return strcmp(name, "wait") == 0 ? 127 : 1;
    }
    if (strcmp(name, "wait") == 0) {
        if (!arg) {
            for (size_t i = 0; i < sh->jobs.len;) {
                Job *job = &sh->jobs.items[i];
                if (job->id && job->asynchronous)
                    (void)wait_for(sh, job, false);
                if (shell_signal())
                    return 128 + shell_signal();
                if (job_state(job) == DONE)
                    jobs_remove(sh, job);
                else
                    ++i;
            }
            return 0;
        }
        int result = 0;
        for (size_t i = 1; argv[i]; ++i) {
            Job *job = select_job(sh, argv[i], true, true);
            if (!job) {
                errorf("wait: no such job: %s", argv[i]);
                result = 127;
                continue;
            }
            result = wait_for(sh, job, false);
            if (job_state(job) == DONE)
                jobs_remove(sh, job);
            if (shell_signal())
                break;
        }
        return result;
    }
    if (arg && argv[2]) {
        errorf("usage: %s [%%job]", name);
        return 2;
    }
    Job *job = select_job(sh, arg, false, false);
    if (!job) {
        errorf("%s: no such job%s%s", name, arg ? ": " : "", arg ? arg : "");
        return 1;
    }
    if (strcmp(name, "fg") == 0)
        return job_foreground(sh, job, true);
    if (resume_job(sh, job) < 0)
        return 1;
    job->background = true;
    outf("[%u] %s &\n", job->id, job->label);
    return 0;
}

bool jobs_have_stopped(const Shell *sh)
{
    for (size_t i = 0; i < sh->jobs.len; ++i)
        if (job_state(&sh->jobs.items[i]) == STOPPED)
            return true;
    return false;
}

void jobs_destroy(Shell *sh, bool hangup)
{
    for (size_t i = 0; i < sh->jobs.len; ++i) {
        Job *job = &sh->jobs.items[i];
        int state = job_state(job);
        if ((hangup && state != DONE) || state == STOPPED) {
            (void)signal_job(sh, job, SIGHUP);
            (void)signal_job(sh, job, SIGCONT);
        }
        job_free(job);
    }
    free(sh->jobs.items);
    sh->jobs = (Jobs){0};
}

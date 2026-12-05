#include "ash.h"

#include <errno.h>
#include <locale.h>
#include <signal.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

static Shell *terminal_owner;

static void atexit_restore(void)
{
    if (terminal_owner)
        release_terminal(terminal_owner);
}

static Diagnostic evaluate(Shell *sh, const char *input, bool partial)
{
    Tokens tokens = {0};
    Program program = {0};
    Diagnostic result = lex_input(input, &tokens, partial);
    if (!result.status)
        result = parse(&tokens, &program);
    if (!result.status && program.len)
        sh->status = execute_program(sh, &program, input);
    program_free(&program);
    tokens_free(&tokens);
    return result;
}

static int syntax_error(Shell *sh, Diagnostic result, const char *input, const char *name,
                        size_t line)
{
    for (size_t i = 0; i < result.offset; ++i)
        if (input[i] == '\n')
            ++line;
    if (name)
        errorf("%s:%zu: syntax error: %s", name, line, result.message);
    else
        errorf("syntax error: %s", result.message);
    return sh->status = 2;
}

int shell_eval(Shell *sh, const char *input)
{
    if (strlen(input) > INPUT_MAX) {
        errorf("command exceeds the input limit");
        return sh->status = 2;
    }
    Diagnostic result = evaluate(sh, input, false);
    return result.status ? syntax_error(sh, result, input, NULL, 0) : sh->status;
}

typedef enum { LINE, LINE_EOF, LINE_INTERRUPT, LINE_ERROR, LINE_INVALID } LineResult;

static LineResult read_line(Shell *sh, FILE *stream, Buffer *input, bool poll_input)
{
    for (;;) {
        if (poll_input) {
            bool ready = false;
            while (!ready) {
                jobs_reap(sh);
                if (shell_signal())
                    return LINE_INTERRUPT;
                if (wait_event(sh, fileno(stream), -1, &ready) < 0)
                    return LINE_ERROR;
            }
        }
        errno = 0;
        int c = getc(stream);
        if (c == EOF) {
            if (ferror(stream)) {
                if (errno == EINTR) {
                    clearerr(stream);
                    jobs_reap(sh);
                    if (shell_signal())
                        return LINE_INTERRUPT;
                    continue;
                }
                return LINE_ERROR;
            }
            return input->len ? LINE : LINE_EOF;
        }
        if (c == 0 || input->len >= INPUT_MAX)
            return LINE_INVALID;
        buf_char(input, (char)c);
        if (c == '\n')
            return LINE;
    }
}

int shell_stream(Shell *sh, FILE *stream, const char *name)
{
    Buffer input = {0};
    size_t start = 1, line = 1;
    Diagnostic last = {0};
    bool poll_input = stream == stdin && lseek(STDIN_FILENO, 0, SEEK_CUR) < 0;
    while (!sh->exiting && !shell_signal()) {
        size_t previous = input.len;
        LineResult read = read_line(sh, stream, &input, poll_input);
        if (read == LINE_EOF || (read == LINE && previous == input.len)) {
            if (last.status) {
                last = evaluate(sh, input.data, false);
                if (last.status)
                    syntax_error(sh, last, input.data, name, start);
            }
            break;
        }
        if (read == LINE_ERROR) {
            syserror(name);
            sh->status = 1;
            break;
        }
        if (read == LINE_INTERRUPT)
            break;
        if (read == LINE_INVALID) {
            errorf("%s:%zu: NUL byte or input exceeds the limit", name, line);
            sh->status = 2;
            break;
        }
        ++line;
        last = evaluate(sh, input.data, !feof(stream));
        if (last.status == SYNTAX_MORE && !feof(stream))
            continue;
        if (last.status) {
            syntax_error(sh, last, input.data, name, start);
            break;
        }
        buf_reset(&input);
        start = line;
        jobs_reap(sh);
    }
    free(input.data);
    int signo = shell_signal();
    if (signo)
        sh->status = 128 + signo;
    return sh->status;
}

int shell_source(Shell *sh, const char *path)
{
    if (sh->source_depth >= SOURCE_MAX_DEPTH) {
        errorf("source: nesting limit reached: %s", path);
        return 1;
    }
    FILE *stream = open_input(path);
    if (!stream) {
        syserror(path);
        return 1;
    }
    ++sh->source_depth;
    sh->status = 0;
    int result = shell_stream(sh, stream, path);
    --sh->source_depth;
    fclose(stream);
    return result;
}

static void interactive_loop(Shell *sh)
{
    Buffer input = {0};
    Diagnostic pending = {0};
    while (!sh->exiting) {
        if (jobs_notify(sh))
            jobs_print_notifications(sh);
        char *line = NULL;
        EditResult result = edit_line(sh, input.len != 0, &line);
        if (result == EDIT_ERROR) {
            sh->status = 1;
            break;
        }
        if (result == EDIT_EOF) {
            if (input.len)
                syntax_error(sh, pending, input.data, NULL, 0);
            if (jobs_have_stopped(sh)) {
                static const char warning[] = "ash: there are stopped jobs\n";
                write_all(sh->tty, warning, sizeof(warning) - 1);
                buf_reset(&input);
                if (!sh->exit_status) {
                    sh->exit_status = 1;
                    continue;
                }
            }
            break;
        }
        sh->exit_status = 0;
        if (result == EDIT_CANCEL) {
            int signo = event_take(sh);
            buf_reset(&input);
            sh->status = 128 + (signo ? signo : SIGINT);
            if (signo == SIGINT)
                (void)write_all(sh->tty, "^C\n", 3);
            else if (signo == SIGQUIT)
                (void)write_all(sh->tty, "^\\\n", 3);
            if (signo == SIGTERM || signo == SIGHUP)
                break;
            continue;
        }
        if (result == EDIT_INVALID) {
            errorf("NUL byte or input exceeds the limit");
            buf_reset(&input);
            sh->status = 2;
            continue;
        }
        size_t n = strlen(line);
        if (n >= INPUT_MAX - input.len) {
            errorf("command exceeds the input limit");
            free(line);
            buf_reset(&input);
            sh->status = 2;
            continue;
        }
        buf_add(&input, line, n);
        buf_char(&input, '\n');
        free(line);
        pending = evaluate(sh, input.data, true);
        if (pending.status == SYNTAX_MORE)
            continue;
        if (pending.status)
            syntax_error(sh, pending, input.data, NULL, 0);
        int signo = event_take(sh);
        if (signo == SIGTERM || signo == SIGHUP) {
            sh->status = 128 + signo;
            break;
        }
        input.data[--input.len] = '\0';
        history_add(sh, input.data);
        buf_reset(&input);
    }
    free(input.data);
}

static void load_rc(Shell *sh)
{
    char *path = user_path("XDG_CONFIG_HOME", ".config", "ashrc");
    if (!path)
        return;
    FILE *stream = open_input(path);
    if (stream) {
        ++sh->source_depth;
        (void)shell_stream(sh, stream, path);
        --sh->source_depth;
        fclose(stream);
    } else if (errno != ENOENT) {
        syserror(path);
    }
    free(path);
    if (!sh->exiting && !shell_signal())
        sh->status = 0;
}

static void usage(FILE *out)
{
    fputs("Usage: ash-shell [--no-rc] [-i] [-c command [name [argument ...]]]\n"
          "       ash-shell [--no-rc] [--] [script [argument ...]]\n"
          "       ash-shell --help | --version\n",
          out);
}

int main(int argc, char **argv)
{
    setvbuf(stdout, NULL, _IONBF, 0);
    setvbuf(stderr, NULL, _IONBF, 0);
    const char *command = NULL, *script = NULL;
    bool no_rc = false, force_interactive = false;
    int i = 1;
    for (; i < argc && argv[i][0] == '-' && argv[i][1]; ++i) {
        if (strcmp(argv[i], "--") == 0) {
            ++i;
            break;
        }
        if (strcmp(argv[i], "--help") == 0) {
            usage(stdout);
            return 0;
        }
        if (strcmp(argv[i], "--version") == 0) {
            puts("ash-shell " ASH_VERSION "\nCopyright (c) 2026 Mikael Kalesaran");
            return 0;
        }
        if (strcmp(argv[i], "--no-rc") == 0) {
            no_rc = true;
        } else if (strcmp(argv[i], "-i") == 0) {
            force_interactive = true;
        } else if (strcmp(argv[i], "-c") == 0 && i + 1 < argc) {
            command = argv[++i];
            ++i;
            break;
        } else {
            usage(stderr);
            return 2;
        }
    }
    if (!command && i < argc && strcmp(argv[i], "-") != 0)
        script = argv[i];
    const char *arg0 = i < argc ? argv[i++] : "ash-shell";
    (void)setlocale(LC_ALL, "");
    static Shell sh;
    sh = (Shell){.pid = getpid(),
                 .tty = -1,
                 .event = {-1, -1},
                 .arg0 = arg0,
                 .args = argv + i,
                 .argc = (size_t)(argc - i),
                 .interactive = !command && !script && (force_interactive || isatty(STDIN_FILENO))};
    if (!setup_signals(&sh))
        return 125;
    if (sh.interactive && !setup_terminal(&sh)) {
        if (force_interactive) {
            errorf("interactive mode requires a controlling terminal");
            return 125;
        }
        sh.interactive = false;
    }
    terminal_owner = &sh;
    if (atexit(atexit_restore) != 0) {
        release_terminal(&sh);
        return 125;
    }
    if (sh.interactive) {
        if (MB_CUR_MAX == 1 && !setlocale(LC_CTYPE, "C.UTF-8"))
            (void)setlocale(LC_CTYPE, "en_US.UTF-8");
        if (!no_rc)
            load_rc(&sh);
        if (!sh.exiting && !shell_signal()) {
            history_init(&sh);
            interactive_loop(&sh);
        }
    } else if (command) {
        shell_eval(&sh, command);
    } else if (script) {
        sh.status = shell_source(&sh, script);
    } else {
        setvbuf(stdin, NULL, _IONBF, 0);
        shell_stream(&sh, stdin, "stdin");
    }
    int signo = shell_signal();
    int status = signo ? 128 + signo : sh.status;
    release_terminal(&sh);
    jobs_destroy(&sh, sh.interactive || signo);
    history_free(&sh.history);
    names_free(&sh.aliases);
    names_free(&sh.variables);
    close(sh.event[0]);
    close(sh.event[1]);
    terminal_owner = NULL;
    return sh.exiting ? sh.exit_status : status;
}

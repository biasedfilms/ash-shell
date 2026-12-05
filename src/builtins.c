#include "ash.h"

#include <errno.h>
#include <stdarg.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

extern char **environ;

/* Builtin output must never be buffered across descriptor restoration. */
static bool output_failed;

static void out_bytes(const char *text, size_t size)
{
    if (!output_failed && !write_all(STDOUT_FILENO, text, size))
        output_failed = true;
}

static void out_text(const char *text) { out_bytes(text, strlen(text)); }

static void out_char(char byte) { out_bytes(&byte, 1); }

void outf(const char *fmt, ...)
{
    va_list args;
    va_start(args, fmt);
    if (!output_failed && !fd_vprint(STDOUT_FILENO, fmt, &args))
        output_failed = true;
    va_end(args);
}

static int usage_error(const char *usage)
{
    errorf("usage: %s", usage);
    return 2;
}

static bool valid_name(const char *name)
{
    size_t n = name_length(name);
    return n && !name[n];
}

static void quote(const char *text)
{
    out_char('\'');
    for (; *text; ++text) {
        if (*text == '\'')
            out_text("'\\''");
        else
            out_char((unsigned char)*text);
    }
    out_char('\'');
}

static bool export_value(Shell *sh, const char *name, const char *value)
{
    if (setenv(name, value, 1) < 0) {
        syserror(name);
        return false;
    }
    names_unset(&sh->variables, name);
    return true;
}

static int builtin_cd(Shell *sh, char **argv)
{
    size_t i = 1;
    if (argv[i] && (strcmp(argv[i], "-P") == 0 || strcmp(argv[i], "--") == 0))
        ++i;
    if (argv[i] && (argv[i + 1] || (argv[i][0] == '-' && argv[i][1] && i == 1)))
        return usage_error("cd [-P|--] [directory]");
    const char *arg = argv[i], *target = arg;
    bool previous = arg && strcmp(arg, "-") == 0;
    if (!arg || previous)
        target = shell_get(sh, previous ? "OLDPWD" : "HOME");
    if (!target) {
        errorf("cd: %s is unset", previous ? "OLDPWD" : "HOME");
        return 1;
    }
    char *old = physical_cwd();
    if (chdir(target) < 0) {
        errorf("cd: %s: %s", target, strerror(errno));
        free(old);
        return 1;
    }
    char *current = physical_cwd();
    bool ok = true;
    if (old)
        ok = export_value(sh, "OLDPWD", old);
    if (current) {
        if (!export_value(sh, "PWD", current))
            ok = false;
    } else {
        syserror("cd: current directory");
        unsetenv("PWD");
        names_unset(&sh->variables, "PWD");
        ok = false;
    }
    if (previous && current)
        outf("%s\n", current);
    free(current);
    free(old);
    return ok ? 0 : 1;
}

static int builtin_pwd(Shell *sh, char **argv)
{
    (void)sh;
    if (argv[1] && (strcmp(argv[1], "-P") != 0 || argv[2]))
        return usage_error("pwd [-P]");
    char *current = physical_cwd();
    if (!current) {
        syserror("pwd");
        return 1;
    }
    outf("%s\n", current);
    free(current);
    return 0;
}

static int builtin_exit(Shell *sh, char **argv)
{
    if (argv[1] && argv[2])
        return usage_error("exit [status]");
    long status = sh->status;
    if (argv[1] && !parse_number(argv[1], &status))
        return usage_error("exit [status]");
    sh->exiting = true;
    sh->exit_status = (unsigned char)status;
    return sh->exit_status;
}

static int builtin_echo(Shell *sh, char **argv)
{
    (void)sh;
    bool newline = !argv[1] || strcmp(argv[1], "-n") != 0;
    size_t start = newline ? 1 : 2;
    for (size_t i = start; argv[i]; ++i) {
        if (i != start)
            out_char(' ');
        out_text(argv[i]);
    }
    if (newline)
        out_char('\n');
    return 0;
}

static int builtin_export(Shell *sh, char **argv)
{
    if (!argv[1] || strcmp(argv[1], "-p") == 0) {
        if (argv[1] && argv[2])
            return usage_error("export [-p | name[=value] ...]");
        for (char **entry = environ; *entry; ++entry) {
            size_t n = assignment_length(*entry);
            if (n) {
                out_text("export ");
                out_bytes(*entry, n + 1);
                quote(*entry + n + 1);
                out_char('\n');
            }
        }
        return 0;
    }
    int ret = 0;
    for (size_t i = 1; argv[i]; ++i) {
        size_t n = assignment_length(argv[i]);
        if (!n && !valid_name(argv[i])) {
            errorf("export: invalid name: %s", argv[i]);
            ret = 2;
            continue;
        }
        char *name = n ? copy_bytes(argv[i], n) : copy_string(argv[i]);
        const char *value = n ? argv[i] + n + 1 : shell_get(sh, name);
        if (!export_value(sh, name, value ? value : ""))
            ret = 1;
        free(name);
    }
    return ret;
}

static int builtin_unset(Shell *sh, char **argv)
{
    int ret = 0;
    for (size_t i = 1; argv[i]; ++i) {
        if (!valid_name(argv[i])) {
            errorf("unset: invalid name: %s", argv[i]);
            ret = 2;
        } else if (unsetenv(argv[i]) < 0) {
            syserror(argv[i]);
            ret = 1;
        } else {
            names_unset(&sh->variables, argv[i]);
        }
    }
    return ret;
}

static int builtin_env(Shell *sh, char **argv)
{
    size_t i = 1;
    if (argv[i] && strcmp(argv[i], "--") == 0)
        ++i;
    else if (argv[i] && argv[i][0] == '-' && argv[i][1])
        return usage_error("env [--] [name=value ...] [program [argument ...]]");
    size_t n;
    while (argv[i] && (n = assignment_length(argv[i]))) {
        char *name = copy_bytes(argv[i], n);
        bool ok = export_value(sh, name, argv[i] + n + 1);
        free(name);
        if (!ok)
            return 1;
        ++i;
    }
    if (argv[i])
        exec_native(sh, argv + i);
    for (char **entry = environ; *entry; ++entry)
        outf("%s\n", *entry);
    return 0;
}

static bool alias_name(const char *text)
{
    return *text && strspn(text, "abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ"
                                 "0123456789_-+.") == strlen(text);
}

static bool alias_value(const char *text)
{
    Tokens tokens = {0};
    Diagnostic diag = lex(text, &tokens);
    bool valid = !diag.status && tokens.len > 1;
    for (size_t i = 0; valid && i + 1 < tokens.len; ++i)
        valid = tokens.items[i].kind == WORD;
    tokens_free(&tokens);
    return valid;
}

static void print_alias(const char *name, const char *value)
{
    outf("alias %s=", name);
    quote(value);
    out_char('\n');
}

static int builtin_alias(Shell *sh, char **argv)
{
    if (!argv[1]) {
        for (size_t i = 0; i < sh->aliases.len; ++i)
            print_alias(sh->aliases.items[i].name, sh->aliases.items[i].value);
        return 0;
    }
    int result = 0;
    for (size_t i = 1; argv[i]; ++i) {
        const char *eq = strchr(argv[i], '=');
        if (!eq) {
            const char *value = names_get(&sh->aliases, argv[i]);
            if (value) {
                print_alias(argv[i], value);
            } else {
                errorf("alias: unknown name: %s", argv[i]);
                result = 1;
            }
            continue;
        }
        char *name = copy_bytes(argv[i], (size_t)(eq - argv[i]));
        if (alias_name(name) && alias_value(eq + 1)) {
            names_set(&sh->aliases, name, eq + 1);
        } else {
            errorf("alias: expected a valid name and a sequence of words: %s", name);
            result = 2;
        }
        free(name);
    }
    return result;
}

static int builtin_unalias(Shell *sh, char **argv)
{
    if (!argv[1])
        return usage_error("unalias -a | name ...");
    if (strcmp(argv[1], "-a") == 0) {
        if (argv[2])
            return usage_error("unalias -a | name ...");
        names_free(&sh->aliases);
        return 0;
    }
    int status = 0;
    for (size_t i = 1; argv[i]; ++i) {
        if (!names_get(&sh->aliases, argv[i])) {
            errorf("unalias: unknown name: %s", argv[i]);
            status = 1;
        }
        names_unset(&sh->aliases, argv[i]);
    }
    return status;
}

static int identify(Shell *sh, char **argv, bool verbose)
{
    int result = 0;
    for (size_t i = 0; argv[i]; ++i) {
        const char *name = argv[i];
        const char *alias = names_get(&sh->aliases, name);
        if (alias) {
            if (verbose) {
                outf("%s is aliased to ", name);
                quote(alias);
                out_char('\n');
            } else {
                print_alias(name, alias);
            }
        } else if (is_builtin(name)) {
            if (verbose)
                outf("%s is a shell builtin\n", name);
            else
                outf("%s\n", name);
        } else {
            int failure;
            char *path = find_executable(shell_get(sh, "PATH"), name, &failure);
            if (path) {
                if (verbose)
                    outf("%s is %s\n", name, path);
                else
                    outf("%s\n", path);
                free(path);
            } else {
                if (verbose)
                    errorf("type: not found: %s", name);
                result = 1;
            }
        }
    }
    return result;
}

static int builtin_type(Shell *sh, char **argv)
{
    return argv[1] ? identify(sh, argv + 1, true) : usage_error("type name ...");
}

static int builtin_command(Shell *sh, char **argv)
{
    if (argv[1] && argv[2]) {
        if (strcmp(argv[1], "-v") == 0)
            return identify(sh, argv + 2, false);
        if (strcmp(argv[1], "-V") == 0)
            return identify(sh, argv + 2, true);
    }
    return usage_error("command [-v|-V] name [argument ...]");
}

static int builtin_source(Shell *sh, char **argv)
{
    if (!argv[1] || argv[2])
        return usage_error("source file");
    return shell_source(sh, argv[1]);
}

static int builtin_true(Shell *sh, char **argv)
{
    (void)sh;
    (void)argv;
    return 0;
}

static int builtin_false(Shell *sh, char **argv)
{
    (void)sh;
    (void)argv;
    return 1;
}

static int builtin_help(Shell *sh, char **argv);

typedef struct {
    const char *name, *usage, *description;
    int (*run)(Shell *, char **);
} Builtin;

static const Builtin builtins[] = {
    {"alias", "alias [name[=words] ...]", "List, inspect, or define aliases.", builtin_alias},
    {"bg", "bg [%job]", "Resume a job in the background.", jobs_builtin},
    {"cd", "cd [-P|--] [directory]", "Change the working directory.", builtin_cd},
    {"command", "command [-v|-V] name [argument ...]", "Bypass aliases or identify commands.",
     builtin_command},
    {"echo", "echo [-n] [argument ...]", "Write arguments separated by spaces.", builtin_echo},
    {"env", "env [--] [name=value ...] [program [argument ...]]", "Print or supply an environment.",
     builtin_env},
    {"exit", "exit [status]", "Exit with the supplied or last status.", builtin_exit},
    {"export", "export [-p | name[=value] ...]", "Add variables to the environment.",
     builtin_export},
    {"false", "false", "Return status 1.", builtin_false},
    {"fg", "fg [%job]", "Move a job to the foreground.", jobs_builtin},
    {"help", "help [builtin]", "Show builtin usage.", builtin_help},
    {"history", "history [-c]", "List history or clear it across sessions.", history_builtin},
    {"jobs", "jobs", "List known jobs.", jobs_builtin},
    {"pwd", "pwd [-P]", "Print the physical working directory.", builtin_pwd},
    {"source", "source file", "Read commands into the current shell.", builtin_source},
    {"true", "true", "Return status 0.", builtin_true},
    {"type", "type name ...", "Describe how each name resolves.", builtin_type},
    {"unalias", "unalias -a | name ...", "Remove aliases.", builtin_unalias},
    {"unset", "unset name ...", "Remove variables.", builtin_unset},
    {"wait", "wait [%job|pid ...]", "Wait for background jobs.", jobs_builtin}};

static const Builtin *lookup(const char *name)
{
    for (size_t i = 0; i < sizeof(builtins) / sizeof(*builtins); ++i)
        if (strcmp(builtins[i].name, name) == 0)
            return &builtins[i];
    return NULL;
}

const char *builtin_name(size_t index)
{
    return index < sizeof(builtins) / sizeof(*builtins) ? builtins[index].name : NULL;
}

bool is_builtin(const char *name) { return lookup(name) != NULL; }

int run_builtin(Shell *sh, char **argv)
{
    const Builtin *builtin = lookup(argv[0]);
    if (!builtin)
        return 127;
    bool previous = output_failed;
    output_failed = false;
    int status = builtin->run(sh, argv);
    if (output_failed && !status)
        status = 1;
    output_failed = previous;
    return status;
}

static int builtin_help(Shell *sh, char **argv)
{
    (void)sh;
    if (!argv[1]) {
        for (size_t i = 0; i < sizeof(builtins) / sizeof(*builtins); ++i)
            outf("%-10s %s\n", builtins[i].name, builtins[i].description);
        return 0;
    }
    if (argv[2])
        return usage_error("help [builtin]");
    const Builtin *builtin = lookup(argv[1]);
    if (!builtin) {
        errorf("help: unknown builtin: %s", argv[1]);
        return 1;
    }
    outf("%s\n", builtin->usage);
    outf("%s\n", builtin->description);
    return 0;
}

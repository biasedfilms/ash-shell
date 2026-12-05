#ifndef ASH_H
#define ASH_H

#include <stdarg.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdio.h>
#include <sys/types.h>
#include <termios.h>

#define ASH_VERSION "1.0.0"
#define USER_FD_MAX 9
#define INTERNAL_FD_MIN (USER_FD_MAX + 1)
#define SOURCE_MAX_DEPTH 32
#define INPUT_MAX (1024 * 1024)

typedef struct {
    char *data;
    size_t len, cap;
} Buffer;

typedef struct {
    char **items;
    size_t len, cap;
} Strings;

void *resize_array(void *ptr, size_t count, size_t size);
void *grow_array(void *ptr, size_t *capacity, size_t needed, size_t size);
char *copy_string(const char *s);
char *copy_bytes(const char *s, size_t n);
void buf_add(Buffer *b, const char *s, size_t n);
void buf_char(Buffer *b, char c);
void buf_reset(Buffer *b);
char *buf_take(Buffer *b);
void strings_add(Strings *s, char *owned);
void strings_free(Strings *s);
void errorf(const char *fmt, ...)
#if defined(__GNUC__)
    __attribute__((format(printf, 1, 2)))
#endif
    ;
void syserror(const char *name);
bool fd_vprint(int fd, const char *fmt, va_list *args)
#if defined(__GNUC__)
    __attribute__((format(printf, 2, 0)))
#endif
    ;
bool fd_print(int fd, const char *fmt, ...)
#if defined(__GNUC__)
    __attribute__((format(printf, 2, 3)))
#endif
    ;
void outf(const char *fmt, ...)
#if defined(__GNUC__)
    __attribute__((format(printf, 1, 2)))
#endif
    ;
bool write_all(int fd, const char *data, size_t size);
int internal_fd(int fd);
int internal_pipe(int fds[2]);
bool parse_number(const char *s, long *out);
FILE *open_input(const char *path);
char *physical_cwd(void);
void safe_text(Buffer *out, const char *text);

typedef enum {
    END,
    WORD,
    NEWLINE,
    SEMI,
    AMP,
    AND,
    OR,
    PIPE,
    INPUT,
    OUTPUT,
    APPEND,
    DUP_IN,
    DUP_OUT,
    READ_WRITE,
    CLOBBER,
    UNSUPPORTED
} TokenKind;

typedef struct {
    TokenKind kind;
    int fd;
    char *text;
    size_t start, end;
} Token;

typedef struct {
    Token *items;
    size_t len, cap;
} Tokens;

typedef enum { SYNTAX_OK, SYNTAX_MORE, SYNTAX_BAD } Syntax;
typedef struct {
    Syntax status;
    const char *message;
    size_t offset;
} Diagnostic;

typedef struct {
    TokenKind kind;
    int fd;
    const char *word;
} Redirect;

typedef struct {
    const char **words;
    size_t nwords, word_cap;
    Redirect *redirs;
    size_t nredirs, redir_cap;
} Command;

typedef struct {
    Command *commands;
    size_t len, cap;
    TokenKind next;
    size_t start, end;
} Pipeline;

typedef struct {
    Pipeline *pipes;
    size_t len, cap;
    bool background;
} Chain;

typedef struct {
    Chain *chains;
    size_t len, cap;
} Program;

/* A program borrows word strings from its token list. */
Diagnostic lex(const char *input, Tokens *tokens);
Diagnostic lex_input(const char *input, Tokens *tokens, bool partial);
Diagnostic parse(const Tokens *tokens, Program *program);
void tokens_free(Tokens *tokens);
void program_free(Program *program);
const char *token_name(TokenKind kind);

typedef struct {
    char *name, *value;
} NameValue;

typedef struct {
    NameValue *items;
    size_t len, cap;
} Names;

const char *names_get(const Names *names, const char *name);
void names_set(Names *names, const char *name, const char *value);
void names_unset(Names *names, const char *name);
void names_free(Names *names);
size_t name_length(const char *text);
size_t assignment_length(const char *text);

typedef struct {
    Strings entries;
    size_t limit, bytes;
    char *path;
    bool suppress_current;
} History;

typedef struct {
    pid_t pid;
    int status;
    enum { RUNNING, STOPPED, DONE } state;
} Process;

typedef struct {
    unsigned id;
    pid_t pgid;
    Process *processes;
    size_t count;
    char *label;
    struct termios modes;
    bool have_modes, background, announced, asynchronous;
} Job;

typedef struct {
    Job *items;
    size_t len, cap;
    unsigned next_id;
} Jobs;

typedef struct Shell {
    Names variables, aliases;
    Jobs jobs;
    History history;
    int status, exit_status, tty;
    int event[2];
    pid_t pid, last_background, inherited_group, previous_group;
    struct termios modes;
    bool interactive, job_control, exiting, have_modes, in_child, bracketed_paste;
    unsigned source_depth;
    const char *arg0;
    char **args;
    size_t argc;
} Shell;

const char *shell_get(const Shell *sh, const char *name);
bool shell_set(Shell *sh, const char *name, const char *value);
int shell_eval(Shell *sh, const char *input);
int shell_stream(Shell *sh, FILE *stream, const char *name);
int shell_source(Shell *sh, const char *path);
int execute_program(Shell *sh, const Program *program, const char *input);
bool setup_signals(Shell *sh);
void reset_child_signals(Shell *sh);
bool setup_terminal(Shell *sh);
void restore_terminal(Shell *sh);
void release_terminal(Shell *sh);
int event_take(Shell *sh);
int shell_signal(void);
void set_shell_signal(int signo);
bool shell_resized(void);
int wait_event(Shell *sh, int input_fd, int timeout, bool *input_ready);
Job *jobs_add(Shell *sh, size_t count, const char *label);
void jobs_remove(Shell *sh, Job *job);
void jobs_reap(Shell *sh);
bool jobs_notify(Shell *sh);
void jobs_print_notifications(Shell *sh);
void jobs_started(Shell *sh, Job *job);
bool jobs_have_stopped(const Shell *sh);
int job_foreground(Shell *sh, Job *job, bool resume);
int job_status(const Job *job);
int jobs_builtin(Shell *sh, char **argv);
void jobs_destroy(Shell *sh, bool hangup);

typedef enum { ARGUMENT, SCALAR } ExpandMode;
bool expand_word(const Shell *sh, const char *raw, ExpandMode mode, Strings *out);
bool expand_alias(const Shell *sh, const Command *cmd, Strings *words);
char *find_executable(const char *path, const char *name, int *failure);
int run_builtin(Shell *sh, char **argv);
bool is_builtin(const char *name);
const char *builtin_name(size_t index);
void exec_native(const Shell *sh, char **argv);

const char *user_home(void);
void history_init(Shell *sh);
void history_free(History *history);
void history_add(Shell *sh, const char *line);
int history_builtin(Shell *sh, char **argv);
char *user_path(const char *xdg, const char *fallback, const char *name);
void complete(Shell *sh, Buffer *line, size_t *cursor, Strings *matches);
char *prompt_text(const Shell *sh, bool continuation);
typedef enum { EDIT_LINE, EDIT_EOF, EDIT_CANCEL, EDIT_INVALID, EDIT_ERROR } EditResult;
EditResult edit_line(Shell *sh, bool continuation, char **line);

#endif

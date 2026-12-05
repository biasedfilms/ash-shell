#include "ash.h"

#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

#define CHECK(condition)                                                                           \
    do {                                                                                           \
        if (!(condition)) {                                                                        \
            fprintf(stderr, "%s:%d: %s\n", __FILE__, __LINE__, #condition);                        \
            exit(1);                                                                               \
        }                                                                                          \
    } while (0)

static void test_buffer(void)
{
    Buffer b = {0};
    for (size_t i = 0; i < 10000; ++i)
        buf_char(&b, 'a');
    CHECK(b.len == 10000 && b.data[9999] == 'a' && b.data[10000] == 0);
    buf_reset(&b);
    buf_add(&b, "xyz", 3);
    char *owned = buf_take(&b);
    CHECK(!b.data && strcmp(owned, "xyz") == 0);
    free(owned);
}

static void test_syntax(void)
{
    Tokens tokens = {0};
    Program program = {0};
    const char *input = "A='b c' tool 2>>file | sort && echo done & false # comment\n";
    CHECK(lex(input, &tokens).status == SYNTAX_OK);
    CHECK(strcmp(tokens.items[0].text, "A='b c'") == 0);
    CHECK(tokens.items[2].kind == APPEND && tokens.items[2].fd == 2);
    CHECK(parse(&tokens, &program).status == SYNTAX_OK);
    CHECK(program.len == 2);
    const Chain *chain = &program.chains[0];
    CHECK(chain->background && chain->len == 2);
    CHECK(chain->pipes[0].next == AND && chain->pipes[0].len == 2);
    CHECK(chain->pipes[0].commands[0].nredirs == 1 &&
          strcmp(chain->pipes[0].commands[0].redirs[0].word, "file") == 0);
    program_free(&program);
    tokens_free(&tokens);

    CHECK(lex("echo 'unfinished", &tokens).status == SYNTAX_MORE);
    tokens_free(&tokens);
    CHECK(lex("cat 12>file", &tokens).status == SYNTAX_BAD);
    tokens_free(&tokens);
    CHECK(lex("echo $(date)", &tokens).status == SYNTAX_BAD);
    tokens_free(&tokens);
    CHECK(lex("true | | false", &tokens).status == SYNTAX_OK);
    CHECK(parse(&tokens, &program).status == SYNTAX_BAD);
    program_free(&program);
    tokens_free(&tokens);
}

static void test_expansion(void)
{
    Shell sh = {.status = 42, .arg0 = "ash", .pid = getpid()};
    names_set(&sh.variables, "TEXT", "a b");
    Strings fields = {0};
    CHECK(expand_word(&sh, "$TEXT", ARGUMENT, &fields));
    CHECK(fields.len == 2 && strcmp(fields.items[0], "a") == 0 &&
          strcmp(fields.items[1], "b") == 0);
    strings_free(&fields);
    CHECK(expand_word(&sh, "\"$TEXT\"' '\"$?\"", ARGUMENT, &fields));
    CHECK(fields.len == 1 && strcmp(fields.items[0], "a b 42") == 0);
    strings_free(&fields);
    CHECK(expand_word(&sh, "$TEXT", SCALAR, &fields));
    CHECK(fields.len == 1 && strcmp(fields.items[0], "a b") == 0);
    strings_free(&fields);
    names_free(&sh.variables);
    CHECK(assignment_length("X=1") == 1 && !assignment_length("2X=1"));
}

static void test_history_and_completion(void)
{
    char dir[] = "/tmp/ash-unit.XXXXXX";
    CHECK(mkdtemp(dir));
    int parent = open(".", O_RDONLY);
    CHECK(parent >= 0 && chdir(dir) == 0);
    CHECK(setenv("HOME", dir, 1) == 0 && setenv("XDG_STATE_HOME", dir, 1) == 0);
    CHECK(unsetenv("ASH_HISTORY") == 0 && unsetenv("ASH_HISTORY_EXCLUDE") == 0);
    CHECK(unsetenv("ASH_HISTORY_IGNORE_SPACE") == 0);
    Shell sh = {0};
    names_set(&sh.variables, "ASH_HISTORY_SIZE", "2");
    history_init(&sh);
    CHECK(sh.history.path && sh.history.limit == 2);
    history_add(&sh, "echo discarded");
    history_add(&sh, "echo 'a\nb'");
    history_add(&sh, "echo \\\\");
    struct stat st;
    CHECK(stat(sh.history.path, &st) == 0 && (st.st_mode & 077) == 0);
    CHECK(sh.history.entries.len == 2);
    history_free(&sh.history);
    history_init(&sh);
    CHECK(sh.history.entries.len == 2 && strcmp(sh.history.entries.items[0], "echo 'a\nb'") == 0 &&
          strcmp(sh.history.entries.items[1], "echo \\\\") == 0);
    CHECK(history_builtin(&sh, (char *[]){"history", "-c", NULL}) == 0);
    CHECK(sh.history.entries.len == 0);
    history_free(&sh.history);
    names_free(&sh.variables);

    int fd = open("a file;name", O_CREAT | O_WRONLY, 0600);
    CHECK(fd >= 0 && close(fd) == 0);
    Buffer line = {0};
    buf_add(&line, "cat a\\ f", 8);
    size_t cursor = line.len;
    Strings matches = {0};
    complete(&sh, &line, &cursor, &matches);
    CHECK(strcmp(line.data, "cat a\\ file\\;name ") == 0 && cursor == line.len);
    CHECK(matches.len == 0);
    buf_reset(&line);
    buf_add(&line, "unal", 4);
    cursor = line.len;
    complete(&sh, &line, &cursor, &matches);
    CHECK(strcmp(line.data, "unalias ") == 0 && cursor == line.len);
    free(line.data);
    strings_free(&matches);
    CHECK(unlink("a file;name") == 0);
    CHECK(unlink("ash-shell/history") == 0 && unlink("ash-shell/history.lock") == 0);
    CHECK(rmdir("ash-shell") == 0 && fchdir(parent) == 0 && close(parent) == 0);
    CHECK(rmdir(dir) == 0);
}

int main(void)
{
    test_buffer();
    test_syntax();
    test_expansion();
    test_history_and_completion();
    puts("4 unit groups passed");
    return 0;
}

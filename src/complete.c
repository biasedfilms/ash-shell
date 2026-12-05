#include "ash.h"

#include <dirent.h>
#include <fcntl.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

#define COMPLETE_LIMIT 4096

static bool shell_break(char c) { return c && strchr(" \t\n;&|<>()", c); }

static const char *word_tail(const char *p)
{
    char quote = 0;
    for (; *p; ++p) {
        if (*p == '\\' && quote != '\'') {
            if (p[1] && (!quote || strchr("$\\\"\n\140", p[1])))
                ++p;
        } else if (*p == quote) {
            quote = 0;
        } else if (!quote && (*p == '\'' || *p == '"')) {
            quote = *p;
        } else if (!quote && shell_break(*p)) {
            break;
        }
    }
    return p;
}

static char *decode_prefix(const char *p, const char *end)
{
    Buffer text = {0};
    char quote = 0;
    while (p < end) {
        char c = *p++;
        if (c == quote)
            quote = 0;
        else if (!quote && (c == '\'' || c == '"'))
            quote = c;
        else if (c == '\\' && quote != '\'' && p < end && (!quote || strchr("$\\\"\n\140", *p))) {
            if (*p != '\n')
                buf_char(&text, *p);
            ++p;
        } else {
            buf_char(&text, c);
        }
    }
    return buf_take(&text);
}

static size_t completion_start(const char *text, size_t cursor)
{
    size_t start = 0;
    while (start < cursor) {
        if (shell_break(text[start])) {
            ++start;
        } else {
            size_t end = (size_t)(word_tail(text + start) - text);
            if (end >= cursor)
                break;
            start = end;
        }
    }
    return start;
}

static bool command_position(const char *text, size_t start, bool *directories, bool *comment)
{
    char *before = copy_bytes(text, start);
    Tokens tokens = {0};
    Diagnostic result = lex(before, &tokens);
    bool command = true, redirect = false;
    if (!result.status && tokens.len) {
        const Token *end = &tokens.items[tokens.len - 1];
        size_t last = tokens.len > 1 ? end[-1].end : 0;
        for (; last < start; ++last) {
            if (before[last] == '#') {
                *comment = true;
                break;
            }
        }
    }
    for (size_t i = 0; i < tokens.len; ++i) {
        const Token *t = &tokens.items[i];
        if (t->kind >= INPUT && t->kind <= CLOBBER) {
            redirect = true;
        } else if (t->kind == WORD) {
            if (redirect) {
                redirect = false;
            } else if (command && !assignment_length(t->text)) {
                command = false;
                *directories = strcmp(t->text, "cd") == 0;
            }
        } else if (t->kind != END) {
            command = true;
            redirect = *directories = false;
        }
    }
    if (redirect)
        *directories = false;
    tokens_free(&tokens);
    free(before);
    return command && !redirect;
}

static void offer(Strings *matches, const char *prefix, const char *name)
{
    if (matches->len <= COMPLETE_LIMIT && strncmp(name, prefix, strlen(prefix)) == 0)
        strings_add(matches, copy_string(name));
}

static void scan_dir(Strings *matches, const char *directory, const char *head, const char *prefix,
                     bool executable, bool directories)
{
    DIR *stream = opendir(directory);
    if (!stream)
        return;
    int descriptor = dirfd(stream);
    if (descriptor < 0) {
        closedir(stream);
        return;
    }
    size_t n = strlen(prefix);
    struct dirent *entry;
    while (matches->len <= COMPLETE_LIMIT && (entry = readdir(stream))) {
        const char *name = entry->d_name;
        if (name[0] == '.' &&
            (prefix[0] != '.' || strcmp(name, ".") == 0 || strcmp(name, "..") == 0))
            continue;
        if (strncmp(name, prefix, n) != 0)
            continue;
        struct stat st;
        bool exists = fstatat(descriptor, name, &st, 0) == 0;
        bool dir = exists && S_ISDIR(st.st_mode);
        if (directories && !dir)
            continue;
        if (executable &&
            (!exists || !S_ISREG(st.st_mode) || faccessat(descriptor, name, X_OK, 0) != 0))
            continue;
        Buffer item = {0};
        buf_add(&item, head, strlen(head));
        buf_add(&item, name, strlen(name));
        if (dir)
            buf_char(&item, '/');
        strings_add(matches, buf_take(&item));
    }
    closedir(stream);
}

static void program_matches(const Shell *sh, const char *prefix, Strings *matches)
{
    const char *name;
    for (size_t i = 0; (name = builtin_name(i)); ++i)
        offer(matches, prefix, name);
    for (size_t i = 0; i < sh->aliases.len; ++i)
        offer(matches, prefix, sh->aliases.items[i].name);
    const char *path = shell_get(sh, "PATH");
    if (!path)
        path = "/usr/bin:/bin";
    while (matches->len <= COMPLETE_LIMIT) {
        const char *end = strchr(path, ':');
        size_t n = end ? (size_t)(end - path) : strlen(path);
        char *dir = n ? copy_bytes(path, n) : copy_string(".");
        scan_dir(matches, dir, "", prefix, true, false);
        free(dir);
        if (!end)
            break;
        path = end + 1;
    }
}

static void file_matches(const Shell *sh, const char *text, bool tilde, bool dirs, Strings *out)
{
    const char *slash = strrchr(text, '/');
    char *head = slash ? copy_bytes(text, (size_t)(slash - text + 1)) : copy_string("");
    char *directory = *head ? copy_string(head) : copy_string(".");
    if (tilde && strncmp(head, "~/", 2) == 0) {
        const char *home = shell_get(sh, "HOME");
        if (!home)
            home = user_home();
        if (home) {
            Buffer path = {0};
            buf_add(&path, home, strlen(home));
            buf_add(&path, head + 1, strlen(head + 1));
            free(directory);
            directory = buf_take(&path);
        }
    }
    scan_dir(out, directory, head, slash ? slash + 1 : text, false, dirs);
    free(directory);
    free(head);
}

static int compare(const void *lhs, const void *rhs)
{
    const char *const *a = lhs, *const *b = rhs;
    return strcmp(*a, *b);
}

static void unique_matches(Strings *matches)
{
    qsort(matches->items, matches->len, sizeof(*matches->items), compare);
    size_t j = 1;
    for (size_t i = 1; i < matches->len; ++i) {
        if (strcmp(matches->items[i], matches->items[j - 1]) == 0)
            free(matches->items[i]);
        else
            matches->items[j++] = matches->items[i];
    }
    matches->len = j;
    matches->items[j] = NULL;
}

static void encode_path(Buffer *out, const char *text, size_t length, bool tilde)
{
    if (tilde && length && *text == '~') {
        buf_char(out, '~');
        ++text;
        --length;
    }
    for (size_t i = 0; i < length; ++i) {
        char c = text[i];
        if (c == '\n') {
            buf_add(out, "'\n'", 3);
        } else {
            if (strchr(" \t;&|<>()'\"\\$*?[]\140#!~", c))
                buf_char(out, '\\');
            buf_char(out, c);
        }
    }
}

void complete(Shell *sh, Buffer *line, size_t *cursor, Strings *matches)
{
    const char *text = line->data ? line->data : "";
    size_t start = completion_start(text, *cursor);
    if (text[start] == '#')
        return;
    bool dirs = false, comment = false;
    bool program = command_position(text, start, &dirs, &comment);
    if (comment)
        return;
    char *prefix = decode_prefix(text + start, text + *cursor);
    bool tilde = text[start] == '~';
    if (program && !strchr(prefix, '/'))
        program_matches(sh, prefix, matches);
    if (!program || strchr(prefix, '/') || !matches->len)
        file_matches(sh, prefix, tilde, dirs, matches);
    if (!matches->len || matches->len > COMPLETE_LIMIT) {
        strings_free(matches);
        free(prefix);
        return;
    }
    unique_matches(matches);
    size_t common = strlen(matches->items[0]);
    for (size_t i = 1; i < matches->len; ++i) {
        size_t j = 0;
        while (j < common && matches->items[i][j] == matches->items[0][j])
            ++j;
        common = j;
    }
    if (matches->len > 1)
        while (common && ((unsigned char)matches->items[0][common] & 0xc0) == 0x80)
            --common;
    if (matches->len == 1 || common > strlen(prefix)) {
        size_t end = (size_t)(word_tail(text + start) - text);
        Buffer replacement = {0};
        buf_add(&replacement, text, start);
        encode_path(&replacement, matches->items[0], common, tilde);
        if (matches->len == 1 && matches->items[0][common - 1] != '/' &&
            (text[end] == '\0' || !strchr(" \t\n", text[end])))
            buf_char(&replacement, ' ');
        size_t position = replacement.len;
        buf_add(&replacement, text + end, strlen(text + end));
        if (replacement.len < INPUT_MAX) {
            free(line->data);
            *line = replacement;
            *cursor = position;
        } else {
            free(replacement.data);
        }
        strings_free(matches);
    }
    free(prefix);
}

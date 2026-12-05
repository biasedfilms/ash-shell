#include "ash.h"

#include <errno.h>
#include <glob.h>
#include <pwd.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

static size_t name_index(const Names *names, const char *name)
{
    for (size_t i = 0; i < names->len; ++i)
        if (strcmp(names->items[i].name, name) == 0)
            return i;
    return names->len;
}

const char *names_get(const Names *names, const char *name)
{
    size_t i = name_index(names, name);
    return i < names->len ? names->items[i].value : NULL;
}

void names_set(Names *names, const char *name, const char *value)
{
    size_t i = name_index(names, name);
    char *owned = copy_string(value);
    if (i == names->len) {
        names->items = grow_array(names->items, &names->cap, i + 1, sizeof(*names->items));
        names->items[i].name = copy_string(name);
        ++names->len;
    } else {
        free(names->items[i].value);
    }
    names->items[i].value = owned;
}

void names_unset(Names *names, const char *name)
{
    size_t i = name_index(names, name);
    if (i < names->len) {
        free(names->items[i].name);
        free(names->items[i].value);
        --names->len;
        memmove(names->items + i, names->items + i + 1, (names->len - i) * sizeof(*names->items));
    }
}

void names_free(Names *names)
{
    for (size_t i = 0; i < names->len; ++i) {
        free(names->items[i].name);
        free(names->items[i].value);
    }
    free(names->items);
    *names = (Names){0};
}

const char *shell_get(const Shell *sh, const char *name)
{
    const char *local = names_get(&sh->variables, name);
    return local ? local : getenv(name);
}

bool shell_set(Shell *sh, const char *name, const char *value)
{
    if (getenv(name)) {
        if (setenv(name, value, 1) < 0) {
            syserror(name);
            return false;
        }
    } else {
        names_set(&sh->variables, name, value);
    }
    return true;
}

enum { PROTECTED = 1, SPLIT, PATTERN };

typedef struct {
    Buffer text, flags;
} Word;

static void word_add(Word *w, const char *s, size_t n, char flag)
{
    buf_add(&w->text, s, n);
    while (n--)
        buf_char(&w->flags, flag);
}

static const char *tilde(const Shell *sh, Word *w, const char *p)
{
    const char *end = p + 1;
    while (*end && *end != '/' && !strchr("'\"\\$", *end))
        ++end;
    if (*end && *end != '/')
        return p;
    const char *home;
    if (end == p + 1) {
        home = shell_get(sh, "HOME");
        if (!home)
            home = user_home();
    } else {
        char *user = copy_bytes(p + 1, (size_t)(end - p - 1));
        struct passwd *pw = getpwnam(user);
        free(user);
        home = pw ? pw->pw_dir : NULL;
    }
    if (!home)
        return p;
    word_add(w, home, strlen(home), PROTECTED);
    return end;
}

static const char *parameter(const Shell *sh, const char *p, size_t n, char number[64])
{
    if (n == 1) {
        switch (*p) {
        case '?':
            snprintf(number, 64, "%d", sh->status);
            return number;
        case '$':
            snprintf(number, 64, "%ld", (long)sh->pid);
            return number;
        case '!':
            if (!sh->last_background)
                return "";
            snprintf(number, 64, "%ld", (long)sh->last_background);
            return number;
        case '#':
            snprintf(number, 64, "%zu", sh->argc);
            return number;
        default:
            break;
        }
    }
    char *name = copy_bytes(p, n);
    long index;
    const char *value;
    if (*name >= '0' && *name <= '9' && parse_number(name, &index)) {
        value = index == 0 ? sh->arg0 : (size_t)index <= sh->argc ? sh->args[index - 1] : NULL;
    } else {
        value = shell_get(sh, name);
    }
    free(name);
    return value ? value : "";
}

static bool expand_parameter(const Shell *sh, Word *w, const char **cursor, char flag)
{
    const char *p = *cursor + 1;
    bool braces = *p == '{';
    if (braces)
        ++p;
    size_t n = name_length(p);
    if (!n && *p && strchr("?$!#0123456789", *p)) {
        n = 1;
        if (braces && *p >= '0' && *p <= '9')
            while (p[n] >= '0' && p[n] <= '9')
                ++n;
    }
    if (braces && (!n || p[n] != '}')) {
        errorf("unsupported parameter expansion");
        return false;
    }
    if (!n) {
        if (*p == '@' || *p == '*') {
            errorf("positional list expansion is unsupported");
            return false;
        }
        word_add(w, "$", 1, flag == SPLIT ? PATTERN : flag);
        ++*cursor;
        return true;
    }
    char number[64];
    const char *value = parameter(sh, p, n, number);
    word_add(w, value, strlen(value), flag);
    *cursor = p + n + braces;
    return true;
}

static bool expand_bytes(const Shell *sh, const char *p, Word *w)
{
    if (*p == '~')
        p = tilde(sh, w, p);
    char quote = 0;
    while (*p) {
        char c = *p;
        if (c == quote) {
            quote = 0;
            ++p;
        } else if (!quote && (c == '"' || c == '\'')) {
            quote = c;
            word_add(w, "", 1, PROTECTED);
            ++p;
        } else if (c == '\\' && quote != '\'' &&
                   (!quote || (p[1] && strchr("$\\\"\n\140", p[1])))) {
            if (p[1] != '\n')
                word_add(w, p + 1, 1, PROTECTED);
            p += 2;
        } else if (c == '$' && quote != '\'') {
            if (!expand_parameter(sh, w, &p, quote ? PROTECTED : SPLIT))
                return false;
        } else {
            word_add(w, p++, 1, quote ? PROTECTED : PATTERN);
        }
    }
    return true;
}

static bool finish_field(Buffer *plain, Buffer *pattern, bool wild, Strings *out)
{
    if (wild) {
        glob_t paths = {0};
        int result = glob(pattern->data, 0, NULL, &paths);
        if (result == 0) {
            for (size_t i = 0; i < paths.gl_pathc; ++i)
                strings_add(out, copy_string(paths.gl_pathv[i]));
        }
        globfree(&paths);
        if (result == 0)
            return true;
        if (result != GLOB_NOMATCH) {
            errorf("cannot expand pattern: %s", plain->data);
            return false;
        }
    }
    strings_add(out, copy_string(plain->data ? plain->data : ""));
    return true;
}

static bool expand_fields(const Word *w, Strings *out)
{
    Buffer plain = {0}, pattern = {0};
    bool present = false, quoted = false, wild = false, ok = true;
    size_t initial = out->len;
    for (size_t i = 0; i < w->text.len; ++i) {
        char c = w->text.data[i];
        char flag = w->flags.data[i];
        if (flag == SPLIT && strchr(" \t\n", c)) {
            if (present && !finish_field(&plain, &pattern, wild, out)) {
                ok = false;
                break;
            }
            present = wild = false;
            buf_reset(&plain);
            buf_reset(&pattern);
            continue;
        }
        if (!c) {
            quoted = true;
            continue;
        }
        present = true;
        if (flag != PROTECTED && strchr("*?[", c))
            wild = true;
        if (c == '\\' || (flag == PROTECTED && strchr("*?[]-!^", c)))
            buf_char(&pattern, '\\');
        buf_char(&pattern, c);
        buf_char(&plain, c);
    }
    if (ok && present)
        ok = finish_field(&plain, &pattern, wild, out);
    if (ok && quoted && out->len == initial)
        strings_add(out, copy_string(""));
    free(plain.data);
    free(pattern.data);
    return ok;
}

bool expand_word(const Shell *sh, const char *raw, ExpandMode mode, Strings *out)
{
    if (*raw != '~' && !strpbrk(raw, "'\"\\$*?[")) {
        if (*raw || mode == SCALAR)
            strings_add(out, copy_string(raw));
        return true;
    }
    Word w = {0};
    bool ok = expand_bytes(sh, raw, &w);
    if (ok && mode == SCALAR) {
        size_t n = 0;
        for (size_t i = 0; i < w.text.len; ++i)
            if (w.text.data[i])
                w.text.data[n++] = w.text.data[i];
        strings_add(out, copy_bytes(w.text.data ? w.text.data : "", n));
    } else if (ok) {
        ok = expand_fields(&w, out);
    }
    free(w.text.data);
    free(w.flags.data);
    return ok;
}

bool expand_alias(const Shell *sh, const Command *cmd, Strings *words)
{
    if (!sh->aliases.len)
        return true;
    size_t start = 0;
    while (start < cmd->nwords && assignment_length(cmd->words[start]))
        ++start;
    if (start == cmd->nwords || !names_get(&sh->aliases, cmd->words[start]))
        return true;
    for (size_t i = 0; i < cmd->nwords; ++i)
        strings_add(words, copy_string(cmd->words[i]));
    Strings seen = {0};
    bool ok = true;
    while (start < words->len) {
        const char *word = words->items[start];
        const char *value = names_get(&sh->aliases, word);
        if (!value)
            break;
        bool repeated = false;
        for (size_t i = 0; i < seen.len; ++i)
            if (strcmp(seen.items[i], word) == 0)
                repeated = true;
        if (repeated)
            break;
        if (seen.len == 32) {
            errorf("alias expansion exceeded 32 names");
            ok = false;
            break;
        }
        strings_add(&seen, copy_string(word));
        Tokens tokens = {0};
        Diagnostic diagnostic = lex(value, &tokens);
        if (diagnostic.status || tokens.len < 2) {
            ok = false;
        } else {
            for (size_t i = 0; i + 1 < tokens.len; ++i)
                if (tokens.items[i].kind != WORD)
                    ok = false;
        }
        if (ok) {
            Strings next = {0};
            for (size_t i = 0; i < start; ++i)
                strings_add(&next, copy_string(words->items[i]));
            for (size_t i = 0; i + 1 < tokens.len; ++i)
                strings_add(&next, copy_string(tokens.items[i].text));
            for (size_t i = start + 1; i < words->len; ++i)
                strings_add(&next, copy_string(words->items[i]));
            strings_free(words);
            *words = next;
            while (start < words->len && assignment_length(words->items[start]))
                ++start;
        } else {
            errorf("alias %s requires a sequence of words", word);
        }
        tokens_free(&tokens);
        if (!ok)
            break;
    }
    strings_free(&seen);
    return ok;
}

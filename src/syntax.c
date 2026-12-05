#include "ash.h"

#include <stdlib.h>
#include <string.h>

static bool blank(char c) { return c == ' ' || c == '\t'; }

static bool digit(char c) { return c >= '0' && c <= '9'; }

static bool operator_byte(char c) { return c && strchr("\n;&|<>()", c); }

const char *token_name(TokenKind kind)
{
    static const char *const names[] = {"end of input",
                                        "word",
                                        "newline",
                                        ";",
                                        "&",
                                        "&&",
                                        "||",
                                        "|",
                                        "<",
                                        ">",
                                        ">>",
                                        "<&",
                                        ">&",
                                        "<>",
                                        ">|",
                                        "unsupported syntax"};
    return names[kind];
}

static TokenKind take_operator(const char **cursor)
{
    const char *p = *cursor;
    ++*cursor;
    switch (*p) {
    case '\n':
        return NEWLINE;
    case ';':
        return SEMI;
    case '&':
        if (p[1] == '&') {
            ++*cursor;
            return AND;
        }
        return AMP;
    case '|':
        if (p[1] == '|') {
            ++*cursor;
            return OR;
        }
        return PIPE;
    case '<':
        if (p[1] == '<')
            return UNSUPPORTED;
        if (p[1] == '&') {
            ++*cursor;
            return DUP_IN;
        }
        if (p[1] == '>') {
            ++*cursor;
            return READ_WRITE;
        }
        return INPUT;
    case '>':
        if (p[1] == '>') {
            ++*cursor;
            return APPEND;
        }
        if (p[1] == '&') {
            ++*cursor;
            return DUP_OUT;
        }
        if (p[1] == '|') {
            ++*cursor;
            return CLOBBER;
        }
        return OUTPUT;
    default:
        return UNSUPPORTED;
    }
}

static bool valid_parameter(const char *p)
{
    if (*p == '@' || *p == '*')
        return false;
    if (*p++ != '{')
        return true;
    size_t n = name_length(p);
    if (!n && digit(*p)) {
        while (digit(p[n]))
            ++n;
    } else if (!n && *p && strchr("?$!#", *p)) {
        n = 1;
    }
    return n && p[n] == '}';
}

static Diagnostic word_end(const char *input, const char **cursor)
{
    const char *p = *cursor;
    char quote = 0;
    const char *quote_start = p;
    while (*p) {
        char c = *p;
        if (!quote && (blank(c) || operator_byte(c)))
            break;
        if (c == '\\' && quote != '\'') {
            if (!p[1])
                return (Diagnostic){SYNTAX_MORE, "incomplete escape", (size_t)(p - input)};
            p += 2;
            continue;
        }
        if (c == quote) {
            quote = 0;
        } else if (!quote && (c == '\'' || c == '"')) {
            quote = c;
            quote_start = p;
        } else if (quote != '\'' && (c == 0x60 || (c == '$' && p[1] == '('))) {
            return (Diagnostic){SYNTAX_BAD, "command or arithmetic substitution is unsupported",
                                (size_t)(p - input)};
        } else if (quote != '\'' && c == '$' && !valid_parameter(p + 1)) {
            return (Diagnostic){SYNTAX_BAD, "unsupported parameter expansion", (size_t)(p - input)};
        }
        ++p;
    }
    if (quote)
        return (Diagnostic){SYNTAX_MORE, "unterminated quote", (size_t)(quote_start - input)};
    *cursor = p;
    return (Diagnostic){0};
}

static Diagnostic lex_words(const char *input, Tokens *tokens)
{
    const char *p = input;
    for (;;) {
        if (blank(*p)) {
            ++p;
            continue;
        }
        if (*p == '#')
            while (*p && *p != '\n')
                ++p;
        const char *start = p;
        Token token = {.fd = -1, .start = (size_t)(p - input)};
        if (!*p) {
            token.kind = END;
        } else {
            const char *number = p;
            int fd = 0;
            while (digit(*number)) {
                if (fd <= USER_FD_MAX)
                    fd = fd * 10 + (*number - '0');
                ++number;
            }
            if (number != p && (*number == '<' || *number == '>')) {
                if (fd > USER_FD_MAX)
                    return (Diagnostic){SYNTAX_BAD, "redirection descriptor must be 0 through 9",
                                        token.start};
                token.fd = fd;
                p = number;
            }
            if (operator_byte(*p)) {
                token.kind = take_operator(&p);
                if (token.kind == UNSUPPORTED)
                    return (Diagnostic){SYNTAX_BAD, "unsupported shell operator", token.start};
            } else {
                Diagnostic result = word_end(input, &p);
                if (result.status)
                    return result;
                token.kind = WORD;
                token.text = copy_bytes(start, (size_t)(p - start));
            }
        }
        token.end = (size_t)(p - input);
        tokens->items = grow_array(tokens->items, &tokens->cap, tokens->len + 1, sizeof(token));
        tokens->items[tokens->len++] = token;
        if (token.kind == END)
            return (Diagnostic){0};
    }
}

/* Remove physical line joins before recognizing words and operators.
 * Map the surviving bytes back to the original command for job labels and errors.
 */
Diagnostic lex_input(const char *input, Tokens *tokens, bool partial)
{
    if (!strstr(input, "\\\n"))
        return lex_words(input, tokens);
    size_t length = strlen(input), count = 0;
    size_t *offsets = resize_array(NULL, length + 1, sizeof(*offsets));
    char *text = resize_array(NULL, length + 1, 1);
    char quote = 0;
    bool boundary = true, comment = false;
    Diagnostic result = {0};
    for (size_t i = 0; i < length; ++i) {
        char c = input[i];
        if (!comment && quote != '\'' && c == '\\' && input[i + 1]) {
            if (input[i + 1] == '\n') {
                if (partial && i + 2 == length) {
                    result = (Diagnostic){SYNTAX_MORE, "incomplete escape", i};
                    goto done;
                }
                ++i;
                continue;
            }
            if (!quote || strchr("$\\\"\140", input[i + 1])) {
                offsets[count] = i;
                text[count++] = input[i++];
                offsets[count] = i;
                text[count++] = input[i];
                boundary = false;
                continue;
            }
        }
        if (comment) {
            if (c == '\n')
                comment = false;
        } else if (c == quote) {
            quote = 0;
        } else if (!quote && (c == '\'' || c == '"')) {
            quote = c;
        } else if (!quote && boundary && c == '#') {
            comment = true;
        }
        boundary = !quote && (blank(c) || operator_byte(c));
        offsets[count] = i;
        text[count++] = c;
    }
    offsets[count] = length;
    text[count] = '\0';
    result = lex_words(text, tokens);
    if (result.status)
        result.offset = offsets[result.offset];
    for (size_t i = 0; i < tokens->len; ++i) {
        Token *token = &tokens->items[i];
        token->end = token->end > token->start ? offsets[token->end - 1] + 1 : offsets[token->end];
        token->start = offsets[token->start];
    }

done:
    free(text);
    free(offsets);
    return result;
}

Diagnostic lex(const char *input, Tokens *tokens) { return lex_input(input, tokens, false); }

void tokens_free(Tokens *tokens)
{
    for (size_t i = 0; i < tokens->len; ++i)
        free(tokens->items[i].text);
    free(tokens->items);
    *tokens = (Tokens){0};
}

static bool is_redir(TokenKind kind) { return kind >= INPUT && kind <= CLOBBER; }

static Diagnostic unexpected(const Token *token, bool continuation)
{
    return (Diagnostic){continuation && token->kind == END ? SYNTAX_MORE : SYNTAX_BAD,
                        token_name(token->kind), token->start};
}

static Diagnostic parse_command(const Token **cursor, Command *cmd)
{
    const Token *p = *cursor;
    while (p->kind == WORD || is_redir(p->kind)) {
        if (p->kind == WORD) {
            cmd->words =
                grow_array(cmd->words, &cmd->word_cap, cmd->nwords + 1, sizeof(*cmd->words));
            cmd->words[cmd->nwords++] = p++->text;
            continue;
        }
        TokenKind kind = p->kind;
        int fd = p++->fd;
        if (p->kind != WORD)
            return unexpected(p, false);
        if (fd < 0)
            fd = kind == INPUT || kind == DUP_IN || kind == READ_WRITE ? 0 : 1;
        cmd->redirs =
            grow_array(cmd->redirs, &cmd->redir_cap, cmd->nredirs + 1, sizeof(*cmd->redirs));
        cmd->redirs[cmd->nredirs++] = (Redirect){kind, fd, p++->text};
    }
    if (!cmd->nwords && !cmd->nredirs)
        return unexpected(p, true);
    *cursor = p;
    return (Diagnostic){0};
}

static Diagnostic parse_pipeline(const Token **cursor, Pipeline *pipe)
{
    const Token *p = *cursor;
    pipe->start = p->start;
    for (;;) {
        pipe->commands =
            grow_array(pipe->commands, &pipe->cap, pipe->len + 1, sizeof(*pipe->commands));
        Command *cmd = &pipe->commands[pipe->len++];
        *cmd = (Command){0};
        Diagnostic result = parse_command(&p, cmd);
        if (result.status)
            return result;
        if (p->kind != PIPE)
            break;
        do {
            ++p;
        } while (p->kind == NEWLINE);
    }
    pipe->end = (p - 1)->end;
    *cursor = p;
    return (Diagnostic){0};
}

static Diagnostic parse_chain(const Token **cursor, Chain *chain)
{
    const Token *p = *cursor;
    for (;;) {
        chain->pipes = grow_array(chain->pipes, &chain->cap, chain->len + 1, sizeof(*chain->pipes));
        Pipeline *pipe = &chain->pipes[chain->len++];
        *pipe = (Pipeline){0};
        Diagnostic result = parse_pipeline(&p, pipe);
        if (result.status)
            return result;
        if (p->kind != AND && p->kind != OR)
            break;
        pipe->next = p->kind;
        do {
            ++p;
        } while (p->kind == NEWLINE);
    }
    *cursor = p;
    return (Diagnostic){0};
}

Diagnostic parse(const Tokens *tokens, Program *program)
{
    const Token *p = tokens->items;
    while (p->kind != END) {
        if (p->kind == NEWLINE) {
            ++p;
            continue;
        }
        program->chains =
            grow_array(program->chains, &program->cap, program->len + 1, sizeof(*program->chains));
        Chain *chain = &program->chains[program->len++];
        *chain = (Chain){0};
        Diagnostic result = parse_chain(&p, chain);
        if (result.status)
            return result;
        if (p->kind == AMP) {
            chain->background = true;
            ++p;
        } else if (p->kind == NEWLINE || p->kind == SEMI) {
            ++p;
        } else if (p->kind != END) {
            return unexpected(p, false);
        }
    }
    return (Diagnostic){0};
}

void program_free(Program *program)
{
    for (size_t i = 0; i < program->len; ++i) {
        Chain *chain = &program->chains[i];
        for (size_t j = 0; j < chain->len; ++j) {
            Pipeline *pipe = &chain->pipes[j];
            for (size_t k = 0; k < pipe->len; ++k) {
                free(pipe->commands[k].words);
                free(pipe->commands[k].redirs);
            }
            free(pipe->commands);
        }
        free(chain->pipes);
    }
    free(program->chains);
    *program = (Program){0};
}

#include "ash.h"

#include <errno.h>
#include <signal.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <unistd.h>
#include <wchar.h>

enum {
    KEY_UP = 256,
    KEY_DOWN,
    KEY_LEFT,
    KEY_RIGHT,
    KEY_HOME,
    KEY_END,
    KEY_DELETE,
    KEY_PASTE,
    KEY_PASTE_END,
    KEY_IGNORE,
    KEY_EOF,
    KEY_ERROR,
    KEY_EVENT
};

typedef struct {
    Buffer line, draft, search, pasted;
    char *prompt;
    size_t cursor, history_index, search_index, paste_escape;
    size_t previous_row, columns, rows;
    bool drawn, searching, search_failed, pasting, color, dirty, invalid;
} Editor;

static size_t character(const char *text, size_t available, int *width)
{
    mbstate_t state = {0};
    wchar_t wc;
    size_t n = mbrtowc(&wc, text, available, &state);
    if (n == 0 || n == (size_t)-1 || n == (size_t)-2) {
        *width = -1;
        return 1;
    }
    *width = wcwidth(wc);
    return n;
}

static size_t next_character(const Buffer *line, size_t i)
{
    int width;
    if (i < line->len)
        i += character(line->data + i, line->len - i, &width);
    while (i < line->len) {
        size_t n = character(line->data + i, line->len - i, &width);
        if (width != 0)
            break;
        i += n;
    }
    return i;
}

static size_t previous_character(const Buffer *line, size_t i)
{
    while (i) {
        size_t lower = i > 4 ? i - 4 : 0;
        size_t start = i - 1;
        while (start > lower && ((unsigned char)line->data[start] & 0xc0) == 0x80)
            --start;
        int width;
        size_t n = character(line->data + start, i - start, &width);
        if (start + n != i)
            return i - 1;
        i = start;
        if (width != 0)
            break;
    }
    return i;
}

static void replace(Buffer *line, size_t from, size_t to, const char *bytes, size_t n)
{
    size_t old = to - from;
    size_t size = line->len - old + n;
    if (size >= INPUT_MAX)
        return;
    line->data = grow_array(line->data, &line->cap, size + 1, 1);
    memmove(line->data + from + n, line->data + to, line->len - to);
    if (n)
        memcpy(line->data + from, bytes, n);
    line->len = size;
    line->data[size] = '\0';
}

static void insert(Editor *e, char byte)
{
    if (e->line.len + 1 < INPUT_MAX) {
        replace(&e->line, e->cursor, e->cursor, &byte, 1);
        ++e->cursor;
    } else {
        e->invalid = true;
    }
}

static void set_line(Editor *e, const char *line)
{
    buf_reset(&e->line);
    if (line)
        buf_add(&e->line, line, strlen(line));
    e->cursor = e->line.len;
}

typedef struct {
    Buffer bytes;
    size_t *starts;
    size_t count, capacity, column, columns;
    size_t cursor_row, cursor_column;
} Layout;

static void layout_row(Layout *layout)
{
    if (layout->count)
        buf_add(&layout->bytes, "\r\n", 2);
    layout->starts =
        grow_array(layout->starts, &layout->capacity, layout->count + 1, sizeof(*layout->starts));
    layout->starts[layout->count++] = layout->bytes.len;
    layout->column = 0;
}

static void layout_part(Layout *layout, const char *text, size_t cursor, bool multiline)
{
    size_t n = strlen(text);
    for (size_t i = 0; i < n;) {
        bool newline = multiline && text[i] == '\n';
        int width = 0;
        size_t step = newline ? 1 : character(text + i, n - i, &width);
        bool invalid = width < 0 || (size_t)width > layout->columns ||
                       (width == 0 && layout->column == 0 && !newline);
        size_t cells = invalid ? 1 : (size_t)width;
        if (layout->column + cells > layout->columns)
            layout_row(layout);
        if (i == cursor) {
            layout->cursor_row = layout->count - 1;
            layout->cursor_column = layout->column;
        }
        if (newline) {
            layout_row(layout);
        } else {
            buf_add(&layout->bytes, invalid ? "?" : text + i, invalid ? 1 : step);
            layout->column += cells;
        }
        if (i < cursor && cursor < i + step) {
            layout->cursor_row = layout->count - 1;
            layout->cursor_column = layout->column;
        }
        i += step;
    }
    if (cursor == n) {
        layout->cursor_row = layout->count - 1;
        layout->cursor_column = layout->column;
    }
}

static void movement(Buffer *out, size_t count, char direction)
{
    if (count) {
        char sequence[32];
        int n = snprintf(sequence, sizeof(sequence), "\033[%zu%c", count, direction);
        if (n > 0 && (size_t)n < sizeof(sequence))
            buf_add(out, sequence, (size_t)n);
    }
}

static void erase(Buffer *out, const Editor *e)
{
    if (e->drawn) {
        buf_char(out, '\r');
        movement(out, e->previous_row, 'A');
        buf_add(out, "\033[J", 3);
    }
}

static void dimensions(Shell *sh, Editor *e)
{
    struct winsize size = {0};
    (void)ioctl(sh->tty, TIOCGWINSZ, &size);
    e->columns = size.ws_col ? (size.ws_col > 1 ? (size_t)size.ws_col - 1 : 1) : 79;
    e->rows = size.ws_row > 2 ? (size_t)size.ws_row - 1 : 1;
    if (!size.ws_row)
        e->rows = 23;
}

static bool redraw(Shell *sh, Editor *e)
{
    Layout layout = {.columns = e->columns};
    layout_row(&layout);
    if (e->searching) {
        layout_part(&layout, e->search_failed ? "(failed reverse search) " : "(reverse search) ",
                    (size_t)-1, false);
        layout_part(&layout, e->search.data ? e->search.data : "", (size_t)-1, false);
        layout_part(&layout, ": ", (size_t)-1, false);
    } else {
        if (e->color) {
            const char *color = sh->status ? "\033[31m" : "\033[34m";
            buf_add(&layout.bytes, color, strlen(color));
        }
        layout_part(&layout, e->prompt, (size_t)-1, false);
        if (e->color)
            buf_add(&layout.bytes, "\033[0m", 4);
    }
    layout_part(&layout, e->line.data ? e->line.data : "", e->cursor, true);

    size_t top = layout.count > e->rows ? layout.count - e->rows : 0;
    if (top > layout.cursor_row)
        top = layout.cursor_row;
    size_t end = layout.count - top > e->rows ? top + e->rows : layout.count;
    size_t offset = layout.starts[top];
    size_t limit = end == layout.count ? layout.bytes.len : layout.starts[end] - 2;

    Buffer out = {0};
    erase(&out, e);
    if (limit > offset)
        buf_add(&out, layout.bytes.data + offset, limit - offset);
    if (e->color)
        buf_add(&out, "\033[0m", 4);
    buf_char(&out, '\r');
    movement(&out, end - 1 - layout.cursor_row, 'A');
    movement(&out, layout.cursor_column, 'C');
    e->previous_row = layout.cursor_row - top;
    e->drawn = true;
    e->dirty = false;
    bool ok = write_all(sh->tty, out.data, out.len);
    free(out.data);
    free(layout.bytes.data);
    free(layout.starts);
    return ok;
}

static void clear_editor(Shell *sh, Editor *e)
{
    Buffer out = {0};
    erase(&out, e);
    if (out.len)
        (void)write_all(sh->tty, out.data, out.len);
    free(out.data);
    e->drawn = false;
    e->dirty = true;
}

static int input_byte(Shell *sh, int timeout)
{
    bool ready = false;
    if (shell_signal())
        return KEY_EVENT;
    int count = wait_event(sh, sh->tty, timeout, &ready);
    if (count < 0)
        return KEY_ERROR;
    if (!ready || shell_signal())
        return KEY_EVENT;
    unsigned char byte;
    ssize_t n = read(sh->tty, &byte, 1);
    if (n == 1)
        return byte;
    if (n == 0 || (n < 0 && errno == EIO))
        return KEY_EOF;
    return errno == EINTR ? KEY_EVENT : KEY_ERROR;
}

static int escape_key(Shell *sh)
{
    int c = input_byte(sh, 45);
    if (c == KEY_EVENT)
        return 27;
    if (c != '[' && c != 'O')
        return KEY_IGNORE;
    unsigned parameter = 0;
    bool modifier = false;
    for (size_t i = 0; i < 16; ++i) {
        c = input_byte(sh, 45);
        if (c == KEY_EVENT || c == KEY_EOF || c == KEY_ERROR)
            return c;
        if (c >= '0' && c <= '9' && !modifier && parameter < 10000)
            parameter = parameter * 10 + (unsigned)(c - '0');
        if (c == ';')
            modifier = true;
        switch (c) {
        case 'A':
            return KEY_UP;
        case 'B':
            return KEY_DOWN;
        case 'C':
            return KEY_RIGHT;
        case 'D':
            return KEY_LEFT;
        case 'H':
            return KEY_HOME;
        case 'F':
            return KEY_END;
        case '~':
            switch (parameter) {
            case 1:
            case 7:
                return KEY_HOME;
            case 3:
                return KEY_DELETE;
            case 4:
            case 8:
                return KEY_END;
            case 200:
                return KEY_PASTE;
            case 201:
                return KEY_PASTE_END;
            default:
                return KEY_IGNORE;
            }
        default:
            if (c >= 0x40 && c <= 0x7e)
                return KEY_IGNORE;
            break;
        }
    }
    return KEY_IGNORE;
}

static void history_step(Shell *sh, Editor *e, bool up)
{
    const Strings *entries = &sh->history.entries;
    if (up && e->history_index > 0) {
        if (e->history_index == entries->len) {
            buf_reset(&e->draft);
            buf_add(&e->draft, e->line.data ? e->line.data : "", e->line.len);
        }
        set_line(e, entries->items[--e->history_index]);
    } else if (!up && e->history_index < entries->len) {
        ++e->history_index;
        set_line(e, e->history_index == entries->len ? e->draft.data
                                                     : entries->items[e->history_index]);
    }
}

static void search_history(const Shell *sh, Editor *e, bool earlier)
{
    const Strings *entries = &sh->history.entries;
    size_t start = earlier ? e->search_index : entries->len;
    const char *query = e->search.data ? e->search.data : "";
    for (size_t i = start; i > 0; --i)
        if (strstr(entries->items[i - 1], query)) {
            set_line(e, entries->items[i - 1]);
            e->search_index = i - 1;
            e->search_failed = false;
            return;
        }
    e->search_failed = true;
}

static bool search_key(Shell *sh, Editor *e, int key)
{
    if (key == 18) {
        search_history(sh, e, true);
    } else if (key == 27) {
        set_line(e, e->draft.data);
        e->searching = false;
    } else if (key == 8 || key == 127) {
        size_t i = previous_character(&e->search, e->search.len);
        replace(&e->search, i, e->search.len, "", 0);
        search_history(sh, e, false);
    } else if (key >= 32 && key < 256) {
        if (e->search.len + 1 < INPUT_MAX)
            buf_char(&e->search, (char)key);
        search_history(sh, e, false);
    } else {
        e->searching = false;
        return false;
    }
    return true;
}

static void show_matches(Shell *sh, Editor *e, const Strings *matches)
{
    clear_editor(sh, e);
    Buffer list = {0};
    size_t limit = matches->len > 30 ? 30 : matches->len;
    for (size_t i = 0; i < limit; ++i) {
        safe_text(&list, matches->items[i]);
        buf_add(&list, "\r\n", 2);
    }
    if (limit != matches->len)
        buf_add(&list, "More matches. Type another character.\r\n",
                sizeof("More matches. Type another character.\r\n") - 1);
    (void)write_all(sh->tty, list.data, list.len);
    free(list.data);
}

static void paste_insert(Editor *e, char byte)
{
    if (!byte || e->line.len + e->pasted.len + 1 >= INPUT_MAX)
        e->invalid = true;
    else if (!e->invalid)
        buf_char(&e->pasted, byte);
}

static void paste_byte(Editor *e, int key)
{
    static const char end[] = "\033[201~";
    if (key >= 0 && key < 256 && key == end[e->paste_escape]) {
        if (++e->paste_escape == sizeof(end) - 1) {
            if (!e->invalid) {
                replace(&e->line, e->cursor, e->cursor, e->pasted.data, e->pasted.len);
                e->cursor += e->pasted.len;
            }
            buf_reset(&e->pasted);
            e->pasting = false;
            e->paste_escape = 0;
        }
        return;
    }
    for (size_t i = 0; i < e->paste_escape; ++i)
        paste_insert(e, end[i]);
    e->paste_escape = 0;
    if (key == 27) {
        e->paste_escape = 1;
    } else if (key >= 0 && key < 256) {
        paste_insert(e, key == '\r' ? '\n' : (char)key);
    }
}

static void edit_key(Shell *sh, Editor *e, int key)
{
    size_t position;
    switch (key) {
    case KEY_UP:
    case 16:
        history_step(sh, e, true);
        break;
    case KEY_DOWN:
    case 14:
        history_step(sh, e, false);
        break;
    case KEY_LEFT:
    case 2:
        e->cursor = previous_character(&e->line, e->cursor);
        break;
    case KEY_RIGHT:
    case 6:
        e->cursor = next_character(&e->line, e->cursor);
        break;
    case KEY_HOME:
    case 1:
        e->cursor = 0;
        break;
    case KEY_END:
    case 5:
        e->cursor = e->line.len;
        break;
    case KEY_DELETE:
    case 4:
        replace(&e->line, e->cursor, next_character(&e->line, e->cursor), "", 0);
        break;
    case 8:
    case 127:
        position = previous_character(&e->line, e->cursor);
        replace(&e->line, position, e->cursor, "", 0);
        e->cursor = position;
        break;
    case 21:
        replace(&e->line, 0, e->cursor, "", 0);
        e->cursor = 0;
        break;
    case 11:
        replace(&e->line, e->cursor, e->line.len, "", 0);
        break;
    case 23:
        position = e->cursor;
        while (position && strchr(" \t\n", e->line.data[position - 1]))
            --position;
        while (position && !strchr(" \t\n", e->line.data[position - 1]))
            --position;
        replace(&e->line, position, e->cursor, "", 0);
        e->cursor = position;
        break;
    case 12:
        (void)write_all(sh->tty, "\033[H\033[2J", 7);
        e->drawn = false;
        break;
    case 18:
        buf_reset(&e->draft);
        buf_add(&e->draft, e->line.data ? e->line.data : "", e->line.len);
        buf_reset(&e->search);
        e->searching = true;
        e->search_index = sh->history.entries.len;
        search_history(sh, e, true);
        break;
    case '\t': {
        Strings matches = {0};
        complete(sh, &e->line, &e->cursor, &matches);
        if (matches.len)
            show_matches(sh, e, &matches);
        strings_free(&matches);
        break;
    }
    case KEY_PASTE:
        e->pasting = true;
        break;
    default:
        if (key >= 32 && key < 256)
            insert(e, (char)key);
        break;
    }
}

static EditResult canonical_line(Shell *sh, const char *prompt, char **line)
{
    if (!write_all(sh->tty, prompt, strlen(prompt)))
        return EDIT_ERROR;
    Buffer text = {0};
    EditResult result;
    bool invalid = false;
    for (;;) {
        int key = input_byte(sh, -1);
        if (shell_signal()) {
            result = EDIT_CANCEL;
            break;
        }
        if (key == KEY_EVENT)
            continue;
        if (key == KEY_ERROR) {
            result = EDIT_ERROR;
            break;
        }
        if (key == KEY_EOF || key == '\n') {
            if (invalid) {
                result = EDIT_INVALID;
            } else if (key == KEY_EOF && !text.len) {
                result = EDIT_EOF;
            } else {
                *line = buf_take(&text);
                result = EDIT_LINE;
            }
            break;
        }
        if (key == 0 || text.len + 1 >= INPUT_MAX)
            invalid = true;
        if (!invalid)
            buf_char(&text, (char)key);
    }
    free(text.data);
    return result;
}

static EditResult raw_line(Shell *sh, Editor *e, char **line)
{
    dimensions(sh, e);
    e->dirty = true;
    for (;;) {
        if (shell_signal()) {
            return EDIT_CANCEL;
        }
        if (shell_resized()) {
            dimensions(sh, e);
            e->dirty = true;
        }
        if (jobs_notify(sh)) {
            clear_editor(sh, e);
            jobs_print_notifications(sh);
        }
        if (e->dirty && !e->pasting && !redraw(sh, e))
            return EDIT_ERROR;
        int key = input_byte(sh, -1);
        for (;;) {
            if (key == 27 && !e->pasting)
                key = escape_key(sh);
            if (key == KEY_ERROR)
                return EDIT_ERROR;
            if (key == KEY_EOF || (key == 4 && !e->line.len && !e->pasting && !e->searching))
                return EDIT_EOF;
            if (key == KEY_EVENT)
                break;
            if (e->pasting) {
                paste_byte(e, key);
            } else if (!e->searching || !search_key(sh, e, key)) {
                if (key == '\r' || key == '\n') {
                    if (e->invalid)
                        return EDIT_INVALID;
                    e->cursor = e->line.len;
                    if (!redraw(sh, e))
                        return EDIT_ERROR;
                    *line = buf_take(&e->line);
                    return EDIT_LINE;
                }
                edit_key(sh, e, key);
            }
            e->dirty = true;
            key = input_byte(sh, 0);
        }
    }
}

EditResult edit_line(Shell *sh, bool continuation, char **line)
{
    Editor e = {.prompt = prompt_text(sh, continuation), .history_index = sh->history.entries.len};
    const char *term = getenv("TERM");
    bool capable = term && *term && strcmp(term, "dumb") != 0;
    struct termios cooked, raw;
    EditResult result;
    if (!capable || tcgetattr(sh->tty, &cooked) < 0) {
        result = canonical_line(sh, e.prompt, line);
    } else {
        sh->modes = cooked;
        raw = cooked;
        raw.c_lflag &= (tcflag_t) ~(ICANON | ECHO | IEXTEN);
        raw.c_iflag &= (tcflag_t) ~(IXON | ICRNL | INLCR | IGNCR | ISTRIP);
        raw.c_cc[VMIN] = 1;
        raw.c_cc[VTIME] = 0;
        if (tcsetattr(sh->tty, TCSANOW, &raw) < 0) {
            result = canonical_line(sh, e.prompt, line);
        } else {
            const char *color = shell_get(sh, "ASH_COLOR");
            e.color = !getenv("NO_COLOR") && (!color || strcmp(color, "off") != 0);
            sh->bracketed_paste = write_all(sh->tty, "\033[?2004h", 8);
            result = raw_line(sh, &e, line);
            restore_terminal(sh);
            (void)write_all(sh->tty, "\n", 1);
        }
    }
    free(e.prompt);
    free(e.line.data);
    free(e.draft.data);
    free(e.search.data);
    free(e.pasted.data);
    return result == EDIT_ERROR && shell_signal() ? EDIT_CANCEL : result;
}

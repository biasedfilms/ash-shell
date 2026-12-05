#include "ash.h"

#include <errno.h>
#include <fcntl.h>
#include <signal.h>
#include <stdarg.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <wchar.h>
#include <wctype.h>

static _Noreturn void out_of_memory(void)
{
    static const char message[] = "ash: out of memory\n";
    (void)write_all(STDERR_FILENO, message, sizeof(message) - 1);
    exit(125);
}

void *resize_array(void *ptr, size_t count, size_t size)
{
    if (size && count > SIZE_MAX / size)
        out_of_memory();
    ptr = realloc(ptr, count ? count * size : 1);
    if (!ptr)
        out_of_memory();
    return ptr;
}

void *grow_array(void *ptr, size_t *capacity, size_t needed, size_t size)
{
    if (needed <= *capacity)
        return ptr;
    size_t next = *capacity ? *capacity : 8;
    while (next < needed)
        next = next > SIZE_MAX / 2 ? needed : next * 2;
    ptr = resize_array(ptr, next, size);
    *capacity = next;
    return ptr;
}

char *copy_bytes(const char *s, size_t n)
{
    if (n == SIZE_MAX)
        out_of_memory();
    char *out = resize_array(NULL, n + 1, 1);
    memcpy(out, s, n);
    out[n] = '\0';
    return out;
}

char *copy_string(const char *s) { return copy_bytes(s, strlen(s)); }

void buf_add(Buffer *b, const char *s, size_t n)
{
    if (n >= SIZE_MAX - b->len)
        out_of_memory();
    b->data = grow_array(b->data, &b->cap, b->len + n + 1, 1);
    memcpy(b->data + b->len, s, n);
    b->len += n;
    b->data[b->len] = '\0';
}

void buf_char(Buffer *b, char c) { buf_add(b, &c, 1); }

void buf_reset(Buffer *b)
{
    b->len = 0;
    if (b->data)
        b->data[0] = '\0';
}

char *buf_take(Buffer *b)
{
    char *out = b->data ? b->data : copy_string("");
    *b = (Buffer){0};
    return out;
}

void strings_add(Strings *s, char *owned)
{
    s->items = grow_array(s->items, &s->cap, s->len + 2, sizeof(*s->items));
    s->items[s->len++] = owned;
    s->items[s->len] = NULL;
}

void strings_free(Strings *s)
{
    for (size_t i = 0; i < s->len; ++i)
        free(s->items[i]);
    free(s->items);
    *s = (Strings){0};
}

bool fd_vprint(int fd, const char *fmt, va_list args)
{
    char small[256];
    va_list copy;
    va_copy(copy, args);
    /* Clang 18 loses initialization state across this va_copy on glibc. */
    // NOLINTNEXTLINE(clang-analyzer-valist.Uninitialized)
    int length = vsnprintf(small, sizeof(small), fmt, copy);
    va_end(copy);
    if (length < 0)
        return false;
    if ((size_t)length < sizeof(small))
        return write_all(fd, small, (size_t)length);
    char *text = resize_array(NULL, (size_t)length + 1, 1);
    bool ok = vsnprintf(text, (size_t)length + 1, fmt, args) == length &&
              write_all(fd, text, (size_t)length);
    free(text);
    return ok;
}

bool fd_print(int fd, const char *fmt, ...)
{
    va_list args;
    va_start(args, fmt);
    bool ok = fd_vprint(fd, fmt, args);
    va_end(args);
    return ok;
}

void errorf(const char *fmt, ...)
{
    va_list args;
    (void)write_all(STDERR_FILENO, "ash: ", 5);
    va_start(args, fmt);
    (void)fd_vprint(STDERR_FILENO, fmt, args);
    va_end(args);
    (void)write_all(STDERR_FILENO, "\n", 1);
}

void syserror(const char *name)
{
    int saved = errno;
    errorf("%s: %s", name, strerror(saved));
}

static volatile sig_atomic_t pending_signal;

int shell_signal(void) { return (int)pending_signal; }

void set_shell_signal(int signo) { pending_signal = signo; }

bool write_all(int fd, const char *data, size_t size)
{
    while (size) {
        if (shell_signal()) {
            errno = EINTR;
            return false;
        }
        ssize_t n = write(fd, data, size);
        if (n < 0 && errno == EINTR)
            continue;
        if (n <= 0)
            return false;
        data += n;
        size -= (size_t)n;
    }
    return true;
}

int internal_fd(int fd)
{
    if (fd < 0)
        return -1;
    if (fd >= INTERNAL_FD_MIN) {
        if (fcntl(fd, F_SETFD, FD_CLOEXEC) != -1)
            return fd;
    } else {
        int result = fcntl(fd, F_DUPFD_CLOEXEC, INTERNAL_FD_MIN);
        if (result >= 0) {
            close(fd);
            return result;
        }
    }
    int saved = errno;
    close(fd);
    errno = saved;
    return -1;
}

int internal_pipe(int fds[2])
{
    int pair[2];
    if (pipe(pair) < 0)
        return -1;
    int read_fd = internal_fd(pair[0]);
    if (read_fd < 0) {
        int saved = errno;
        close(pair[1]);
        errno = saved;
        return -1;
    }
    int write_fd = internal_fd(pair[1]);
    if (write_fd < 0) {
        int saved = errno;
        close(read_fd);
        errno = saved;
        return -1;
    }
    fds[0] = read_fd;
    fds[1] = write_fd;
    return 0;
}

bool parse_number(const char *s, long *out)
{
    if (!*s)
        return false;
    const char *p = s + (*s == '-' || *s == '+');
    if (!*p)
        return false;
    for (; *p; ++p)
        if (*p < '0' || *p > '9')
            return false;
    char *end;
    errno = 0;
    long n = strtol(s, &end, 10);
    if (errno || *end)
        return false;
    *out = n;
    return true;
}

FILE *open_input(const char *path)
{
    int fd = internal_fd(open(path, O_RDONLY | O_CLOEXEC));
    if (fd < 0)
        return NULL;
    FILE *stream = fdopen(fd, "r");
    if (!stream) {
        int saved = errno;
        close(fd);
        errno = saved;
    }
    return stream;
}

void safe_text(Buffer *out, const char *text)
{
    mbstate_t state = {0};
    size_t remain = strlen(text);
    while (remain) {
        wchar_t wc;
        size_t n = mbrtowc(&wc, text, remain, &state);
        if (n == (size_t)-1 || n == (size_t)-2) {
            memset(&state, 0, sizeof(state));
            n = 1;
            buf_char(out, '?');
        } else if (iswprint(wc) && wcwidth(wc) >= 0) {
            buf_add(out, text, n);
        } else {
            buf_char(out, '?');
        }
        text += n;
        remain -= n;
    }
}

char *physical_cwd(void)
{
    size_t size = 256;
    for (;;) {
        char *buffer = resize_array(NULL, size, 1);
        if (getcwd(buffer, size))
            return buffer;
        int saved = errno;
        free(buffer);
        if (saved != ERANGE) {
            errno = saved;
            return NULL;
        }
        if (size > SIZE_MAX / 2) {
            errno = ERANGE;
            return NULL;
        }
        size *= 2;
    }
}

static bool name_first(char c)
{
    return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || c == '_';
}

size_t name_length(const char *text)
{
    if (!name_first(*text))
        return 0;
    size_t n = 1;
    while (name_first(text[n]) || (text[n] >= '0' && text[n] <= '9'))
        ++n;
    return n;
}

size_t assignment_length(const char *text)
{
    size_t n = name_length(text);
    return n && text[n] == '=' ? n : 0;
}

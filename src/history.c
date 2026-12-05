#include "ash.h"

#include <errno.h>
#include <fcntl.h>
#include <pwd.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

#define HISTORY_MAX 10000
#define HISTORY_COMPACT_BYTES (1024 * 1024)
#define HISTORY_READ_BYTES (16 * 1024 * 1024)
#define HISTORY_MEMORY_BYTES (16 * 1024 * 1024)

const char *user_home(void)
{
    const char *home = getenv("HOME");
    if (home && *home == '/')
        return home;
    struct passwd *pw = getpwuid(getuid());
    return pw && pw->pw_dir[0] == '/' ? pw->pw_dir : NULL;
}

char *user_path(const char *xdg, const char *fallback, const char *name)
{
    Buffer path = {0};
    const char *base = getenv(xdg);
    if (base && *base == '/') {
        buf_add(&path, base, strlen(base));
    } else {
        base = user_home();
        if (!base)
            return NULL;
        buf_add(&path, base, strlen(base));
        buf_char(&path, '/');
        buf_add(&path, fallback, strlen(fallback));
    }
    buf_add(&path, "/ash-shell/", 11);
    buf_add(&path, name, strlen(name));
    return buf_take(&path);
}

static bool make_parent(const char *path)
{
    char *name = copy_string(path);
    bool ok = true;
    for (char *p = name + 1; *p; ++p) {
        if (*p != '/')
            continue;
        *p = 0;
        if (mkdir(name, 0700) < 0 && errno != EEXIST) {
            ok = false;
            break;
        }
        *p = '/';
    }
    free(name);
    return ok;
}

static int private_open(const char *path, int options)
{
    /* Validate before changing an existing inode or using it for locking. */
    int fd = open(path, options | O_CLOEXEC | O_NOFOLLOW | O_NONBLOCK, 0600);
    if (fd < 0)
        return -1;
    struct stat st;
    if (fstat(fd, &st) < 0) {
        int saved = errno;
        close(fd);
        errno = saved;
        return -1;
    }
    if (!S_ISREG(st.st_mode) || st.st_uid != geteuid() || st.st_nlink != 1 ||
        (st.st_mode & 077) != 0) {
        close(fd);
        errno = EACCES;
        return -1;
    }
    return fd;
}

static int history_lock(const char *path)
{
    Buffer lock = {0};
    buf_add(&lock, path, strlen(path));
    buf_add(&lock, ".lock", 5);
    int fd = private_open(lock.data, O_RDWR | O_CREAT);
    free(lock.data);
    if (fd < 0)
        return -1;
    struct flock operation = {.l_type = F_WRLCK, .l_whence = SEEK_SET};
    while (fcntl(fd, F_SETLKW, &operation) < 0) {
        if (errno == EINTR && !shell_signal())
            continue;
        int saved = errno;
        close(fd);
        errno = saved;
        return -1;
    }
    return fd;
}

static void history_push(History *history, char *entry)
{
    size_t bytes = strlen(entry) + 1;
    if (!history->limit || bytes > INPUT_MAX) {
        free(entry);
        return;
    }
    Strings *entries = &history->entries;
    size_t trim = 0;
    while (entries->len - trim >= history->limit || history->bytes + bytes > HISTORY_MEMORY_BYTES) {
        history->bytes -= strlen(entries->items[trim]) + 1;
        free(entries->items[trim++]);
    }
    if (trim) {
        entries->len -= trim;
        memmove(entries->items, entries->items + trim, entries->len * sizeof(*entries->items));
    }
    strings_add(entries, entry);
    history->bytes += bytes;
}

static char *decode(const char *record, size_t n)
{
    if (n < 3 || memchr(record, '\0', n) || memcmp(record, "v1:", 3) != 0)
        return NULL;
    Buffer line = {0};
    for (size_t i = 3; i < n; ++i) {
        char c = record[i];
        if (c == '\\') {
            if (++i == n || (record[i] != 'n' && record[i] != '\\')) {
                free(line.data);
                return NULL;
            }
            c = record[i] == 'n' ? '\n' : '\\';
        }
        buf_char(&line, c);
    }
    return buf_take(&line);
}

static bool history_read(int fd, History *history)
{
    if (shell_signal())
        return false;
    struct stat st;
    if (fstat(fd, &st) < 0)
        return false;
    off_t start = st.st_size > HISTORY_READ_BYTES ? st.st_size - HISTORY_READ_BYTES : 0;
    if (lseek(fd, start, SEEK_SET) < 0)
        return false;
    char chunk[8192];
    Buffer record = {0};
    bool skip = start != 0;
    bool ok = true;
    for (;;) {
        ssize_t n = read(fd, chunk, sizeof(chunk));
        if (n < 0 && errno == EINTR && !shell_signal())
            continue;
        if (n <= 0) {
            ok = n == 0;
            break;
        }
        for (ssize_t i = 0; i < n; ++i) {
            char c = chunk[i];
            if (c == '\n') {
                if (!skip && record.len) {
                    char *entry = decode(record.data, record.len);
                    if (entry)
                        history_push(history, entry);
                }
                skip = false;
                buf_reset(&record);
            } else if (!skip) {
                if (record.len >= 2u * INPUT_MAX + 3)
                    skip = true;
                else
                    buf_char(&record, c);
            }
        }
    }
    free(record.data);
    return ok;
}

static void encode(Buffer *record, const char *line)
{
    buf_reset(record);
    buf_add(record, "v1:", 3);
    for (; *line; ++line) {
        if (*line == '\\' || *line == '\n') {
            buf_char(record, '\\');
            buf_char(record, *line == '\n' ? 'n' : '\\');
        } else {
            buf_char(record, *line);
        }
    }
    buf_char(record, '\n');
}

static bool history_replace(const char *path, const History *history)
{
    Buffer temp = {0}, record = {0};
    buf_add(&temp, path, strlen(path));
    buf_add(&temp, ".XXXXXX", 7);
    int fd = mkstemp(temp.data);
    bool ok = fd >= 0;
    if (ok) {
        ok = fcntl(fd, F_SETFD, FD_CLOEXEC) == 0;
        for (size_t i = 0; ok && i < history->entries.len; ++i) {
            encode(&record, history->entries.items[i]);
            ok = write_all(fd, record.data, record.len);
        }
        if (ok)
            ok = fsync(fd) == 0;
        if (close(fd) < 0)
            ok = false;
        if (ok)
            ok = rename(temp.data, path) == 0;
        if (!ok)
            unlink(temp.data);
    }
    free(temp.data);
    free(record.data);
    return ok;
}

static bool history_append(const History *history, const char *line)
{
    int lock = history_lock(history->path);
    if (lock < 0)
        return false;
    int fd = private_open(history->path, O_RDWR | O_APPEND | O_CREAT);
    if (fd < 0) {
        close(lock);
        return false;
    }
    struct stat st;
    bool ok = fstat(fd, &st) == 0;
    if (ok && st.st_size >= HISTORY_COMPACT_BYTES) {
        History latest = {.limit = history->limit};
        ok = history_read(fd, &latest);
        if (ok) {
            history_push(&latest, copy_string(line));
            ok = history_replace(history->path, &latest);
        }
        history_free(&latest);
    } else if (ok) {
        char tail;
        ssize_t n = st.st_size > 0 ? pread(fd, &tail, 1, st.st_size - 1) : 0;
        ok = st.st_size == 0 || (n == 1 && (tail == '\n' || write_all(fd, "\0\n", 2)));
        if (ok) {
            Buffer record = {0};
            encode(&record, line);
            ok = write_all(fd, record.data, record.len);
            free(record.data);
        }
    }
    if (close(fd) < 0)
        ok = false;
    close(lock);
    return ok;
}

static bool setting(const Shell *sh, const char *name, const char *value)
{
    const char *current = shell_get(sh, name);
    return current && strcmp(current, value) == 0;
}

void history_init(Shell *sh)
{
    const char *size = shell_get(sh, "ASH_HISTORY_SIZE");
    long limit = 1000;
    if (size && (!parse_number(size, &limit) || limit < 0 || limit > HISTORY_MAX)) {
        errorf("ASH_HISTORY_SIZE must be between 0 and %d", HISTORY_MAX);
        limit = 1000;
    }
    History *history = &sh->history;
    history->limit = (size_t)limit;
    if (!limit || setting(sh, "ASH_HISTORY", "off"))
        return;
    history->path = user_path("XDG_STATE_HOME", ".local/state", "history");
    if (!history->path)
        return;
    int lock = make_parent(history->path) ? history_lock(history->path) : -1;
    if (lock >= 0) {
        int fd = private_open(history->path, O_RDONLY);
        bool ok = fd >= 0 ? history_read(fd, history) : errno == ENOENT;
        if (fd >= 0)
            close(fd);
        close(lock);
        if (ok)
            return;
    }
    syserror("history unavailable");
    free(history->path);
    history->path = NULL;
}

void history_add(Shell *sh, const char *line)
{
    History *history = &sh->history;
    if (history->suppress_current) {
        history->suppress_current = false;
        return;
    }
    if (!history->limit || strspn(line, " \t\n") == strlen(line))
        return;
    if (*line == ' ' && setting(sh, "ASH_HISTORY_IGNORE_SPACE", "1"))
        return;
    const char *exclude = shell_get(sh, "ASH_HISTORY_EXCLUDE");
    if (exclude && *exclude && strncmp(line, exclude, strlen(exclude)) == 0)
        return;
    if (history->entries.len && setting(sh, "ASH_HISTORY_DEDUP", "1") &&
        strcmp(history->entries.items[history->entries.len - 1], line) == 0)
        return;
    history_push(history, copy_string(line));
    if (history->path && !setting(sh, "ASH_HISTORY", "off") && !history_append(history, line)) {
        syserror("history write");
        free(history->path);
        history->path = NULL;
    }
}

int history_builtin(Shell *sh, char **argv)
{
    History *history = &sh->history;
    if (!argv[1]) {
        for (size_t i = 0; i < history->entries.len; ++i)
            outf("%5zu  %s\n", i + 1, history->entries.items[i]);
        return 0;
    }
    if (strcmp(argv[1], "-c") != 0 || argv[2]) {
        errorf("usage: history [-c]");
        return 2;
    }
    if (history->path && !sh->in_child && !setting(sh, "ASH_HISTORY", "off")) {
        int lock = history_lock(history->path);
        bool ok = false;
        if (lock >= 0) {
            int fd = private_open(history->path, O_RDWR | O_CREAT);
            if (fd >= 0) {
                ok = ftruncate(fd, 0) == 0;
                close(fd);
            }
            close(lock);
        }
        if (!ok) {
            syserror("history clear");
            return 1;
        }
    }
    strings_free(&history->entries);
    history->bytes = 0;
    history->suppress_current = true;
    return 0;
}

void history_free(History *history)
{
    strings_free(&history->entries);
    free(history->path);
    *history = (History){0};
}

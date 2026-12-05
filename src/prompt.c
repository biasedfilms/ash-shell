#include "ash.h"

#include <fcntl.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

static char *join(const char *base, const char *name)
{
    Buffer path = {0};
    buf_add(&path, base, strlen(base));
    if (path.len && path.data[path.len - 1] != '/')
        buf_char(&path, '/');
    buf_add(&path, name, strlen(name));
    return buf_take(&path);
}

static bool metadata_line(const char *path, char *line, size_t size)
{
    int fd = open(path, O_RDONLY | O_CLOEXEC | O_NOFOLLOW | O_NONBLOCK);
    if (fd < 0)
        return false;
    struct stat st;
    ssize_t n = -1;
    if (fstat(fd, &st) == 0 && S_ISREG(st.st_mode))
        n = read(fd, line, size - 1);
    close(fd);
    if (n <= 0 || (size_t)n == size - 1)
        return false;
    line[n] = 0;
    line[strcspn(line, "\r\n")] = 0;
    return true;
}

static char *git_name(const char *cwd)
{
    char *directory = copy_string(cwd);
    char *branch = NULL;
    for (;;) {
        char *git = join(directory, ".git");
        struct stat st;
        bool found = lstat(git, &st) == 0;
        char line[4096];
        if (found && S_ISREG(st.st_mode) && metadata_line(git, line, sizeof(line)) &&
            strncmp(line, "gitdir: ", 8) == 0 && line[8]) {
            free(git);
            git = line[8] == '/' ? copy_string(line + 8) : join(directory, line + 8);
        }
        if (found) {
            char *head = join(git, "HEAD");
            if (metadata_line(head, line, sizeof(line))) {
                static const char prefix[] = "ref: refs/heads/";
                if (strncmp(line, prefix, sizeof(prefix) - 1) == 0) {
                    branch = copy_string(line + sizeof(prefix) - 1);
                } else if (strlen(line) >= 7 && strspn(line, "0123456789abcdef") == strlen(line)) {
                    branch = copy_bytes(line, 7);
                }
            }
            free(head);
        }
        free(git);
        if (found || strcmp(directory, "/") == 0)
            break;
        char *slash = strrchr(directory, '/');
        if (!slash)
            break;
        slash[slash == directory] = 0;
    }
    free(directory);
    return branch;
}

static void append_directory(const Shell *sh, Buffer *out, const char *path)
{
    const char *home = shell_get(sh, "HOME");
    if (!home)
        home = user_home();
    size_t n = home ? strlen(home) : 0;
    if (n && strncmp(path, home, n) == 0 && (path[n] == '/' || !path[n])) {
        buf_char(out, '~');
        path += n;
    }
    safe_text(out, path);
}

char *prompt_text(const Shell *sh, bool continuation)
{
    const char *format = shell_get(sh, continuation ? "ASH_PROMPT2" : "ASH_PROMPT");
    if (!format)
        format = continuation ? "> " : "%d%g > ";
    const char *git = shell_get(sh, "ASH_GIT");
    char *cwd = NULL, *branch = NULL;
    bool branch_checked = false;
    Buffer out = {0};
    while (*format && out.len < 4096) {
        const char *end = strchr(format, '%');
        if (!end || end != format) {
            char *literal = end ? copy_bytes(format, (size_t)(end - format)) : copy_string(format);
            safe_text(&out, literal);
            free(literal);
            if (!end)
                break;
            format = end;
        }
        if (!format[1]) {
            buf_char(&out, '%');
            break;
        }
        switch (format[1]) {
        case 'd':
            if (!cwd)
                cwd = physical_cwd();
            append_directory(sh, &out, cwd ? cwd : "?");
            break;
        case 'g':
            if (!branch_checked && git && strcmp(git, "1") == 0) {
                if (!cwd)
                    cwd = physical_cwd();
                if (cwd)
                    branch = git_name(cwd);
                branch_checked = true;
            }
            if (branch && *branch) {
                buf_char(&out, ' ');
                safe_text(&out, branch);
            }
            break;
        case '?': {
            char status[20];
            snprintf(status, sizeof(status), "%d", sh->status);
            buf_add(&out, status, strlen(status));
            break;
        }
        case '%':
            buf_char(&out, '%');
            break;
        default:
            buf_add(&out, format, 2);
            break;
        }
        format += 2;
    }
    free(cwd);
    free(branch);
    return buf_take(&out);
}

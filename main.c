/*
 * PS5 File Explorer - standalone ELF payload for ps5-payload-sdk
 *
 * Runs on an already-jailbroken PS5 (loaded through your ELF loader).
 * No browser, no internet: it opens a small TCP server on the local network
 * and you browse / download / upload files with ps5explorer.py (or plain nc).
 *
 * Protocol (one request line per command, '\n' terminated):
 *   pwd | cd [dir] | ls [dir] | stat <p> | get <p> | cat <p>
 *   put <p>\t<size>  | mkdir <p> | rm <p> | rmdir <p> | mv <a>\t<b> | quit
 *
 * Safety: write operations are limited to /data and USB/extended storage
 * unless you build with -DALLOW_ALL_WRITES. This is a guard rail against
 * typos, not a security boundary.
 */

#include <errno.h>
#include <fcntl.h>
#include <netinet/in.h>
#include <signal.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <dirent.h>
#include <unistd.h>

#define PORT 9030
#define PATHLEN 1024
#define LINELEN 4096
#define IOBUF_SIZE (128 * 1024)

static char iobuf[IOBUF_SIZE];

/* ---------- on-screen notification ---------- */

#ifdef HOST_TEST
static void notify(const char *msg) {
    printf("[notify] %s\n", msg);
    fflush(stdout);
}
#else
typedef struct notify_request {
    char reserved[45];
    char message[3075];
} notify_request_t;

int sceKernelSendNotificationRequest(int, notify_request_t *, size_t, int);

static void notify(const char *msg) {
    notify_request_t req;
    memset(&req, 0, sizeof(req));
    snprintf(req.message, sizeof(req.message), "%s", msg);
    sceKernelSendNotificationRequest(0, &req, sizeof(req), 0);
}
#endif

/* ---------- write guard ---------- */

#ifndef ALLOW_ALL_WRITES
static const char *const WRITABLE[] = {
    "/data",
    "/mnt/usb0", "/mnt/usb1", "/mnt/usb2", "/mnt/usb3",
    "/mnt/usb4", "/mnt/usb5", "/mnt/usb6", "/mnt/usb7",
    "/mnt/ext0", "/mnt/ext1",
    NULL,
};

static int has_prefix(const char *path, const char *prefix) {
    size_t n = strlen(prefix);
    return strncmp(path, prefix, n) == 0 && (path[n] == '\0' || path[n] == '/');
}

static int is_writable(const char *path) {
    for (int i = 0; WRITABLE[i]; i++) {
        if (has_prefix(path, WRITABLE[i])) return 1;
    }
    return 0;
}
#else
static int is_writable(const char *path) {
    (void)path;
    return 1;
}
#endif

/* ---------- socket helpers ---------- */

static int send_all(int fd, const void *buf, size_t len) {
    const char *p = buf;
    while (len) {
        ssize_t n = send(fd, p, len, 0);
        if (n < 0) {
            if (errno == EINTR) continue;
            return -1;
        }
        p += n;
        len -= (size_t)n;
    }
    return 0;
}

static int recv_all(int fd, void *buf, size_t len) {
    char *p = buf;
    while (len) {
        ssize_t n = recv(fd, p, len, 0);
        if (n == 0) return -1;
        if (n < 0) {
            if (errno == EINTR) continue;
            return -1;
        }
        p += n;
        len -= (size_t)n;
    }
    return 0;
}

static int say(int fd, const char *fmt, ...) {
    char buf[2048];
    va_list ap;
    va_start(ap, fmt);
    int n = vsnprintf(buf, sizeof(buf), fmt, ap);
    va_end(ap);
    if (n < 0) return -1;
    if ((size_t)n >= sizeof(buf)) n = (int)sizeof(buf) - 1;
    return send_all(fd, buf, (size_t)n);
}

static int reply_err(int fd) {
    return say(fd, "ERR %s\n", strerror(errno));
}

/* Reads one line, byte by byte so raw upload data after it is never consumed. */
static int read_line(int fd, char *line, size_t cap) {
    size_t len = 0;
    for (;;) {
        char c;
        ssize_t n = recv(fd, &c, 1, 0);
        if (n == 0) return -1;
        if (n < 0) {
            if (errno == EINTR) continue;
            return -1;
        }
        if (c == '\n') break;
        if (c == '\r') continue;
        if (len + 1 < cap) line[len++] = c;
    }
    line[len] = '\0';
    return (int)len;
}

static int write_all(int fd, const char *p, size_t len) {
    while (len) {
        ssize_t n = write(fd, p, len);
        if (n < 0) {
            if (errno == EINTR) continue;
            return -1;
        }
        p += n;
        len -= (size_t)n;
    }
    return 0;
}

/* ---------- path handling ---------- */

/* Joins arg onto cwd (if relative) and removes "." and ".." components. */
static void resolve(const char *cwd, const char *arg, char *out, size_t cap) {
    char tmp[2 * LINELEN];
    if (arg[0] == '/') snprintf(tmp, sizeof(tmp), "%s", arg);
    else snprintf(tmp, sizeof(tmp), "%s/%s", cwd, arg);

    char *stack[256];
    int depth = 0;
    char *save = NULL;
    for (char *tok = strtok_r(tmp, "/", &save); tok; tok = strtok_r(NULL, "/", &save)) {
        if (!strcmp(tok, ".")) continue;
        if (!strcmp(tok, "..")) {
            if (depth > 0) depth--;
            continue;
        }
        if (depth < 256) stack[depth++] = tok;
    }

    if (depth == 0) {
        snprintf(out, cap, "/");
        return;
    }
    size_t len = 0;
    out[0] = '\0';
    for (int i = 0; i < depth; i++) {
        int n = snprintf(out + len, cap - len, "/%s", stack[i]);
        if (n < 0 || (size_t)n >= cap - len) break;
        len += (size_t)n;
    }
}

static char type_char(mode_t m) {
    if (S_ISDIR(m)) return 'd';
    if (S_ISREG(m)) return 'f';
    if (S_ISLNK(m)) return 'l';
    if (S_ISCHR(m)) return 'c';
    if (S_ISBLK(m)) return 'b';
    return '?';
}

static char *split_tab(char *s) {
    char *t = strchr(s, '\t');
    if (!t) return NULL;
    *t = '\0';
    return t + 1;
}

/* ---------- commands (return 0 = continue, -1 = drop connection) ---------- */

static int cmd_ls(int fd, const char *path) {
    DIR *d = opendir(path);
    if (!d) return reply_err(fd);
    if (say(fd, "OK\n") < 0) {
        closedir(d);
        return -1;
    }
    struct dirent *e;
    while ((e = readdir(d)) != NULL) {
        if (!strcmp(e->d_name, ".") || !strcmp(e->d_name, "..")) continue;
        char full[PATHLEN + 300];
        snprintf(full, sizeof(full), "%s/%s", path, e->d_name);
        struct stat st;
        char t = '?';
        long long size = 0;
        unsigned mode = 0;
        if (lstat(full, &st) == 0) {
            t = type_char(st.st_mode);
            size = (long long)st.st_size;
            mode = (unsigned)(st.st_mode & 07777);
        }
        if (say(fd, "%c %lld %04o %s\n", t, size, mode, e->d_name) < 0) {
            closedir(d);
            return -1;
        }
    }
    closedir(d);
    return say(fd, "END\n");
}

static int cmd_get(int fd, const char *path) {
    int f = open(path, O_RDONLY);
    if (f < 0) return reply_err(fd);
    struct stat st;
    if (fstat(f, &st) != 0) {
        int e = errno;
        close(f);
        errno = e;
        return reply_err(fd);
    }
    if (!S_ISREG(st.st_mode)) {
        close(f);
        return say(fd, "ERR not a regular file\n");
    }
    long long remaining = (long long)st.st_size;
    if (say(fd, "OK %lld\n", remaining) < 0) {
        close(f);
        return -1;
    }
    while (remaining > 0) {
        size_t want = remaining > IOBUF_SIZE ? IOBUF_SIZE : (size_t)remaining;
        ssize_t n = read(f, iobuf, want);
        if (n <= 0 || send_all(fd, iobuf, (size_t)n) < 0) {
            close(f);
            return -1; /* stream is out of sync, drop the connection */
        }
        remaining -= n;
    }
    close(f);
    return 0;
}

static int cmd_put(int fd, const char *path, long long size) {
    if (size < 0) return say(fd, "ERR bad size\n");
    if (!is_writable(path)) return say(fd, "ERR writes are blocked outside /data and USB/ext storage\n");
    int f = open(path, O_WRONLY | O_CREAT | O_TRUNC, 0644);
    if (f < 0) return reply_err(fd);
    if (say(fd, "READY\n") < 0) {
        close(f);
        return -1;
    }
    int werr = 0;
    long long remaining = size;
    while (remaining > 0) {
        size_t chunk = remaining > IOBUF_SIZE ? IOBUF_SIZE : (size_t)remaining;
        if (recv_all(fd, iobuf, chunk) < 0) {
            close(f);
            return -1;
        }
        /* keep draining the socket even after a disk error so the stream stays in sync */
        if (!werr && write_all(f, iobuf, chunk) < 0) werr = errno;
        remaining -= (long long)chunk;
    }
    if (close(f) != 0 && !werr) werr = errno;
    if (werr) {
        errno = werr;
        return reply_err(fd);
    }
    return say(fd, "OK\n");
}

static int cmd_stat(int fd, const char *path) {
    struct stat st;
    if (stat(path, &st) != 0) return reply_err(fd);
    return say(fd, "OK %c %lld %04o %lld\n", type_char(st.st_mode), (long long)st.st_size,
               (unsigned)(st.st_mode & 07777), (long long)st.st_mtime);
}

static int cmd_help(int fd) {
    static const char *const lines[] = {
        "pwd                 show current directory",
        "cd [dir]            change directory",
        "ls [dir]            list directory",
        "stat <path>         type, size, mode, mtime",
        "get <file>          download (cat prints it)",
        "put <file>\t<size>   upload, then send <size> raw bytes after READY",
        "mkdir <dir>         create directory",
        "rm <file>           delete file",
        "rmdir <dir>         delete empty directory",
        "mv <a>\t<b>          rename / move",
        "quit                close session",
    };
    if (say(fd, "OK\n") < 0) return -1;
    for (size_t i = 0; i < sizeof(lines) / sizeof(lines[0]); i++) {
        if (say(fd, "%s\n", lines[i]) < 0) return -1;
    }
    return say(fd, "END\n");
}

/* ---------- session ---------- */

static void session(int fd) {
    char cwd[PATHLEN] = "/";
    char line[LINELEN];

    if (say(fd, "PS5 file explorer ready. Type 'help'.\n") < 0) return;

    for (;;) {
        if (read_line(fd, line, sizeof(line)) < 0) return;

        char *cmd = line;
        char *arg = cmd;
        while (*arg && *arg != ' ' && *arg != '\t') arg++;
        if (*arg) {
            *arg++ = '\0';
            while (*arg == ' ') arg++;
        }

        char p[PATHLEN];
        int rc = 0;

        if (!*cmd) {
            continue;
        } else if (!strcmp(cmd, "help")) {
            rc = cmd_help(fd);
        } else if (!strcmp(cmd, "quit") || !strcmp(cmd, "exit")) {
            say(fd, "OK bye\n");
            return;
        } else if (!strcmp(cmd, "pwd")) {
            rc = say(fd, "OK %s\n", cwd);
        } else if (!strcmp(cmd, "cd")) {
            resolve(cwd, *arg ? arg : "/", p, sizeof(p));
            struct stat st;
            if (stat(p, &st) != 0) rc = reply_err(fd);
            else if (!S_ISDIR(st.st_mode)) rc = say(fd, "ERR not a directory\n");
            else {
                snprintf(cwd, sizeof(cwd), "%s", p);
                rc = say(fd, "OK %s\n", cwd);
            }
        } else if (!strcmp(cmd, "ls")) {
            resolve(cwd, *arg ? arg : ".", p, sizeof(p));
            rc = cmd_ls(fd, p);
        } else if (!strcmp(cmd, "stat")) {
            resolve(cwd, *arg ? arg : ".", p, sizeof(p));
            rc = cmd_stat(fd, p);
        } else if (!strcmp(cmd, "get") || !strcmp(cmd, "cat")) {
            if (!*arg) rc = say(fd, "ERR usage: get <file>\n");
            else {
                resolve(cwd, arg, p, sizeof(p));
                rc = cmd_get(fd, p);
            }
        } else if (!strcmp(cmd, "put")) {
            char *size_s = split_tab(arg);
            if (!*arg || !size_s) rc = say(fd, "ERR usage: put <file><TAB><size>\n");
            else {
                resolve(cwd, arg, p, sizeof(p));
                rc = cmd_put(fd, p, strtoll(size_s, NULL, 10));
            }
        } else if (!strcmp(cmd, "mkdir") || !strcmp(cmd, "rm") || !strcmp(cmd, "rmdir")) {
            if (!*arg) rc = say(fd, "ERR missing path\n");
            else {
                resolve(cwd, arg, p, sizeof(p));
                if (!is_writable(p)) rc = say(fd, "ERR writes are blocked outside /data and USB/ext storage\n");
                else {
                    int r = !strcmp(cmd, "mkdir") ? mkdir(p, 0755)
                          : !strcmp(cmd, "rm")    ? unlink(p)
                                                  : rmdir(p);
                    rc = r == 0 ? say(fd, "OK\n") : reply_err(fd);
                }
            }
        } else if (!strcmp(cmd, "mv")) {
            char *dst = split_tab(arg);
            if (!dst) {
                dst = strchr(arg, ' ');
                if (dst) *dst++ = '\0';
            }
            if (!*arg || !dst || !*dst) rc = say(fd, "ERR usage: mv <src><TAB><dst>\n");
            else {
                char q[PATHLEN];
                resolve(cwd, arg, p, sizeof(p));
                resolve(cwd, dst, q, sizeof(q));
                if (!is_writable(p) || !is_writable(q))
                    rc = say(fd, "ERR writes are blocked outside /data and USB/ext storage\n");
                else rc = rename(p, q) == 0 ? say(fd, "OK\n") : reply_err(fd);
            }
        } else {
            rc = say(fd, "ERR unknown command '%s' (try help)\n", cmd);
        }

        if (rc < 0) return;
    }
}

int main(void) {
    signal(SIGPIPE, SIG_IGN);

    int srv = socket(AF_INET, SOCK_STREAM, 0);
    if (srv < 0) {
        notify("File Explorer: socket() failed");
        return 1;
    }
    int one = 1;
    setsockopt(srv, SOL_SOCKET, SO_REUSEADDR, &one, sizeof(one));

    struct sockaddr_in addr;
    memset(&addr, 0, sizeof(addr));
    addr.sin_family = AF_INET;
    addr.sin_addr.s_addr = htonl(INADDR_ANY);
    addr.sin_port = htons(PORT);

    /* an older instance may still hold the port for a moment after a reload */
    int bound = 0;
    for (int i = 0; i < 10 && !bound; i++) {
        if (bind(srv, (struct sockaddr *)&addr, sizeof(addr)) == 0) bound = 1;
        else sleep(1);
    }
    if (!bound || listen(srv, 2) != 0) {
        notify("File Explorer: port 9030 is busy");
        close(srv);
        return 1;
    }

    char msg[128];
    snprintf(msg, sizeof(msg), "File Explorer listening on port %d", PORT);
    notify(msg);

    for (;;) {
        int fd = accept(srv, NULL, NULL);
        if (fd < 0) {
            if (errno == EINTR || errno == ECONNABORTED) continue;
            break;
        }
        session(fd);
        close(fd);
    }

    close(srv);
    return 0;
}

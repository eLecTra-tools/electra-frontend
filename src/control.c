// control.c - Command sources for scripting: script files, stdin and a local Unix socket
#include "control.h"

#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/un.h>
#include <unistd.h>

#define MAX_CLIENTS 8
#define MAX_QUEUE 4096
#define LINE_MAX_LEN 8192

typedef struct { int client; char *line; } QItem;
typedef struct { int fd; unsigned gen; char buf[LINE_MAX_LEN]; int len; } Client;

static QItem queue[MAX_QUEUE];
static int q_head, q_count;
static int listen_fd = -1;
static char sock_path[256];
static Client clients[MAX_CLIENTS];
static unsigned next_gen = 1;
static bool stdin_on, stdin_eof, have_scripts;
static char stdin_buf[LINE_MAX_LEN];
static int stdin_len;

void control_default_socket(char *out, int outlen) {
    const char *env = getenv("ELECTRA_GUI_SOCKET");
    if (env && env[0]) snprintf(out, outlen, "%s", env);
    else snprintf(out, outlen, "/tmp/electra-gui-%d.sock", (int)getuid());
}

static void enqueue(int client, const char *line) {
    while (*line == ' ' || *line == '\t') line++;
    if (!*line || *line == '#' || q_count == MAX_QUEUE) return;
    queue[(q_head + q_count) % MAX_QUEUE] = (QItem){ client, strdup(line) };
    q_count++;
}

// Splits buf on newlines, enqueueing complete lines; keeps the partial tail
static void split_lines(int client, char *buf, int *len) {
    int start = 0;
    for (int i = 0; i < *len; i++) {
        if (buf[i] == '\n') {
            buf[i] = '\0';
            if (i > start && buf[i - 1] == '\r') buf[i - 1] = '\0';
            enqueue(client, buf + start);
            start = i + 1;
        }
    }
    memmove(buf, buf + start, *len - start);
    *len -= start;
}

bool control_listen(const char *path, char *err, int errlen) {
    struct sockaddr_un addr = { .sun_family = AF_UNIX };
    if (strlen(path) >= sizeof(addr.sun_path)) {
        snprintf(err, errlen, "socket path too long");
        return false;
    }
    snprintf(addr.sun_path, sizeof(addr.sun_path), "%s", path);
    int fd = socket(AF_UNIX, SOCK_STREAM, 0);
    if (fd < 0) {
        snprintf(err, errlen, "socket: %s", strerror(errno));
        return false;
    }
    // refuse to steal the socket of another running instance, but clean up stale ones
    if (connect(fd, (struct sockaddr *)&addr, sizeof(addr)) == 0) {
        close(fd);
        snprintf(err, errlen, "another instance is already listening on %s", path);
        return false;
    }
    close(fd);
    unlink(path);
    fd = socket(AF_UNIX, SOCK_STREAM, 0);
    if (bind(fd, (struct sockaddr *)&addr, sizeof(addr)) != 0 || listen(fd, 4) != 0) {
        snprintf(err, errlen, "bind %s: %s", path, strerror(errno));
        close(fd);
        return false;
    }
    chmod(path, 0600);
    fcntl(fd, F_SETFL, fcntl(fd, F_GETFL) | O_NONBLOCK);
    listen_fd = fd;
    snprintf(sock_path, sizeof(sock_path), "%s", path);
    for (int i = 0; i < MAX_CLIENTS; i++) clients[i].fd = -1;
    return true;
}

bool control_add_script(const char *path, char *err, int errlen) {
    have_scripts = true;
    if (!strcmp(path, "-")) {
        stdin_on = true;
        fcntl(STDIN_FILENO, F_SETFL, fcntl(STDIN_FILENO, F_GETFL) | O_NONBLOCK);
        return true;
    }
    FILE *f = fopen(path, "r");
    if (!f) {
        snprintf(err, errlen, "cannot open script %s: %s", path, strerror(errno));
        return false;
    }
    char line[LINE_MAX_LEN];
    while (fgets(line, sizeof(line), f)) {
        line[strcspn(line, "\r\n")] = '\0';
        enqueue(CONTROL_STDOUT, line);
    }
    fclose(f);
    return true;
}

void control_poll(void) {
    if (listen_fd >= 0) {
        int fd;
        while ((fd = accept(listen_fd, NULL, NULL)) >= 0) {
            int slot = -1;
            for (int i = 0; i < MAX_CLIENTS; i++) if (clients[i].fd < 0) { slot = i; break; }
            if (slot < 0) {
                close(fd);
                continue;
            }
            fcntl(fd, F_SETFL, fcntl(fd, F_GETFL) | O_NONBLOCK);
            clients[slot] = (Client){ .fd = fd, .gen = next_gen++ };
        }
        for (int i = 0; i < MAX_CLIENTS; i++) {
            Client *c = &clients[i];
            if (c->fd < 0) continue;
            for (;;) {
                ssize_t n = read(c->fd, c->buf + c->len, sizeof(c->buf) - 1 - c->len);
                if (n > 0) {
                    c->len += (int)n;
                    split_lines((int)((c->gen << 4) | i), c->buf, &c->len);
                    if (c->len == (int)sizeof(c->buf) - 1) c->len = 0;   // overlong line: drop it
                    continue;
                }
                if (n == 0 || (errno != EAGAIN && errno != EWOULDBLOCK)) {
                    close(c->fd);
                    c->fd = -1;
                }
                break;
            }
        }
    }
    if (stdin_on && !stdin_eof) {
        for (;;) {
            ssize_t n = read(STDIN_FILENO, stdin_buf + stdin_len, sizeof(stdin_buf) - 1 - stdin_len);
            if (n > 0) {
                stdin_len += (int)n;
                split_lines(CONTROL_STDOUT, stdin_buf, &stdin_len);
                continue;
            }
            if (n == 0) {
                stdin_buf[stdin_len] = '\0';
                enqueue(CONTROL_STDOUT, stdin_buf);
                stdin_len = 0;
                stdin_eof = true;
            }
            break;
        }
    }
}

bool control_next(char *line, int len, int *client) {
    if (q_count == 0) return false;
    QItem it = queue[q_head];
    q_head = (q_head + 1) % MAX_QUEUE;
    q_count--;
    snprintf(line, len, "%s", it.line);
    *client = it.client;
    free(it.line);
    return true;
}

void control_reply(int client, const char *line) {
    if (client == CONTROL_STDOUT) {
        printf("%s\n", line);
        fflush(stdout);
        return;
    }
    Client *c = &clients[client & 0xF];
    if (c->fd < 0 || c->gen != (unsigned)client >> 4) return;   // client went away
    size_t len = strlen(line), off = 0;
    char nl = '\n';
    for (int pass = 0; pass < 2; pass++) {
        const char *data = pass ? &nl : line;
        size_t total = pass ? 1 : len;
        off = 0;
        int spins = 0;
        while (off < total) {
            ssize_t n = write(c->fd, data + off, total - off);
            if (n > 0) off += (size_t)n;
            else if (n < 0 && (errno == EAGAIN || errno == EWOULDBLOCK) && spins++ < 2000) usleep(1000);
            else return;
        }
    }
}

bool control_has_scripts(void) { return have_scripts; }

bool control_scripts_finished(void) {
    if (!have_scripts || (stdin_on && !stdin_eof)) return false;
    for (int i = 0; i < q_count; i++) {
        if (queue[(q_head + i) % MAX_QUEUE].client == CONTROL_STDOUT) return false;
    }
    return true;
}

void control_shutdown(void) {
    for (int i = 0; i < MAX_CLIENTS; i++) if (clients[i].fd >= 0) close(clients[i].fd);
    if (listen_fd >= 0) {
        close(listen_fd);
        unlink(sock_path);
        listen_fd = -1;
    }
    while (q_count > 0) {
        free(queue[q_head].line);
        q_head = (q_head + 1) % MAX_QUEUE;
        q_count--;
    }
}

/* ---------------------------------------------------------------- client mode */

static bool send_line(int fd, const char *cmd, bool *all_ok) {
    if (write(fd, cmd, strlen(cmd)) < 0 || write(fd, "\n", 1) < 0) return false;
    char buf[1 << 16];
    size_t len = 0;
    for (;;) {
        ssize_t n = read(fd, buf + len, 1);
        if (n <= 0) return false;
        if (buf[len] == '\n' || len == sizeof(buf) - 2) break;
        len++;
    }
    buf[len] = '\0';
    printf("%s\n", buf);
    fflush(stdout);
    if (!strstr(buf, "\"ok\":true")) *all_ok = false;
    return true;
}

int control_send(const char *path, int argc, char **argv) {
    struct sockaddr_un addr = { .sun_family = AF_UNIX };
    if (strlen(path) >= sizeof(addr.sun_path)) {
        fprintf(stderr, "electra-gui: socket path too long (max %zu bytes): %s\n", sizeof(addr.sun_path) - 1, path);
        return 2;
    }
    snprintf(addr.sun_path, sizeof(addr.sun_path), "%s", path);
    int fd = socket(AF_UNIX, SOCK_STREAM, 0);
    if (fd < 0 || connect(fd, (struct sockaddr *)&addr, sizeof(addr)) != 0) {
        fprintf(stderr, "electra-gui: cannot connect to %s (is the GUI running with --listen?)\n", path);
        if (fd >= 0) close(fd);
        return 2;
    }
    bool ok = true;
    if (argc > 0) {
        // join the arguments back into one command, quoting the ones with spaces
        char cmd[LINE_MAX_LEN] = "";
        size_t k = 0;
        for (int i = 0; i < argc && k < sizeof(cmd) - 4; i++) {
            bool quote = strpbrk(argv[i], " \t'") != NULL || !argv[i][0];
            k += snprintf(cmd + k, sizeof(cmd) - k, i ? " " : "");
            if (quote) {
                k += snprintf(cmd + k, sizeof(cmd) - k, "\"");
                for (const char *p = argv[i]; *p && k < sizeof(cmd) - 4; p++) {
                    if (*p == '"' || *p == '\\') cmd[k++] = '\\';
                    cmd[k++] = *p;
                }
                k += snprintf(cmd + k, sizeof(cmd) - k, "\"");
            } else {
                k += snprintf(cmd + k, sizeof(cmd) - k, "%s", argv[i]);
            }
        }
        if (!send_line(fd, cmd, &ok)) ok = false;
    } else {
        char line[LINE_MAX_LEN];
        while (fgets(line, sizeof(line), stdin)) {
            line[strcspn(line, "\r\n")] = '\0';
            const char *p = line;
            while (*p == ' ' || *p == '\t') p++;
            if (!*p || *p == '#') continue;
            if (!send_line(fd, p, &ok)) {
                ok = false;
                break;
            }
        }
    }
    close(fd);
    return ok ? 0 : 1;
}

/* serial_host.c — host end of an emulated serial line. See serial_host.h. */

#if defined(__NetBSD__)
#define _NETBSD_SOURCE 1
#endif

/* _XOPEN_SOURCE hides Darwin's BSD interfaces unless this is requested. */
#if defined(__APPLE__)
#define _DARWIN_C_SOURCE 1
#endif

#define _XOPEN_SOURCE 600   /* posix_openpt, grantpt, unlockpt, ptsname */
#define _DEFAULT_SOURCE     /* cfmakeraw */
/* On the BSDs, defining _XOPEN_SOURCE turns __BSD_VISIBLE off, hiding
 * cfmakeraw, B115200, INADDR_LOOPBACK and MSG_NOSIGNAL (see issue #203). */
#if defined(__FreeBSD__) || defined(__DragonFly__) || defined(__OpenBSD__) || defined(__NetBSD__)
#define __BSD_VISIBLE 1
#endif

#include "serial_host.h"
#include "notify.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#ifndef _WIN32
#include <errno.h>
#include <fcntl.h>
#include <termios.h>
#include <unistd.h>
#include <arpa/inet.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <sys/socket.h>
#ifndef MSG_NOSIGNAL
#define MSG_NOSIGNAL 0
#endif
#endif

void serial_host_clear(SerialHost *h) {
    memset(h, 0, sizeof(*h));
    h->pty_master = h->tcp_listen = h->tcp_client = -1;
}

bool serial_host_is_open(const SerialHost *h) {
    return h->pty_master >= 0 || h->tcp_listen >= 0;
}

bool serial_host_connected(const SerialHost *h) {
    return h->tcp ? h->tcp_client >= 0 : h->pty_master >= 0;
}

#ifndef _WIN32

static void close_fd(int *fd) {
    if (*fd >= 0) { close(*fd); *fd = -1; }
}

static bool open_pty(SerialHost *h, const char *link_path) {
    int fd = posix_openpt(O_RDWR | O_NOCTTY | O_NONBLOCK);
    if (fd < 0) {
        fprintf(stderr, "%s: posix_openpt: %s\n", h->name, strerror(errno));
        return false;
    }
    const char *slave = NULL;
    if (grantpt(fd) == 0 && unlockpt(fd) == 0) slave = ptsname(fd);
    if (!slave) {
        fprintf(stderr, "%s: cannot prepare the PTY: %s\n", h->name, strerror(errno));
        close(fd);
        return false;
    }
    snprintf(h->pty_slave, sizeof(h->pty_slave), "%s", slave);

    /* Line settings belong to the slave side. Open it once to make it raw
     * (no echo, no line editing, no CR/LF translation); the settings stay
     * after this descriptor closes, so the user's program inherits them. */
    int sfd = open(slave, O_RDWR | O_NOCTTY);
    if (sfd >= 0) {
        struct termios tio;
        if (tcgetattr(sfd, &tio) == 0) {
            cfmakeraw(&tio);
            tio.c_cflag |= CS8 | CREAD | CLOCAL;
            cfsetispeed(&tio, B115200);
            cfsetospeed(&tio, B115200);
            tcsetattr(sfd, TCSANOW, &tio);
        }
        close(sfd);
    }
    h->pty_master = fd;

    h->pty_link[0] = '\0';
    if (link_path && link_path[0]) {
        unlink(link_path);
        if (symlink(h->pty_slave, link_path) == 0)
            snprintf(h->pty_link, sizeof(h->pty_link), "%s", link_path);
        else
            fprintf(stderr, "%s: symlink(%s -> %s) failed: %s\n",
                    h->name, link_path, h->pty_slave, strerror(errno));
    }
    if (h->pty_link[0])
        notify_post("%s: PTY ready at %s (alias %s)", h->name, h->pty_slave, h->pty_link);
    else
        notify_post("%s: PTY ready at %s", h->name, h->pty_slave);
    return true;
}

static bool open_tcp(SerialHost *h, int port) {
    int fd = socket(AF_INET, SOCK_STREAM, 0);
    if (fd < 0) {
        fprintf(stderr, "%s: socket: %s\n", h->name, strerror(errno));
        return false;
    }
    int one = 1;
    setsockopt(fd, SOL_SOCKET, SO_REUSEADDR, &one, sizeof(one));
    struct sockaddr_in sa;
    memset(&sa, 0, sizeof(sa));
    sa.sin_family = AF_INET;
    sa.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    sa.sin_port = htons((unsigned short)port);
    if (bind(fd, (struct sockaddr *)&sa, sizeof(sa)) < 0 || listen(fd, 1) < 0) {
        fprintf(stderr, "%s: cannot listen on localhost:%d: %s\n",
                h->name, port, strerror(errno));
        close(fd);
        return false;
    }
    fcntl(fd, F_SETFL, fcntl(fd, F_GETFL, 0) | O_NONBLOCK);
    h->tcp_listen = fd;
    h->tcp_port = port;
    notify_post("%s: TCP listening on localhost:%d", h->name, port);
    return true;
}

static void drop_client(SerialHost *h) {
    close_fd(&h->tcp_client);
    notify_post("%s: TCP client disconnected", h->name);
}

static void accept_client(SerialHost *h) {
    if (h->tcp_listen < 0 || h->tcp_client >= 0) return;
    int fd = accept(h->tcp_listen, NULL, NULL);
    if (fd < 0) return;
    fcntl(fd, F_SETFL, fcntl(fd, F_GETFL, 0) | O_NONBLOCK);
    int one = 1;
    setsockopt(fd, IPPROTO_TCP, TCP_NODELAY, &one, sizeof(one));
    h->tcp_client = fd;
    notify_post("%s: TCP client connected", h->name);
}

#endif /* !_WIN32 */

bool serial_host_open(SerialHost *h, const char *name, const char *backend,
                      int tcp_port, const char *pty_link) {
    serial_host_clear(h);
    snprintf(h->name, sizeof(h->name), "%s", name ? name : "serial");
    h->tcp = backend && !strcmp(backend, "tcp");
#ifdef _WIN32
    (void)tcp_port; (void)pty_link;
    fprintf(stderr, "%s: host serial backends are not available on Windows\n", h->name);
    return false;
#else
    return h->tcp ? open_tcp(h, tcp_port) : open_pty(h, pty_link);
#endif
}

void serial_host_close(SerialHost *h) {
#ifndef _WIN32
    /* Remove the alias only while it still points at our slave. */
    if (h->pty_link[0]) {
        char target[64];
        ssize_t n = readlink(h->pty_link, target, sizeof(target) - 1);
        if (n > 0) {
            target[n] = '\0';
            if (!strcmp(target, h->pty_slave)) unlink(h->pty_link);
        }
    }
    close_fd(&h->pty_master);
    close_fd(&h->tcp_client);
    close_fd(&h->tcp_listen);
#endif
    bool tcp = h->tcp;
    char name[sizeof(h->name)];
    memcpy(name, h->name, sizeof(name));
    serial_host_clear(h);
    h->tcp = tcp;
    memcpy(h->name, name, sizeof(name));
}

size_t serial_host_read(SerialHost *h, u8 *buf, size_t cap) {
#ifdef _WIN32
    (void)h; (void)buf; (void)cap;
    return 0;
#else
    if (!cap) return 0;
    if (!h->tcp) {
        if (h->pty_master < 0) return 0;
        ssize_t n = read(h->pty_master, buf, cap);
        return n > 0 ? (size_t)n : 0;
    }
    accept_client(h);
    if (h->tcp_client < 0) return 0;
    ssize_t n = recv(h->tcp_client, buf, cap, 0);
    /* recv()==0 is the client's FIN. It may still read what we send, so
     * the connection stays until a send fails. */
    return n > 0 ? (size_t)n : 0;
#endif
}

size_t serial_host_write(SerialHost *h, const u8 *buf, size_t n) {
#ifdef _WIN32
    (void)h; (void)buf; (void)n;
    return 0;
#else
    if (!n) return 0;
    if (!h->tcp) {
        if (h->pty_master < 0) return 0;
        ssize_t w = write(h->pty_master, buf, n);
        return w > 0 ? (size_t)w : 0;
    }
    accept_client(h);
    if (h->tcp_client < 0) return 0;
    ssize_t w = send(h->tcp_client, buf, n, MSG_NOSIGNAL);
    if (w < 0) {
        if (errno != EAGAIN && errno != EWOULDBLOCK && errno != EINTR)
            drop_client(h);
        return 0;
    }
    return (size_t)w;
#endif
}

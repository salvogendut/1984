/* serial_host — the host end of an emulated serial line.
 *
 * A non-blocking byte pipe to the outside world, either a pseudo-terminal
 * (the host program opens /dev/pts/N, or a stable symlink to it) or a TCP
 * listener on localhost that accepts one client at a time. It carries no
 * card behaviour: the card keeps its own queues and moves bytes through
 * serial_host_read()/serial_host_write() from its per-frame poll.
 *
 * The USIfAC predates this module and keeps its own copy of the same
 * PTY/TCP code; the PICOTRON card uses this one.
 */
#pragma once

#include "types.h"
#include <stdbool.h>
#include <stddef.h>

typedef struct {
    char name[24];        /* prefix for notifications, e.g. "PICOTRON" */
    bool tcp;             /* false: PTY backend, true: TCP backend */

    int  pty_master;      /* -1 when closed */
    char pty_slave[64];   /* /dev/pts/N, shown in the overlay */
    char pty_link[512];   /* alias symlinked to pty_slave; "" when none */

    int  tcp_listen;      /* -1 when closed */
    int  tcp_client;      /* -1 when no client is connected */
    int  tcp_port;
} SerialHost;

/* Mark a SerialHost closed without touching any descriptor. */
void   serial_host_clear(SerialHost *h);

/* Open the host end. `backend` is "pty" or "tcp"; `tcp_port` is used only
 * by the TCP backend and `pty_link` (optional) only by the PTY backend.
 * Returns false, with the SerialHost left closed, when the host refuses. */
bool   serial_host_open (SerialHost *h, const char *name, const char *backend,
                         int tcp_port, const char *pty_link);
void   serial_host_close(SerialHost *h);
bool   serial_host_is_open(const SerialHost *h);

/* True when something can receive bytes now: always for the PTY (the
 * kernel buffers them), and only with a connected client for TCP. */
bool   serial_host_connected(const SerialHost *h);

/* Non-blocking. Accepts a waiting TCP client first. Returns the number of
 * bytes read into `buf`, 0 when nothing is waiting. */
size_t serial_host_read (SerialHost *h, u8 *buf, size_t cap);

/* Non-blocking. Returns how many bytes the host took; the caller keeps the
 * rest for a later call. A TCP client that has gone away is closed and the
 * listener waits for the next one. */
size_t serial_host_write(SerialHost *h, const u8 *buf, size_t n);

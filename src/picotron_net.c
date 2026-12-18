/* picotron_net.c — PerryNet v1 device of the emulated PICOTRON/232/W.
 * See picotron_net.h and docs/PICOTRON.md. */

#define _DEFAULT_SOURCE
#define _POSIX_C_SOURCE 200809L
#if defined(__APPLE__)
#define _DARWIN_C_SOURCE 1
#endif
#if defined(__FreeBSD__) || defined(__DragonFly__) || defined(__OpenBSD__) || defined(__NetBSD__)
#define __BSD_VISIBLE 1
#endif

#include "picotron_net.h"
#include "picotron.h"
#include "leds.h"

#include <SDL3/SDL.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#ifdef _WIN32

/* The card needs host PTYs and BSD sockets; picotron_init() refuses it on
 * Windows, so these are never called with a device. */
PicoNet *pnet_create(const char *ssid, bool autojoin, u32 now_ms) {
    (void)ssid; (void)autojoin; (void)now_ms;
    return NULL;
}
void pnet_destroy(PicoNet *n) { (void)n; }
void pnet_route(PicoNet *n, bool active) { (void)n; (void)active; }
void pnet_pump(PicoNet *n, struct Picotron *p) { (void)n; (void)p; }
void pnet_poll(PicoNet *n, struct Picotron *p) { (void)n; (void)p; }
bool pnet_online(const PicoNet *n) { (void)n; return false; }
const char *pnet_link_name(const PicoNet *n) { (void)n; return "off"; }

#else

#include <errno.h>
#include <fcntl.h>
#include <netdb.h>
#include <poll.h>
#include <unistd.h>
#include <arpa/inet.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <sys/socket.h>
#ifndef MSG_NOSIGNAL
#define MSG_NOSIGNAL 0
#endif

/* Limits the board announces in HELLO. */
#define PN_PAYLOAD    512u
#define PN_BODY       (PN_PAYLOAD + 8u)
#define PN_WIRE_MAX   (2u * PN_BODY + 2u)    /* every byte escaped, two ends */
#define PN_CHANNELS   8u
#define PN_LISTENERS  2u
#define PN_FEATURES   0x7Fu                  /* station, DNS, TCP, listen, UDP, UART, clock */
#define PN_NAME       "PerryNet Pico W"

#define CH_RX         2048u                  /* per TCP channel, as on the board */
#define UDP_MAX       256u                   /* one datagram per UDP channel */
#define PUSH_CHUNK    32u                    /* TCP_DATA size in push mode */
#define PUSH_MS       120u                   /* push cadence per channel */
#define RECV_DEFAULT  32u
#define RECV_MAX      511u                   /* largest TCP_RECV that fits an ACK */
#define OPEN_MS       15000u                 /* DNS/TCP_OPEN gives up after this */
#define JOIN_MS       2000u                  /* simulated association + DHCP */
#define UART_APPLY_MS 100u
#define UART_WAIT_MS  5000u

enum {
    OP_ACK = 0x80, OP_EVENT = 0x81, OP_TCP_DATA = 0x82, OP_UDP_DATA = 0x83,
};
enum {
    EV_READY = 0x01, EV_WIFI_UP = 0x02, EV_WIFI_DOWN = 0x03,
    EV_TCP_ACCEPT = 0x10, EV_TCP_CLOSED = 0x11, EV_TCP_ERROR = 0x12,
};
enum {
    ST_OK, ST_BAD_FRAME, ST_BAD_OPCODE, ST_BAD_LENGTH, ST_BAD_CHANNEL, ST_NO_SLOT,
    ST_WIFI_DOWN, ST_CONNECT_FAILED, ST_IO_ERROR, ST_UNSUPPORTED, ST_BUSY,
    ST_BAD_ARGUMENT,
};

typedef enum { LINK_OFF, LINK_JOINING, LINK_UP } Link;

typedef struct {
    u8   type;                 /* 0 free, 1 TCP, 2 UDP */
    int  fd;
    bool pull;                 /* TCP: host pulls with TCP_RECV */
    bool closed;               /* TCP: peer finished or socket failed */
    bool error;                /* TCP: TCP_ERROR still to report */
    bool opening;              /* TCP: TCP_OPEN still pending */
    bool accepted;             /* TCP: TCP_ACCEPT still to report */
    bool datagram;             /* UDP: a datagram waits in rx */
    u8   listener;
    u8   peer[4];
    u16  peer_port;
    u16  udp_len;
    u32  next_push;
    u32  head, tail;
    u8   rx[CH_RX];
} Channel;

/* Name lookups run on a worker thread so a slow resolver cannot stall the
 * emulation. The job is shared until both sides let go of it. */
typedef struct {
    SDL_AtomicInt refs;
    SDL_AtomicInt done;
    bool ok;
    u8   ip[4];
    char host[256];
} Lookup;

struct PicoNet {
    u32  now;

    /* Settings: the working copy and what SETTINGS_SAVE stored. */
    char ssid[33], pass[65];
    char saved_ssid[33], saved_pass[65];
    bool autojoin;
    u32  uart_baud;

    /* Simulated Wi-Fi link. */
    Link link;
    u32  join_due;
    bool was_up, up_event, down_event;
    u32  attempts, ups, downs, attempt_at, up_at, down_at;

    /* Stream to the CPC. */
    bool active, ready;
    u8   body[PN_BODY];
    u32  length;
    bool escaped, discard;
    bool uart_pending, uart_recovery;
    u32  uart_due, uart_confirm;

    Channel ch[PN_CHANNELS];
    int  listener[PN_LISTENERS];

    /* The one DNS_RESOLVE or TCP_OPEN in progress. */
    struct {
        bool busy, done, tcp, connecting;
        u8   seq, channel, flags, status;
        int  slot;
        u16  port;
        u32  since;
        u8   result[7];
        u32  length;
        Lookup *lookup;
    } pending;
};

/* ------------------------------------------------------------------ */
/* Little-endian fields and the frame check                            */

static u16 get16(const u8 *b) { return (u16)(b[0] | b[1] << 8); }
static u32 get32(const u8 *b) {
    return (u32)b[0] | (u32)b[1] << 8 | (u32)b[2] << 16 | (u32)b[3] << 24;
}
static void put16(u8 *b, u16 v) { b[0] = (u8)v; b[1] = (u8)(v >> 8); }
static void put32(u8 *b, u32 v) {
    for (int i = 0; i < 4; i++) b[i] = (u8)(v >> (8 * i));
}

/* CRC-16/CCITT-FALSE: polynomial 0x1021, initial value 0xFFFF. */
static u16 crc16(const u8 *b, size_t n) {
    u16 crc = 0xFFFF;
    while (n--) {
        crc ^= (u16)(*b++ << 8);
        for (int i = 0; i < 8; i++)
            crc = (u16)((crc & 0x8000) ? (crc << 1) ^ 0x1021 : crc << 1);
    }
    return crc;
}

/* ------------------------------------------------------------------ */
/* Frames to the CPC                                                   */

static bool out_ready(const PicoNet *n, const Picotron *p) {
    return n->active && picotron_rx_free(p) >= PN_WIRE_MAX;
}

static bool send_frame(PicoNet *n, Picotron *p, u8 op, u8 seq, u8 channel,
                       const u8 *payload, u32 len) {
    if (!n->active || len > PN_PAYLOAD) return false;
    u8 raw[PN_BODY], wire[PN_WIRE_MAX];
    raw[0] = 1; raw[1] = op; raw[2] = seq; raw[3] = channel;
    put16(raw + 4, (u16)len);
    if (len) memcpy(raw + 6, payload, len);
    put16(raw + 6 + len, crc16(raw, len + 6));
    u32 w = 0;
    wire[w++] = 0xC0;
    for (u32 i = 0; i < len + 8; i++) {
        if (raw[i] == 0xC0)      { wire[w++] = 0xDB; wire[w++] = 0xDC; }
        else if (raw[i] == 0xDB) { wire[w++] = 0xDB; wire[w++] = 0xDD; }
        else                     wire[w++] = raw[i];
    }
    wire[w++] = 0xC0;
    if (picotron_rx_free(p) < w) return false;
    picotron_rx_put(p, wire, w);
    leds_ping(LED_PICOTRON_WIFI);
    return true;
}

static bool ack(PicoNet *n, Picotron *p, u8 seq, u8 channel, u8 status,
                const u8 *data, u32 len) {
    u8 out[PN_PAYLOAD];
    if (len >= PN_PAYLOAD) { status = ST_BAD_LENGTH; len = 0; }
    out[0] = status;
    if (len) memcpy(out + 1, data, len);
    return send_frame(n, p, OP_ACK, seq, channel, out, len + 1);
}

static bool event(PicoNet *n, Picotron *p, u8 channel, u8 ev, const u8 *data, u32 len) {
    u8 out[PN_PAYLOAD];
    if (len >= PN_PAYLOAD) return false;
    out[0] = ev;
    if (len) memcpy(out + 1, data, len);
    return send_frame(n, p, OP_EVENT, 0, channel, out, len + 1);
}

/* ------------------------------------------------------------------ */
/* Simulated Wi-Fi                                                     */

/* The emulated network is the host's loopback: TCP listeners accept on
 * 127.0.0.1, so that is the address the board reports. */
static const u8 NET_IP[4]   = { 127, 0, 0, 1 };
static const u8 NET_MASK[4] = { 255, 0, 0, 0 };
static const u8 NET_MAC[6]  = { 0x02, 0x19, 0x84, 0x23, 0x2D, 0x57 };
static const u8 NET_BSSID[6] = { 0x02, 0x19, 0x84, 0x00, 0x00, 0x01 };
#define NET_RSSI (-48)

bool pnet_online(const PicoNet *n) { return n && n->link == LINK_UP; }

const char *pnet_link_name(const PicoNet *n) {
    if (!n) return "off";
    return n->link == LINK_UP ? "up" : n->link == LINK_JOINING ? "joining" : "off";
}

/* Arduino-style status codes, as the board reports them. */
static u8 wifi_state(const PicoNet *n) {
    return n->link == LINK_UP ? 3 : n->link == LINK_JOINING ? 0 : 6;
}

static void wifi_status(const PicoNet *n, u8 out[28]) {
    memset(out, 0, 28);
    out[0] = wifi_state(n);
    out[1] = n->link == LINK_UP;
    if (n->link == LINK_OFF) return;
    memcpy(out + 22, NET_MAC, 6);
    if (n->link != LINK_UP) return;
    put32(out + 2, (u32)NET_RSSI);
    memcpy(out + 6, NET_IP, 4);
    memcpy(out + 10, NET_IP, 4);
    memcpy(out + 14, NET_MASK, 4);
    memcpy(out + 18, NET_IP, 4);
}

static void wifi_diag(const PicoNet *n, u8 out[77]) {
    u8 net[28];
    wifi_status(n, net);
    memset(out, 0, 77);
    out[0] = net[0];
    out[1] = net[1];
    out[2] = n->link != LINK_OFF;              /* station mode while the radio runs */
    memcpy(out + 6, net + 2, 26);              /* RSSI, addresses, MAC */
    if (n->link == LINK_UP) memcpy(out + 32, NET_BSSID, 6);
    put32(out + 40, n->attempts);
    put32(out + 44, n->ups);
    put32(out + 48, n->downs);
    put32(out + 52, n->ups);                   /* got-IP events */
    put32(out + 60, n->now - n->attempt_at);
    put32(out + 64, n->ups ? n->now - n->up_at : 0);
    put32(out + 68, n->downs ? n->now - n->down_at : 0);
    put32(out + 72, n->ups ? n->now - n->up_at : 0);
}

static u8 wifi_join(PicoNet *n) {
    if (!n->ssid[0]) return ST_BAD_ARGUMENT;
    n->attempts++;
    n->attempt_at = n->now;
    /* Joining restarts the radio, so a connected board drops first. */
    n->link = LINK_JOINING;
    n->join_due = n->now + JOIN_MS;
    return ST_OK;
}

/* ------------------------------------------------------------------ */
/* Sockets                                                             */

static void set_nonblocking(int fd) {
    fcntl(fd, F_SETFL, fcntl(fd, F_GETFL, 0) | O_NONBLOCK);
}
static void close_fd(int *fd) {
    if (*fd >= 0) { close(*fd); *fd = -1; }
}

static void lookup_release(Lookup *l) {
    if (l && SDL_AtomicDecRef(&l->refs)) free(l);
}

static void close_channel(Channel *c) {
    close_fd(&c->fd);
    memset(c, 0, sizeof(*c));
    c->fd = -1;
}

static int free_slot(const PicoNet *n) {
    for (unsigned i = 0; i < PN_CHANNELS; i++)
        if (!n->ch[i].type) return (int)i;
    return -1;
}

static Channel *get_channel(PicoNet *n, u8 id, u8 type) {
    return id && id <= PN_CHANNELS && n->ch[id - 1].type == type ? &n->ch[id - 1] : NULL;
}

static void cancel_pending(PicoNet *n) {
    lookup_release(n->pending.lookup);
    n->pending.lookup = NULL;
    n->pending.busy = n->pending.done = n->pending.connecting = false;
}

static void close_objects(PicoNet *n) {
    cancel_pending(n);
    for (unsigned i = 0; i < PN_CHANNELS; i++) close_channel(&n->ch[i]);
    for (unsigned i = 0; i < PN_LISTENERS; i++) close_fd(&n->listener[i]);
}

static void pending_fail(PicoNet *n, u8 status) {
    if (n->pending.tcp && n->pending.slot >= 0) close_channel(&n->ch[n->pending.slot]);
    lookup_release(n->pending.lookup);
    n->pending.lookup = NULL;
    n->pending.connecting = false;
    n->pending.status = status;
    n->pending.length = 0;
    n->pending.done = true;
}

/* Wi-Fi went down: every socket goes with it, and a command still waiting
 * is answered WIFI_DOWN. */
static void network_closing(PicoNet *n) {
    bool waiting = n->pending.busy;
    u8 seq = n->pending.seq, channel = n->pending.channel;
    close_objects(n);
    if (waiting) {
        n->pending.busy = n->pending.done = true;
        n->pending.tcp = false;
        n->pending.seq = seq;
        n->pending.channel = channel;
        n->pending.status = ST_WIFI_DOWN;
        n->pending.length = 0;
    }
}

static int lookup_thread(void *arg) {
    Lookup *l = arg;
    struct addrinfo hints, *res = NULL;
    memset(&hints, 0, sizeof(hints));
    hints.ai_family = AF_INET;
    hints.ai_socktype = SOCK_STREAM;
    if (getaddrinfo(l->host, NULL, &hints, &res) == 0 && res) {
        const struct sockaddr_in *sa = (const struct sockaddr_in *)res->ai_addr;
        memcpy(l->ip, &sa->sin_addr, 4);
        l->ok = true;
    }
    if (res) freeaddrinfo(res);
    SDL_SetAtomicInt(&l->done, 1);
    lookup_release(l);
    return 0;
}

static void connected(PicoNet *n) {
    Channel *c = &n->ch[n->pending.slot];
    struct sockaddr_in local;
    socklen_t len = sizeof(local);
    memset(&local, 0, sizeof(local));
    getsockname(c->fd, (struct sockaddr *)&local, &len);
    c->opening = false;
    n->pending.result[0] = (u8)(n->pending.slot + 1);
    memcpy(n->pending.result + 1, &local.sin_addr, 4);
    put16(n->pending.result + 5, ntohs(local.sin_port));
    n->pending.status = ST_OK;
    n->pending.length = 7;
    n->pending.done = true;
    n->pending.connecting = false;
}

static void resolved(PicoNet *n, bool ok, const u8 ip[4]) {
    if (!ok) { pending_fail(n, ST_CONNECT_FAILED); return; }
    if (!n->pending.tcp) {
        memcpy(n->pending.result, ip, 4);
        n->pending.length = 4;
        n->pending.status = ST_OK;
        n->pending.done = true;
        return;
    }
    Channel *c = &n->ch[n->pending.slot];
    c->fd = socket(AF_INET, SOCK_STREAM, 0);
    if (c->fd < 0) { pending_fail(n, ST_NO_SLOT); return; }
    set_nonblocking(c->fd);
    c->pull = (n->pending.flags & 2) != 0;
    c->next_push = n->now + PUSH_MS;
    if (n->pending.flags & 1) {
        int one = 1;
        setsockopt(c->fd, IPPROTO_TCP, TCP_NODELAY, &one, sizeof(one));
    }
    struct sockaddr_in sa;
    memset(&sa, 0, sizeof(sa));
    sa.sin_family = AF_INET;
    sa.sin_port = htons(n->pending.port);
    memcpy(&sa.sin_addr, ip, 4);
    if (connect(c->fd, (struct sockaddr *)&sa, sizeof(sa)) == 0) connected(n);
    else if (errno == EINPROGRESS) n->pending.connecting = true;
    else pending_fail(n, ST_CONNECT_FAILED);
}

static void start_lookup(PicoNet *n, const char *host) {
    u8 ip[4];
    struct in_addr a;
    if (inet_pton(AF_INET, host, &a) == 1) {
        memcpy(ip, &a, 4);
        resolved(n, true, ip);
        return;
    }
    Lookup *l = calloc(1, sizeof(*l));
    if (!l) { pending_fail(n, ST_CONNECT_FAILED); return; }
    snprintf(l->host, sizeof(l->host), "%s", host);
    SDL_SetAtomicInt(&l->refs, 2);
    SDL_Thread *t = SDL_CreateThread(lookup_thread, "picotron-dns", l);
    if (!t) {
        free(l);
        pending_fail(n, ST_CONNECT_FAILED);
        return;
    }
    SDL_DetachThread(t);
    n->pending.lookup = l;
}

/* Pull what the socket has into the channel, up to its free space. */
static void tcp_fill(Channel *c) {
    while (c->fd >= 0 && !c->closed) {
        u32 used = c->head - c->tail;
        if (used >= CH_RX) return;
        u32 start = c->head & (CH_RX - 1);
        u32 room = CH_RX - used;
        if (room > CH_RX - start) room = CH_RX - start;
        ssize_t r = recv(c->fd, c->rx + start, room, 0);
        if (r > 0) { c->head += (u32)r; leds_ping(LED_PICOTRON_WIFI); continue; }
        if (r == 0) { c->closed = true; return; }
        if (errno == EINTR) continue;
        if (errno == EAGAIN || errno == EWOULDBLOCK) return;
        close_fd(&c->fd);
        c->closed = c->error = true;
        return;
    }
}

static int open_socket(int type, bool loopback, u16 port) {
    int fd = socket(AF_INET, type, 0);
    if (fd < 0) return -1;
    int one = 1;
    setsockopt(fd, SOL_SOCKET, SO_REUSEADDR, &one, sizeof(one));
    struct sockaddr_in sa;
    memset(&sa, 0, sizeof(sa));
    sa.sin_family = AF_INET;
    sa.sin_addr.s_addr = htonl(loopback ? INADDR_LOOPBACK : INADDR_ANY);
    sa.sin_port = htons(port);
    if (bind(fd, (struct sockaddr *)&sa, sizeof(sa)) < 0 ||
            (type == SOCK_STREAM && listen(fd, 4) < 0)) {
        close(fd);
        return -1;
    }
    set_nonblocking(fd);
    return fd;
}

static u32 peek(const Channel *c, u8 *out, u32 max) {
    u32 n = c->head - c->tail;
    if (n > max) n = max;
    for (u32 i = 0; i < n; i++) out[i] = c->rx[(c->tail + i) & (CH_RX - 1)];
    return n;
}

/* ------------------------------------------------------------------ */
/* Commands                                                            */

static void settings_reload(PicoNet *n) {
    memcpy(n->ssid, n->saved_ssid, sizeof(n->ssid));
    memcpy(n->pass, n->saved_pass, sizeof(n->pass));
}

/* Power-up and RESET_DEVICE: radio off, then join the saved network
 * unless auto-join is off. */
static void net_start(PicoNet *n) {
    n->link = LINK_OFF;
    n->was_up = n->up_event = n->down_event = false;
    if (n->autojoin && n->ssid[0]) (void)wifi_join(n);
}

static void net_reset(PicoNet *n) {
    close_objects(n);
    n->up_event = pnet_online(n);
    n->down_event = false;
}

static bool uart_rate(u32 baud) {
    static const u32 rates[] = { 300, 600, 1200, 2400, 4800, 9600, 19200, 38400, 57600, 115200 };
    for (size_t i = 0; i < sizeof(rates) / sizeof(rates[0]); i++)
        if (baud == rates[i]) return true;
    return false;
}

/* DNS_RESOLVE (0x20) and TCP_OPEN (0x30): answered when the work is done. */
static u8 begin_open(PicoNet *n, u8 op, u8 seq, u8 channel, const u8 *pl, u32 len) {
    if (!pnet_online(n)) return ST_WIFI_DOWN;
    if (n->pending.busy) return ST_BUSY;
    bool tcp = op == 0x30;
    const u8 *host = pl;
    u32 size = len;
    if (tcp) {
        if (len < 4 || len != 4u + pl[0]) return ST_BAD_LENGTH;
        size = pl[0];
        host = pl + 1;
    }
    if (!size || size > 253) return ST_BAD_LENGTH;
    if (memchr(host, 0, size)) return ST_BAD_ARGUMENT;
    int slot = tcp ? free_slot(n) : -1;
    if (tcp && slot < 0) return ST_NO_SLOT;
    u16 port = tcp ? get16(host + size) : 0;
    u8 flags = tcp ? host[size + 2] : 0;
    if (tcp && (!port || (flags & ~3u))) return ST_BAD_ARGUMENT;

    cancel_pending(n);
    memset(&n->pending, 0, sizeof(n->pending));
    n->pending.busy = true;
    n->pending.tcp = tcp;
    n->pending.seq = seq;
    n->pending.channel = channel;
    n->pending.slot = slot;
    n->pending.port = port;
    n->pending.flags = flags;
    n->pending.since = n->now;
    if (tcp) {
        close_channel(&n->ch[slot]);
        n->ch[slot].type = 1;
        n->ch[slot].opening = true;
    }
    char name[254];
    memcpy(name, host, size);
    name[size] = '\0';
    start_lookup(n, name);
    return 0xFF;   /* no ACK yet */
}

static u8 tcp_listen(PicoNet *n, const u8 *pl, u32 len, u8 *out, u32 *out_len) {
    if (!pnet_online(n)) return ST_WIFI_DOWN;
    if (len != 2) return ST_BAD_LENGTH;
    u16 port = get16(pl);
    if (!port) return ST_BAD_ARGUMENT;
    unsigned slot = 0;
    while (slot < PN_LISTENERS && n->listener[slot] >= 0) slot++;
    if (slot == PN_LISTENERS) return ST_NO_SLOT;
    int fd = open_socket(SOCK_STREAM, true, port);
    if (fd < 0) return ST_IO_ERROR;
    n->listener[slot] = fd;
    out[0] = (u8)(0x80 + slot);
    put16(out + 1, port);
    *out_len = 3;
    return ST_OK;
}

static u8 udp_open(PicoNet *n, const u8 *pl, u32 len, u8 *out, u32 *out_len) {
    if (!pnet_online(n)) return ST_WIFI_DOWN;
    if (len != 2) return ST_BAD_LENGTH;
    int slot = free_slot(n);
    if (slot < 0) return ST_NO_SLOT;
    int fd = open_socket(SOCK_DGRAM, false, get16(pl));
    if (fd < 0) return ST_IO_ERROR;
    struct sockaddr_in local;
    socklen_t sl = sizeof(local);
    memset(&local, 0, sizeof(local));
    getsockname(fd, (struct sockaddr *)&local, &sl);
    Channel *c = &n->ch[slot];
    close_channel(c);
    c->type = 2;
    c->fd = fd;
    out[0] = (u8)(slot + 1);
    put16(out + 1, ntohs(local.sin_port));
    *out_len = 3;
    return ST_OK;
}

static void dispatch(PicoNet *n, Picotron *p, u8 op, u8 seq, u8 channel,
                     const u8 *pl, u32 len) {
    u8 out[PN_PAYLOAD];
    u32 out_len = 0;
    u8 status = ST_OK;
    Channel *c;

    switch (op) {
    case 0x70:                                    /* PING */
        ack(n, p, seq, channel, ST_OK, pl, len);
        return;
    case 0x01:                                    /* HELLO */
        out[0] = 1; out[1] = 0;                   /* firmware 1.0 */
        put16(out + 2, PN_PAYLOAD);
        out[4] = PN_CHANNELS;
        out[5] = PN_LISTENERS;
        put32(out + 6, PN_FEATURES);
        memcpy(out + 10, PN_NAME, sizeof(PN_NAME));
        ack(n, p, seq, channel, ST_OK, out, 10 + sizeof(PN_NAME));
        return;
    case 0x02:                                    /* RESET_DEVICE */
        ack(n, p, seq, channel, ST_OK, NULL, 0);
        net_reset(n);
        settings_reload(n);
        n->uart_baud = 9600;
        n->uart_pending = n->uart_recovery = false;
        n->ready = true;
        net_start(n);
        return;
    case 0x10:                                    /* WIFI_GET */
        out[0] = (u8)strlen(n->ssid);
        out[1] = n->pass[0] != '\0';
        memcpy(out + 2, n->ssid, out[0]);
        out_len = out[0] + 2u;
        break;
    case 0x11:                                    /* WIFI_SET */
        if (len < 2 || pl[0] > 32 || pl[1] > 64 || len != 2u + pl[0] + pl[1]) {
            status = ST_BAD_LENGTH;
            break;
        }
        if (memchr(pl + 2, 0, len - 2)) { status = ST_BAD_ARGUMENT; break; }
        memset(n->ssid, 0, sizeof(n->ssid));
        memset(n->pass, 0, sizeof(n->pass));
        memcpy(n->ssid, pl + 2, pl[0]);
        memcpy(n->pass, pl + 2 + pl[0], pl[1]);
        break;
    case 0x12:                                    /* WIFI_CONNECT */
        status = wifi_join(n);
        break;
    case 0x13:                                    /* WIFI_DISCONNECT */
        n->link = LINK_OFF;
        break;
    case 0x14:                                    /* WIFI_STATUS */
        wifi_status(n, out);
        out_len = 28;
        break;
    case 0x15:                                    /* SETTINGS_SAVE */
        memcpy(n->saved_ssid, n->ssid, sizeof(n->ssid));
        memcpy(n->saved_pass, n->pass, sizeof(n->pass));
        break;
    case 0x16:                                    /* WIFI_DIAG */
        wifi_diag(n, out);
        out_len = 77;
        break;
    case 0x50:                                    /* UART_GET */
        put32(out, n->uart_baud);
        out[4] = 0;
        out_len = 5;
        break;
    case 0x51: {                                  /* UART_SET */
        if (len != 5) { status = ST_BAD_LENGTH; break; }
        u32 baud = get32(pl);
        u8 flags = pl[4];
        if (!uart_rate(baud) || (flags & ~3u)) { status = ST_BAD_ARGUMENT; break; }
        if (flags & 1) { status = ST_UNSUPPORTED; break; }
        ack(n, p, seq, channel, ST_OK, NULL, 0);
        /* The link to the CPC is the bus, so the speed is only a setting;
         * an unsaved change still falls back to 9600 after five seconds
         * without a valid frame, with a new READY. */
        n->uart_baud = baud;
        n->uart_pending = true;
        n->uart_due = n->now + UART_APPLY_MS;
        n->uart_recovery = !(flags & 2) && baud != 9600;
        return;
    }
    case 0x20: case 0x30:                         /* DNS_RESOLVE, TCP_OPEN */
        status = begin_open(n, op, seq, channel, pl, len);
        if (status == 0xFF) return;
        break;
    case 0x31: case 0x32: case 0x35:              /* TCP_CLOSE, TCP_SEND, TCP_RECV */
        c = get_channel(n, channel, 1);
        if (!c || c->opening || c->accepted) { status = ST_BAD_CHANNEL; break; }
        if (op == 0x31) {
            close_channel(c);
        } else if (op == 0x32) {
            u32 written = 0;
            if (c->fd >= 0 && !c->closed && len) {
                ssize_t w = send(c->fd, pl, len, MSG_NOSIGNAL);
                if (w > 0) { written = (u32)w; leds_ping(LED_PICOTRON_WIFI); }
            }
            status = written == len ? ST_OK : ST_IO_ERROR;
            put16(out, (u16)written);
            out_len = 2;
        } else {
            if (len != 0 && len != 2) { status = ST_BAD_LENGTH; break; }
            u32 max = len ? get16(pl) : RECV_DEFAULT;
            if (max > RECV_MAX) max = RECV_MAX;
            tcp_fill(c);
            out_len = peek(c, out, max);
            if (ack(n, p, seq, channel, ST_OK, out, out_len)) c->tail += out_len;
            return;
        }
        break;
    case 0x33:                                    /* TCP_LISTEN */
        status = tcp_listen(n, pl, len, out, &out_len);
        break;
    case 0x34:                                    /* TCP_LISTEN_CLOSE */
        if (channel < 0x80 || channel >= 0x80 + PN_LISTENERS || n->listener[channel - 0x80] < 0)
            status = ST_BAD_CHANNEL;
        else
            close_fd(&n->listener[channel - 0x80]);
        break;
    case 0x40:                                    /* UDP_OPEN */
        status = udp_open(n, pl, len, out, &out_len);
        break;
    case 0x41: case 0x42:                         /* UDP_CLOSE, UDP_SEND */
        c = get_channel(n, channel, 2);
        if (!c) { status = ST_BAD_CHANNEL; break; }
        if (op == 0x41) {
            close_channel(c);
        } else {
            if (len < 6) { status = ST_BAD_LENGTH; break; }
            u16 port = get16(pl + 4);
            if (!port) { status = ST_BAD_ARGUMENT; break; }
            struct sockaddr_in sa;
            memset(&sa, 0, sizeof(sa));
            sa.sin_family = AF_INET;
            sa.sin_port = htons(port);
            memcpy(&sa.sin_addr, pl, 4);
            ssize_t w = sendto(c->fd, pl + 6, len - 6, MSG_NOSIGNAL,
                               (struct sockaddr *)&sa, sizeof(sa));
            status = w == (ssize_t)(len - 6) ? ST_OK : ST_IO_ERROR;
            if (status == ST_OK) leds_ping(LED_PICOTRON_WIFI);
            put16(out, status == ST_OK ? (u16)(len - 6) : 0);
            out_len = 2;
        }
        break;
    case 0x60: {                                  /* TIME_GET */
        /* The board's clock is valid once it has been online (SNTP). */
        bool valid = n->ups > 0;
        out[0] = valid;
        put32(out + 1, valid ? (u32)time(NULL) : 0);
        put32(out + 5, n->now);
        out_len = 9;
        break;
    }
    default:
        status = ST_BAD_OPCODE;
        break;
    }
    ack(n, p, seq, channel, status, out, out_len);
}

/* One complete SLIP frame body is in n->body. */
static void frame(PicoNet *n, Picotron *p) {
    if (n->length < 8) { ack(n, p, 0, 0, ST_BAD_FRAME, NULL, 0); return; }
    u32 len = get16(n->body + 4);
    if (len > PN_PAYLOAD || n->length != len + 8) {
        ack(n, p, n->body[2], n->body[3], ST_BAD_LENGTH, NULL, 0);
        return;
    }
    if (n->body[0] != 1 || crc16(n->body, len + 6) != get16(n->body + len + 6)) {
        ack(n, p, n->body[2], n->body[3], ST_BAD_FRAME, NULL, 0);
        return;
    }
    /* A valid frame at the new UART speed confirms the change. */
    if (n->uart_recovery && !n->uart_pending) n->uart_recovery = false;
    dispatch(n, p, n->body[1], n->body[2], n->body[3], n->body + 6, len);
}

/* ------------------------------------------------------------------ */
/* Link events, pending replies and socket traffic                     */

static void emit_link_events(PicoNet *n, Picotron *p) {
    if (n->ready && out_ready(n, p)) n->ready = !event(n, p, 0, EV_READY, NULL, 0);
    if (n->down_event && out_ready(n, p) && event(n, p, 0, EV_WIFI_DOWN, NULL, 0))
        n->down_event = false;
    if (n->up_event && out_ready(n, p)) {
        u8 st[28];
        wifi_status(n, st);
        memmove(st + 1, st + 2, 26);             /* status code, then RSSI..MAC */
        if (event(n, p, 0, EV_WIFI_UP, st, 27)) n->up_event = false;
    }
}

static void advance_link(PicoNet *n) {
    if (n->link == LINK_JOINING && (int32_t)(n->now - n->join_due) >= 0) n->link = LINK_UP;
    bool up = n->link == LINK_UP;
    if (up == n->was_up) return;
    if (up) {
        n->ups++;
        n->up_at = n->now;
        n->up_event = true;
    } else {
        n->downs++;
        n->down_at = n->now;
        n->down_event = true;
        n->up_event = false;
        network_closing(n);
    }
    n->was_up = up;
}

static void poll_pending(PicoNet *n) {
    if (!n->pending.busy || n->pending.done) return;
    Lookup *l = n->pending.lookup;
    if (l && SDL_GetAtomicInt(&l->done)) {
        bool ok = l->ok;
        u8 ip[4];
        memcpy(ip, l->ip, 4);
        lookup_release(l);
        n->pending.lookup = NULL;
        resolved(n, ok, ip);
    }
    if (n->pending.connecting) {
        Channel *c = &n->ch[n->pending.slot];
        struct pollfd pfd = { .fd = c->fd, .events = POLLOUT };
        if (poll(&pfd, 1, 0) > 0) {
            int err = 0;
            socklen_t el = sizeof(err);
            if (getsockopt(c->fd, SOL_SOCKET, SO_ERROR, &err, &el) == 0 && !err)
                connected(n);
            else
                pending_fail(n, ST_CONNECT_FAILED);
        }
    }
    if (n->pending.busy && !n->pending.done && n->now - n->pending.since > OPEN_MS)
        pending_fail(n, ST_CONNECT_FAILED);
}

static void poll_listeners(PicoNet *n) {
    for (unsigned i = 0; i < PN_LISTENERS; i++) {
        if (n->listener[i] < 0) continue;
        for (;;) {
            struct sockaddr_in peer;
            socklen_t pl = sizeof(peer);
            int fd = accept(n->listener[i], (struct sockaddr *)&peer, &pl);
            if (fd < 0) break;
            int slot = free_slot(n);
            if (slot < 0 || !n->active) { close(fd); continue; }
            set_nonblocking(fd);
            int one = 1;
            setsockopt(fd, IPPROTO_TCP, TCP_NODELAY, &one, sizeof(one));
            Channel *c = &n->ch[slot];
            close_channel(c);
            c->type = 1;
            c->fd = fd;
            c->accepted = true;
            c->listener = (u8)(0x80 + i);
            memcpy(c->peer, &peer.sin_addr, 4);
            c->peer_port = ntohs(peer.sin_port);
            c->next_push = n->now + PUSH_MS;
            leds_ping(LED_PICOTRON_WIFI);
        }
    }
}

static void poll_udp(Channel *c) {
    if (c->datagram || c->fd < 0) return;
    struct sockaddr_in from;
    socklen_t fl = sizeof(from);
    ssize_t r = recvfrom(c->fd, c->rx, UDP_MAX, 0, (struct sockaddr *)&from, &fl);
    if (r < 0) return;
    leds_ping(LED_PICOTRON_WIFI);
    c->udp_len = (u16)r;
    memcpy(c->peer, &from.sin_addr, 4);
    c->peer_port = ntohs(from.sin_port);
    c->datagram = true;
}

/* Channel events and data, one frame per channel per pass, as on the board. */
static void emit_channels(PicoNet *n, Picotron *p) {
    u8 out[PN_PAYLOAD];
    for (unsigned i = 0; i < PN_CHANNELS && out_ready(n, p); i++) {
        Channel *c = &n->ch[i];
        u8 id = (u8)(i + 1);
        if (c->type == 1 && !c->opening) {
            if (c->accepted) {
                out[0] = c->listener;
                memcpy(out + 1, c->peer, 4);
                put16(out + 5, c->peer_port);
                if (event(n, p, id, EV_TCP_ACCEPT, out, 7)) c->accepted = false;
                continue;
            }
            if (c->error) {
                out[0] = ST_IO_ERROR;
                if (event(n, p, id, EV_TCP_ERROR, out, 1)) c->error = false;
                continue;
            }
            if (!c->pull && c->head != c->tail && (int32_t)(n->now - c->next_push) >= 0) {
                u32 len = peek(c, out, PUSH_CHUNK);
                if (send_frame(n, p, OP_TCP_DATA, 0, id, out, len)) {
                    c->tail += len;
                    c->next_push = n->now + PUSH_MS;
                }
                continue;
            }
            if (c->closed && c->head == c->tail && event(n, p, id, EV_TCP_CLOSED, NULL, 0))
                close_channel(c);
        } else if (c->type == 2 && c->datagram) {
            memcpy(out, c->peer, 4);
            put16(out + 4, c->peer_port);
            memcpy(out + 6, c->rx, c->udp_len);
            if (send_frame(n, p, OP_UDP_DATA, 0, id, out, c->udp_len + 6u))
                c->datagram = false;
        }
    }
}

/* ------------------------------------------------------------------ */
/* Public                                                              */

PicoNet *pnet_create(const char *ssid, bool autojoin, u32 now_ms) {
    PicoNet *n = calloc(1, sizeof(*n));
    if (!n) return NULL;
    for (unsigned i = 0; i < PN_CHANNELS; i++) n->ch[i].fd = -1;
    for (unsigned i = 0; i < PN_LISTENERS; i++) n->listener[i] = -1;
    n->now = now_ms;
    snprintf(n->saved_ssid, sizeof(n->saved_ssid), "%s", ssid ? ssid : "");
    n->autojoin = autojoin;
    settings_reload(n);
    n->uart_baud = 9600;
    net_start(n);
    return n;
}

void pnet_destroy(PicoNet *n) {
    if (!n) return;
    close_objects(n);
    free(n);
}

void pnet_route(PicoNet *n, bool active) {
    if (!n) return;
    n->active = false;
    net_reset(n);
    n->uart_pending = n->uart_recovery = false;
    n->length = 0;
    n->escaped = n->discard = false;
    n->active = active;
    n->ready = active;
}

void pnet_pump(PicoNet *n, Picotron *p) {
    if (!n || !n->active) return;
    emit_link_events(n, p);
    u8 v;
    while (out_ready(n, p) && picotron_tx_get(p, &v)) {
        if (v == 0xC0) {
            if (n->escaped && !n->discard) ack(n, p, 0, 0, ST_BAD_FRAME, NULL, 0);
            else if (n->length && !n->discard) frame(n, p);
            n->length = 0;
            n->escaped = n->discard = false;
            continue;
        }
        if (n->discard) continue;
        if (n->escaped) {
            n->escaped = false;
            if (v == 0xDC) v = 0xC0;
            else if (v == 0xDD) v = 0xDB;
            else {
                ack(n, p, 0, 0, ST_BAD_FRAME, NULL, 0);
                n->discard = true;
                n->length = 0;
                continue;
            }
        } else if (v == 0xDB) {
            n->escaped = true;
            continue;
        }
        if (n->length == PN_BODY) {
            ack(n, p, 0, 0, ST_BAD_LENGTH, NULL, 0);
            n->length = 0;
            n->discard = true;
            continue;
        }
        n->body[n->length++] = v;
    }
}

void pnet_poll(PicoNet *n, Picotron *p) {
    if (!n) return;
    n->now = p->now_ms;
    advance_link(n);
    poll_pending(n);
    poll_listeners(n);
    for (unsigned i = 0; i < PN_CHANNELS; i++) {
        Channel *c = &n->ch[i];
        if (c->type == 1 && !c->opening) tcp_fill(c);
        else if (c->type == 2) poll_udp(c);
    }
    if (!n->active) return;
    if (n->uart_pending && (int32_t)(n->now - n->uart_due) >= 0) {
        n->uart_pending = false;
        n->uart_confirm = n->now;
    }
    if (n->uart_recovery && !n->uart_pending && n->now - n->uart_confirm >= UART_WAIT_MS) {
        n->uart_baud = 9600;
        n->uart_recovery = false;
        n->length = 0;
        n->escaped = n->discard = false;
        n->ready = true;
    }
    emit_link_events(n, p);
    if (n->pending.busy && n->pending.done && out_ready(n, p) &&
            ack(n, p, n->pending.seq, n->pending.channel, n->pending.status,
                n->pending.result, n->pending.length))
        n->pending.busy = false;
    emit_channels(n, p);
    pnet_pump(n, p);
}

#endif /* !_WIN32 */

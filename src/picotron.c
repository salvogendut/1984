/* picotron.c — PICOTRON/232/W card registers and DB9 line. See picotron.h. */

#include "picotron.h"
#include "picotron_net.h"
#include "leds.h"

#include <stdio.h>
#include <string.h>

#define QMASK (PICOTRON_QUEUE - 1u)
_Static_assert((PICOTRON_QUEUE & QMASK) == 0, "queue size must be a power of two");

static u32 rx_count(const Picotron *p) { return p->rx_head - p->rx_tail; }
static u32 tx_count(const Picotron *p) { return p->tx_head - p->tx_tail; }

u32 picotron_rx_free(const Picotron *p) { return PICOTRON_QUEUE - rx_count(p); }

void picotron_rx_put(Picotron *p, const u8 *bytes, size_t n) {
    for (size_t i = 0; i < n; i++) {
        if (!picotron_rx_free(p)) { p->rx_dropped += (u32)(n - i); break; }
        p->rx[p->rx_head++ & QMASK] = bytes[i];
    }
}

bool picotron_tx_get(Picotron *p, u8 *out) {
    if (!tx_count(p)) return false;
    *out = p->tx[p->tx_tail++ & QMASK];
    return true;
}

static void clear_queues(Picotron *p) {
    p->rx_head = p->rx_tail = 0;
    p->tx_head = p->tx_tail = 0;
}

/* Control replies go into the receive stream whole, or not at all. */
static void reply(Picotron *p, const char *text) {
    size_t n = strlen(text);
    if (n > picotron_rx_free(p)) { p->reply_dropped++; return; }
    picotron_rx_put(p, (const u8 *)text, n);
}

static void speed_reply(Picotron *p) {
    char text[32];
    snprintf(text, sizeof(text), "\r\nSPEED:%lu\r\n", (unsigned long)p->baud);
    reply(p, text);
}

/* Controls 32/33, control 0 and CPC reset: empty both queues and tell the
 * PerryNet side, which closes its sessions on every selection. */
static void select_stream(Picotron *p, bool wifi) {
    clear_queues(p);
    p->wifi = wifi;
    if (p->net) pnet_route(p->net, wifi);
}

/* The board changes speed with empty queues, then reports the new speed.
 * The host side of the emulated DB9 has no speed, so it applies at once. */
static void set_speed(Picotron *p, u32 baud, bool with_reply) {
    clear_queues(p);
    p->baud = baud;
    if (with_reply) speed_reply(p);
}

void picotron_init(Picotron *p, bool enable, const char *backend, int tcp_port,
                   const char *pty_link, const char *ssid, bool autojoin) {
    memset(p, 0, sizeof(*p));
    serial_host_clear(&p->line);
    p->baud = 115200;
    if (!enable) return;
#ifdef _WIN32
    (void)backend; (void)tcp_port; (void)pty_link; (void)ssid; (void)autojoin;
    fprintf(stderr, "picotron: not available on Windows yet - disabling\n");
    return;
#else
    if (!serial_host_open(&p->line, "PICOTRON", backend, tcp_port, pty_link))
        return;
    p->net = pnet_create(ssid ? ssid : "", autojoin, p->now_ms);
    if (!p->net) {
        serial_host_close(&p->line);
        return;
    }
    p->present = true;
#endif
}

void picotron_shutdown(Picotron *p) {
    serial_host_close(&p->line);
    pnet_destroy(p->net);
    p->net = NULL;
    p->present = false;
}

void picotron_reset(Picotron *p) {
    if (!p->present) return;
    select_stream(p, false);
    set_speed(p, 115200, false);
}

u8 picotron_read(Picotron *p, u8 lo) {
    if (!p->present) return 0xFF;
    if (lo & 1)
        return rx_count(p) ? 0xFF : 0x01;
    if (!rx_count(p)) return 0x00;
    u8 b = p->rx[p->rx_tail++ & QMASK];
    /* Reading made room: let PerryNet finish any frame it held back. */
    if (p->wifi && tx_count(p)) pnet_pump(p->net, p);
    return b;
}

void picotron_write(Picotron *p, u8 lo, u8 val) {
    static const u32 rates[] = { 300, 2400, 9600, 19200, 38400, 57600, 115200 };
    if (!p->present) return;
    if (!(lo & 1)) {
        if (tx_count(p) == PICOTRON_QUEUE) { p->tx_dropped++; return; }
        p->tx[p->tx_head++ & QMASK] = val;
        /* An RS232 byte lights TX when it leaves on the DB9 (poll_line). */
        if (p->wifi) {
            leds_ping(LED_PICOTRON_WIFI);
            pnet_pump(p->net, p);
        }
        return;
    }
    if (val == 0) {
        select_stream(p, false);
        set_speed(p, 115200, false);
    } else if (val == 1) {
        p->rx_head = p->rx_tail = 0;
    } else if (val == 3) {
        /* Normal byte mode is the only mode. */
    } else if (val >= 10 && val <= 16) {
        set_speed(p, rates[val - 10], true);
    } else if (val == 20) {
        set_speed(p, 31250, true);
    } else if (val == 30) {
        speed_reply(p);
    } else if (val == 31) {
        reply(p, "\r\nREV:D;FW:1.0.0;IMAGE:cpc;DATA:FBD0;CTRL:FBD1\r\n");
    } else if (val == 32 || val == 33) {
        select_stream(p, val == 33);
    } else if (val == 34) {
        reply(p, p->wifi ? "\r\nMODE:WIFI;PROTO:PERRYNET:1\r\n" : "\r\nMODE:RS232\r\n");
    } else {
        p->unsupported++;
        reply(p, val == 2 ? "\r\nERROR:BURST\r\n"
                 : (val >= 17 && val <= 19) ? "\r\nERROR:BAUD\r\n"
                 : "\r\nERROR:COMMAND\r\n");
    }
}

/* DB9 <-> host. Host bytes wait in the PTY or socket until the queue has
 * room; CPC bytes wait in the queue until the host takes them. With no TCP
 * client connected the line is unplugged and CPC bytes are lost.
 *
 * The split LED follows the DB9 wire, as the board's TX/RX LEDs follow the
 * UART: control replies never light it, and the UART still transmits (and
 * lights TX) with nothing plugged in. */
static void poll_line(Picotron *p) {
    u8 buf[512];
    for (;;) {
        u32 room = picotron_rx_free(p);
        if (!room) break;
        size_t n = serial_host_read(&p->line, buf, room < sizeof(buf) ? room : sizeof(buf));
        if (!n) break;
        picotron_rx_put(p, buf, n);
        leds_ping_split(LED_PICOTRON, false);
    }
    if (!serial_host_connected(&p->line)) {
        if (tx_count(p)) leds_ping_split(LED_PICOTRON, true);
        p->tx_tail = p->tx_head;
        return;
    }
    while (tx_count(p)) {
        u32 start = p->tx_tail & QMASK;
        u32 n = tx_count(p);
        if (n > PICOTRON_QUEUE - start) n = PICOTRON_QUEUE - start;
        size_t taken = serial_host_write(&p->line, p->tx + start, n);
        if (!taken) break;
        p->tx_tail += (u32)taken;
        leds_ping_split(LED_PICOTRON, true);
    }
}

/* While PerryNet is selected the DB9 is not routed anywhere: the UART
 * still receives (and lights RX), and the bytes are lost. */
static void discard_line(Picotron *p) {
    u8 buf[512];
    while (serial_host_read(&p->line, buf, sizeof(buf)))
        leds_ping_split(LED_PICOTRON, false);
}

void picotron_poll(Picotron *p) {
    if (!p->present) return;
    p->now_ms += PICOTRON_FRAME_MS;
    if (p->wifi) discard_line(p);
    else         poll_line(p);
    pnet_poll(p->net, p);
}

void picotron_describe(const Picotron *p, char *out, size_t cap) {
    if (!p->present) { snprintf(out, cap, "off"); return; }
    const char *link = p->net ? pnet_link_name(p->net) : "off";
    if (p->wifi)
        snprintf(out, cap, "Wi-Fi %s", link);
    else
        snprintf(out, cap, "RS232 %lu, Wi-Fi %s", (unsigned long)p->baud, link);
}

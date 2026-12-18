/* picotron — PICOTRON/232/W serial and Wi-Fi card (firmware 1.0.0).
 *
 * An MX4 expansion card built around a Raspberry Pi Pico W. It keeps the
 * two ports of the original USIfAC (Rev A, PIC16F1579) serial board and
 * adds a second stream, PerryNet v1, that reaches the network over Wi-Fi.
 * See docs/PICOTRON.md and https://github.com/salvogendut/picotron232w.
 *
 * Ports (MX4 bus; the board decodes A10=0, A5=0 and uses A0, so every
 * &FBD0..&FBDF address answers, even addresses as data and odd as status):
 *   &FBD0  r  consume one received byte; 0 when the queue is empty
 *   &FBD0  w  queue a byte to the selected stream (DB9 or PerryNet)
 *   &FBD1  r  1 when nothing is waiting, 255 when a byte is waiting
 *   &FBD1  w  control (see picotron_write in picotron.c):
 *              0 reset to RS232/115200, 1 clear RX, 3 byte mode,
 *              10..16 and 20 set the speed and answer "\r\nSPEED:n\r\n",
 *              30 speed, 31 identity, 32/33 select RS232/PerryNet,
 *              34 mode; anything else answers an "\r\nERROR:...\r\n" line.
 *
 * RS232 goes to a host PTY or a localhost TCP port, as the USIfAC does.
 * PerryNet is answered by an emulated Pico W: a simulated Wi-Fi link
 * and real host sockets for DNS, TCP and UDP (picotron_net.c).
 */
#pragma once

#include "serial_host.h"
#include "types.h"
#include <stdbool.h>
#include <stddef.h>

#define PICOTRON_QUEUE 4096u  /* each direction, as on the board */
#define PICOTRON_FRAME_MS 20u /* the card clock advances once per CPC frame */

struct PicoNet;

typedef struct Picotron {
    bool present;
    bool wifi;           /* selected stream: false = DB9 (RS232), true = PerryNet */
    u32  baud;           /* RS232 speed set by control 0, 10..16 or 20 */
    u32  now_ms;         /* card clock in emulated milliseconds */

    u8   rx[PICOTRON_QUEUE];  /* board -> CPC */
    u32  rx_head, rx_tail;
    u8   tx[PICOTRON_QUEUE];  /* CPC -> board */
    u32  tx_head, tx_tail;

    u32  rx_dropped, tx_dropped, reply_dropped, unsupported;

    SerialHost line;          /* the DB9, on a host PTY or TCP port */
    struct PicoNet *net;      /* PerryNet device, NULL when absent */
} Picotron;

/* `backend` is "pty" or "tcp" (the DB9 side). `ssid` is the network the
 * board has saved; an empty name leaves Wi-Fi unconfigured. With `autojoin`
 * the board joins it at power-up, otherwise only on WIFI_CONNECT. */
void picotron_init    (Picotron *p, bool enable, const char *backend, int tcp_port,
                       const char *pty_link, const char *ssid, bool autojoin);
void picotron_shutdown(Picotron *p);

/* CPC /RESET: back to RS232 at 115200 with empty queues. Wi-Fi stays joined. */
void picotron_reset(Picotron *p);

/* CPC bus. `lo` is the low byte of the port address. */
u8   picotron_read (Picotron *p, u8 lo);
void picotron_write(Picotron *p, u8 lo, u8 val);

/* Once per emulated frame: moves DB9 bytes, runs the Wi-Fi link and sockets. */
void picotron_poll(Picotron *p);

/* For the overlay: "RS232 115200", "Wi-Fi up", ... */
void picotron_describe(const Picotron *p, char *out, size_t cap);

/* Shared with picotron_net.c. */
u32  picotron_rx_free(const Picotron *p);
void picotron_rx_put (Picotron *p, const u8 *bytes, size_t n);
bool picotron_tx_get (Picotron *p, u8 *out);

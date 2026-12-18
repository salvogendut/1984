/* Unit tests for the PICOTRON/232/W card (src/picotron*.c).
 *
 * Everything goes through the card's two ports, as a CPC program would:
 * control writes and their text replies, the DB9 over the TCP backend, and
 * PerryNet frames against real loopback sockets. */
#define _DEFAULT_SOURCE
#define _POSIX_C_SOURCE 200809L
/* _POSIX_C_SOURCE hides INADDR_LOOPBACK on Darwin and the BSDs unless
 * their own interfaces are asked for too, as in src/picotron_net.c. */
#if defined(__APPLE__)
#define _DARWIN_C_SOURCE 1
#endif
#if defined(__FreeBSD__) || defined(__DragonFly__) || defined(__OpenBSD__) || defined(__NetBSD__)
#define __BSD_VISIBLE 1
#endif
#include <assert.h>
#include <errno.h>
#include <fcntl.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>
#include <arpa/inet.h>
#include <netinet/in.h>
#include <sys/socket.h>
#include <SDL3/SDL.h>

#include "leds.h"
#include "notify.h"
#include "picotron.h"

/* LED pings, counted: the split LED is the DB9's, the white one Wi-Fi's. */
static int led_rx, led_tx, led_wifi;
void leds_ping_split(LedId id, bool tx) {
    assert(id == LED_PICOTRON);
    if (tx) led_tx++; else led_rx++;
}
void leds_ping(LedId id) {
    assert(id == LED_PICOTRON_WIFI);
    led_wifi++;
}
static void leds_clear(void) { led_rx = led_tx = led_wifi = 0; }
void notify_post(const char *fmt, ...) { (void)fmt; }

#define DATA 0xD0
#define CTRL 0xD1

static Picotron card;

/* ---------------------------------------------------------------- host */

static int free_port(int type) {
    int fd = socket(AF_INET, type, 0);
    struct sockaddr_in sa = { .sin_family = AF_INET };
    sa.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    assert(bind(fd, (struct sockaddr *)&sa, sizeof(sa)) == 0);
    socklen_t len = sizeof(sa);
    getsockname(fd, (struct sockaddr *)&sa, &len);
    close(fd);
    return ntohs(sa.sin_port);
}

static int tcp_server(int *port) {
    int fd = socket(AF_INET, SOCK_STREAM, 0);
    struct sockaddr_in sa = { .sin_family = AF_INET };
    sa.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    assert(bind(fd, (struct sockaddr *)&sa, sizeof(sa)) == 0);
    assert(listen(fd, 4) == 0);
    socklen_t len = sizeof(sa);
    getsockname(fd, (struct sockaddr *)&sa, &len);
    *port = ntohs(sa.sin_port);
    return fd;
}

static int tcp_client(int port) {
    int fd = socket(AF_INET, SOCK_STREAM, 0);
    struct sockaddr_in sa = { .sin_family = AF_INET, .sin_port = htons((u16)port) };
    sa.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    assert(connect(fd, (struct sockaddr *)&sa, sizeof(sa)) == 0);
    return fd;
}

static void set_timeout(int fd, int ms) {
    struct timeval tv = { ms / 1000, (ms % 1000) * 1000 };
    setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));
}

/* ---------------------------------------------------------------- card */

static void start_with(const char *ssid, bool autojoin) {
    char port[8];
    snprintf(port, sizeof(port), "%d", free_port(SOCK_STREAM));
    picotron_init(&card, true, "tcp", atoi(port), "", ssid, autojoin);
    assert(card.present);
}

static void start(const char *ssid) { start_with(ssid, true); }

static void stop(void) { picotron_shutdown(&card); }

static void ctl(u8 v) { picotron_write(&card, CTRL, v); }

/* One emulated frame; a millisecond of real time lets host sockets and
 * the name-lookup thread make progress. */
static void tick(void) {
    picotron_poll(&card);
    SDL_Delay(1);
}

static size_t drain(char *buf, size_t cap) {
    size_t n = 0;
    while (picotron_read(&card, CTRL) == 0xFF && n + 1 < cap)
        buf[n++] = (char)picotron_read(&card, DATA);
    buf[n] = '\0';
    return n;
}

static void expect_text(const char *want) {
    char got[256];
    drain(got, sizeof(got));
    if (strcmp(got, want)) {
        fprintf(stderr, "expected %s, got %s\n", want, got);
        assert(0);
    }
}

/* ------------------------------------------------------------- PerryNet */

typedef struct {
    u8  op, seq, ch;
    u16 len;
    u8  data[520];
} Frame;

static u16 crc16(const u8 *b, size_t n) {
    u16 crc = 0xFFFF;
    while (n--) {
        crc ^= (u16)(*b++ << 8);
        for (int i = 0; i < 8; i++) crc = (u16)(crc & 0x8000 ? (crc << 1) ^ 0x1021 : crc << 1);
    }
    return crc;
}

static void put_byte(u8 b) { picotron_write(&card, DATA, b); }

static void send_raw(const u8 *body, size_t n) {
    put_byte(0xC0);
    for (size_t i = 0; i < n; i++) {
        if (body[i] == 0xC0)      { put_byte(0xDB); put_byte(0xDC); }
        else if (body[i] == 0xDB) { put_byte(0xDB); put_byte(0xDD); }
        else                      put_byte(body[i]);
    }
    put_byte(0xC0);
}

static void send_frame(u8 op, u8 seq, u8 ch, const void *pl, size_t n) {
    u8 body[520];
    body[0] = 1; body[1] = op; body[2] = seq; body[3] = ch;
    body[4] = (u8)n; body[5] = (u8)(n >> 8);
    if (n) memcpy(body + 6, pl, n);
    u16 crc = crc16(body, n + 6);
    body[6 + n] = (u8)crc; body[7 + n] = (u8)(crc >> 8);
    send_raw(body, n + 8);
}

static u8   wire[1200];
static size_t wire_len;

/* Next complete frame already in the card's RX queue, if any. */
static bool read_frame(Frame *f) {
    while (picotron_read(&card, CTRL) == 0xFF) {
        u8 b = picotron_read(&card, DATA);
        if (b != 0xC0) { assert(wire_len < sizeof(wire)); wire[wire_len++] = b; continue; }
        if (!wire_len) continue;
        u8 body[530];
        size_t n = 0;
        for (size_t i = 0; i < wire_len; i++) {
            u8 v = wire[i];
            if (v == 0xDB) v = wire[++i] == 0xDC ? 0xC0 : 0xDB;
            body[n++] = v;
        }
        wire_len = 0;
        assert(n >= 8 && body[0] == 1);
        f->op = body[1]; f->seq = body[2]; f->ch = body[3];
        f->len = (u16)(body[4] | body[5] << 8);
        assert(n == f->len + 8u);
        assert(crc16(body, f->len + 6) == (u16)(body[6 + f->len] | body[7 + f->len] << 8));
        memcpy(f->data, body + 6, f->len);
        return true;
    }
    return false;
}

/* Wait up to `frames` emulated frames for the next frame. */
static bool next_frame(Frame *f, int frames) {
    for (int i = 0; i <= frames; i++) {
        if (read_frame(f)) return true;
        if (i < frames) tick();
    }
    return false;
}

/* Next ACK for `seq`, skipping events and data. */
static Frame wait_ack(u8 seq) {
    Frame f;
    for (;;) {
        /* 1000 frames outlast the card's 15 s open timeout. */
        assert(next_frame(&f, 1000));
        if (f.op == 0x80 && f.seq == seq) return f;
    }
}

static Frame request(u8 op, u8 seq, u8 ch, const void *pl, size_t n) {
    send_frame(op, seq, ch, pl, n);
    return wait_ack(seq);
}

static Frame wait_event(u8 ev, int frames) {
    Frame f;
    for (int waited = 0; waited <= frames; waited++) {
        while (read_frame(&f))
            if (f.op == 0x81 && f.data[0] == ev) return f;
        tick();
    }
    fprintf(stderr, "event %02X did not arrive\n", ev);
    assert(0);
    return f;
}

static void wifi_ready(void) {
    wire_len = 0;
    ctl(33);
    wait_event(0x01, 2);              /* READY */
    wait_event(0x02, 200);            /* WIFI_UP once the join completes */
}

/* --------------------------------------------------------------- tests */

static void test_registers(void) {
    start("1984");
    assert(picotron_read(&card, CTRL) == 0x01);
    assert(picotron_read(&card, DATA) == 0x00);

    ctl(12);  expect_text("\r\nSPEED:9600\r\n");
    ctl(30);  expect_text("\r\nSPEED:9600\r\n");
    ctl(20);  expect_text("\r\nSPEED:31250\r\n");
    ctl(31);  expect_text("\r\nREV:D;FW:1.0.0;IMAGE:cpc;DATA:FBD0;CTRL:FBD1\r\n");
    ctl(34);  expect_text("\r\nMODE:RS232\r\n");
    ctl(2);   expect_text("\r\nERROR:BURST\r\n");
    ctl(18);  expect_text("\r\nERROR:BAUD\r\n");
    ctl(99);  expect_text("\r\nERROR:COMMAND\r\n");
    ctl(3);   expect_text("");
    ctl(30);  expect_text("\r\nSPEED:31250\r\n");     /* ERROR:BAUD kept the speed */

    ctl(0);   expect_text("");
    ctl(30);  expect_text("\r\nSPEED:115200\r\n");

    ctl(30);
    ctl(1);                                            /* clear RX */
    assert(picotron_read(&card, CTRL) == 0x01);

    /* A0 picks the register anywhere in &FBD0..&FBDF. */
    ctl(30);
    assert(picotron_read(&card, 0xDD) == 0xFF);
    assert(picotron_read(&card, 0xD8) == '\r');
    ctl(1);

    /* CPC reset: RS232 at 115200, even from PerryNet. */
    ctl(13);
    ctl(33);
    picotron_reset(&card);
    assert(picotron_read(&card, CTRL) == 0x01);
    ctl(34);  expect_text("\r\nMODE:RS232\r\n");
    ctl(30);  expect_text("\r\nSPEED:115200\r\n");
    stop();
    puts("registers: ok");
}

static void test_rs232(void) {
    start("1984");
    int client = tcp_client(card.line.tcp_port);
    set_timeout(client, 1000);
    tick();
    assert(send(client, "hello", 5, 0) == 5);
    SDL_Delay(20);
    tick();
    expect_text("hello");

    for (const char *s = "abc"; *s; s++) picotron_write(&card, DATA, (u8)*s);
    tick();
    char buf[16] = { 0 };
    assert(recv(client, buf, sizeof(buf), 0) == 3 && !memcmp(buf, "abc", 3));

    /* With PerryNet selected the DB9 is not routed: its bytes are lost. */
    ctl(33);
    assert(send(client, "zz", 2, 0) == 2);
    SDL_Delay(20);
    tick();
    ctl(32);
    tick();
    expect_text("");
    close(client);
    stop();
    puts("rs232: ok");
}

static void test_perrynet(void) {
    start("1984");
    wifi_ready();

    Frame f = request(0x01, 1, 0, NULL, 0);                    /* HELLO */
    static const u8 hello[] = { 0, 1, 0, 0x00, 0x02, 8, 2, 0x7F, 0, 0, 0 };
    assert(f.len == 27 && !memcmp(f.data, hello, sizeof(hello)));
    assert(!strcmp((const char *)f.data + 11, "PerryNet Pico W"));

    static const u8 ping[] = { 'a', 0xC0, 'b', 0xDB, 'c' };    /* SLIP escapes */
    f = request(0x70, 2, 0, ping, sizeof(ping));
    assert(f.len == 6 && f.data[0] == 0 && !memcmp(f.data + 1, ping, sizeof(ping)));

    u8 bad[9] = { 1, 0x70, 3, 0, 1, 0, 'x', 0, 0 };            /* wrong CRC */
    send_raw(bad, sizeof(bad));
    f = wait_ack(3);
    assert(f.data[0] == 1);                                    /* BAD_FRAME */
    f = request(0x7E, 4, 0, NULL, 0);
    assert(f.data[0] == 2);                                    /* BAD_OPCODE */

    f = request(0x14, 5, 0, NULL, 0);                          /* WIFI_STATUS */
    assert(f.len == 29 && f.data[1] == 3 && f.data[2] == 1);
    assert(f.data[7] == 127 && f.data[10] == 1);

    f = request(0x10, 6, 0, NULL, 0);                          /* WIFI_GET */
    assert(f.len == 7 && f.data[1] == 4 && f.data[2] == 0 && !memcmp(f.data + 3, "1984", 4));

    f = request(0x16, 7, 0, NULL, 0);                          /* WIFI_DIAG */
    assert(f.len == 78 && f.data[1] == 3 && f.data[41] == 1 && f.data[45] == 1);

    static const u8 set[] = { 3, 6, 'l', 'a', 'b', 's', 'e', 'c', 'r', 'e', 't' };
    assert(request(0x11, 8, 0, set, sizeof(set)).data[0] == 0);
    f = request(0x10, 9, 0, NULL, 0);
    assert(f.data[1] == 3 && f.data[2] == 1 && !memcmp(f.data + 3, "lab", 3));
    static const u8 bad_set[] = { 3, 0, 'a', 0, 'b' };
    assert(request(0x11, 10, 0, bad_set, sizeof(bad_set)).data[0] == 11);
    assert(request(0x11, 11, 0, set, 4).data[0] == 3);

    /* Joining again restarts the radio: down, then up two seconds later. */
    assert(request(0x12, 12, 0, NULL, 0).data[0] == 0);
    wait_event(0x03, 2);
    f = request(0x14, 13, 0, NULL, 0);
    assert(f.data[1] == 0 && f.data[2] == 0);
    wait_event(0x02, 200);

    assert(request(0x13, 14, 0, NULL, 0).data[0] == 0);        /* WIFI_DISCONNECT */
    wait_event(0x03, 2);
    assert(request(0x14, 15, 0, NULL, 0).data[1] == 6);
    static const u8 open[] = { 9, '1', '2', '7', '.', '0', '.', '0', '.', '1', 80, 0, 0 };
    assert(request(0x30, 16, 0, open, sizeof(open)).data[0] == 6);  /* WIFI_DOWN */

    static const u8 none[] = { 0, 0 };
    assert(request(0x11, 17, 0, none, 2).data[0] == 0);
    assert(request(0x12, 18, 0, NULL, 0).data[0] == 11);      /* no network saved */

    /* RESET_DEVICE reloads the saved settings ("1984") and rejoins. */
    assert(request(0x02, 19, 0, NULL, 0).data[0] == 0);
    wait_event(0x01, 2);
    wait_event(0x02, 200);
    f = request(0x10, 20, 0, NULL, 0);
    assert(f.data[1] == 4 && !memcmp(f.data + 3, "1984", 4));

    /* SETTINGS_SAVE keeps WIFI_SET across RESET_DEVICE. */
    assert(request(0x11, 21, 0, set, sizeof(set)).data[0] == 0);
    assert(request(0x15, 22, 0, NULL, 0).data[0] == 0);
    assert(request(0x02, 23, 0, NULL, 0).data[0] == 0);
    wait_event(0x02, 200);
    assert(!memcmp(request(0x10, 24, 0, NULL, 0).data + 3, "lab", 3));

    /* UART_SET without save falls back to 9600 five seconds later. */
    static const u8 uart[] = { 0x00, 0xC2, 0x01, 0x00, 0 };    /* 115200 */
    assert(request(0x51, 25, 0, uart, sizeof(uart)).data[0] == 0);
    f = request(0x50, 26, 0, NULL, 0);
    assert(f.len == 6 && f.data[1] == 0x00 && f.data[2] == 0xC2 && f.data[3] == 0x01);
    wait_event(0x01, 300);                                     /* READY again */
    f = request(0x50, 27, 0, NULL, 0);
    assert(f.data[1] == 0x80 && f.data[2] == 0x25);           /* 9600 */
    static const u8 uart_bad[] = { 0x34, 0x12, 0, 0, 0 };
    assert(request(0x51, 28, 0, uart_bad, sizeof(uart_bad)).data[0] == 11);
    static const u8 uart_cts[] = { 0x80, 0x25, 0, 0, 1 };
    assert(request(0x51, 29, 0, uart_cts, sizeof(uart_cts)).data[0] == 9);

    f = request(0x60, 30, 0, NULL, 0);                         /* TIME_GET */
    u32 utc = (u32)f.data[2] | (u32)f.data[3] << 8 | (u32)f.data[4] << 16 | (u32)f.data[5] << 24;
    assert(f.len == 10 && f.data[1] == 1 && (u32)time(NULL) - utc < 5);

    ctl(34);
    expect_text("\r\nMODE:WIFI;PROTO:PERRYNET:1\r\n");
    stop();
    puts("perrynet: ok");
}

/* Replies wait while the RX queue lacks room for a whole frame; reading
 * makes room and the held-back frames follow, in order. */
static void test_backpressure(void) {
    start("1984");
    wifi_ready();
    static u8 big[500];
    memset(big, 0x55, sizeof(big));
    for (u8 seq = 1; seq <= 7; seq++) send_frame(0x70, seq, 0, big, sizeof(big));
    for (u8 seq = 1; seq <= 7; seq++) {
        Frame f = wait_ack(seq);
        assert(f.len == 501 && f.data[0] == 0);
    }
    assert(card.tx_dropped == 0 && card.rx_dropped == 0);
    stop();
    puts("backpressure: ok");
}

static void test_tcp(void) {
    start("1984");
    wifi_ready();
    int port;
    int server = tcp_server(&port);
    set_timeout(server, 2000);

    /* Pull mode. */
    u8 open[16] = { 9, '1', '2', '7', '.', '0', '.', '0', '.', '1', (u8)port, (u8)(port >> 8), 2 };
    Frame f = request(0x30, 1, 0, open, 13);
    assert(f.data[0] == 0 && f.len == 8 && f.data[1] == 1 && f.data[2] == 127);
    u8 ch = f.data[1];
    int peer = accept(server, NULL, NULL);
    assert(peer >= 0);
    set_timeout(peer, 2000);

    assert(send(peer, "hello world", 11, 0) == 11);
    SDL_Delay(20);
    u8 max5[] = { 5, 0 };
    f = request(0x35, 2, ch, max5, 2);
    assert(f.len == 6 && !memcmp(f.data + 1, "hello", 5));
    f = request(0x35, 3, ch, NULL, 0);
    assert(f.len == 7 && !memcmp(f.data + 1, " world", 6));

    f = request(0x32, 4, ch, "xyz", 3);
    assert(f.data[0] == 0 && f.data[1] == 3);
    char buf[64];
    assert(recv(peer, buf, sizeof(buf), 0) == 3 && !memcmp(buf, "xyz", 3));

    /* Peer closes: RECV is empty, then TCP_CLOSED, then the channel is gone. */
    close(peer);
    SDL_Delay(20);
    tick();
    wait_event(0x11, 10);
    assert(request(0x35, 5, ch, NULL, 0).data[0] == 4);       /* BAD_CHANNEL */

    /* One open at a time: a name lookup keeps the first one busy. */
    u8 named[16] = { 9, 'l', 'o', 'c', 'a', 'l', 'h', 'o', 's', 't', (u8)port, (u8)(port >> 8), 0 };
    send_frame(0x30, 6, 0, named, 13);
    f = request(0x20, 7, 0, "localhost", 9);
    assert(f.data[0] == 10);                                   /* BUSY */
    f = wait_ack(6);
    assert(f.data[0] == 0);
    ch = f.data[1];
    peer = accept(server, NULL, NULL);
    assert(peer >= 0);

    /* Push mode: 32 bytes at most every 120 ms. */
    static char block[100];
    memset(block, 'p', sizeof(block));
    assert(send(peer, block, sizeof(block), 0) == (ssize_t)sizeof(block));
    SDL_Delay(20);
    int got = 0, frames = 0;
    u32 first = 0, last = 0;
    while (got < 100) {
        assert(next_frame(&f, 50));
        if (f.op != 0x82) continue;
        assert(f.ch == ch && f.len <= 32);
        if (!frames) first = card.now_ms;
        last = card.now_ms;
        got += f.len;
        frames++;
    }
    assert(got == 100 && frames == 4 && last - first >= 3 * 120);

    assert(request(0x31, 8, ch, NULL, 0).data[0] == 0);       /* TCP_CLOSE */
    assert(recv(peer, buf, sizeof(buf), 0) == 0);
    close(peer);

    /* Refused connection. */
    close(server);
    f = request(0x30, 9, 0, open, 13);
    assert(f.data[0] == 7);                                    /* CONNECT_FAILED */
    stop();
    puts("tcp: ok");
}

static void test_dns(void) {
    start("1984");
    wifi_ready();
    Frame f = request(0x20, 1, 0, "localhost", 9);
    assert(f.data[0] == 0 && f.len == 5 && f.data[1] == 127 && f.data[4] == 1);
    assert(request(0x20, 2, 0, NULL, 0).data[0] == 3);         /* BAD_LENGTH */
    f = request(0x20, 3, 0, "no-such-host.invalid", 20);
    assert(f.data[0] == 7);
    stop();
    puts("dns: ok");
}

static void test_listen(void) {
    start("1984");
    wifi_ready();
    int port = free_port(SOCK_STREAM);
    u8 p[2] = { (u8)port, (u8)(port >> 8) };
    Frame f = request(0x33, 1, 0, p, 2);
    assert(f.data[0] == 0 && f.data[1] == 0x80 && f.data[2] == p[0] && f.data[3] == p[1]);

    int client = tcp_client(port);
    set_timeout(client, 2000);
    f = wait_event(0x10, 10);                                  /* TCP_ACCEPT */
    u8 ch = f.ch;
    assert(ch >= 1 && f.data[1] == 0x80 && f.data[2] == 127);

    assert(send(client, "hi", 2, 0) == 2);
    SDL_Delay(20);
    do assert(next_frame(&f, 50)); while (f.op != 0x82);
    assert(f.ch == ch && f.len == 2 && !memcmp(f.data, "hi", 2));

    assert(request(0x32, 2, ch, "yo", 2).data[0] == 0);
    char buf[8];
    assert(recv(client, buf, sizeof(buf), 0) == 2 && !memcmp(buf, "yo", 2));

    assert(request(0x34, 3, 0x80, NULL, 0).data[0] == 0);
    assert(request(0x34, 4, 0x80, NULL, 0).data[0] == 4);

    /* Selecting a stream closes every session. */
    ctl(32);
    ctl(33);
    assert(recv(client, buf, sizeof(buf), 0) == 0);
    close(client);
    stop();
    puts("listen: ok");
}

static void test_udp(void) {
    start("1984");
    wifi_ready();
    int peer = socket(AF_INET, SOCK_DGRAM, 0);
    struct sockaddr_in sa = { .sin_family = AF_INET };
    sa.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    assert(bind(peer, (struct sockaddr *)&sa, sizeof(sa)) == 0);
    socklen_t len = sizeof(sa);
    getsockname(peer, (struct sockaddr *)&sa, &len);
    set_timeout(peer, 2000);
    int port = ntohs(sa.sin_port);

    u8 any[2] = { 0, 0 };
    Frame f = request(0x40, 1, 0, any, 2);
    assert(f.data[0] == 0 && f.len == 4);
    u8 ch = f.data[1];
    int local = f.data[2] | f.data[3] << 8;
    assert(local);

    u8 dgram[16] = { 127, 0, 0, 1, (u8)port, (u8)(port >> 8), 'p', 'i', 'n', 'g' };
    f = request(0x42, 2, ch, dgram, 10);
    assert(f.data[0] == 0 && f.data[1] == 4);
    char buf[16];
    struct sockaddr_in from;
    len = sizeof(from);
    assert(recvfrom(peer, buf, sizeof(buf), 0, (struct sockaddr *)&from, &len) == 4);
    assert(!memcmp(buf, "ping", 4) && ntohs(from.sin_port) == local);
    assert(sendto(peer, "pong", 4, 0, (struct sockaddr *)&from, len) == 4);
    SDL_Delay(20);
    do assert(next_frame(&f, 50)); while (f.op != 0x83);
    assert(f.ch == ch && f.len == 10 && f.data[0] == 127);
    assert((f.data[4] | f.data[5] << 8) == port && !memcmp(f.data + 6, "pong", 4));

    assert(request(0x41, 3, ch, NULL, 0).data[0] == 0);
    assert(request(0x41, 4, ch, NULL, 0).data[0] == 4);
    close(peer);
    stop();
    puts("udp: ok");
}

/* The split LED follows the DB9 wire, as the board's TX/RX LEDs do; the
 * white LED lights for Wi-Fi traffic only. */
static void test_leds(void) {
    start("1984");
    int client = tcp_client(card.line.tcp_port);
    tick();

    leds_clear();
    ctl(31);                                   /* replies never cross the DB9 */
    expect_text("\r\nREV:D;FW:1.0.0;IMAGE:cpc;DATA:FBD0;CTRL:FBD1\r\n");
    tick();
    assert(!led_rx && !led_tx && !led_wifi);

    assert(send(client, "x", 1, 0) == 1);
    SDL_Delay(20);
    tick();
    expect_text("x");
    assert(led_rx && !led_tx && !led_wifi);

    leds_clear();
    picotron_write(&card, DATA, 'y');
    assert(!led_tx);                           /* TX lights as it leaves */
    tick();
    assert(led_tx && !led_rx && !led_wifi);

    leds_clear();
    wifi_ready();                              /* READY, then WIFI_UP */
    assert(led_wifi && !led_rx && !led_tx);
    leds_clear();
    request(0x02, 1, 0, "p", 1);               /* PING */
    assert(led_wifi && !led_rx && !led_tx);

    leds_clear();
    assert(send(client, "z", 1, 0) == 1);      /* the DB9 still receives */
    SDL_Delay(20);
    tick();
    assert(led_rx && !led_tx);
    close(client);
    stop();
    puts("leds: ok");
}

static void test_no_network_saved(void) {
    start("");
    ctl(33);
    wait_event(0x01, 2);
    for (int i = 0; i < 150; i++) tick();
    Frame f = request(0x14, 1, 0, NULL, 0);
    assert(f.data[1] == 6 && f.data[2] == 0);                  /* radio off */
    stop();
    puts("no network saved: ok");
}

/* Auto-join off: the saved network is joined only on WIFI_CONNECT. */
static void test_autojoin_off(void) {
    start_with("1984", false);
    ctl(33);
    wait_event(0x01, 2);
    for (int i = 0; i < 150; i++) tick();
    Frame f = request(0x14, 1, 0, NULL, 0);
    assert(f.data[1] == 6);
    f = request(0x10, 2, 0, NULL, 0);
    assert(f.data[1] == 4 && !memcmp(f.data + 3, "1984", 4));
    assert(request(0x12, 3, 0, NULL, 0).data[0] == 0);
    assert(request(0x14, 4, 0, NULL, 0).data[1] == 0);        /* joining */
    wait_event(0x02, 200);
    assert(request(0x14, 5, 0, NULL, 0).data[1] == 3);
    stop();
    puts("auto-join off: ok");
}

int main(void) {
    test_registers();
    test_rs232();
    test_perrynet();
    test_backpressure();
    test_tcp();
    test_dns();
    test_listen();
    test_udp();
    test_leds();
    test_no_network_saved();
    test_autojoin_off();
    return 0;
}

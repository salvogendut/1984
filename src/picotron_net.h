/* picotron_net — the PerryNet v1 device inside the emulated PICOTRON/232/W.
 *
 * Written from the PerryNet protocol description and the PICOTRON 1.0.0
 * compatibility notes. Frames arrive in the card's TX queue and replies go
 * into its RX queue; a frame is only produced when a whole worst-case frame
 * fits, as on the board. Wi-Fi is simulated (a join takes two seconds of
 * emulated time); DNS, TCP and UDP use the host's own network, and TCP
 * listeners accept connections on localhost only.
 */
#pragma once

#include "types.h"
#include <stdbool.h>

struct Picotron;
typedef struct PicoNet PicoNet;

PicoNet *pnet_create (const char *ssid, bool autojoin, u32 now_ms);
void     pnet_destroy(PicoNet *n);

/* The CPC selected a stream (controls 0, 32, 33 and CPC reset): close all
 * sessions, reset the frame decoder, and announce READY when `active`. */
void     pnet_route(PicoNet *n, bool active);

/* Consume frames from the card's TX queue while replies fit. */
void     pnet_pump (PicoNet *n, struct Picotron *p);

/* Advance the Wi-Fi link and sockets to p->now_ms; send events and data. */
void     pnet_poll (PicoNet *n, struct Picotron *p);

bool        pnet_online(const PicoNet *n);
const char *pnet_link_name(const PicoNet *n);  /* "off", "joining", "up" */

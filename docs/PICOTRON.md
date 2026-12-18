# PICOTRON/232/W — serial and Wi-Fi card

1984 emulates the [PICOTRON/232/W](https://github.com/salvogendut/picotron232w),
an MX4 card built around a Raspberry Pi Pico W, as it behaves with its
**firmware 1.0.0**. The card has two streams on the same two ports:

- **RS232**: the DB9 serial port. In 1984 it goes to a host PTY or a
  localhost TCP port, as the USIfAC's does.
- **Wi-Fi**: PerryNet v1, a framed protocol for DNS, TCP and UDP. In 1984
  the Wi-Fi link is simulated and the sockets are the host's own.

PICOTERM, PICO4EWEN, NETTEST, the board's diagnostics disk and plain
USIfAC-style BASIC programs run on it unchanged.

## Why it is not the USIfAC

1984's [USIfAC](USIFAC.md) models the USIfAC II. The PICOTRON follows the
original Rev A serial board instead, and the two answer control writes
differently. After `OUT &FBD1,12` (9600 baud), for example, the PICOTRON
replies `SPEED:9600` in the receive stream, while the USIfAC II says
nothing. Programs written for one board can depend on that difference, so
the PICOTRON is a card of its own. It uses the USIfAC's ports, so only one of
the two can be fitted at a time.

## Ports

The board decodes `A10=0, A5=0`, and A0 selects the register. 1984 answers
the whole `&FBD0..&FBDF` range: even addresses are the data port, odd ones
the status/control port. So a USIfAC II presence check on `&FBD8` reads a
data byte, as it does on the board.

| Operation | Result |
| --- | --- |
| `OUT &FBD0,byte` | Queue a byte to the selected stream |
| `INP(&FBD0)` | Take one received byte; 0 if nothing is waiting |
| `INP(&FBD1)` | 1 when nothing is waiting, 255 when a byte is waiting |
| Control 0 | Select RS232, empty both queues, 115200 baud; no reply |
| Control 1 | Empty the receive queue |
| Control 3 | Byte mode, which is always on; no reply |
| Control 10–16 | 300 / 2400 / 9600 / 19200 / 38400 / 57600 / 115200 baud, reply `\r\nSPEED:<baud>\r\n` |
| Control 20 | 31250 baud (MIDI rate), with the same reply |
| Control 30 | Report the speed: `\r\nSPEED:<baud>\r\n` |
| Control 31 | `\r\nREV:D;FW:1.0.0;IMAGE:cpc;DATA:FBD0;CTRL:FBD1\r\n` |
| Control 32 / 33 | Select RS232 / Wi-Fi (PerryNet). Both empty the queues and close every network session; Wi-Fi then sends a PerryNet READY event |
| Control 34 | `\r\nMODE:RS232\r\n` or `\r\nMODE:WIFI;PROTO:PERRYNET:1\r\n` |
| Control 2 | `\r\nERROR:BURST\r\n` (no burst mode on this board) |
| Control 17–19 | `\r\nERROR:BAUD\r\n`; the speed stays as it was |
| Any other control | `\r\nERROR:COMMAND\r\n` |

- A speed change empties both queues before it replies.
- Replies go into the receive queue whole, or not at all.
- Each direction has a 4096-byte queue.
- A CPC reset selects RS232 at 115200, like control 0. Wi-Fi stays joined.

## RS232

The DB9 is a host PTY (default) or a TCP listener on `localhost`, set up
the same way as the USIfAC's (see [USIFAC.md](USIFAC.md#connecting)):

```
picocom -b 115200 /tmp/picotron.pty   # with picotron_pty_link=/tmp/picotron.pty
nc localhost 4002                     # with picotron_backend=tcp
```

The speed the CPC selects has no effect on the host side, so any terminal
speed works.

- **Host to CPC:** bytes wait in the PTY or socket until the card's queue
  has room.
- **CPC to host:** bytes wait in the card's queue until the host takes them.
- **No TCP client connected:** the cable counts as unplugged, and CPC bytes
  are lost.
- **Wi-Fi selected:** bytes arriving on the DB9 are lost, as on the board.

## Wi-Fi (PerryNet v1)

After `OUT &FBD1,33`, the two ports carry SLIP-framed PerryNet v1 frames.
The card replies with the same details as a board running firmware 1.0.0:

- **HELLO:** version 1.0, 512-byte payloads, 8 channels, 2 listeners,
  feature flags `7F`, name `PerryNet Pico W`.
- **Commands:** PING, RESET_DEVICE, WIFI_GET/SET/CONNECT/DISCONNECT/STATUS/DIAG,
  SETTINGS_SAVE, DNS_RESOLVE, TCP_OPEN/CLOSE/SEND/RECV, TCP_LISTEN/LISTEN_CLOSE,
  UDP_OPEN/CLOSE/SEND, UART_GET/SET and TIME_GET.
- **Events:** READY, WIFI_UP, WIFI_DOWN, TCP_ACCEPT, TCP_CLOSED, TCP_ERROR,
  and incoming TCP_DATA and UDP_DATA frames.
- **Backpressure:** a reply or event is sent only when a whole worst-case
  frame fits in the receive queue. Reading makes room, and held-back replies
  follow in order.
- **Push and pull:** a TCP channel in push mode sends at most 32 bytes every
  120 ms. In pull mode a TCP_RECV returns up to 511 bytes.
- **One open at a time:** while a DNS_RESOLVE or TCP_OPEN is in progress,
  another one gets BUSY. Either gives up after 15 seconds.

### The simulated network

- **Saved network:** the board has one, `picotron_ssid` (default `1984`).
  It joins at power-up unless `picotron_autojoin=false`.
- **Joining:** a join, at power-up or on WIFI_CONNECT, takes two seconds of
  emulated time and ends with a WIFI_UP event.
- **Any name connects:** there is no radio to model, so a join with any
  non-empty network name succeeds. WIFI_DISCONNECT turns the radio off.
- **Addresses:** the emulated network is the host's loopback. The board
  reports IP `127.0.0.1`, mask `255.0.0.0`, signal -48 dBm and a local MAC
  `02:19:84:23:2D:57`.
- **DNS, TCP_OPEN and UDP_SEND** use the host's network, so the CPC reaches
  whatever the host can reach. Name lookups run on a worker thread, so a slow
  resolver does not stall the emulation.
- **TCP_LISTEN** accepts connections on `127.0.0.1` only. A CPC server is
  reachable from the host, not from your LAN.
- **UDP_OPEN** binds on all interfaces, so the CPC can send to other hosts.
- **Settings last for the session.**
  - WIFI_SET and SETTINGS_SAVE keep the new network until 1984 restarts.
  - RESET_DEVICE goes back to what was last saved.
  - UART_SET changes only the value UART_GET reports. An unsaved change falls
    back to 9600 after five seconds without a frame, as on the board.
- **Clock:** TIME_GET returns the host's clock once the board has been
  online.

## Configuration

`~/.config/1984/1984.conf`, section `[hardware]`:

```
mx4=true
picotron=true              # fit the card; turns usifac (and perryfi) off
picotron_backend=pty       # DB9: "pty" (default) or "tcp"
picotron_tcp_port=4002     # only with picotron_backend=tcp
picotron_pty_link=         # optional stable symlink to the PTY, e.g. /tmp/picotron.pty
picotron_ssid=1984         # network the board has saved; empty = none
picotron_autojoin=true     # false: Wi-Fi waits for a WIFI_CONNECT
```

The card is on the MX4 bus, so it is only fitted with `mx4=true`.

In the overlay (F9 → Extensions):

- **PICOTRON/232/W** turns the card on and off. While running, the row
  shows the selected stream and the Wi-Fi state, for example
  `RS232 115200, Wi-Fi up`.
- **PICOTRON DB9** switches the DB9 between PTY and TCP.
- Turning the card on takes out the USIfAC and the Wi-Fi Modem, and turning
  the USIfAC on takes out the PICOTRON.

The card has two lights in the LED bar:

- **DB9 (red/green split):** follows the RS232 wire, as the board's own TX
  and RX LEDs do. Red lights for bytes arriving on the DB9, green for bytes
  leaving it. Control replies such as `SPEED:9600` never cross the wire, so
  they don't light it. Bytes arriving while Wi-Fi is selected still light
  red, even though the card throws them away.
- **Wi-Fi (white):** blinks while Wi-Fi is in use: PerryNet frames between
  the CPC and the card, and data on the card's network sockets. The real
  board has no such light. It is there so you can tell the two streams
  apart.

The card is not available on Windows, and it is always off in the
`--web` session service. Otherwise an anonymous browser session could
use it to open sockets on the host.

## What is not emulated

- **Bus timing:** the board's WAIT safety fault, cycles lost when port
  accesses come too close together, and the speed limits that PICOTERM's
  bus pacing works around. On 1984 every access succeeds.
- **The rest of the board's firmware:** its USB console, the `sysinst`
  setup screen, settings saved to flash, and the TCP-to-RS232 bridge build.
- **The radio itself:** signal strength, roaming, failed or partial joins
  and real DHCP are not simulated.
- **Other port aliases:** addresses outside `&FBD0..&FBDF` that the board's
  partial decode would also answer.

## Smoke test from BASIC

```basic
10 OUT &FBD1,12                       ' 9600 baud: the board answers
20 FOR T=1 TO 200:NEXT
30 WHILE INP(&FBD1)=255:PRINT CHR$(INP(&FBD0));:WEND
```

The program prints `SPEED:9600`.

## Software checked against it

- ABASC USIfAC tests (`USIFAC`, `USIESC`). `SPEED:9600` appears, and bytes
  pass both ways through the PTY.
- PICOTRON diagnostics (`DIAG`):
  - **P** passes: identity, 9600 and 19200 set and read back, and the
    original speed restored.
  - **L** passes all 256 byte values with the PTY looped back on the host.
- NETTEST:
  - HELLO, both PINGs, CRC, Wi-Fi status and diagnostics pass.
  - With `picotron_autojoin=false`, the retry reports `RETRY CONNECTED`.
- PICOTERM:
  - Telnet over Wi-Fi to a local TCP server.
  - The RS232 terminal through the PTY.
  - **R** rejoins Wi-Fi.
- PICO4EWEN connects to a local TCP server over Wi-Fi.

## Implementation

- `src/picotron.c` holds the registers and the DB9.
- `src/picotron_net.c` is the PerryNet device. It was written from the
  PerryNet protocol description and the board's documented behaviour.
- `src/serial_host.c` is the host PTY/TCP end of the DB9.
- `tests/test_picotron.c` drives all three through the two CPC ports,
  against real loopback sockets.

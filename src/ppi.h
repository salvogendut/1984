#pragma once
#include "types.h"

/*
 * Intel 8255 PPI — Programmable Peripheral Interface
 *
 * Port A (input):  PSG data bus / keyboard row data
 * Port B (input):  cassette data in, CRTC VSYNC, printer busy, hardware sense bits
 * Port C (output): keyboard row select (bits 0-3), PSG control (bits 6-7),
 *                  cassette write / motor (bits 4-5)
 */

typedef struct {
    u8 port_a;         /* current latch */
    u8 port_b;
    u8 port_c;
    u8 control;        /* mode control word */
    u8 input_a;        /* value currently driven onto external port A pins */

    u8 kbd_row;        /* keyboard matrix row selected by port C bits 0-3 */
    bool vsync_signal; /* fed from CRTC */
    u8 tape_level;     /* cassette data input level, OR'd into Port B bit 7 */
    bool plus;         /* PPI integrated into the Plus ASIC */
} PPI;

void ppi_init(PPI *p, bool plus);
void ppi_write(PPI *p, u8 port, u8 val);   /* port 0-3 (A/B/C/ctrl) */
u8   ppi_read(PPI *p, u8 port);
u8   ppi_output_c(const PPI *p);           /* externally driven port C pins */
void ppi_refresh_outputs(PPI *p);
void ppi_set_port_a_input(PPI *p, u8 value);
void ppi_set_vsync(PPI *p, bool v);
void ppi_set_tape_level(PPI *p, u8 level);   /* 0x00 or 0x80 */

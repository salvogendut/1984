#pragma once

#include <stdbool.h>
#include <stdio.h>

#include "types.h"

#define CARTRIDGE_BLOCK_PAGES 32
#define CARTRIDGE_PAGE_COUNT  (3 * CARTRIDGE_BLOCK_PAGES)
#define CARTRIDGE_PAGE_SIZE   0x4000

typedef struct {
    u8 *page[CARTRIDGE_PAGE_COUNT];  /* NULL for missing CPR chunks */
    bool extended;                   /* PicoGX, more than 512 KiB */
} Cartridge;

void cartridge_init(Cartridge *cart);
void cartridge_destroy(Cartridge *cart);
/* Load into a fresh cartridge. Destroy a successful load before reuse. */
int  cartridge_load(Cartridge *cart, const char *path);
int  cartridge_load_file(Cartridge *cart, FILE *file);

bool      cartridge_page_present(const Cartridge *cart, unsigned page);
const u8 *cartridge_page(const Cartridge *cart, unsigned page);

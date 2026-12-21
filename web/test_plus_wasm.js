"use strict";

// Exercise the Z80 bus and Plus interrupt line with a small, sparse CPR.
const assert = require("node:assert/strict");
const create6128 = require("./dist/6128.js");

function testCartridge() {
  const boot = Buffer.from([
    0x01, 0x80, 0xdf, 0xed, 0x49, // OUT to DF80h, map slot 0 at C000h
    0x3a, 0xfd, 0xff,             // LD A,(FFFDh), next fetch from cb64
  ]);
  const page = Buffer.alloc(256);
  page.set([0xc3, 0x40, 0x00], boot.length); // JP 0040h
  page.set([0x3e, 0xaa, 0x32, 0x01, 0x80, 0x76], 0x38); // IRQ marker, HALT
  const unlock = [0xff, 0x00, 0xff, 0x77, 0xb3, 0x51, 0xa8, 0xd4, 0x62,
                  0x39, 0x9c, 0x46, 0x2b, 0x15, 0x8a, 0xcd, 0xee];
  page.set([
    0x0e, 0x9f, 0xed, 0x49,             // select upper slot 31
    0x3a, 0x00, 0xc0, 0x32, 0x00, 0x80, // copy cb95 marker to 8000h
    0x31, 0x00, 0xc0, 0xed, 0x56,       // LD SP,C000h / IM 1
    0x06, 0xbc,                         // unlock the ASIC via BCxxh
    ...unlock.flatMap(v => [0x3e, v, 0xed, 0x79]),
    0x01, 0xb8, 0x7f, 0xed, 0x49,       // RMR2, map ASIC registers
    0x21, 0x30, 0x40, 0x22, 0x00, 0x90, // DMA program at 9000h, INT + STOP
    0x21, 0x00, 0x90, 0x22, 0x00, 0x6c, // DMA0 source
    0x3e, 0x01, 0x32, 0x0f, 0x6c,       // start DMA0 with interrupts masked
    0x3a, 0x0f, 0x6c, 0xe6, 0x40, 0x28, 0xf9, // wait for DCSR bit 6
    0x0e, 0x90, 0xed, 0x49,             // RMR bit 4 resets the raster IRQ
    0xfb, 0x00, 0xf3, 0x76,             // EI / NOP / DI / HALT
  ], 0x40);

  function chunk(name, data) {
    const header = Buffer.alloc(8);
    header.write(name);
    header.writeUInt32LE(data.length, 4);
    return Buffer.concat([header, data, Buffer.alloc(data.length & 1)]);
  }
  const cpr = Buffer.concat([
    Buffer.from("RIFF\0\0\0\0AMS!"),
    chunk("cb00", boot),
    chunk("cb64", page),
    chunk("cb95", Buffer.from([0x5a])),
  ]);
  cpr.writeUInt32LE(cpr.length - 8, 4);
  return cpr;
}

create6128().then(m => {
  m.FS.writeFile("/plus.cpr", testCartridge());
  assert.equal(m.ccall("poc_load_cartridge", "number", ["string"], ["/plus.cpr"]), 0);
  m._poc_step();
  assert.equal(m._poc_debug_mem_read(0x8000), 0x5a, "PicoGX must switch both ROMs");
  assert.equal(m._poc_debug_mem_read(0x8001), 0xaa, "RMR must preserve DMA0 IRQ");
  m._poc_debug_disassemble(0, 4); // reads the entire address space
  assert.equal(m._poc_debug_mem_read(0xc000), 0x5a, "inspection must keep block 2");
  m._poc_reset();
  assert.equal(m._poc_debug_mem_read(0), 0x01, "reset must restore cb00");
  console.log("Plus cartridge and DMA IRQ WASM tests passed");
}).catch(error => {
  console.error(error);
  process.exit(1);
});

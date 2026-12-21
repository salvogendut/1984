"use strict";

// Exercise the real Z80, interrupt path and framebuffer without game media.
const assert = require("node:assert/strict");
const create6128 = require("./dist/6128.js");

function rasterSnapshot(type, plus) {
  const sna = new Uint8Array(256 + 65536);
  sna.set(Buffer.from("MV - SNA"));
  sna[0x10] = 3;
  sna[0x22] = 0x80; // SP = 8000h
  sna[0x24] = 0x40; // PC = 4000h
  sna[0x25] = 1;    // IM 1
  sna[0x2e] = 3;
  sna[0x32] = 0x0b; // pen 3 white
  sna[0x3f] = 0x14; // black border
  sna[0x40] = 0x0d; // Mode 1, RAM under both ROMs
  sna.set([63, 40, 46, 0x8e, 38, 0, 25, 30, 0, 7, 0, 0, 0x30, 0], 0x43);
  sna[0x6b] = 64;
  sna[0x6d] = plus ? 4 : 2;
  sna[0xa4] = type;
  sna[0xa6] = 0x30;
  const ram = sna.subarray(256);
  ram.fill(0xff, 0xc000); // solid pen 3
  ram.set([
    0x01, 0x4c, 0x7f, // LD BC,7F4Ch
    0x16, 0x52,       // LD D,52h
    0x3e, 0x75,       // LD A,75h
    0x21, 0x00, 0x50, // LD HL,5000h
    0xfb, 0x76,       // EI / HALT
    0xc3, 0x00, 0x40, // JP 4000h
  ], 0x4000);
  ram[0x5000] = 0x4b;
  ram.set([
    0xed, 0x49,       // OUT (C),C   red
    0xed, 0x51,       // OUT (C),D   green
    0xd3, 0x00,       // OUT (00h),A blue
    0x06, 0x80,       // LD B,80h
    0xed, 0xa3,       // OUTI        white
    0xc9,
  ], 0x38);
  return sna;
}

function checkSplits(m, model, type, plus, offset, roundTrip = false) {
  assert.equal(m._poc_init_model(model, 0), 0);
  m.FS.writeFile("/raster.sna", rasterSnapshot(type, plus));
  assert.equal(m.ccall("poc_load_snapshot", "number", ["string"], ["/raster.sna"]), 0);
  if (roundTrip) {
    assert.equal(m.ccall("poc_save_snapshot", "number", ["string"], ["/saved.sna"]), 0);
    assert.equal(m.ccall("poc_load_snapshot", "number", ["string"], ["/saved.sna"]), 0);
  }
  for (let i = 0; i < 4; i++) m._poc_step();

  const w = m._poc_width(), h = m._poc_height();
  const base = m._poc_pixels() >>> 2;
  let lines = 0;
  for (let y = 0; y < h; y++) {
    const row = m.HEAPU32.subarray(base + w * y, base + w * (y + 1));
    const red = row.indexOf(0xff0000);
    if (red < 0) continue;
    const left = row.indexOf(0xffffff);
    assert.equal(red - left, offset, `model ${model} type ${type} line ${y}`);
    assert.equal(row.indexOf(0x00ff00), red + 64);
    assert.equal(row.indexOf(0x0000ff), red + 128);
    assert.equal(row.indexOf(0xffffff, red), red + 240);
    lines++;
  }
  assert.ok(lines > 0, "IM 1 handler must run during display");
}

create6128().then(m => {
  // HSYNC ends at 46 + 14. Five clocks for IM 1 place the first OUT at
  // character 1 on a discrete CRTC or 2 on Type 3. Add two clocks and
  // the ink phase from the Compendium §9.2.2.
  for (const type of [0, 1, 2]) checkSplits(m, 0, type, false, 3 * 16 + 8);
  checkSplits(m, 0, 3, false, 4 * 16 + 8);
  checkSplits(m, 1, 3, true, 4 * 16 + 5);
  checkSplits(m, 1, 1, false, 3 * 16 + 8); // classic snapshot on Plus
  checkSplits(m, 1, 1, false, 3 * 16 + 8, true);
  console.log("Gate Array raster timing WASM tests passed");
}).catch(error => {
  console.error(error);
  process.exit(1);
});

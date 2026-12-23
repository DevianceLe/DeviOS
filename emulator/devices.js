/* devices.js -- the chips of the machine (machine.js): 8259 interrupt
 * controllers, 8254 timer, CMOS clock, 8042 keyboard and mouse, COM1, PCI
 * with an Intel e1000 network card.  No local APIC: DeviOS runs on one
 * processor with the 8259s.  The ACPI tables are machine.js's. */
'use strict';

const PIT_HZ = 1193182;
const KEYS1 = { Escape: 1, Digit1: 2, Digit2: 3, Digit3: 4, Digit4: 5, Digit5: 6, Digit6: 7, Digit7: 8, Digit8: 9, Digit9: 10, Digit0: 11, Minus: 12, Equal: 13, Backspace: 14, Tab: 15,
  KeyQ: 16, KeyW: 17, KeyE: 18, KeyR: 19, KeyT: 20, KeyY: 21, KeyU: 22, KeyI: 23, KeyO: 24, KeyP: 25, BracketLeft: 26, BracketRight: 27, Enter: 28, ControlLeft: 29,
  KeyA: 30, KeyS: 31, KeyD: 32, KeyF: 33, KeyG: 34, KeyH: 35, KeyJ: 36, KeyK: 37, KeyL: 38, Semicolon: 39, Quote: 40, Backquote: 41, ShiftLeft: 42, Backslash: 43,
  KeyZ: 44, KeyX: 45, KeyC: 46, KeyV: 47, KeyB: 48, KeyN: 49, KeyM: 50, Comma: 51, Period: 52, Slash: 53, ShiftRight: 54, NumpadMultiply: 55, AltLeft: 56, Space: 57, CapsLock: 58,
  F1: 59, F2: 60, F3: 61, F4: 62, F5: 63, F6: 64, F7: 65, F8: 66, F9: 67, F10: 68, NumLock: 69, ScrollLock: 70, Numpad7: 71, Numpad8: 72, Numpad9: 73, NumpadSubtract: 74,
  Numpad4: 75, Numpad5: 76, Numpad6: 77, NumpadAdd: 78, Numpad1: 79, Numpad2: 80, Numpad3: 81, Numpad0: 82, NumpadDecimal: 83, IntlBackslash: 86, F11: 87, F12: 88,
  NumpadEnter: 0x11C, ControlRight: 0x11D, NumpadDivide: 0x135, AltRight: 0x138, Home: 0x147, ArrowUp: 0x148, PageUp: 0x149, ArrowLeft: 0x14B, ArrowRight: 0x14D, End: 0x14F,
  ArrowDown: 0x150, PageDown: 0x151, Insert: 0x152, Delete: 0x153, MetaLeft: 0x15B, MetaRight: 0x15C, ContextMenu: 0x15D };

Object.assign(Machine.prototype, {
  initDevices() {
    this.pic = [0, 1].map((i) => ({ base: 8 + i * 0x68, imr: 0xff, irr: 0, isr: 0, lines: 0, icw: 0, rr: 0 }));
    this.pit = [0, 1, 2].map(() => ({ mode: 0, reload: 65536, lo: -1, start: 0, latch: -1, rhi: 0, acc: 3 })); this.p61 = 0; this.nextTick = Infinity; this.tickMs = 0;
    this.cmosI = 0; this.cmosB = 2;
    this.kq = []; this.ks = { cfg: 0x47, cmd: 0, kexp: 0, mexp: 0, mon: false, kon: true, rates: [], id: 0, out: 0, aux: 0, full: false };
    this.mx = { dx: 0, dy: 0, dz: 0, b: 0, sent: 0 };
    this.uart = { ier: 0, lcr: 0, mcr: 0, scr: 0, line: '' };
    this.pciA = 0; this.bar0 = E1000; this.pciCmd = 0; this.pciLine = E1000_IRQ;
    this.nic = { r: new Uint32Array(0x8000 >> 2), rxq: [] };
    const m = this.o.mac || [0x52, 0x54, 0, 0xde, 0x71, 5]; this.mac = m;
    this.nic.r[0x5400 >> 2] = (m[0] | m[1] << 8 | m[2] << 16 | m[3] << 24) >>> 0; this.nic.r[0x5404 >> 2] = (m[4] | m[5] << 8 | 0x80000000) >>> 0;
    this.nic.r[2] = 0x80083;                       /* link up, full duplex, 1 Gb/s */
  },
  /* ------------------------------------------------ 8259 */
  irqLine(n, on) {
    const p = this.pic[n >> 3], b = 1 << (n & 7);
    if (on) { if (!(p.lines & b)) { p.irr |= b; } p.lines |= b; } else { p.lines &= ~b; p.irr &= ~b; }
    if (on) this.i32[S_IRQ >> 2] = 1;
  },
  irqPulse(n) { this.pic[n >> 3].irr |= 1 << (n & 7); this.i32[S_IRQ >> 2] = 1; },
  picPend(p) { const r = p.irr & ~p.imr; for (let i = 0; i < 8; i++) { if (p.isr >> i & 1) return -1; if (r >> i & 1) return i; } return -1; },
  irqReady() {
    const s = this.pic[1], m = this.pic[0]; if (!(m.irr | s.irr)) return false;
    if (this.picPend(s) >= 0) m.irr |= 4; else m.irr &= ~4;
    return this.picPend(m) >= 0;
  },
  irqTake() {
    if (!this.irqReady()) return -1; const m = this.pic[0]; let i = this.picPend(m);
    m.isr |= 1 << i; if (i !== 2) { m.irr &= ~(1 << i); return m.base + i; }
    const s = this.pic[1]; i = this.picPend(s); s.isr |= 1 << i; s.irr &= ~(1 << i); if (s.lines >> i & 1) s.lvl = 1; return s.base + i;
  },
  picW(k, a, v) {
    const p = this.pic[k];
    if (a) { if (p.icw === 1) { p.base = v & 0xf8; p.icw = 2; } else if (p.icw === 2) p.icw = 3; else if (p.icw === 3) p.icw = 0; else p.imr = v; return; }
    if (v & 0x10) { p.icw = 1; p.imr = 0; p.isr = 0; p.irr = 0; return; }
    if (v & 8) { if (v & 2) p.rr = v & 1; return; }
    if (v & 0x20) { let i = v & 7; if (!(v & 0x40)) { i = 0; while (i < 8 && !(p.isr >> i & 1)) i++; } if (i < 8) { p.isr &= ~(1 << i); if (k === 1 && i === 3 && p.lines & 8) p.irr |= 8; } }
  },
  /* ------------------------------------------------ 8254 */
  pitCount(c) { const t = this.pit[c], el = Math.floor((this.o.now() - t.start) * PIT_HZ / 1000); return t.mode === 0 ? (t.reload - el) & 0xffff : t.reload - el % t.reload; },
  pitW(c, v) {
    const t = this.pit[c];
    if (t.acc === 3 && t.lo < 0) { t.lo = v; return; }
    const n = t.acc === 3 ? t.lo | v << 8 : t.acc === 1 ? v : v << 8; t.lo = -1; t.reload = n || 65536; t.start = this.o.now();
    if (c === 0) { this.tickMs = t.reload * 1000 / PIT_HZ; this.nextTick = t.start + this.tickMs; }
  },
  timers() {
    const now = this.o.now();
    if (now >= this.nextTick) { this.irqPulse(0); this.nextTick += this.tickMs; if (this.nextTick < now) this.nextTick = now + this.tickMs; }
  },
  nextTimer() { return this.nextTick - this.o.now(); },
  /* ------------------------------------------------ 8042 */
  kbUpdate() {
    const k = this.ks; if (k.full) return;
    if (!this.kq.length && k.mon) this.mousePacket();
    if (!this.kq.length) return;
    const [b, aux] = this.kq.shift(); k.out = b; k.aux = aux; k.full = true;
    if (k.cfg & (aux ? 2 : 1)) this.irqPulse(aux ? 12 : 1);
  },
  kbPut(aux, ...b) { for (const x of b) this.kq.push([x, aux]); this.kbUpdate(); },
  key(code, down) { const s = KEYS1[code]; if (!s || this.kq.length > 9000) return false; const b = s & 0x7f | (down ? 0 : 0x80); if (s & 0x100) this.kbPut(0, 0xE0, b); else this.kbPut(0, b); return true; },
  mouse(dx, dy, dz, buttons) { const m = this.mx; m.dx += dx; m.dy += dy; m.dz += dz; if (buttons !== m.b) { if (this.ks.mon) this.mousePacket(true); m.b = buttons; } if (this.ks.mon) this.kbUpdate(); },
  mousePacket(force) {
    const m = this.mx, max = force ? 40 : 1; let n = 0;
    while ((m.dx || m.dy || m.dz || m.b !== m.sent || force) && n++ < max) {
      force = false;
      const c = (v, l) => Math.max(-l, Math.min(l, v)), x = c(m.dx, 255), y = c(-m.dy, 255), z = c(m.dz, 7);
      m.dx -= x; m.dy += y; m.dz -= z; m.sent = m.b;
      this.kq.push([8 | m.b & 7 | (x < 0 ? 16 : 0) | (y < 0 ? 32 : 0), 1], [x & 255, 1], [y & 255, 1]);
      if (this.ks.id === 3) this.kq.push([z & 255, 1]); else if (this.ks.id === 4) this.kq.push([z & 15 | (m.b & 0x18) << 1, 1]);
    }
  },
  kbCmd(v) {
    const k = this.ks; k.cmd = 0;
    switch (v) {
      case 0x20: this.kbPut(0, k.cfg); break; case 0x60: case 0xD4: case 0xD1: case 0xD2: case 0xD3: k.cmd = v; break;
      case 0xAA: this.kbPut(0, 0x55); break; case 0xAB: case 0xA9: this.kbPut(0, 0); break;
      case 0xA7: k.cfg |= 0x20; break; case 0xA8: k.cfg &= ~0x20; break; case 0xAD: k.cfg |= 0x10; break; case 0xAE: k.cfg &= ~0x10; break;
      case 0xFE: this.onReset(); break;
    }
  },
  kbData(v) {
    const k = this.ks, c = k.cmd; k.cmd = 0;
    if (c === 0x60) { k.cfg = v; return; }
    if (c === 0xD2) { this.kbPut(0, v); return; } if (c === 0xD3) { this.kbPut(1, v); return; } if (c === 0xD1) return;
    if (c === 0xD4) {
      if (k.mexp) { if (k.mexp === 0xF3) { k.rates.push(v); const r = k.rates.slice(-3).join(); if (r === '200,100,80') k.id = 3; else if (r === '200,200,80' && k.id === 3) k.id = 4; } k.mexp = 0; this.kbPut(1, 0xFA); return; }
      if (v === 0xFF) { k.id = 0; k.mon = false; this.kbPut(1, 0xFA, 0xAA, 0); } else if (v === 0xF2) this.kbPut(1, 0xFA, k.id);
      else if (v === 0xE9) this.kbPut(1, 0xFA, k.mon ? 0x20 : 0, 2, 100);
      else { if (v === 0xF3 || v === 0xE8) k.mexp = v; else if (v === 0xF4) { this.mx.dx = this.mx.dy = this.mx.dz = 0; k.mon = true; } else if (v === 0xF5 || v === 0xF6) k.mon = false; this.kbPut(1, 0xFA); }
      return;
    }
    if (k.kexp) { k.kexp = 0; this.kbPut(0, 0xFA); return; }
    if (v === 0xFF) this.kbPut(0, 0xFA, 0xAA); else if (v === 0xF2) this.kbPut(0, 0xFA, 0xAB, 0x83); else { if (v === 0xED || v === 0xF0 || v === 0xF3) k.kexp = v; this.kbPut(0, 0xFA); }
  },
  onReset() { this.dead = 'restart'; },
  /* ------------------------------------------------ CMOS clock (BCD, 24 h, UTC) */
  cmosR(r) {
    const d = new Date(this.o.wall ? this.o.wall() : Date.now()), b = (v) => Math.floor(v / 10) << 4 | v % 10;
    switch (r) { case 0: return b(d.getUTCSeconds()); case 2: return b(d.getUTCMinutes()); case 4: return b(d.getUTCHours()); case 6: return d.getUTCDay() + 1; case 7: return b(d.getUTCDate()); case 8: return b(d.getUTCMonth() + 1);
      case 9: return b(d.getUTCFullYear() % 100); case 0x32: return 0x20; case 0x0A: return 0x26; case 0x0B: return this.cmosB; case 0x0D: return 0x80; }
    return 0;
  },
  /* ------------------------------------------------ PCI: a host bridge and the network card at 00:03.0 */
  pciR(a) {
    const dev = a >> 11 & 31, r = a & 0xfc; if (!(a >>> 31) || a & 0xff0700) return 0xffffffff;
    if (dev === 0) return r === 0 ? 0x12378086 : r === 8 ? 0x06000002 : r === 4 ? 0x02000007 : 0;
    if (dev !== 3 || this.o.nonic) return 0xffffffff;
    switch (r) { case 0: return 0x100E8086; case 4: return this.pciCmd; case 8: return 0x02000003; case 0x10: return this.bar0; case 0x2C: return 0x11001AF4; case 0x3C: return this.pciLine | 0x100; } return 0;
  },
  pciWr(a, v, sz, sh) {
    if ((a >> 11 & 31) !== 3 || a & 0xff0700) return; const r = a & 0xfc;
    if (sz < 4) { const m = (sz === 1 ? 0xff : 0xffff) << sh; v = this.pciR(a) & ~m | v << sh & m; }
    if (r === 4) this.pciCmd = v & 0x407; else if (r === 0x10) this.bar0 = v === -1 || v >>> 0 === 0xffffffff ? 0xfffe0000 : (v & 0xfffe0000) >>> 0; else if (r === 0x3C) this.pciLine = v & 255;
  },
  /* ------------------------------------------------ ports */
  ioR(p, sz) {
    switch (p) {
      case 0x20: case 0xA0: { const c = this.pic[p >> 7]; return c.rr ? c.isr : c.irr; }
      case 0x21: return this.pic[0].imr; case 0xA1: return this.pic[1].imr;
      case 0x40: case 0x42: { const t = this.pit[p & 3], v = t.latch >= 0 ? t.latch : this.pitCount(p & 3); t.rhi ^= 1; if (!t.rhi) { const r = v >> 8 & 255; t.latch = -1; return r; } if (t.latch < 0) t.latch = v; return v & 255; }
      case 0x60: { const k = this.ks, v = k.out; k.full = false; this.kbUpdate(); return v; }
      case 0x61: { const t = this.pit[2], out = this.o.now() - t.start >= t.reload * 1000 / PIT_HZ; return this.p61 & 3 | (out ? 0x20 : 0) | (this.o.now() * 66 & 1 ? 0x10 : 0); }
      case 0x64: this.kbUpdate(); return 0x14 | (this.ks.full ? 1 : 0) | (this.ks.full && this.ks.aux ? 0x20 : 0);
      case 0x71: return this.cmosR(this.cmosI);
      case 0x3FD: return 0x60; case 0x3FA: return 1; case 0x3FE: return 0xB0; case 0x3F9: return this.uart.ier; case 0x3FB: return this.uart.lcr; case 0x3FC: return this.uart.mcr; case 0x3FF: return this.uart.scr; case 0x3F8: return 0;
      case 0xCF8: return this.pciA;
      case 0x80: return 0;
    }
    if (p >= 0xCFC && p < 0xD00) return this.pciR(this.pciA) >>> (8 * (p & 3)) & (sz === 4 ? -1 : sz === 2 ? 0xffff : 0xff);
    return sz === 1 ? 0xff : sz === 2 ? 0xffff : 0xffffffff;
  },
  ioW(p, v, sz) {
    switch (p) {
      case 0x20: this.picW(0, 0, v); return; case 0x21: this.picW(0, 1, v); return; case 0xA0: this.picW(1, 0, v); return; case 0xA1: this.picW(1, 1, v); return;
      case 0x40: this.pitW(0, v); return; case 0x42: this.pitW(2, v); return;
      case 0x43: { const c = v >> 6; if (c === 3) return; const t = this.pit[c]; if (!(v & 0x30)) { t.latch = this.pitCount(c); t.rhi = 0; } else { t.acc = v >> 4 & 3; t.mode = v >> 1 & 7; t.lo = -1; t.rhi = 0; t.latch = -1; if (c === 0) this.nextTick = Infinity; } return; }
      case 0x60: this.kbData(v); return; case 0x64: this.kbCmd(v); return; case 0x61: this.p61 = v; return;
      case 0x70: this.cmosI = v & 0x7f; return; case 0x71: if (this.cmosI === 0x0B) this.cmosB = v; return;
      case 0x3F8: if (!(this.uart.lcr & 0x80)) { if (v === 10) { this.o.onSerial(this.uart.line); this.uart.line = ''; } else if (v !== 13) this.uart.line += String.fromCharCode(v); } return;
      case 0x3F9: this.uart.ier = v; return; case 0x3FB: this.uart.lcr = v; return; case 0x3FC: this.uart.mcr = v; return; case 0x3FF: this.uart.scr = v; return;
      case 0xCF8: this.pciA = v >>> 0; return; case 0xCF9: if (v & 4) this.onReset(); return;
      case 0x604: case 0xB004: if (v & 0x2000) this.dead = 'off'; return;
    }
    if (p >= 0xCFC && p < 0xD00) this.pciWr(this.pciA, v, sz, 8 * (p & 3));
  },
  /* ------------------------------------------------ memory-mapped registers: the network card */
  mmioR(pa, sz) {
    const o = pa - this.bar0; if (o < 0 || o >= 0x20000) return pa >= LAPIC && pa < LAPIC + 4096 ? 0 : 0xffffffff;
    const r = this.nic.r;
    if (o === 0xC0) { const v = r[0xC0 >> 2]; r[0xC0 >> 2] = 0; this.nicIrq(); return v; }
    if (o === 0x14) return r[5];
    return o < 0x8000 ? r[o >> 2] >>> (8 * (o & 3)) : 0;
  },
  mmioW(pa, v, sz) {
    const o = pa - this.bar0; if (o < 0 || o >= 0x8000) return; const r = this.nic.r; v >>>= 0;
    switch (o) {
      case 0x00: r[0] = v & ~0x04000000; if (v & 0x04000000) { r[0xC0 >> 2] = r[0xD0 >> 2] = r[0x100 >> 2] = r[0x400 >> 2] = 0; this.nicIrq(); } return;
      case 0x14: { const a = v >> 8 & 0xff, m = this.mac; r[5] = (0x10 | (a < 3 ? m[2 * a] | m[2 * a + 1] << 8 : 0) << 16) >>> 0; return; }
      case 0xC0: r[o >> 2] &= ~v; this.nicIrq(); return;
      case 0xC8: r[0xC0 >> 2] |= v; this.nicIrq(); return;
      case 0xD0: r[o >> 2] |= v; this.nicIrq(); return;
      case 0xD8: r[0xD0 >> 2] &= ~v; this.nicIrq(); return;
      case 0x3818: r[o >> 2] = v; this.nicTx(); return;
      case 0x2818: r[o >> 2] = v; this.nicRx(); return;
    }
    r[o >> 2] = v;
  },
  nicIrq() { this.irqLine(this.pciLine & 15, !!(this.nic.r[0xC0 >> 2] & this.nic.r[0xD0 >> 2])); },
  nicTx() {
    const r = this.nic.r; if (!(r[0x400 >> 2] & 2)) return; const n = r[0x3808 >> 2] >> 4; let h = r[0x3810 >> 2]; const base = r[0x3800 >> 2]; let guard = n;
    while (h !== r[0x3818 >> 2] && guard-- > 0) {
      const d = HOSTRAM + base + h * 16, addr = this.u32[d >> 2], len = this.u16[(d + 8) >> 1];
      if (addr + len <= this.ramSize && len) { const f = this.u8.slice(HOSTRAM + addr, HOSTRAM + addr + len); if (this.o.onPacket) this.o.onPacket(f); }
      this.touch(base + h * 16, 16); this.u8[d + 12] |= 1; h = (h + 1) % n;
    }
    r[0x3810 >> 2] = h; r[0xC0 >> 2] |= 1; this.nicIrq();
  },
  /* a frame from the network */
  receive(f) { if (this.nic.rxq.length < 50000) this.nic.rxq.push(f); this.nicRx(); },
  nicRx() {
    const r = this.nic.r, q = this.nic.rxq; if (!q.length) return; if (!(r[0x100 >> 2] & 2)) { q.length = 0; return; }
    const n = r[0x2808 >> 2] >> 4, base = r[0x2800 >> 2]; let h = r[0x2810 >> 2], got = 0;
    while (q.length && h !== r[0x2818 >> 2]) {
      const f = q.shift(), d = HOSTRAM + base + h * 16, addr = this.u32[d >> 2], len = Math.max(60, f.length);
      if (addr + len <= this.ramSize) { this.touch(addr, len); this.u8.fill(0, HOSTRAM + addr, HOSTRAM + addr + len); this.u8.set(f, HOSTRAM + addr); }
      this.touch(base + h * 16, 16); this.u16[(d + 8) >> 1] = len; this.u8[d + 13] = 0; this.u8[d + 12] = 7; h = (h + 1) % n; got = 1;
    }
    r[0x2810 >> 2] = h; if (got) { r[0xC0 >> 2] |= 0x80; this.nicIrq(); }
  },
});

/* machine.js -- the PC around the processor (cpu.js): memory, page tables,
 * interrupts, the rare instructions, and the devices DeviOS talks to:
 * 8259, 8254, local APIC timer, CMOS clock, 8042 keyboard and mouse, COM1,
 * PCI with an e1000 network card, and a linear frame buffer.
 *
 * new Machine({ ram, width, height, kernel, rdisk, cmdline?, onSerial, onPacket, now }) */
'use strict';

const TSC_KHZ = 1000000;                  /* the guest's TSC runs at 1 GHz */
const LFB = 0xE0000000, LAPIC = 0xFEE00000, E1000 = 0xFEB00000, E1000_IRQ = 11;
const EXIT_FAULT = { fault: 1 };

class Machine {
  constructor(o) {
    this.o = o; this.ramSize = (o.ram || 192) << 20; this.w = o.width; this.h = o.height;
    this.fbSize = (this.w * this.h * 4 + 4095) & ~4095;
    this.fbHost = HOSTRAM + this.ramSize;
    this.mem = new WebAssembly.Memory({ initial: (this.fbHost + this.fbSize + 65535) >> 16 });
    const b = this.mem.buffer;
    this.u8 = new Uint8Array(b); this.u16 = new Uint16Array(b); this.u32 = new Uint32Array(b); this.i32 = new Int32Array(b); this.u64 = new BigUint64Array(b);
    this.R = new BigUint64Array(b, 0, 16);
    this.table = new WebAssembly.Table({ element: 'anyfunc', initial: 4096 }); this.nfn = 0;
    const base = new WebAssembly.Instance(new WebAssembly.Module(baseModule()), { e: { m: this.mem, t: this.table } }).exports;
    this.run_ = base.run; this.flagsF = base.flags;
    const e = { m: this.mem, flags: base.flags, mulhu: base.mulhu, mulhs: base.mulhs };
    for (const s of [1, 2, 4, 8]) { e['sl' + s] = (lo, hi) => this.slowLoad(lo, hi, s); e['ss' + s] = (lo, hi) => this.slowStore(lo, hi, s); }
    this.env = { e };
    this.pflag = new Uint8Array((this.ramSize >>> 12) + 1);          /* 1 holds translated code, 2 a page table */
    this.slowCache = new Map(); this.regions = new Map(); this.pageCode = new Map();             /* pa * 4 + ctx -> entry; page -> { keys, bits } */
    this.cs = 8; this.cpl = 0; this.cr0 = 0x80010033; this.cr2 = 0n; this.cr3 = 0x1000; this.cr4 = 0x20; this.kroot = 0; this.ucr3 = -1; this.ptDirty = 1;
    this.msr = new Map([[0x1B, 0xFEE00900n], [0xC0000080, 0x500n]]);
    this.idt = 0n; this.idtl = 0; this.gdt = 0n; this.gdtl = 0; this.tr = 0; this.trBase = 0n; this.ldtr = 0;
    this.halted = false; this.shadow = 0; this.dead = null; this.stats = { regions: 0, bytes: 0, slow: 0, ints: 0, faults: 0, flush: 0 };
    this.t0 = o.now(); this.tscLast = 0;
    this.fbDirty = true;
    this.initDevices(); this.reset();
  }
  reset() {
    const o = this.o, dv = new DataView(this.mem.buffer);
    const P = (pa) => HOSTRAM + pa;
    /* the first 4 GiB, 2 MiB pages, as stage 2 (anim.asm) leaves them */
    this.u64[P(0x1000) >> 3] = 0x2003n;
    for (let i = 0; i < 4; i++) this.u64[(P(0x2000) >> 3) + i] = BigInt(0x3003 + i * 0x1000);
    for (let i = 0; i < 2048; i++) this.u64[(P(0x3000) >> 3) + i] = BigInt(i) * 0x200000n + 0x83n;
    this.u8.set(o.kernel, P(0x100000));
    const rd = (this.ramSize - ((o.rdisk.length + 4095) & ~4095)) & ~0xfffff;
    this.u8.set(o.rdisk, P(rd)); this.rdAddr = rd;
    /* memory map, boot-info block (kernel/bootinfo.h) */
    dv.setUint32(P(0xA000), 3, true); dv.setUint32(P(0xA004), 0x30323845, true);
    [[0, 0x9F000, 1], [0x100000, rd - 0x100000, 1], [rd, this.ramSize - rd, 2]].forEach(([a, l, t], i) => {
      const q = P(0xA008 + i * 24); dv.setUint32(q, a, true); dv.setUint32(q + 8, l, true); dv.setUint32(q + 16, t, true); dv.setUint32(q + 20, 1, true); });
    /* just enough ACPI for "Shut down": RSDP, RSDT, FADT (PM1a control at port 0x604) and a DSDT with \\_S5_ */
    const tab = (at, sig, body) => { const n = 36 + body.length, h = P(at); for (let i = 0; i < 4; i++) this.u8[h + i] = sig.charCodeAt(i); dv.setUint32(h + 4, n, true); this.u8[h + 8] = 1; for (let i = 0; i < 6; i++) this.u8[h + 10 + i] = 'DEVIOS'.charCodeAt(i); this.u8.set(body, h + 36); let c = 0; for (let i = 0; i < n; i++) c += this.u8[h + i]; this.u8[h + 9] = -c; };
    const fa = new Uint8Array(80), fd = new DataView(fa.buffer); fd.setUint32(4, 0xE0200, true); fd.setUint32(28, 0x604, true); fa[53] = 2;
    tab(0xE0200, 'DSDT', [8, 0x5F, 0x53, 0x35, 0x5F, 0x12, 6, 4, 0, 0, 0, 0, 0]); tab(0xE0100, 'FACP', fa); tab(0xE0040, 'RSDT', [0, 1, 0xE, 0]);
    this.u8.set([0x52, 0x53, 0x44, 0x20, 0x50, 0x54, 0x52, 0x20, 0, 0x44, 0x45, 0x56, 0x49, 0x4F, 0x53, 0, 0x40, 0, 0xE, 0], P(0xE0000)); let rs = 0; for (let i = 0; i < 20; i++) rs += this.u8[P(0xE0000) + i]; this.u8[P(0xE0008)] = -rs;
    const bi = P(0x520);
    [0x49425644, 3, LFB].forEach((v, i) => dv.setUint32(bi + i * 4, v, true));
    dv.setUint16(bi + 12, this.w, true); dv.setUint16(bi + 14, this.h, true); dv.setUint16(bi + 16, this.w * 4, true); dv.setUint16(bi + 18, 0x144, true);
    dv.setUint32(bi + 20, rd, true); dv.setUint32(bi + 24, 4000000, true); dv.setUint32(bi + 28, (o.rdisk.length + 511) >> 9, true);
    this.rip = 0x100000n; this.R[4] = 0x7000n; this.i32[S_FL >> 2] = 0; this.flushAll();
  }
  get rip() { return this.u64[S_RIP >> 3]; }
  set rip(v) { this.u64[S_RIP >> 3] = BigInt.asUintN(64, v); }

  /* ---------------------------------------------------------- time */
  tsc() { let t = Math.floor((this.o.now() - this.t0) * TSC_KHZ); if (t <= this.tscLast) t = this.tscLast + 20; return this.tscLast = t; }

  /* ---------------------------------------------------------- page tables */
  flushCtx(c) { this.u8.fill(0xff, TLB + c * 0x8000, TLB + (c + 1) * 0x8000); this.u8.fill(0xff, JC + c * 0x10000, JC + (c + 1) * 0x10000); }
  flushAll() { this.flushCtx(0); this.flushCtx(1); this.flushCtx(2); this.setCtx(); }
  flushJc() { this.u8.fill(0xff, JC, JC + 0x30000); }
  setCtx() { this.i32[S_CTX >> 2] = this.ctx = !this.kroot || this.cr3 === this.kroot ? 0 : this.cpl === 3 ? 2 : 1; }
  setCr3(v) {
    const n = Number(v & 0xffffffff000n);
    if (!this.kroot) { this.cr3 = n; this.flushAll(); return; }
    if (n === this.kroot) { if (this.cr3 === n) { this.stats.flush++; this.flushCtx(0); } }
    else if (n !== this.ucr3 || this.ptDirty) { this.flushCtx(1); this.flushCtx(2); this.ucr3 = n; this.ptDirty = 0; this.stats.flush++; }
    this.cr3 = n; this.setCtx();
  }
  /* acc: 1 write, 2 user, 4 fetch.  A physical address, or -1 after recording the page fault */
  walk(lo, hi, acc) {
    lo >>>= 0; hi >>>= 0;
    const u32 = this.u32, watch = this.cr3 !== this.kroot && this.kroot; let t = this.cr3, rw = 1, us = 1, nx = 0, big = 0, e = 0;
    const ix = [hi >>> 7 & 511, (hi & 0x7f) << 2 | lo >>> 30, lo >>> 21 & 511, lo >>> 12 & 511];
    const top = hi >>> 15; if (top !== 0 && top !== 0x1ffff) { this.fault(13, 0); return -1; }
    for (let l = 0; l < 4; l++) {
      if (t >= this.ramSize) return this.pf(lo, hi, acc, 0);
      if (watch && !(this.pflag[t >>> 12] & 2)) this.watchPt(t);
      const q = (HOSTRAM + t + ix[l] * 8) >> 2, el = u32[q], eh = u32[q + 1];
      if (!(el & 1)) return this.pf(lo, hi, acc, 0);
      rw &= el >> 1; us &= el >> 2; nx |= eh >>> 31; e = q;
      t = (eh & 0xfffff) * 4294967296 + ((el & 0xfffff000) >>> 0);
      if (l && l < 3 && el & 0x80) { big = l; break; }
      if (!(el & 0x20)) u32[q] = el | 0x20;
    }
    if (acc & 2 && !us || acc & 1 && !rw && (acc & 2 || this.cr0 & 0x10000) || acc & 4 && nx) return this.pf(lo, hi, acc, 1);
    const el = u32[e], want = 0x20 | (acc & 1 ? 0x40 : 0);
    if ((el & want) !== want) u32[e] = el | want;
    if (big === 2) return t - t % 0x200000 + (lo & 0x1fffff);
    if (big === 1) return t - t % 0x40000000 + (lo & 0x3fffffff);
    return t + (lo & 0xfff);
  }
  watchPt(t) {
    this.pflag[t >>> 12] |= 2;
    for (let c = 0; c < 3; c++) this.dropWrite(c, t);
  }
  dropWrite(c, pa) { /* the identity view of this page */
    const q = (TLB + c * 0x8000 + 0x4000 + ((pa >>> 12) & (TLBN - 1)) * 16) >> 2;
    this.u32[q] = this.u32[q + 1] = 0xffffffff;
  }
  dropWriteAll(pa) { /* every view: match the host address */
    for (let c = 0; c < 3; c++) for (let i = 0, q = (TLB + c * 0x8000 + 0x4000) >> 2; i < TLBN; i++, q += 4)
      if (((this.u32[q] + this.i32[q + 2]) >>> 0) === HOSTRAM + pa) this.u32[q] = this.u32[q + 1] = 0xffffffff;
  }
  pf(lo, hi, acc, p) { this.cr2 = BigInt(hi) << 32n | BigInt(lo); return this.fault(14, p | (acc & 1 ? 2 : 0) | (acc & 2 ? 4 : 0) | (acc & 4 ? 16 : 0)); }
  fault(vec, err) { this.flt = { vec, err }; this.i32[S_FAULT >> 2] = 1; return -1; }
  host(pa) { return pa < this.ramSize ? HOSTRAM + pa : pa >= LFB && pa < LFB + this.fbSize ? this.fbHost + (pa - LFB) : -1; }

  slowLoad(lo, hi, sz) {
    lo >>>= 0; const u = this.cpl === 3 ? 2 : 0, off = lo & 4095;
    if (off + sz > 4096) {
      let v = 0n; for (let i = 0; i < sz; i++) { const l = lo + i, pa = this.walk(l, l > 0xffffffff ? hi + 1 : hi, u); if (pa < 0) return; const h = this.host(pa); v |= BigInt(h < 0 ? this.mmioR(pa, 1) & 255 : this.u8[h]) << BigInt(i * 8); }
      this.u64[S_TMP >> 3] = v; return;
    }
    const pa = this.walk(lo, hi, u); if (pa < 0) return;
    const h = this.host(pa);
    if (h < 0) { this.u32[S_TMP >> 2] = this.mmioR(pa, sz); this.u32[(S_TMP >> 2) + 1] = sz === 8 ? this.mmioR(pa + 4, 4) : 0; return; }
    const q = (TLB + this.ctx * 0x8000 + (lo >>> 12 & (TLBN - 1)) * 16) >> 2;
    this.u32[q] = lo & 0xfffff000; this.u32[q + 1] = hi; this.i32[q + 2] = h - lo | 0;
    this.u64[S_TMP >> 3] = sz === 1 ? BigInt(this.u8[h]) : sz === 8 && !(h & 7) ? this.u64[h >> 3] : this.rdHost(h, sz);
  }
  rdHost(h, sz) { let v = 0n; for (let i = sz - 1; i >= 0; i--) v = v << 8n | BigInt(this.u8[h + i]); return v; }
  slowStore(lo, hi, sz) {
    lo >>>= 0; const acc = this.cpl === 3 ? 3 : 1, off = lo & 4095, T = S_TMP;
    if (off + sz > 4096) {
      const h = []; for (let i = 0; i < sz; i++) { const l = lo + i, pa = this.walk(l, l > 0xffffffff ? hi + 1 : hi, acc); if (pa < 0) return; h.push(pa); }
      for (let i = 0; i < sz; i++) { const x = this.host(h[i]); if (x < 0) this.mmioW(h[i], this.u8[T + i], 1); else { this.touch(h[i], 1); this.u8[x] = this.u8[T + i]; } }
      return;
    }
    const pa = this.walk(lo, hi, acc); if (pa < 0) return;
    const h = this.host(pa);
    if (h < 0) { this.mmioW(pa, this.u32[T >> 2], sz === 8 ? 4 : sz); if (sz === 8) this.mmioW(pa + 4, this.u32[(T >> 2) + 1], 4); return; }
    if (pa >= LFB) this.fbDirty = true;
    if (pa < this.ramSize && this.pflag[pa >>> 12]) this.touch(pa, sz);
    else {
      const q = (TLB + this.ctx * 0x8000 + 0x4000 + (lo >>> 12 & (TLBN - 1)) * 16) >> 2;
      this.u32[q] = lo & 0xfffff000; this.u32[q + 1] = hi; this.i32[q + 2] = h - lo | 0;
    }
    for (let i = 0; i < sz; i++) this.u8[h + i] = this.u8[T + i];
  }
  /* a write that goes around the write TLB: watched pages */
  touch(pa, n) {
    for (let p = pa >>> 12; p <= (pa + n - 1) >>> 12; p++) {
      const f = this.pflag[p]; if (!f) continue;
      if (f & 2) { this.pflag[p] &= ~2; this.ptDirty = 1; }
      if (f & 1) {
        const c = this.pageCode.get(p); if (!c) { this.pflag[p] &= ~1; continue; }
        const s = p === pa >>> 12 ? pa & 4095 : 0, e = p === (pa + n - 1) >>> 12 ? (pa + n - 1) & 4095 : 4095;
        let hit = false; for (let k = s >> 5; k <= e >> 5; k++) if (c.bits[k]) { hit = true; break; }
        if (hit) { for (const k of c.keys) this.dropRegion(k); this.pageCode.delete(p); this.pflag[p] &= ~1; this.flushJc(); }
      }
    }
  }
  dropRegion(k) { this.regions.delete(k); }
  /* the frame buffer: has anything been drawn since the last call? */
  takeFrame() {
    if (!this.fbDirty) return false; this.fbDirty = false;
    for (let c = 0; c < 3; c++) for (let i = 0, q = (TLB + c * 0x8000 + 0x4000) >> 2; i < TLBN; i++, q += 4)
      if (((this.u32[q] + this.i32[q + 2]) >>> 0) >= this.fbHost && this.u32[q] !== 0xffffffff) this.u32[q] = this.u32[q + 1] = 0xffffffff;
    return true;
  }

  /* ---------------------------------------------------------- memory for execSlow */
  rd(va, sz) { va = BigInt.asUintN(64, va); this.slowLoad(Number(va & M32), Number(va >> 32n), sz); if (this.i32[S_FAULT >> 2]) throw EXIT_FAULT; return this.u64[S_TMP >> 3]; }
  wr(va, v, sz) { va = BigInt.asUintN(64, va); this.u64[S_TMP >> 3] = BigInt.asUintN(64, v); this.slowStore(Number(va & M32), Number(va >> 32n), sz); if (this.i32[S_FAULT >> 2]) throw EXIT_FAULT; }
  gp(e = 0) { this.fault(13, e); throw EXIT_FAULT; }

  /* ---------------------------------------------------------- translated code */
  lookup() {
    const rip = this.rip, lo = Number(rip & M32), hi = Number(rip >> 32n), acc = 4 | (this.cpl === 3 ? 2 : 0);
    const pa = this.walk(lo, hi, acc); if (pa < 0) return false;
    if (pa >= this.ramSize) { this.dead = 'code outside memory at ' + rip.toString(16); return false; }
    const key = pa * 4 + this.ctx, page = rip & ~4095n;
    let e = this.regions.get(key);
    if (!e || e.page !== page) {
      const p0 = pa - (lo & 4095); let p1 = -1;
      const fetch = (i) => {
        if (i < 4096) return this.u8[HOSTRAM + p0 + i];
        if (p1 < 0) { const v = page + 4096n; p1 = this.walk(Number(v & M32), Number(v >> 32n), acc); if (p1 < 0) { this.i32[S_FAULT >> 2] = 0; throw EXIT_FAULT; } }
        return this.u8[HOSTRAM + p1 + i - 4096];
      };
      let r;
      try { r = translate(page, lo & 4095, this.ctx, fetch); }
      catch (x) { if (x === EXIT_FAULT) { this.fault(14, this.flt.err); return false; } if (x.gp) { this.fault(13, 0); return false; } throw x; }
      if (this.nfn >= (this.o.codeMax || 12000)) this.dropCode();
      const f = new WebAssembly.Instance(new WebAssembly.Module(r.bytes), this.env).exports.f;
      if (this.nfn === this.table.length) this.table.grow(4096);
      const fi = this.nfn++; this.table.set(fi, f); this.stats.regions++; this.stats.bytes += r.bytes.length;
      const keys = r.starts.map((o) => (p0 + o) * 4 + this.ctx);
      r.starts.forEach((o, i) => { if (i === undefined) return; const k = keys[i], old = this.regions.get(k); if (!old || old.page !== page || o === (lo & 4095)) this.regions.set(k, { page, fi, b: i }); });
      this.mark(p0, keys, r.ins, 0); if (p1 >= 0) this.mark(p1, keys, r.ins, 4096);
      e = this.regions.get(key);
    }
    const q = (JC + this.ctx * 0x10000 + (((lo ^ Number(rip >> 12n & M32)) & (JCN - 1)) << 4)) >> 2;
    this.u32[q] = lo; this.u32[q + 1] = hi; this.u32[q + 2] = e.fi; this.u32[q + 3] = e.b;
    return true;
  }
  /* the table keeps every function alive, also those whose page has changed: from time to time start over */
  dropCode() {
    for (const p of this.pageCode.keys()) this.pflag[p] &= ~1;
    this.regions.clear(); this.pageCode.clear(); this.slowCache.clear(); for (let i = 0; i < this.nfn; i++) this.table.set(i, null);
    this.nfn = 0; this.flushJc(); this.stats.drops = (this.stats.drops || 0) + 1;
  }
  mark(p, keys, ins, base) {
    const n = p >>> 12; let c = this.pageCode.get(n);
    if (!c) this.pageCode.set(n, c = { keys: new Set(), bits: new Uint8Array(128) });
    for (const k of keys) c.keys.add(k);
    for (const I of ins.values()) for (let o = I.o; o < I.o + I.len; o++) { const x = o - base; if (x >= 0 && x < 4096) c.bits[x >> 5] = 1; }
    if (!(this.pflag[n] & 1)) { this.pflag[n] |= 1; this.dropWriteAll(p); }
  }

  /* ---------------------------------------------------------- interrupts */
  eflags() { return this.flagsF(this.i32[S_CCOP >> 2], this.u64[S_CCDST >> 3], this.u64[S_CCSRC >> 3]) | this.i32[S_FL >> 2] | 2; }
  setEflags(v) { this.i32[S_CCOP >> 2] = 0; this.u64[S_CCDST >> 3] = BigInt(v & 0x8D5); this.i32[S_FL >> 2] = v & 0x277700; }
  interrupt(vec, err, soft) {
    if (!soft) this.stats.ints++;
    if (this.trace) this.trace(vec, err);
    const old = { rip: this.rip, cs: this.cs, fl: this.eflags(), sp: this.R[4], cpl: this.cpl };
    this.halted = false;
    try {
      this.cpl = 0; this.setCtx();
      const g = this.idt + BigInt(vec * 16), g0 = this.rd(g, 8), g1 = this.rd(g + 8n, 8);
      if (!(g0 >> 47n & 1n)) throw new Error('no gate');
      if (soft && old.cpl > Number(g0 >> 45n & 3n)) { this.cpl = old.cpl; this.setCtx(); this.interrupt(13, vec * 8 + 2); return; }
      const ist = Number(g0 >> 32n & 7n), typ = Number(g0 >> 40n & 15n);
      let sp = ist ? this.rd(this.trBase + BigInt(0x24 + (ist - 1) * 8), 8) : old.cpl ? this.rd(this.trBase + 4n, 8) : old.sp;
      sp &= ~15n;
      const push = (v) => { sp -= 8n; this.wr(sp, v, 8); };
      push(old.cpl ? 0x23n : 0x10n); push(old.sp); push(BigInt(old.fl)); push(BigInt(old.cs)); push(old.rip);
      if (err !== undefined) push(BigInt(err));
      this.R[4] = sp; this.cs = Number(g0 >> 16n & 0xffffn) & ~3;
      this.rip = g0 & 0xffffn | (g0 >> 48n & 0xffffn) << 16n | (g1 & M32) << 32n;
      this.i32[S_FL >> 2] &= typ === 14 ? ~0x4300 : ~0x4100;
    } catch (x) {
      if (x !== EXIT_FAULT && x.message !== 'no gate') throw x;
      this.i32[S_FAULT >> 2] = 0;
      this.dead = `triple fault: vector ${vec} at ${old.rip.toString(16)} (cr2 ${this.cr2.toString(16)}, then ${x === EXIT_FAULT ? 'a fault while entering its handler' : 'no handler'})`;
    }
  }

  /* ---------------------------------------------------------- the rare instructions */
  execSlow() {
    this.stats.slow++;
    const at = this.rip;
    const fetch = (i) => { const v = at + BigInt(i), pa = this.walk(Number(v & M32), Number(v >> 32n & M32), 4 | (this.cpl === 3 ? 2 : 0)); if (pa < 0) throw EXIT_FAULT; return this.u8[HOSTRAM + pa]; };
    const pk = this.walk(Number(at & M32), Number(at >> 32n), 4 | (this.cpl === 3 ? 2 : 0)); if (pk < 0) throw EXIT_FAULT;
    let I = this.slowCache.get(pk); const pc = this.pflag[pk >>> 12];
    if (!I || !(pc & 1) || I.gen !== this.pageCode.get(pk >>> 12)) { I = decode(fetch); I.gen = this.pageCode.get(pk >>> 12); this.slowCache.set(pk, I); }
    const next = at + BigInt(I.len), R = this.R, k = I.k === 'slow' ? I.n : I.k;
    if (this.opcount) this.opcount[k] = (this.opcount[k] || 0) + 1;
    const ea = (m) => { let a = m.disp; if (m.rip) a += next; else { if (m.base >= 0) a += R[m.base]; if (m.index >= 0) a += R[m.index] << BigInt(m.scale); } if (m.a32) a &= M32; if (m.seg) a += this.u64[(m.seg === 1 ? S_FS : S_GS) >> 3]; return a; };
    const get = (o, sz) => { const mask = (1n << BigInt(8 * sz)) - 1n; return o.m ? this.rd(ea(o), sz) : o.i !== undefined ? o.i & mask : o.h !== undefined ? R[o.h] >> 8n & 255n : R[o.r] & mask; };
    const put = (o, v, sz) => { if (o.m) this.wr(ea(o), v, sz); else if (o.h !== undefined) R[o.h] = R[o.h] & ~0xff00n | (v & 255n) << 8n; else if (sz >= 4) R[o.r] = sz === 4 ? v & M32 : v; else { const mask = (1n << BigInt(8 * sz)) - 1n; R[o.r] = R[o.r] & ~mask | v & mask; } };
    const E = I.M || { r: I.rm };
    const priv = () => { if (this.cpl) this.gp(); };
    const edxeax = (v) => { R[0] = v & M32; R[2] = v >> 32n & M32; };
    switch (k) {
      case 'hlt': priv(); this.halted = true; break;
      case 'sti': this.i32[S_FL >> 2] |= 0x200; this.shadow = 1; break;
      case 'clc': case 'stc': case 'cmc': { const f = this.eflags(); this.setEflags(k === 'clc' ? f & ~1 : k === 'stc' ? f | 1 : f ^ 1); break; }
      case 'sahf': this.setEflags(this.eflags() & ~0xD5 | Number(R[0] >> 8n & 0xD5n)); break;
      case 'lahf': R[0] = R[0] & ~0xff00n | BigInt(this.eflags() & 0xD7) << 8n; break;
      case 'popf': { const v = Number(this.rd(R[4], 8) & M32); R[4] += 8n; const keep = this.cpl ? 0x3200 : 0; this.setEflags(v & ~keep | this.eflags() & keep); break; }
      case 'in': case 'out': {
        if (this.cpl) this.gp();
        const port = I.port < 0 ? Number(R[2] & 0xffffn) : I.port;
        if (k === 'in') put({ r: 0 }, BigInt(this.ioR(port, I.os) >>> 0), I.os); else this.ioW(port, Number(get({ r: 0 }, I.os)), I.os);
        break;
      }
      case 'rdtsc': edxeax(BigInt(this.tsc())); break;
      case 'cpuid': this.cpuid(); break;
      case 'rdmsr': { priv(); const m = Number(R[1] & M32); edxeax(m === 0x10 ? BigInt(this.tsc()) : m === 0xC0000100 ? this.u64[S_FS >> 3] : m === 0xC0000101 ? this.u64[S_GS >> 3] : this.msr.get(m) || 0n); break; }
      case 'wrmsr': {
        priv(); const m = Number(R[1] & M32), v = (R[2] & M32) << 32n | R[0] & M32; this.msr.set(m, v);
        if (m === 0xC0000100) this.u64[S_FS >> 3] = v; else if (m === 0xC0000101) this.u64[S_GS >> 3] = v;
        else if (m === 0xC0000082 && !this.kroot) { this.kroot = this.cr3; this.ptDirty = 1; this.flushAll(); }
        break;
      }
      case 'syscall': {
        if (this.cpl !== 3) this.gp();
        const f = this.eflags(); R[1] = next; R[11] = BigInt(f); this.rip = this.msr.get(0xC0000082);
        this.setEflags(f & ~Number(this.msr.get(0xC0000084) || 0n)); this.cs = Number((this.msr.get(0xC0000081) || 0n) >> 32n & 0xfffcn); this.cpl = 0; this.setCtx(); return;
      }
      case 'iret': {
        const sp = R[4], ip = this.rd(sp, 8), cs = Number(this.rd(sp + 8n, 8) & 0xffffn), fl = Number(this.rd(sp + 16n, 8) & M32), nsp = this.rd(sp + 24n, 8);
        this.setEflags(fl); this.rip = ip; R[4] = nsp; this.cs = cs; this.cpl = cs & 3; this.setCtx(); return;
      }
      case 'retf': { const ip = this.rd(R[4], 8), cs = Number(this.rd(R[4] + 8n, 8) & 0xffffn); R[4] += 16n; this.rip = ip; this.cs = cs; return; }
      case 'int': this.rip = next; this.interrupt(I.vec, undefined, 1); return;
      case 'movrc': { priv(); const c = I.reg; R[I.rm] = c === 0 ? BigInt(this.cr0) & M32 : c === 2 ? this.cr2 : c === 3 ? BigInt(this.cr3) : c === 4 ? BigInt(this.cr4) : 0n; break; }
      case 'movcr': { priv(); const c = I.reg, v = R[I.rm]; if (c === 0) { this.cr0 = Number(v & M32) | 0; this.flushAll(); } else if (c === 2) this.cr2 = v; else if (c === 3) this.setCr3(v); else if (c === 4) { this.cr4 = Number(v & M32); this.flushAll(); } break; }
      case 'movrd': case 'movdr': if (k === 'movrd') R[I.rm] = I.reg === 7 ? 0x400n : I.reg === 6 ? 0xffff0ff0n : 0n; break;
      case 'grp6': { const r = I.reg & 7;
        if (r === 3) { priv(); const s = Number(get(E, 2)), d = this.gdt + BigInt(s & ~7), a = this.rd(d, 8), h = this.rd(d + 8n, 8); this.tr = s; this.trBase = a >> 16n & 0xffffffn | (a >> 56n & 255n) << 24n | (h & M32) << 32n; }
        else if (r === 2) this.ldtr = Number(get(E, 2)); else if (r === 1) put(E, BigInt(this.tr), 2); else if (r === 0) put(E, BigInt(this.ldtr), 2); else this.ud(); break; }
      case 'grp7': { const r = I.reg & 7;
        if (I.mod !== 3) {
          const a = ea(I.M);
          if (r === 2 || r === 3) { priv(); const l = Number(this.rd(a, 2)), b = this.rd(a + 2n, 8); if (r === 2) { this.gdt = b; this.gdtl = l; } else { this.idt = b; this.idtl = l; } }
          else if (r < 2) { this.wr(a, BigInt(r ? this.idtl : this.gdtl), 2); this.wr(a + 2n, r ? this.idt : this.gdt, 8); }
          else if (r === 7) { priv(); this.flushPage(a); } else this.ud();
        } else if (r === 7 && (I.rm & 7) === 0) { priv(); const g = this.u64[S_GS >> 3]; this.u64[S_GS >> 3] = this.msr.get(0xC0000102) || 0n; this.msr.set(0xC0000102, g); }
        else if (r === 7 && (I.rm & 7) === 1) { edxeax(BigInt(this.tsc())); R[1] = 0n; }
        else this.ud(); break; }
      case 'grp9': if (I.mod === 3 && (I.reg & 7) >= 6) {
          const x = new Uint32Array(2); (globalThis.crypto || require('crypto').webcrypto).getRandomValues(x);
          put(E, BigInt(x[0]) << 32n | BigInt(x[1]), I.os); this.setEflags(this.eflags() & ~0x8D5 | 1); break;
        }
        if (I.mod !== 3 && (I.reg & 7) === 1) { const a = ea(I.M);
          if (I.os === 8) { const l = this.rd(a, 8), h = this.rd(a + 8n, 8), eq = l === R[0] && h === R[2]; if (eq) { this.wr(a, R[3], 8); this.wr(a + 8n, R[1], 8); } else { R[0] = l; R[2] = h; } this.setEflags(this.eflags() & ~64 | (eq ? 64 : 0)); }
          else { const v = this.rd(a, 8), eq = v === ((R[2] & M32) << 32n | R[0] & M32); if (eq) this.wr(a, (R[1] & M32) << 32n | R[3] & M32, 8); else edxeax(v); this.setEflags(this.eflags() & ~64 | (eq ? 64 : 0)); }
          break; }
        this.ud(); break;
      case 'grp15': { const r = I.reg & 7; if (I.mod === 3) { this.ud(); break; } const a = ea(I.M);
        if (r === 0) { for (let i = 0n; i < 512n; i += 8n) this.wr(a + i, i === 0n ? 0x37fn : i === 24n ? 0x1f80n : 0n, 8); } else if (r === 1 || r === 2) { /* fxrstor, ldmxcsr: nothing is kept */ } else if (r === 3) this.wr(a, 0x1f80n, 4); else this.ud(); break; }
      case 'fpu': case 'clts': case 'wbinvd': break;
      case 'movsr': put(E, BigInt(I.reg === 1 ? this.cs : this.cpl ? 0x23 : 0x10), E.m ? 2 : I.os); break;
      case 'movrs': if (I.reg === 4) this.u64[S_FS >> 3] = 0n; else if (I.reg === 5) this.u64[S_GS >> 3] = 0n; get(E, 2); break;
      case 'movs': case 'stos': case 'lods': case 'scas': case 'cmps': if (!this.string(k, I)) return; break;
      case 'div': this.divide(I, get(I.s, I.os)); break;
      case 'shd': case 'shift': this.oddShift(I, get, put); break;
      default: this.ud();
    }
    this.rip = next;
  }
  ud() { this.fault(6, undefined); throw EXIT_FAULT; }
  flushPage(a) { const l = Number(a & M32) >>> 12 & (TLBN - 1); for (let c = 0; c < 3; c++) for (const w of [0, 0x4000]) { const q = (TLB + c * 0x8000 + w + l * 16) >> 2; this.u32[q] = this.u32[q + 1] = 0xffffffff; } this.flushJc(); }
  divide(I, v) {
    const sz = I.os, R = this.R, n = BigInt(8 * sz), mask = (1n << n) - 1n;
    let lo = R[0] & mask, hi = sz === 1 ? 0n : R[2] & mask, a = sz === 1 ? R[0] & 0xffffn : hi << n | lo;
    const de = () => { this.fault(0, undefined); throw EXIT_FAULT; };
    if (v === 0n) de(); let q, r;
    if (I.sg) { a = BigInt.asIntN(16 * sz, a); v = BigInt.asIntN(8 * sz, v); q = a / v; r = a % v; if (q !== BigInt.asIntN(8 * sz, q)) de(); } else { q = a / v; r = a % v; if (q > mask) de(); }
    q &= mask; r &= mask;
    if (sz === 1) R[0] = R[0] & ~0xffffn | r << 8n | q; else if (sz === 2) { R[0] = R[0] & ~0xffffn | q; R[2] = R[2] & ~0xffffn | r; } else { R[0] = q; R[2] = r; }
  }
  oddShift(I, get, put) { /* rcl, rcr and the 16-bit shld, shrd */
    const sz = I.os, w = 8 * sz, W = BigInt(w); let f = this.eflags(), v = get(I.d, sz);
    if (I.k === 'shd') { const n = get(I.t, 1) & 31n; if (!n) return; const s = get(I.s, sz); let r, c;
      if (I.a === 0) { const x = v << W | s; r = x << n >> W & 0xffffn; c = v >> (W - n) & 1n; } else { const x = s << W | v; r = x >> n & 0xffffn; c = v >> (n - 1n) & 1n; }
      put(I.d, r, sz); this.setEflags(f & ~0x8D5 | Number(c) | (r === 0n ? 64 : 0) | (r >> 15n ? 128 : 0) | ((r ^ v) >> 15n & 1n ? 2048 : 0)); return; }
    let n = Number(get(I.s, 1)) & (sz === 8 ? 63 : 31); if (sz < 4) n %= w + 1; if (!n) { if (sz === 4) put(I.d, v, 4); return; }
    const M = (1n << (W + 1n)) - 1n; let x = BigInt(f & 1) << W | v; const s = BigInt(I.a === 2 ? n : w + 1 - n);
    x = (x << s | x >> (W + 1n - s)) & M; const r = x & (1n << W) - 1n, c = Number(x >> W);
    put(I.d, r, sz); const top = Number(r >> (W - 1n)), nx = Number(r >> (W - 2n) & 1n);
    this.setEflags(f & ~0x801 | c | (I.a === 2 ? top ^ c : top ^ nx) << 11);
  }
  /* string instructions.  False = not finished (the count is in rcx): run it again */
  string(k, I) {
    const R = this.R, sz = I.os, back = this.i32[S_FL >> 2] & 0x400, st = BigInt(back ? -sz : sz), rep = I.rep;
    const segb = I.seg ? this.u64[(I.seg === 1 ? S_FS : S_GS) >> 3] : 0n;
    let n = rep ? R[1] : 1n; if (n === 0n) return true;
    if (!back && (k === 'movs' || k === 'stos') && rep) {
      let left = Number(n > 0x1000000n ? 0x1000000n : n) * sz; const u = this.cpl === 3 ? 2 : 0;
      while (left > 0) {
        const d = R[7], dl = Number(d & M32), s = R[6] + segb, sl = Number(s & M32);
        let c = Math.min(left, 4096 - (dl & 4095)); if (k === 'movs') c = Math.min(c, 4096 - (sl & 4095));
        if (c < sz || c % sz) { if (c >= sz) c -= c % sz; else { const v = k === 'movs' ? this.rd(s, sz) : R[0] & (1n << BigInt(8 * sz)) - 1n; this.wr(d, v, sz); R[7] = d + st; if (k === 'movs') R[6] += st; R[1]--; left -= sz; continue; } }
        const sp = k === 'movs' ? this.walk(sl, Number(s >> 32n), u) : 0; if (sp < 0) throw EXIT_FAULT;
        const dp = this.walk(dl, Number(d >> 32n), u | 1); if (dp < 0) throw EXIT_FAULT;
        const dh = this.host(dp), sh = k === 'movs' ? this.host(sp) : 0;
        if (dh < 0 || sh < 0) { const v = k === 'movs' ? this.rd(s, sz) : R[0] & (1n << BigInt(8 * sz)) - 1n; this.wr(d, v, sz); R[7] = d + st; if (k === 'movs') R[6] += st; R[1]--; left -= sz; continue; }
        if (dp < this.ramSize) { if (this.pflag[dp >>> 12]) this.touch(dp, c); } else this.fbDirty = true;
        if (k === 'movs') {
          if (sh < dh && sh + c > dh) { for (let i = 0; i < c; i += sz) this.u8.copyWithin(dh + i, sh + i, sh + i + sz); } else this.u8.copyWithin(dh, sh, sh + c);
          R[6] += BigInt(c);
        } else {
          const v = R[0]; if (sz === 1) this.u8.fill(Number(v & 255n), dh, dh + c);
          else if (!(dh & (sz - 1))) { if (sz === 8) this.u64.fill(v, dh >> 3, dh + c >> 3); else if (sz === 4) this.u32.fill(Number(v & M32), dh >> 2, dh + c >> 2); else this.u16.fill(Number(v & 0xffffn), dh >> 1, dh + c >> 1); }
          else for (let i = 0; i < c; i++) this.u8[dh + i] = Number(v >> BigInt(8 * (i % sz)) & 255n);
        }
        R[7] = d + BigInt(c); R[1] -= BigInt(c / sz); left -= c;
      }
      return R[1] === 0n;
    }
    for (let i = 0; i < 4096 && n > 0n; i++) {
      const s = R[6] + segb, d = R[7], mask = (1n << BigInt(8 * sz)) - 1n;
      let cmp;
      if (k === 'movs') { this.wr(d, this.rd(s, sz), sz); R[6] += st; R[7] = d + st; }
      else if (k === 'stos') { this.wr(d, R[0] & mask, sz); R[7] = d + st; }
      else if (k === 'lods') { const v = this.rd(s, sz); if (sz >= 4) R[0] = v; else R[0] = R[0] & ~mask | v; R[6] += st; }
      else {
        const a = k === 'scas' ? R[0] & mask : this.rd(s, sz), b = this.rd(d, sz);
        this.i32[S_CCOP >> 2] = CC_SUB * 4 + LG[sz]; this.u64[S_CCDST >> 3] = (a - b) & mask; this.u64[S_CCSRC >> 3] = b; cmp = a === b;
        R[7] = d + st; if (k === 'cmps') R[6] += st;
      }
      if (!rep) return true;
      n = --R[1];
      if (cmp !== undefined && cmp !== (rep === 0xF3)) return true;
    }
    return n === 0n;
  }
  cpuid() {
    const R = this.R, l = Number(R[0] & M32), txt = (s, i) => { let v = 0; for (let k = 0; k < 4; k++) v |= (s.charCodeAt(i + k) || 0) << 8 * k; return BigInt(v >>> 0); };
    let a = 0, b = 0, c = 0, d = 0; const V = 'DeviOSWebCPU', N = 'DeviOS Web Processor (runs in JavaScript)';
    if (l >= 0x80000002 && l <= 0x80000004) { const o = (l - 0x80000002) * 16; R[0] = txt(N, o); R[3] = txt(N, o + 4); R[1] = txt(N, o + 8); R[2] = txt(N, o + 12); return; }
    if (l === 0) { R[0] = 7n; R[3] = txt(V, 0); R[2] = txt(V, 4); R[1] = txt(V, 8); return; }
    if (l === 1) { a = 0x663; b = 0x10800; c = 1 << 30 | 1 << 23 | 1 << 13; d = 1 | 1 << 4 | 1 << 5 | 1 << 6 | 1 << 8 | 1 << 9 | 1 << 13 | 1 << 15 | 1 << 16 | 1 << 19 | 1 << 24 | 1 << 25 | 1 << 26; }
    else if (l === 0x80000000) a = 0x80000008;
    else if (l === 0x80000001) d = 1 << 11 | 1 << 20 | 1 << 29;
    else if (l === 0x80000007) d = 1 << 8;
    else if (l === 0x80000008) a = 0x3024;
    R[0] = BigInt(a >>> 0); R[3] = BigInt(b >>> 0); R[1] = BigInt(c >>> 0); R[2] = BigInt(d >>> 0);
  }

  /* ---------------------------------------------------------- the main loop: run for about `ms` milliseconds.
   * Returns how long the guest can sleep (0 = it is busy), or -1 when it has stopped for good. */
  run(ms) {
    const end = this.o.now() + ms, i32 = this.i32; let slices = 0;
    for (;;) {
      if (this.dead) return -1;
      this.timers();
      const now = this.o.now();
      if (this.halted) {
        if (this.irqReady() && (i32[S_FL >> 2] & 0x200)) this.halted = false;
        else { const w = this.nextTimer(); if (w > 0.3 || now >= end) return Math.max(w, 0.1); continue; }
      }
      if (now >= end && slices) return 0;
      slices++; i32[S_BUD >> 2] = 60000;
      for (;;) {
        if (this.shadow) { if (this.shadow++ > 1) this.shadow = 0; }
        if (!this.shadow && this.irqReady()) {
          if (i32[S_FL >> 2] & 0x200) { const v = this.irqTake(); if (v >= 0) this.interrupt(v); if (this.dead) break; }
        }
        i32[S_IRQ >> 2] = 0;
        const why = this.run_();
        if (why === 0) { if (i32[S_BUD >> 2] < 0) break; continue; }
        if (why === 1) { this.lookup(); if (this.dead) break; }
        else if (why === 2) { try { this.execSlow(); } catch (x) { if (x !== EXIT_FAULT) throw x; } if (this.halted) break; }
        if (i32[S_FAULT >> 2]) { i32[S_FAULT >> 2] = 0; this.stats.faults++; const f = this.flt; this.interrupt(f.vec, f.err); if (this.dead) break; }
      }
    }
  }
}


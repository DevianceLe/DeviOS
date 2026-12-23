/* cpu.js -- an x86-64 processor for web pages (DeviOS browser edition).
 *
 * There is no interpreter for ordinary code: a piece of guest code (all the
 * blocks reachable inside one 4 KiB page) is translated to one WebAssembly
 * function the first time it runs.  Rare instructions (in/out, mov cr, iret,
 * syscall, rep movs ...) leave the translated code and run in execSlow().
 *
 * Scope: 64-bit long mode, integer instructions, one CPU.  DeviOS and its
 * programs are built with -mgeneral-regs-only, so there is no SSE or x87.
 *
 * Guest memory translations live in a software TLB inside the wasm memory:
 *   context 0  the kernel's page tables          (kept while programs run)
 *   context 1  a program's tables, ring 0        (the entry stubs)
 *   context 2  a program's tables, ring 3
 * Page-table pages of programs are watched: only a write to one of them (or
 * another CR3) empties contexts 1 and 2, not every kernel entry. */
'use strict';

/* ------------------------------------------------ state in the wasm memory */
const S_RIP = 0x80, S_CCOP = 0x88, S_CCDST = 0x90, S_CCSRC = 0x98, S_FL = 0xA0,
      S_BUD = 0xA8, S_IRQ = 0xAC, S_CTX = 0xB0, S_FAULT = 0xB4, S_FS = 0xB8,
      S_GS = 0xC0, S_TMP = 0x100, TLB = 0x10000, JC = 0x40000, HOSTRAM = 0x100000;
const TLBN = 1024, JCN = 4096;
/* lazy flags: kind * 4 + log2(size) */
const CC_EFL = 0, CC_ADD = 1, CC_SUB = 2, CC_LOG = 3, CC_INC = 4, CC_DEC = 5, CC_SHL = 6, CC_SHR = 7;
const LG = { 1: 0, 2: 1, 4: 2, 8: 3 };
const I32 = 0x7f, I64 = 0x7e;

/* ------------------------------------------------ a small wasm writer */
function leb(a, v) { v >>>= 0; while (v > 127) { a.push(v & 127 | 128); v >>>= 7; } a.push(v); }
function sleb32(a, v) { v |= 0; for (;;) { const b = v & 127; v >>= 7; if ((v === 0 && !(b & 64)) || (v === -1 && (b & 64))) { a.push(b); return; } a.push(b | 128); } }
function sleb64(a, v) { v = BigInt.asIntN(64, v); if (v >= -0x40000000n && v < 0x40000000n) return sleb32(a, Number(v)); for (;;) { const b = Number(v & 127n); v >>= 7n; if ((v === 0n && !(b & 64)) || (v === -1n && (b & 64))) { a.push(b); return; } a.push(b | 128); } }
function section(out, id, body) { out.push(id); leb(out, body.length); for (let i = 0; i < body.length; i++) out.push(body[i]); }
function str(a, s) { leb(a, s.length); for (let i = 0; i < s.length; i++) a.push(s.charCodeAt(i)); }

const TYPES = [            /* the function types every module has */
  [[I32], [I32]],          /* 0 a region: block -> why it stopped */
  [[], [I32]],             /* 1 run */
  [[I32, I32], []],        /* 2 slow load / store: va low, va high */
  [[I32, I64, I64], [I32]],/* 3 flags(op, dst, src) */
  [[I64, I64], [I64]],     /* 4 mulhu / mulhs */
];
function typeSection(out) {
  const t = []; leb(t, TYPES.length);
  for (const [p, r] of TYPES) { t.push(0x60); leb(t, p.length); t.push(...p); leb(t, r.length); t.push(...r); }
  section(out, 1, t);
}
const TYPESEC = []; typeSection(TYPESEC);

/* wasm opcodes by name */
const W = { i32: {}, i64: {} };
'eqz eq ne lt_s lt_u gt_s gt_u le_s le_u ge_s ge_u'.split(' ').forEach((n, i) => { W.i32[n] = 0x45 + i; W.i64[n] = 0x50 + i; });
'clz ctz popcnt add sub mul div_s div_u rem_s rem_u and or xor shl shr_s shr_u rotl rotr'.split(' ').forEach((n, i) => { W.i32[n] = 0x67 + i; W.i64[n] = 0x79 + i; });

class Code {
  constructor() { this.b = []; this.d = 0; }
  op(...x) { for (const v of x) this.b.push(v); return this; }
  i(n) { return this.op(W.i32[n]); }
  l(n) { return this.op(W.i64[n]); }
  ci(v) { this.b.push(0x41); sleb32(this.b, v); return this; }
  cl(v) { this.b.push(0x42); sleb64(this.b, BigInt(v)); return this; }
  get(n) { this.b.push(0x20); leb(this.b, n); return this; }
  set(n) { this.b.push(0x21); leb(this.b, n); return this; }
  tee(n) { this.b.push(0x22); leb(this.b, n); return this; }
  mem(op, off) { this.b.push(op, 0); leb(this.b, off); return this; }
  wrap() { return this.op(0xa7); }
  ext() { return this.op(0xad); }
  if_(t = 0x40) { this.b.push(4, t); this.d++; return this; }
  else_() { return this.op(5); }
  end() { this.b.push(0x0b); this.d--; return this; }
  block(t = 0x40) { this.b.push(2, t); this.d++; return this; }
  loop(t = 0x40) { this.b.push(3, t); this.d++; return this; }
  br(n) { this.b.push(0x0c); leb(this.b, n); return this; }
  brif(n) { this.b.push(0x0d); leb(this.b, n); return this; }
  call(n) { this.b.push(0x10); leb(this.b, n); return this; }
}
const LD64 = { 1: 0x31, 2: 0x33, 4: 0x35, 8: 0x29 }, ST64 = { 1: 0x3c, 2: 0x3d, 4: 0x3e, 8: 0x37 };

/* ------------------------------------------------ the base module: run, flags, mulhu, mulhs */
function baseModule() {
  const out = [0, 0x61, 0x73, 0x6d, 1, 0, 0, 0]; out.push(...TYPESEC);
  const im = []; leb(im, 2);
  str(im, 'e'); str(im, 'm'); im.push(2, 0, 1);
  str(im, 'e'); str(im, 't'); im.push(1, 0x70, 0, 1);
  section(out, 2, im);
  section(out, 3, [4, 1, 3, 4, 4]);
  const ex = [4]; ['run', 'flags', 'mulhu', 'mulhs'].forEach((n, i) => { str(ex, n); ex.push(0, i); });
  section(out, 7, ex);
  const bodies = [];
  const fn = (locals, c) => { const b = []; leb(b, locals.length); for (const [n, t] of locals) { leb(b, n); b.push(t); } for (const x of c.b) b.push(x); b.push(0x0b); bodies.push(b); };
  { /* run: 0 = time is up or an interrupt, 1 = no translation, else the region's reason */
    const c = new Code(), rip = 0, e = 1;
    c.loop();
    c.ci(0).mem(0x28, S_BUD).ci(0).i('lt_s').ci(0).mem(0x28, S_IRQ).i('or').if_().ci(0).op(0x0f).end();
    c.ci(0).mem(0x29, S_RIP).tee(rip).wrap().get(rip).cl(12).l('shr_u').wrap().i('xor').ci(JCN - 1).i('and').ci(4).i('shl')
      .ci(0).mem(0x28, S_CTX).ci(16).i('shl').i('add').tee(e).mem(0x29, JC).get(rip).l('ne').if_().ci(1).op(0x0f).end();
    c.get(e).mem(0x28, JC + 12).get(e).mem(0x28, JC + 8).op(0x11, 0, 0).tee(2).op(0x45).brif(0).get(2).op(0x0f);
    c.end().op(0);
    fn([[1, I64], [2, I32]], c);
  }
  { /* flags(op, dst, src): CF 1, PF 4, AF 16, ZF 64, SF 128, OF 2048 */
    const c = new Code(), op = 0, d = 1, s = 2, sb = 3, k = 4, a = 5, cf = 6, of = 7, af = 8;
    c.get(op).ci(2).i('shr_u').tee(k).op(0x45).if_().get(d).wrap().op(0x0f).end();
    c.cl(1).cl(8).get(op).ci(3).i('and').ext().l('shl').cl(1).l('sub').l('shl').set(sb);       /* the sign bit */
    c.block().block().block().block().block().block().block();
    c.get(k).op(0x0e); leb(c.b, 7); for (const t of [0, 0, 1, 2, 3, 4, 5, 6]) leb(c.b, t); /* 0,1 add 2 sub 3 log 4 inc 5 dec 6 shl 7 shr */
    const msb = () => c.get(sb).l('and').cl(0).l('ne');
    const trunc = () => c.get(sb).cl(1).l('shl').cl(1).l('sub').l('and');
    c.end();  /* add */
    c.get(d).get(s).l('lt_u').set(cf).get(d).get(s).l('sub').set(a);
    c.get(a).get(d).l('xor').get(s).get(d).l('xor').l('and'); msb().set(of);
    c.get(a).get(d).l('xor').get(s).l('xor').wrap().ci(16).i('and').set(af).br(5);
    c.end();  /* sub */
    c.get(d).get(s).l('add'); trunc().set(a); c.get(a).get(s).l('lt_u').set(cf);
    c.get(a).get(s).l('xor').get(a).get(d).l('xor').l('and'); msb().set(of);
    c.get(a).get(d).l('xor').get(s).l('xor').wrap().ci(16).i('and').set(af).br(4);
    c.end().br(3);  /* logic */
    c.end();  /* inc */
    c.get(s).wrap().set(cf).get(d).get(sb).l('eq').set(of).get(d).cl(15).l('and').l('eqz').ci(4).i('shl').set(af).br(2);
    c.end();  /* dec */
    c.get(s).wrap().set(cf).get(d).get(sb).cl(1).l('sub').l('eq').set(of).get(d).cl(15).l('and').cl(15).l('eq').ci(4).i('shl').set(af).br(1);
    c.end();  /* shl */
    c.get(s); msb().tee(cf).get(d); msb().i('xor').set(of).br(0);
    c.end();  /* shr falls in from label 6 as well: shl has kind 6 -> tells them apart */
    c.get(k).ci(7).i('eq').if_().get(s).wrap().ci(1).i('and').set(cf).get(s).get(d).l('xor'); msb().set(of).end();
    c.get(cf).get(d).wrap().ci(255).i('and').i('popcnt').ci(1).i('and').op(0x45).ci(2).i('shl').i('or').get(af).i('or');
    c.get(d).l('eqz').ci(6).i('shl').i('or').get(d); msb().ci(7).i('shl').i('or').get(of).ci(11).i('shl').i('or');
    fn([[1, I64], [1, I32], [1, I64], [3, I32]], c);
  }
  { /* mulhu */
    const c = new Code(), a = 0, b = 1, al = 2, ah = 3, bl = 4, bh = 5, t = 6, u = 7, M = 0xffffffffn;
    c.get(a).cl(M).l('and').set(al).get(a).cl(32).l('shr_u').set(ah).get(b).cl(M).l('and').set(bl).get(b).cl(32).l('shr_u').set(bh);
    c.get(ah).get(bl).l('mul').get(al).get(bl).l('mul').cl(32).l('shr_u').l('add').set(t);
    c.get(al).get(bh).l('mul').get(t).cl(M).l('and').l('add').set(u);
    c.get(ah).get(bh).l('mul').get(t).cl(32).l('shr_u').l('add').get(u).cl(32).l('shr_u').l('add');
    fn([[6, I64]], c);
  }
  { /* mulhs = mulhu - (a<0?b:0) - (b<0?a:0) */
    const c = new Code();
    c.get(0).get(1).call(2).get(0).cl(63).l('shr_s').get(1).l('and').l('sub').get(1).cl(63).l('shr_s').get(0).l('and').l('sub');
    fn([], c);
  }
  const cs = []; leb(cs, bodies.length); for (const b of bodies) { leb(cs, b.length); for (const x of b) cs.push(x); }
  section(out, 10, cs);
  return new Uint8Array(out);
}

/* ------------------------------------------------ the decoder
 * rd(i) gives the i-th byte of the instruction (or throws a fetch fault).
 * The result: { k: kind, os: operand size, d/s: operands, len, ... }.
 * Operands: {r: n} register, {h: n} AH..BH, {m: 1, ...} memory, {i: BigInt}. */
const ALU = ['add', 'or', 'adc', 'sbb', 'and', 'sub', 'xor', 'cmp'];
function decode(rd) {
  let p = 0, rex = 0, os16 = 0, rep = 0, lock = 0, seg = 0, a32 = 0, b;
  for (;;) {
    b = rd(p++);
    if (b === 0x66) os16 = 1; else if (b === 0xF2 || b === 0xF3) rep = b; else if (b === 0xF0) lock = 1;
    else if (b === 0x64) seg = 1; else if (b === 0x65) seg = 2; else if (b === 0x67) a32 = 1;
    else if (b === 0x2E || b === 0x36 || b === 0x3E || b === 0x26) { /* no effect in 64-bit code */ }
    else break;
  }
  if ((b & 0xF0) === 0x40) { rex = b; b = rd(p++); }
  const RW = rex >> 3 & 1, RR = (rex & 4) << 1, RX = (rex & 2) << 2, RB = (rex & 1) << 3;
  let os = RW ? 8 : os16 ? 2 : 4;
  const I = { k: 'slow', n: '', os, len: 0, rep, lock, seg, a32 };
  const s8 = () => BigInt(rd(p++) << 24 >> 24), u8 = () => rd(p++);
  const s32 = () => { const v = rd(p) | rd(p + 1) << 8 | rd(p + 2) << 16 | rd(p + 3) << 24; p += 4; return BigInt(v); };
  const s16 = () => { const v = (rd(p) | rd(p + 1) << 8) << 16 >> 16; p += 2; return BigInt(v); };
  const u64 = () => { let v = 0n; for (let i = 0; i < 8; i++) v |= BigInt(rd(p + i)) << BigInt(8 * i); p += 8; return v; };
  const immz = (sz) => sz === 2 ? s16() : s32();
  let modrm = -1, mod = 0, reg = 0, rm = 0, M = null;
  const mrm = () => {
    modrm = rd(p++); mod = modrm >> 6; reg = (modrm >> 3 & 7) | RR; rm = modrm & 7;
    if (mod === 3) { rm |= RB; return; }
    M = { m: 1, base: -1, index: -1, scale: 0, disp: 0n, rip: 0, seg, a32 };
    if (rm === 4) {
      const sib = rd(p++); const ix = (sib >> 3 & 7) | RX; let bs = (sib & 7) | RB;
      if (ix !== 4) { M.index = ix; M.scale = sib >> 6; }
      if ((bs & 7) === 5 && mod === 0) M.disp = s32(); else M.base = bs;
    } else if (rm === 5 && mod === 0) { M.rip = 1; M.disp = s32(); }
    else M.base = rm | RB;
    if (mod === 1) M.disp = s8(); else if (mod === 2) M.disp = s32();
  };
  const R = (n, sz) => sz === 1 && !rex && n >= 4 && n < 8 ? { h: n - 4 } : { r: n };
  const E = (sz) => mod === 3 ? R(rm, sz) : M;
  const G = (sz) => R(reg, sz);
  const done = (k, o) => { I.k = k; if (o) Object.assign(I, o); I.len = p; if (M && M.rip) M.end = p; return I; };
  const slow = (n, o) => done('slow', Object.assign({ n, mod, reg: reg, rm, M }, o));

  if (b < 0x40 && b !== 0x0F) {
    const f = b & 7, a = ALU[b >> 3];
    if (f < 6) {
      const sz = f & 1 ? os : 1;
      if (f < 4) { mrm(); return f < 2 ? done('alu', { a, os: sz, d: E(sz), s: G(sz) }) : done('alu', { a, os: sz, d: G(sz), s: E(sz) }); }
      return done('alu', { a, os: sz, d: { r: 0 }, s: { i: f & 1 ? immz(os) : s8() } });
    }
    return slow('ud');
  }
  if (b >= 0x50 && b < 0x58) return done('push', { s: { r: b & 7 | RB }, os: os16 ? 2 : 8 });
  if (b >= 0x58 && b < 0x60) return done('pop', { d: { r: b & 7 | RB }, os: os16 ? 2 : 8 });
  if (b >= 0x70 && b < 0x80) { const o = s8(); return done('jcc', { c: b & 15, rel: o }); }
  if (b >= 0xB0 && b < 0xB8) return done('mov', { os: 1, d: R(b & 7 | RB, 1), s: { i: s8() } });
  if (b >= 0xB8 && b < 0xC0) return done('mov', { d: { r: b & 7 | RB }, s: { i: os === 8 ? u64() : immz(os) } });
  if (b > 0x90 && b < 0x98 || b === 0x90 && RB) return done('xchg', { d: { r: 0 }, s: { r: b & 7 | RB } });
  switch (b) {
    case 0x63: mrm(); return done('movx', { d: G(os), s: E(4), ss: 4, sx: 1 });
    case 0x68: return done('push', { s: { i: immz(os16 ? 2 : 4) }, os: os16 ? 2 : 8 });
    case 0x6A: return done('push', { s: { i: s8() }, os: os16 ? 2 : 8 });
    case 0x69: { mrm(); const e = E(os); return done('imul', { d: G(os), s: e, t: { i: immz(os) } }); }
    case 0x6B: { mrm(); const e = E(os); return done('imul', { d: G(os), s: e, t: { i: s8() } }); }
    case 0x80: { mrm(); return done('alu', { a: ALU[reg & 7], os: 1, d: E(1), s: { i: s8() } }); }
    case 0x81: { mrm(); return done('alu', { a: ALU[reg & 7], d: E(os), s: { i: immz(os) } }); }
    case 0x83: { mrm(); return done('alu', { a: ALU[reg & 7], d: E(os), s: { i: s8() } }); }
    case 0x84: mrm(); return done('test', { os: 1, d: E(1), s: G(1) });
    case 0x85: mrm(); return done('test', { d: E(os), s: G(os) });
    case 0x86: mrm(); return done('xchg', { os: 1, d: E(1), s: G(1) });
    case 0x87: mrm(); return done('xchg', { d: E(os), s: G(os) });
    case 0x88: mrm(); return done('mov', { os: 1, d: E(1), s: G(1) });
    case 0x89: mrm(); return done('mov', { d: E(os), s: G(os) });
    case 0x8A: mrm(); return done('mov', { os: 1, d: G(1), s: E(1) });
    case 0x8B: mrm(); return done('mov', { d: G(os), s: E(os) });
    case 0x8C: mrm(); return slow('movsr');
    case 0x8D: mrm(); return mod === 3 ? slow('ud') : done('lea', { d: G(os), s: M });
    case 0x8E: mrm(); return slow('movrs');
    case 0x8F: mrm(); return done('pop', { d: E(8), os: os16 ? 2 : 8 });
    case 0x90: return done('nop');
    case 0x98: return done('cbw');
    case 0x99: return done('cwd');
    case 0x9C: return done('pushf');
    case 0x9D: return slow('popf');
    case 0x9E: return slow('sahf');
    case 0x9F: return slow('lahf');
    case 0xA0: case 0xA1: { const sz = b & 1 ? os : 1; return done('mov', { os: sz, d: { r: 0 }, s: { m: 1, base: -1, index: -1, scale: 0, disp: a32 ? s32() & 0xffffffffn : u64(), rip: 0, seg } }); }
    case 0xA2: case 0xA3: { const sz = b & 1 ? os : 1; return done('mov', { os: sz, s: { r: 0 }, d: { m: 1, base: -1, index: -1, scale: 0, disp: a32 ? s32() & 0xffffffffn : u64(), rip: 0, seg } }); }
    case 0xA4: return slow('movs', { os: 1 }); case 0xA5: return slow('movs');
    case 0xA6: return slow('cmps', { os: 1 }); case 0xA7: return slow('cmps');
    case 0xA8: return done('test', { os: 1, d: { r: 0 }, s: { i: s8() } });
    case 0xA9: return done('test', { d: { r: 0 }, s: { i: immz(os) } });
    case 0xAA: return slow('stos', { os: 1 }); case 0xAB: return slow('stos');
    case 0xAC: return slow('lods', { os: 1 }); case 0xAD: return slow('lods');
    case 0xAE: return slow('scas', { os: 1 }); case 0xAF: return slow('scas');
    case 0xC0: { mrm(); const e = E(1); return done('shift', { os: 1, a: reg & 7, d: e, s: { i: BigInt(u8()) } }); }
    case 0xC1: { mrm(); const e = E(os); return done('shift', { a: reg & 7, d: e, s: { i: BigInt(u8()) } }); }
    case 0xD0: mrm(); return done('shift', { os: 1, a: reg & 7, d: E(1), s: { i: 1n } });
    case 0xD1: mrm(); return done('shift', { a: reg & 7, d: E(os), s: { i: 1n } });
    case 0xD2: mrm(); return done('shift', { os: 1, a: reg & 7, d: E(1), s: { r: 1 } });
    case 0xD3: mrm(); return done('shift', { a: reg & 7, d: E(os), s: { r: 1 } });
    case 0xC2: { const n = s16() & 0xffffn; return done('ret', { imm: n }); }
    case 0xC3: return done('ret', { imm: 0n });
    case 0xC6: { mrm(); const e = E(1); return done('mov', { os: 1, d: e, s: { i: s8() } }); }
    case 0xC7: { mrm(); const e = E(os); return done('mov', { d: e, s: { i: immz(os) } }); }
    case 0xC9: return done('leave');
    case 0xCB: return slow('retf');
    case 0xCC: return slow('int', { vec: 3 });
    case 0xCD: return slow('int', { vec: u8() });
    case 0xCF: return slow('iret');
    case 0xDB: case 0xD9: case 0xDD: mrm(); return slow('fpu');
    case 0xE4: return slow('in', { os: 1, port: u8() }); case 0xE5: return slow('in', { os: os16 ? 2 : 4, port: u8() });
    case 0xE6: return slow('out', { os: 1, port: u8() }); case 0xE7: return slow('out', { os: os16 ? 2 : 4, port: u8() });
    case 0xE8: { const o = s32(); return done('call', { rel: o }); }
    case 0xE9: { const o = s32(); return done('jmp', { rel: o }); }
    case 0xEB: { const o = s8(); return done('jmp', { rel: o }); }
    case 0xE3: { const o = s8(); return done('jrcxz', { rel: o }); }
    case 0xEC: return slow('in', { os: 1, port: -1 }); case 0xED: return slow('in', { os: os16 ? 2 : 4, port: -1 });
    case 0xEE: return slow('out', { os: 1, port: -1 }); case 0xEF: return slow('out', { os: os16 ? 2 : 4, port: -1 });
    case 0xF4: return slow('hlt');
    case 0xF5: return slow('cmc'); case 0xF8: return slow('clc'); case 0xF9: return slow('stc');
    case 0xFA: return done('cli');
    case 0xFB: return slow('sti');
    case 0xFC: return done('cld'); case 0xFD: return done('std');
    case 0xF6: case 0xF7: {
      const sz = b & 1 ? os : 1; mrm(); const e = E(sz); I.os = sz;
      switch (reg & 7) {
        case 0: case 1: return done('test', { d: e, s: { i: sz === 1 ? s8() : immz(sz) } });
        case 2: return done('not', { d: e }); case 3: return done('neg', { d: e });
        case 4: return done('mul', { s: e, sg: 0 }); case 5: return done('mul', { s: e, sg: 1 });
        case 6: return done('div', { s: e, sg: 0, M, mod, rm }); default: return done('div', { s: e, sg: 1, M, mod, rm });
      }
    }
    case 0xFE: mrm(); return (reg & 7) < 2 ? done('incdec', { os: 1, dec: reg & 1, d: E(1) }) : slow('ud');
    case 0xFF: mrm(); switch (reg & 7) {
      case 0: case 1: return done('incdec', { dec: reg & 1, d: E(os) });
      case 2: return done('callr', { s: E(8) });
      case 4: return done('jmpr', { s: E(8) });
      case 6: return done('push', { s: E(8), os: os16 ? 2 : 8 });
      default: return slow('ud');
    }
    case 0x0F: break;
    default: return slow('ud');
  }
  b = rd(p++);
  if (b >= 0x40 && b < 0x50) { mrm(); return done('cmov', { c: b & 15, d: G(os), s: E(os) }); }
  if (b >= 0x80 && b < 0x90) { const o = s32(); return done('jcc', { c: b & 15, rel: o }); }
  if (b >= 0x90 && b < 0xA0) { mrm(); return done('setcc', { c: b & 15, os: 1, d: E(1) }); }
  if (b >= 0xC8 && b < 0xD0) return done('bswap', { d: { r: b & 7 | RB } });
  switch (b) {
    case 0x00: mrm(); return slow('grp6');
    case 0x01: mrm(); return slow('grp7');
    case 0x05: return slow('syscall');
    case 0x06: return slow('clts');
    case 0x08: case 0x09: return slow('wbinvd');
    case 0x0B: return slow('ud');
    case 0x0D: case 0x18: case 0x19: case 0x1C: case 0x1D: case 0x1E: case 0x1F: mrm(); return done('nop');
    case 0x20: mrm(); return slow('movrc'); case 0x22: mrm(); return slow('movcr');
    case 0x21: mrm(); return slow('movrd'); case 0x23: mrm(); return slow('movdr');
    case 0x30: return slow('wrmsr'); case 0x31: return slow('rdtsc'); case 0x32: return slow('rdmsr');
    case 0xA2: return slow('cpuid');
    case 0xA0: case 0xA8: return done('push', { s: { i: 0n }, os: 8 });
    case 0xA1: case 0xA9: return slow('ud');
    case 0xA3: mrm(); return done('bt', { a: 0, d: E(os), s: G(os) });
    case 0xAB: mrm(); return done('bt', { a: 1, d: E(os), s: G(os) });
    case 0xB3: mrm(); return done('bt', { a: 2, d: E(os), s: G(os) });
    case 0xBB: mrm(); return done('bt', { a: 3, d: E(os), s: G(os) });
    case 0xBA: { mrm(); const e = E(os), a = (reg & 7) - 4; const v = BigInt(u8() & (os * 8 - 1)); return a < 0 ? slow('ud') : done('bt', { a, d: e, s: { i: v } }); }
    case 0xA4: { mrm(); const e = E(os); return done('shd', { a: 0, d: e, s: G(os), t: { i: BigInt(u8()) } }); }
    case 0xA5: mrm(); return done('shd', { a: 0, d: E(os), s: G(os), t: { r: 1 } });
    case 0xAC: { mrm(); const e = E(os); return done('shd', { a: 1, d: e, s: G(os), t: { i: BigInt(u8()) } }); }
    case 0xAD: mrm(); return done('shd', { a: 1, d: E(os), s: G(os), t: { r: 1 } });
    case 0xAE: mrm(); if (mod === 3 && (reg & 7) >= 5) return done('nop'); if ((reg & 7) === 7) return done('nop'); return slow('grp15');
    case 0xAF: mrm(); return done('imul', { d: G(os), s: E(os), t: G(os) });
    case 0xB0: mrm(); return done('cmpxchg', { os: 1, d: E(1), s: G(1) });
    case 0xB1: mrm(); return done('cmpxchg', { d: E(os), s: G(os) });
    case 0xB6: mrm(); return done('movx', { d: G(os), s: E(1), ss: 1, sx: 0 });
    case 0xB7: mrm(); return done('movx', { d: G(os), s: E(2), ss: 2, sx: 0 });
    case 0xBE: mrm(); return done('movx', { d: G(os), s: E(1), ss: 1, sx: 1 });
    case 0xBF: mrm(); return done('movx', { d: G(os), s: E(2), ss: 2, sx: 1 });
    case 0xB8: mrm(); return rep === 0xF3 ? done('popcnt', { d: G(os), s: E(os) }) : slow('ud');
    case 0xBC: mrm(); return done('bsf', { tz: rep === 0xF3, d: G(os), s: E(os) });
    case 0xBD: mrm(); return done('bsr', { d: G(os), s: E(os) });
    case 0xC0: mrm(); return done('xadd', { os: 1, d: E(1), s: G(1) });
    case 0xC1: mrm(); return done('xadd', { d: E(os), s: G(os) });
    case 0xC3: mrm(); return done('mov', { d: E(os), s: G(os) });   /* movnti */
    case 0xC7: mrm(); return slow('grp9');
    default: return slow('ud');
  }
}

/* does an instruction read / write the arithmetic flags?  (bit 0 reads, bit 1 writes all) */
function flagUse(I) {
  switch (I.k) {
    case 'jcc': case 'setcc': case 'cmov': case 'pushf': case 'slow': return 1;
    case 'alu': return I.a === 'adc' || I.a === 'sbb' ? 3 : 2;
    case 'test': case 'neg': case 'imul': case 'mul': case 'cmpxchg': case 'xadd': case 'popcnt': return 2;
    case 'incdec': return 3;
    case 'shift': return I.s.i !== undefined && I.a > 3 && (Number(I.s.i) & (I.os === 8 ? 63 : 31)) ? 2 : 1;
    case 'shd': case 'bt': case 'bsf': case 'bsr': return 1;
    default: return 0;
  }
}
const ENDS = { jcc: 1, jmp: 1, jmpr: 1, call: 1, callr: 1, ret: 1, slow: 1, jrcxz: 1 };

/* ------------------------------------------------ the translator: one region -> one wasm module
 * locals: 0 block, 1..16 GPRs, 17 ccop, 18 ccdst, 19 ccsrc, 20 rip, 21 why,
 *         22 budget, 23.. scratch */
const L_OP = 17, L_DST = 18, L_SRC = 19, L_RIP = 20, L_WHY = 21, L_BUD = 22,
      A = 23, V = 24, T1 = 25, T2 = 26, T3 = 27, T4 = 28, X1 = 29, X2 = 30, X3 = 31;
const F_SL = 0, F_SS = 4, F_FLAGS = 8, F_MULHU = 9, F_MULHS = 10, NIMP = 11;
const M32 = 0xffffffffn, M64 = 0xffffffffffffffffn;

class Region extends Code {
  constructor(page, ctx) { super(); this.page = page; this.ctx = ctx; this.used = 0; this.written = 0; this.cc = -1; this.live = true; }
  r(n) { this.used |= 1 << n; return this.get(n + 1); }
  rs(n) { this.used |= 1 << n; this.written |= 1 << n; return this.set(n + 1); }
  /* i64 on the stack -> zero-extended to sz */
  zx(sz) { if (sz === 4) this.wrap().ext(); else if (sz < 4) this.cl(sz === 1 ? 255 : 65535).l('and'); return this; }
  sx(sz) { if (sz < 8) this.op(sz === 1 ? 0xc2 : sz === 2 ? 0xc3 : 0xc4); return this; }
  imm(v, sz) { return this.cl(sz === 8 ? v : v & ((1n << BigInt(8 * sz)) - 1n)); }
  /* the exits: depth of the labels, see translate() */
  exit(why, rip) { if (rip !== undefined) this.cl(rip).set(L_RIP); this.ci(why).set(L_WHY); return this.br(this.dExit()); }
  dExit() { return this.d - 1; }
  ea(m) {
    let any = 0;
    if (m.rip) { this.cl(this.page + BigInt(this.ip + m.end) + m.disp); any = 1; }
    else {
      if (m.base >= 0) { this.r(m.base); any = 1; }
      if (m.index >= 0) { this.r(m.index); if (m.scale) this.cl(m.scale).l('shl'); if (any) this.l('add'); any = 1; }
      if (!any) this.cl(m.disp); else if (m.disp) this.cl(m.disp).l('add');
    }
    if (m.a32) this.zx(4);
    if (m.seg) this.ci(0).mem(0x29, m.seg === 1 ? S_FS : S_GS).l('add');
    return this;
  }
  tlb(w) { return TLB + this.ctx * 0x8000 + w * 0x4000; }
  probe(sz, w) {
    this.wrap().ci(8).i('shr_u').ci((TLBN - 1) << 4).i('and').tee(X1).mem(0x29, this.tlb(w)).get(A);
    if (sz > 1) this.cl(sz - 1).l('add');
    return this.cl(-4096n).l('and').l('eq');
  }
  host(w) { return this.get(A).wrap().get(X1).mem(0x28, this.tlb(w) + 8).i('add'); }
  faultCheck() { return this.ci(0).mem(0x28, S_FAULT).if_().exit(3, this.page + BigInt(this.ip)).end(); }
  /* address on the stack -> value (the address stays in A) */
  load(sz) {
    this.tee(A).probe(sz, 0).if_(I64).host(0).mem(LD64[sz], 0);
    this.else_().get(A).wrap().get(A).cl(32).l('shr_u').wrap().call(F_SL + LG[sz]).faultCheck().ci(0).mem(0x29, S_TMP).end();
    return this;
  }
  /* address in A, value in V */
  store(sz) {
    this.get(A).probe(sz, 1).if_().host(1).get(V).mem(ST64[sz], 0);
    this.else_().ci(0).get(V).mem(0x37, S_TMP).get(A).wrap().get(A).cl(32).l('shr_u').wrap().call(F_SS + LG[sz]).faultCheck().end();
    return this;
  }
  /* push an operand's value, zero-extended; a memory operand leaves its address in A */
  val(o, sz) {
    if (o.r !== undefined) return this.r(o.r).zx(sz);
    if (o.h !== undefined) return this.r(o.h).cl(8).l('shr_u').cl(255).l('and');
    if (o.i !== undefined) return this.imm(o.i, sz);
    return this.ea(o).load(sz);
  }
  /* value on the stack (zero-extended) -> register or memory whose address is in A */
  put(o, sz) {
    if (o.m) return this.set(V).store(sz);
    if (o.h !== undefined) return this.cl(8).l('shl').r(o.h).cl(~0xff00n).l('and').l('or').rs(o.h);
    if (sz >= 4) return this.rs(o.r);
    return this.r(o.r).cl(sz === 1 ? ~0xffn : ~0xffffn).l('and').l('or').rs(o.r);
  }
  setcc(kind, sz) { this.cc = kind * 4 + LG[sz]; return this.ci(this.cc).set(L_OP); }
  flags() { return this.get(L_OP).get(L_DST).get(L_SRC).call(F_FLAGS); }
  /* materialised flags: i32 on the stack */
  setefl() { this.ext().set(L_DST).setcc(CC_EFL, 1); }
  /* condition c -> i32 (0 or not 0) */
  cond(c) {
    const kind = this.cc < 0 ? -1 : this.cc >> 2, sz = 1 << (this.cc & 3), inv = c & 1, cc = c >> 1;
    const sb = 1n << BigInt(8 * sz - 1);
    const fin = () => { if (inv) this.op(0x45); return this; };
    if (kind > 0) {
      if (cc === 2) { this.get(L_DST).l('eqz'); return fin(); }
      if (cc === 4) { this.get(L_DST).cl(sb).l('and').cl(0).l('ne'); return fin(); }
      if (kind === CC_SUB && cc !== 0 && cc !== 5) {
        const a = () => this.get(L_DST).get(L_SRC).l('add'), u = cc === 1 || cc === 3;
        if (u) { a().zx(sz).get(L_SRC); this.l(cc === 1 ? (inv ? 'ge_u' : 'lt_u') : (inv ? 'gt_u' : 'le_u')); }
        else { a().sx(sz).get(L_SRC).sx(sz); this.l(cc === 6 ? (inv ? 'ge_s' : 'lt_s') : (inv ? 'gt_s' : 'le_s')); }
        return this;
      }
      if (kind === CC_LOG) {
        if (cc === 0 || cc === 1) return this.ci(inv);
        if (cc === 3) { this.get(L_DST).l('eqz'); return fin(); }
        if (cc === 6) { this.get(L_DST).cl(sb).l('and').cl(0).l('ne'); return fin(); }
        if (cc === 7) { this.get(L_DST).sx(sz).cl(0).l(inv ? 'gt_s' : 'le_s'); return this; }
      }
      if (kind === CC_ADD && cc === 1) { this.get(L_DST).get(L_SRC).l('lt_u'); return fin(); }
      if ((kind === CC_INC || kind === CC_DEC) && cc === 1) { this.get(L_SRC).wrap(); return fin(); }
    }
    this.flags();
    switch (cc) {
      case 0: this.ci(0x800).i('and'); break; case 1: this.ci(1).i('and'); break;
      case 2: this.ci(0x40).i('and'); break; case 3: this.ci(0x41).i('and'); break;
      case 4: this.ci(0x80).i('and'); break; case 5: this.ci(4).i('and'); break;
      case 6: this.tee(X2).ci(4).i('shr_u').get(X2).i('xor').ci(0x80).i('and'); break;
      case 7: this.tee(X2).ci(4).i('shr_u').get(X2).i('xor').ci(0x80).i('and').get(X2).ci(0x40).i('and').i('or'); break;
    }
    return fin();
  }
  carry() { this.cond(2); return this.op(0x45, 0x45); }   /* CF as 0 / 1 */
  eflPart(bit) { /* (i32 0/1 on the stack) -> or into X3 at bit */ return this.ci(bit).i('shl').get(X3).i('or').set(X3); }

  insn(I) {
    const sz = I.os, d = I.d, s = I.s, live = I.live;
    switch (I.k) {
      case 'nop': break;
      case 'mov':
        if (d.m) { this.val(s, sz).set(V).ea(d).set(A).store(sz); } else this.val(s, sz).put(d, sz);
        break;
      case 'movx': this.val(s, I.ss); if (I.sx) this.sx(I.ss).zx(sz); this.put(d, sz); break;
      case 'lea': this.ea(Object.assign({}, s, { seg: 0 })).zx(sz).put(d, sz); break;
      case 'alu': {
        const a = I.a;
        if (a === 'xor' && d.r !== undefined && s.r === d.r && sz >= 4) {
          this.cl(0).rs(d.r); if (live) { this.cl(0).set(L_DST); this.setcc(CC_LOG, sz); } break;
        }
        this.val(d, sz).set(T1); if (d.m) this.get(A).set(T4);
        this.val(s, sz).set(T2);
        if (a === 'adc' || a === 'sbb') {
          this.carry().ext().set(T3);
          if (a === 'adc') this.get(T1).get(T2).l('add').get(T3).l('add'); else this.get(T1).get(T2).l('sub').get(T3).l('sub');
          this.zx(sz).set(V);
          if (live) { /* CF, OF, AF, ZF, SF, PF by hand */
            const sb = 1n << BigInt(8 * sz - 1);
            if (a === 'adc') this.get(V).get(T1).l('lt_u').get(V).get(T1).l('eq').get(T3).wrap().i('and').i('or').set(X3);
            else this.get(T1).get(T2).l('lt_u').get(T1).get(T2).l('eq').get(T3).wrap().i('and').i('or').set(X3);
            if (a === 'adc') this.get(T1).get(V).l('xor').get(T2).get(V).l('xor').l('and'); else this.get(T1).get(T2).l('xor').get(T1).get(V).l('xor').l('and');
            this.cl(sb).l('and').cl(0).l('ne').eflPart(11);
            this.get(T1).get(T2).l('xor').get(V).l('xor').wrap().ci(4).i('shr_u').ci(1).i('and').eflPart(4);
            this.zsp(sz);
          }
          if (d.m) this.get(T4).set(A).store(sz); else this.get(V).put(d, sz);
          if (live) { this.get(X3); this.setefl(); }
          break;
        }
        this.get(T1).get(T2).l(a === 'cmp' ? 'sub' : a);
        if (a === 'add' || a === 'sub' || a === 'cmp') this.zx(sz);
        this.set(V);
        if (a !== 'cmp') { if (d.m) this.get(T4).set(A).store(sz); else this.get(V).put(d, sz); }
        if (live) {
          this.get(V).set(L_DST);
          if (a === 'add') { this.get(T2).set(L_SRC); this.setcc(CC_ADD, sz); }
          else if (a === 'sub' || a === 'cmp') { this.get(T2).set(L_SRC); this.setcc(CC_SUB, sz); }
          else this.setcc(CC_LOG, sz);
        }
        break;
      }
      case 'test':
        if (!live) { if (d.m) this.val(d, sz).op(0x1a); break; }
        this.val(d, sz); if (!(s.r !== undefined && s.r === d.r)) this.val(s, sz).l('and'); this.set(L_DST); this.setcc(CC_LOG, sz); break;
      case 'not': this.val(d, sz).cl(-1).l('xor').zx(sz).put(d, sz); break;
      case 'neg':
        this.val(d, sz).set(T1).cl(0).get(T1).l('sub').zx(sz).tee(T2).put(d, sz);
        if (live) { this.get(T2).set(L_DST).get(T1).set(L_SRC); this.setcc(CC_SUB, sz); } break;
      case 'incdec':
        if (live) this.carry().ext().set(T3);
        this.val(d, sz).cl(1).l(I.dec ? 'sub' : 'add').zx(sz).tee(T2).put(d, sz);
        if (live) { this.get(T2).set(L_DST).get(T3).set(L_SRC); this.setcc(I.dec ? CC_DEC : CC_INC, sz); } break;
      case 'xchg':
        if (d.m) { this.ea(d).load(sz).set(T1).get(A).set(T4).val(s, sz).set(V).get(T4).set(A).store(sz).get(T1).put(s, sz); }
        else { this.val(d, sz).set(T1).val(s, sz).put(d, sz).get(T1).put(s, sz); }
        break;
      case 'cmpxchg': {
        this.val(d, sz).set(T1); if (d.m) this.get(A).set(T4);
        this.r(0).zx(sz).set(T2);
        this.get(T1).get(T2).l('eq').set(X3);
        if (d.m) this.val(s, sz).get(T1).get(X3).op(0x1b).set(V).get(T4).set(A).store(sz);
        else this.get(X3).if_().val(s, sz).put(d, sz).end();
        if (d.r === 0) { /* cmpxchg eax, r: destination wins */ } else {
          this.get(X3).op(0x45).if_().get(T1).put({ r: 0 }, sz).end();
        }
        if (live) { this.get(T2).get(T1).l('sub').zx(sz).set(L_DST).get(T1).set(L_SRC); this.setcc(CC_SUB, sz); }
        break;
      }
      case 'xadd':
        this.val(d, sz).set(T1); if (d.m) this.get(A).set(T4);
        this.val(s, sz).set(T2).get(T1).get(T2).l('add').zx(sz).set(V);
        if (d.m) this.get(T4).set(A).store(sz).get(T1).put(s, sz); else this.get(T1).put(s, sz).get(V).put(d, sz);
        if (live) { this.get(V).set(L_DST).get(T2).set(L_SRC); this.setcc(CC_ADD, sz); } break;
      case 'push':
        this.val(s, sz === 2 ? 2 : 8).set(V).r(4).cl(sz).l('sub').tee(A).set(T3).store(sz).get(T3).rs(4); break;
      case 'pop':
        this.r(4).load(sz).set(T1);
        if (d.m) { this.r(4).cl(sz).l('add').rs(4).get(T1).set(V).ea(d).set(A);
          /* a fault here must see the old rsp */
          this.popfix = sz; this.get(A).probe(sz, 1).if_().host(1).get(V).mem(ST64[sz], 0).else_().ci(0).get(V).mem(0x37, S_TMP)
            .get(A).wrap().get(A).cl(32).l('shr_u').wrap().call(F_SS + LG[sz]).ci(0).mem(0x28, S_FAULT).if_().r(4).cl(sz).l('sub').rs(4).exit(3, this.page + BigInt(this.ip)).end().end();
        } else { this.r(4).cl(sz).l('add').rs(4).get(T1).put(d, sz); }
        break;
      case 'leave': this.r(5).load(8).r(5).cl(8).l('add').rs(4).rs(5); break;
      case 'cbw': this.r(0).sx(sz / 2).zx(sz).put({ r: 0 }, sz); break;
      case 'cwd': this.r(0).sx(sz).cl(63).l('shr_s').zx(sz).put({ r: 2 }, sz); break;
      case 'bswap':
        if (sz === 8) {
          this.r(d.r).cl(32).l('rotl').set(T1);
          this.get(T1).cl(0xffff0000ffffn).l('and').cl(16).l('shl').get(T1).cl(16).l('shr_u').cl(0xffff0000ffffn).l('and').l('or').set(T1);
          this.get(T1).cl(0xff00ff00ff00ffn).l('and').cl(8).l('shl').get(T1).cl(8).l('shr_u').cl(0xff00ff00ff00ffn).l('and').l('or').rs(d.r);
        } else {
          this.r(d.r).wrap().tee(X2).ci(0xff00ff).i('and').ci(24).i('shl').get(X2).ci(8).i('shr_u').ci(0xff00).i('and').i('or');
          this.op(0x1a); this.get(X2).ci(8).i('rotl').ci(0x00ff00ff).i('and').get(X2).ci(8).i('rotr').ci(-0xff0100).i('and').i('or').ext().rs(d.r);
        }
        break;
      case 'cmov': this.val(s, sz).set(T1).get(T1); this.val(d, sz).cond(I.c).op(0x1b).put(d, sz); break;
      case 'setcc': this.cond(I.c).op(0x45, 0x45).ext(); if (d.m) this.set(T1).ea(d).set(A).get(T1); this.put(d, 1); break;
      case 'imul': {
        this.val(s, sz).sx(sz).set(T1); this.val(I.t, sz).sx(sz).set(T2);
        this.get(T1).get(T2).l('mul').set(T3);
        if (live) {
          if (sz === 8) this.get(T1).get(T2).call(F_MULHS).get(T3).cl(63).l('shr_s').l('ne').set(X3);
          else this.get(T3).sx(sz).get(T3).l('ne').set(X3);
        }
        this.get(T3).zx(sz).tee(V).put(d, sz);
        if (live) { this.get(X3).ci(0x801).i('mul').set(X3); this.zsp(sz); this.get(X3); this.setefl(); }
        break;
      }
      case 'mul': {
        this.val(s, sz); if (I.sg) this.sx(sz); this.set(T1); this.r(0).zx(sz); if (I.sg) this.sx(sz); this.set(T2);
        this.get(T1).get(T2).l('mul').set(T3);
        if (sz === 8) this.get(T1).get(T2).call(I.sg ? F_MULHS : F_MULHU).set(T4);
        if (sz === 1) this.get(T3).zx(2).put({ r: 0 }, 2);
        else {
          if (sz < 8) this.get(T3).cl(8 * sz).l(I.sg ? 'shr_s' : 'shr_u').set(T4);
          this.get(T3).zx(sz).put({ r: 0 }, sz).get(T4).zx(sz).put({ r: 2 }, sz);
        }
        if (live) {
          if (sz === 1) { if (I.sg) this.get(T3).sx(1).get(T3).l('ne'); else this.get(T3).cl(8).l('shr_u').cl(0).l('ne'); }
          else if (I.sg) { if (sz === 8) this.get(T4).get(T3).cl(63).l('shr_s').l('ne'); else this.get(T3).sx(sz).get(T3).l('ne'); }
          else this.get(T4).zx(sz).cl(0).l('ne');
          this.ci(0x801).i('mul').set(X3).get(T3).zx(sz).set(V); this.zsp(sz); this.get(X3); this.setefl();
        }
        break;
      }
      case 'div': {
        const slow = () => this.if_().exit(2, this.page + BigInt(this.ip)).end();
        if (sz < 4) { this.exit(2, this.page + BigInt(this.ip)); break; }
        this.val(s, sz); if (I.sg) this.sx(sz); this.set(T1);
        this.get(T1).l('eqz'); slow();
        if (sz === 4) {
          this.r(2).cl(32).l('shl').r(0).zx(4).l('or').set(T2);
          if (I.sg) {
            this.get(T1).cl(-1).l('eq'); slow();
            this.get(T2).get(T1).l('div_s').tee(T3).sx(4).get(T3).l('ne'); slow();
            this.get(T2).get(T1).l('rem_s').zx(4).rs(2).get(T3).zx(4).rs(0);
          } else {
            this.get(T2).get(T1).l('div_u').tee(T3).cl(32).l('shr_u').cl(0).l('ne'); slow();
            this.get(T2).get(T1).l('rem_u').rs(2).get(T3).rs(0);
          }
        } else if (I.sg) {
          this.r(2).r(0).cl(63).l('shr_s').l('ne').get(T1).cl(-1).l('eq').i('or'); slow();
          this.r(0).get(T1).l('rem_s').r(0).get(T1).l('div_s').rs(0).rs(2);
        } else {
          this.r(2).cl(0).l('ne'); slow();
          this.r(0).get(T1).l('rem_u').r(0).get(T1).l('div_u').rs(0).rs(2);
        }
        break;
      }
      case 'shift': this.shift(I); break;
      case 'shd': {
        const w = 8 * sz, m = sz === 8 ? 63 : 31, im = I.t.i !== undefined;
        if (sz === 2) { this.exit(2, this.page + BigInt(this.ip)); break; }
        this.val(d, sz).set(T1); if (d.m) this.get(A).set(T4);
        this.val(s, sz).set(T2); this.val(I.t, 1).cl(m).l('and').set(T3);
        this.get(T3).l('eqz').if_(I64).get(T1).else_();
        const n = () => this.cl(w).get(T3).l('sub');
        if (I.a === 0) { this.get(T1).get(T3).l('shl').get(T2); n().l('shr_u'); } else { this.get(T1).get(T3).l('shr_u').get(T2); n().l('shl'); }
        this.l('or').zx(sz).end().set(V);
        if (live) { /* flags unchanged when the count is 0 */
          this.flags().set(X2);
          this.get(T1); if (I.a === 0) { n().l('shr_u'); } else this.get(T3).cl(1).l('sub').l('shr_u'); this.cl(1).l('and').wrap().set(X3);
          this.get(T1).get(V).l('xor').cl(1n << BigInt(w - 1)).l('and').cl(0).l('ne').eflPart(11); this.zsp(sz);
          this.get(X2).get(X3).get(T3).l('eqz').op(0x1b).set(X3);
        }
        if (d.m) this.get(T4).set(A).store(sz); else this.get(V).put(d, sz);
        if (live) { this.get(X3); this.setefl(); }
        break;
      }
      case 'bt': {
        const w = 8 * sz;
        if (d.m && s.i === undefined) { /* the register bit offset reaches outside the operand */
          this.r(s.r).sx(sz).cl(LG[sz] + 3).l('shr_s').cl(LG[sz]).l('shl').ea(d).l('add').load(sz);
        } else this.val(d, sz);
        this.set(T1); if (d.m) this.get(A).set(T4);
        this.val(s, sz).cl(w - 1).l('and').set(T2);
        if (live) this.flags().ci(~1).i('and').get(T1).get(T2).l('shr_u').wrap().ci(1).i('and').i('or').set(X3);
        if (I.a) {
          this.get(T1).cl(1).get(T2).l('shl');
          if (I.a === 1) this.l('or'); else if (I.a === 2) this.cl(-1).l('xor').l('and'); else this.l('xor');
          if (d.m) this.set(V).get(T4).set(A).store(sz); else this.put(d, sz);
        }
        if (live) { this.get(X3); this.setefl(); }
        break;
      }
      case 'bsf': case 'bsr':
        this.val(s, sz).set(T1);
        if (I.tz) this.cl(8 * sz).get(T1).l('ctz').get(T1).l('eqz').op(0x1b).put(d, sz);
        else {
          if (I.k === 'bsf') this.get(T1).l('ctz'); else this.cl(63).get(T1).l('clz').l('sub');
          this.set(T2).val(d, sz).get(T2).get(T1).l('eqz').op(0x1b);
          if (sz === 4) { /* a zero source leaves the whole register alone */ this.op(0x1a); this.get(T1).l('eqz').op(0x45).if_().get(T2).put(d, sz).end(); } else this.put(d, sz);
        }
        if (live) { if (I.tz) this.get(T1).l('eqz').get(T1).l('ctz').l('eqz').ci(6).i('shl').i('or'); else this.get(T1).l('eqz').ci(6).i('shl'); this.setefl(); }
        break;
      case 'popcnt': this.val(s, sz).tee(T1).l('popcnt').put(d, sz); if (live) { this.get(T1).l('eqz').ci(6).i('shl'); this.setefl(); } break;
      case 'pushf':
        this.flags().ci(0).mem(0x28, S_FL).i('or').ci(2).i('or').ext().set(V).r(4).cl(8).l('sub').tee(A).set(T3).store(8).get(T3).rs(4); break;
      case 'cli': this.ci(0).ci(0).mem(0x28, S_FL).ci(~0x200).i('and').mem(0x36, S_FL); break;
      case 'cld': this.ci(0).ci(0).mem(0x28, S_FL).ci(~0x400).i('and').mem(0x36, S_FL); break;
      case 'std': this.ci(0).ci(0).mem(0x28, S_FL).ci(0x400).i('or').mem(0x36, S_FL); break;
      default: throw new Error('no translation for ' + I.k);
    }
  }
  /* ZF, SF, PF of V into X3 (which holds the other flags) */
  zsp(sz) {
    this.get(V).l('eqz').eflPart(6).get(V).cl(1n << BigInt(8 * sz - 1)).l('and').cl(0).l('ne').eflPart(7);
    return this.get(V).wrap().ci(255).i('and').i('popcnt').ci(1).i('and').op(0x45).eflPart(2);
  }
  shift(I) {
    const sz = I.os, d = I.d, w = 8 * sz, m = sz === 8 ? 63 : 31, live = I.live, a = I.a === 6 ? 4 : I.a;
    if (a === 2 || a === 3) { this.exit(2, this.page + BigInt(this.ip)); return; }   /* rcl, rcr */
    if (I.s.i !== undefined) {
      const n = Number(I.s.i) & m;
      if (n === 0) { if (d.m) this.val(d, sz).op(0x1a); else if (sz === 4) this.val(d, 4).put(d, 4); return; }
      if (a >= 4) {
        this.val(d, sz); if (a === 7) this.sx(sz); this.set(T1);
        if (live) { if (a === 4) this.get(T1).cl(n - 1).l('shl').zx(sz); else this.get(T1).cl(n - 1).l(a === 7 ? 'shr_s' : 'shr_u').zx(sz); this.set(T2); }
        this.get(T1).cl(n).l(a === 4 ? 'shl' : a === 7 ? 'shr_s' : 'shr_u').zx(sz).tee(T3).put(d, sz);
        if (live) { this.get(T3).set(L_DST).get(T2).set(L_SRC); this.setcc(a === 4 ? CC_SHL : CC_SHR, sz); }
        return;
      }
    }
    this.val(d, sz).set(T1); if (d.m) this.get(A).set(T4);
    this.val(I.s, 1).cl(m).l('and').set(T3);
    if (live) this.flags().set(X2);
    if (a < 2) { /* rol, ror */
      if (sz === 8) this.get(T1).get(T3).l(a ? 'rotr' : 'rotl');
      else if (sz === 4) this.get(T1).wrap().get(T3).wrap().i(a ? 'rotr' : 'rotl').ext();
      else {
        this.get(T1).cl(w).l('shl').get(T1).l('or').set(T2);
        if (a) this.get(T2).get(T3).cl(w - 1).l('and').l('shr_u').zx(sz); else this.get(T2).cl(w).get(T3).cl(w - 1).l('and').l('sub').l('shr_u').zx(sz);
      }
      this.set(V);
      if (live) {
        this.get(X2).ci(~0x801).i('and').set(X3);
        if (a === 0) { this.get(V).wrap().ci(1).i('and').tee(X1).eflPart(0); this.get(V).cl(w - 1).l('shr_u').wrap().get(X1).i('xor').eflPart(11); }
        else { this.get(V).cl(w - 1).l('shr_u').wrap().tee(X1).eflPart(0); this.get(V).cl(w - 2).l('shr_u').wrap().ci(1).i('and').get(X1).i('xor').eflPart(11); }
      }
    } else {
      if (a === 7) this.get(T1).sx(sz).set(T1);
      this.get(T1).get(T3).l(a === 4 ? 'shl' : a === 7 ? 'shr_s' : 'shr_u').zx(sz).set(V);
      if (live) {
        this.get(T1).get(T3).cl(1).l('sub').l(a === 4 ? 'shl' : a === 7 ? 'shr_s' : 'shr_u').zx(sz).set(T2);
        if (a === 4) this.get(T2).cl(w - 1).l('shr_u').wrap().tee(X3).get(V).cl(w - 1).l('shr_u').wrap().i('xor').eflPart(11);
        else this.get(T2).wrap().ci(1).i('and').set(X3).get(T2).get(V).l('xor').cl(w - 1).l('shr_u').wrap().eflPart(11);
        this.zsp(sz);
      }
    }
    if (live) this.get(X2).get(X3).get(T3).l('eqz').op(0x1b).set(X3);
    if (d.m) this.get(T4).set(A).store(sz); else this.get(V).put(d, sz);
    if (live) { this.get(X3); this.setefl(); }
  }
}

const REGION_MAX = 320;
/* fetch(off) -> a byte of the page's code (off can run past 4095 into the next page) */
function translate(page, off0, ctx, fetch, compileOnly) {
  const ins = new Map(), leaders = new Set([off0]), work = [off0]; let count = 0;
  while (work.length && count < REGION_MAX) {
    let o = work.pop();
    while (!ins.has(o) && count < REGION_MAX && o < 4096) {
      let I;
      try { I = decode((i) => { if (i > 14) throw { gp: 1 }; return fetch(o + i); }); } catch (e) { if (o === off0) throw e; break; }
      ins.set(o, I); count++; I.o = o;
      const nx = o + I.len;
      if (I.k === 'jcc' || I.k === 'jmp' || I.k === 'jrcxz') {
        const t = nx + Number(I.rel); I.t2 = t;
        if (t >= 0 && t < 4096) { leaders.add(t); work.push(t); }
      }
      if (ENDS[I.k]) { if (I.k !== 'jmp' && I.k !== 'jmpr' && I.k !== 'ret' && nx < 4096 && !(I.k === 'slow' && (I.n === 'ud' || I.n === 'iret'))) { leaders.add(nx); o = nx; continue; } break; }
      o = nx;
    }
  }
  /* blocks in address order */
  const starts = [...leaders].filter((o) => ins.has(o)).sort((x, y) => x - y), index = new Map(starts.map((o, i) => [o, i]));
  const blocks = starts.map((st) => { const l = []; let o = st; for (;;) { const I = ins.get(o); if (!I) break; l.push(I); o += I.len; if (ENDS[I.k] || leaders.has(o)) break; } return { st, l, end: o, liveIn: true }; });
  /* which flag results are ever looked at */
  const succ = (b) => { const I = b.l[b.l.length - 1], r = [];
    if (I.k === 'jcc' || I.k === 'jrcxz') r.push(I.t2, b.end); else if (I.k === 'jmp') r.push(I.t2); else if (!ENDS[I.k]) r.push(b.end); else return null;
    return r.map((o) => index.has(o) ? blocks[index.get(o)] : null); };
  for (let pass = 0, ch = true; ch && pass < 6; pass++) {
    ch = false;
    for (let i = blocks.length - 1; i >= 0; i--) {
      const b = blocks[i], sc = succ(b); let live = !sc || sc.some((x) => !x || x.liveIn);
      for (let j = b.l.length - 1; j >= 0; j--) { const u = flagUse(b.l[j]); b.l[j].live = live; if (u & 2) live = false; if (u & 1) live = u === 3 && b.l[j].k === 'incdec' ? b.l[j].live : true; }
      if (live !== b.liveIn) { b.liveIn = live; ch = true; }
    }
    if (pass === 5 && ch) for (const b of blocks) for (const I of b.l) I.live = true;
  }
  const n = blocks.length, c = new Region(page, ctx);
  c.block().loop(); for (let i = 0; i < n; i++) c.block();
  c.get(0).op(0x0e); leb(c.b, n - 1); for (let i = 0; i < n; i++) leb(c.b, i);
  /* depth now: exit, loop, n blocks.  In code i: exit = d-1, loop = d-2, block j = d-2-(n-j)... */
  for (let i = 0; i < n; i++) {
    c.end(); const b = blocks[i]; c.cc = -1;
    const go = (o) => { /* continue at page offset o */
      const j = index.get(o);
      if (j === undefined) { c.exit(0, page + BigInt(o)); return; }
      if (j > i) c.br(c.d - 2 - (n - j)); else {
        c.get(L_BUD).ci(0).i('lt_s').if_().exit(0, page + BigInt(o)).end().ci(j).set(0).br(c.d - 2);
      }
    };
    c.get(L_BUD).ci(b.l.length).i('sub').set(L_BUD);
    for (const I of b.l) {
      c.ip = I.o; const nx = I.o + I.len;
      switch (I.k) {
        case 'jcc': c.cond(I.c).if_(); go(I.t2); c.end(); if (index.get(nx) !== i + 1) go(nx); break;
        case 'jrcxz': c.r(1).l('eqz').if_(); go(I.t2); c.end(); if (index.get(nx) !== i + 1) go(nx); break;
        case 'jmp': if (index.get(I.t2) !== i + 1) go(I.t2); break;
        case 'call': case 'callr':
          if (I.k === 'callr') c.val(I.s, 8).set(T1);
          c.cl(page + BigInt(nx)).set(V).r(4).cl(8).l('sub').tee(A).set(T3).store(8).get(T3).rs(4);
          if (I.k === 'callr') c.get(T1).set(L_RIP).exit(0); else c.exit(0, page + BigInt(nx) + I.rel); break;
        case 'jmpr': c.val(I.s, 8).set(L_RIP).exit(0); break;
        case 'ret': c.r(4).load(8).set(L_RIP).r(4).cl(8n + I.imm).l('add').rs(4).exit(0); break;
        case 'slow': c.exit(2, page + BigInt(I.o)); break;
        default: c.insn(I);
      }
    }
    const last = b.l[b.l.length - 1];
    if (!ENDS[last.k] && index.get(b.end) !== i + 1) go(b.end);
  }
  c.op(0).end().end();
  /* prologue and epilogue around the body */
  const pre = new Code(), post = new Code();
  for (let r = 0; r < 16; r++) {
    if (c.used >> r & 1) pre.ci(0).mem(0x29, r * 8).set(r + 1);
    if (c.written >> r & 1) post.ci(0).get(r + 1).mem(0x37, r * 8);
  }
  pre.ci(0).mem(0x28, S_CCOP).set(L_OP).ci(0).mem(0x29, S_CCDST).set(L_DST).ci(0).mem(0x29, S_CCSRC).set(L_SRC).ci(0).mem(0x28, S_BUD).set(L_BUD);
  post.ci(0).get(L_OP).mem(0x36, S_CCOP).ci(0).get(L_DST).mem(0x37, S_CCDST).ci(0).get(L_SRC).mem(0x37, S_CCSRC).ci(0).get(L_BUD).mem(0x36, S_BUD)
    .ci(0).get(L_RIP).mem(0x37, S_RIP).get(L_WHY).op(0x0b);
  const locals = [4, 16, I64, 1, I32, 3, I64, 2, I32];   /* 1-16, 17, 18-20, 21-22; then 23-28 i64, 29-31 i32 */
  locals[0] = 6; locals.push(6, I64, 3, I32);
  const len = locals.length + pre.b.length + c.b.length + post.b.length, code = [1]; leb(code, len);
  const out = REGHEAD.slice(); out.push(10); const t = []; leb(t, code.length + len); for (const x of t) out.push(x);
  const u = new Uint8Array(out.length + code.length + len); let q = 0;
  for (const part of [out, code, locals, pre.b, c.b, post.b]) { u.set(part, q); q += part.length; }
  let hi = 0, lo = 4096; for (const I of ins.values()) { if (I.o < lo) lo = I.o; if (I.o + I.len > hi) hi = I.o + I.len; }
  return { bytes: u, starts, ins, lo, hi, n: count };
}
const REGHEAD = (() => {
  const out = [0, 0x61, 0x73, 0x6d, 1, 0, 0, 0]; out.push(...TYPESEC);
  const im = []; leb(im, 1 + NIMP); str(im, 'e'); str(im, 'm'); im.push(2, 0, 1);
  ['sl1', 'sl2', 'sl4', 'sl8', 'ss1', 'ss2', 'ss4', 'ss8', 'flags', 'mulhu', 'mulhs'].forEach((n, i) => { str(im, 'e'); str(im, n); im.push(0, i < 8 ? 2 : i === 8 ? 3 : 4); });
  section(out, 2, im); section(out, 3, [1, 0]);
  const ex = [1]; str(ex, 'f'); ex.push(0, NIMP); section(out, 7, ex);
  return out;
})();

/* lzma.js -- unpacks an ".lzma" (LZMA alone) stream with a known size; progress(0..1) now and then */
'use strict';
function unlzma(src, progress) {
  const p0 = src[0], lc = p0 % 9, r = p0 / 9 | 0, lp = r % 5, pb = r / 5 | 0, dv = new DataView(src.buffer, src.byteOffset), size = dv.getUint32(5, true), out = new Uint8Array(size);
  const P = (n) => new Uint16Array(n).fill(1024);
  const lit = P(0x300 << (lc + lp)), isM = P(192), isR = P(12), isR0 = P(12), isR1 = P(12), isR2 = P(12), isL = P(192), slot = P(256), spec = P(128), align = P(16);
  const mkLen = () => ({ c: P(2), lo: P(128), mi: P(128), hi: P(256) }), lenM = mkLen(), lenR = mkLen();
  let ip = 14, code = dv.getUint32(14) >>> 0, range = 0xffffffff, op = 0, st = 0, r0 = 0, r1 = 0, r2 = 0, r3 = 0, next = 1 << 18; ip = 18;
  const bit = (a, i) => { const p = a[i], b = (range >>> 11) * p; let v; if (code < b) { range = b; a[i] = p + (2048 - p >> 5); v = 0; } else { range = range - b >>> 0; code = code - b >>> 0; a[i] = p - (p >> 5); v = 1; } if (range < 0x1000000) { range = range << 8 >>> 0; code = (code << 8 | src[ip++]) >>> 0; } return v; };
  const tree = (a, o, n) => { let m = 1; for (let i = 0; i < n; i++) m = m << 1 | bit(a, o + m); return m - (1 << n); };
  const rtree = (a, o, n) => { let m = 1, s = 0; for (let i = 0; i < n; i++) { const b = bit(a, o + m); m = m << 1 | b; s |= b << i; } return s; };
  const len = (l, ps) => !bit(l.c, 0) ? tree(l.lo, ps << 3, 3) : !bit(l.c, 1) ? 8 + tree(l.mi, ps << 3, 3) : 16 + tree(l.hi, 0, 8);
  const pm = (1 << pb) - 1, lm = (1 << lp) - 1;
  while (op < size) {
    if (op > next) { next += 1 << 18; if (progress) progress(op / size); }
    const ps = op & pm; let n;
    if (!bit(isM, (st << 4) + ps)) {
      const o = 0x300 * (((op & lm) << lc) + ((op ? out[op - 1] : 0) >> 8 - lc)); let m = 1;
      if (st >= 7) { let mb = out[op - r0 - 1]; do { const b = mb >> 7 & 1; mb <<= 1; const v = bit(lit, o + (1 + b << 8) + m); m = m << 1 | v; if (b !== v) break; } while (m < 256); }
      while (m < 256) m = m << 1 | bit(lit, o + m);
      out[op++] = m; st = st < 4 ? 0 : st < 10 ? st - 3 : st - 6; continue;
    }
    if (bit(isR, st)) {
      if (!bit(isR0, st)) { if (!bit(isL, (st << 4) + ps)) { st = st < 7 ? 9 : 11; out[op] = out[op - r0 - 1]; op++; continue; } }
      else { let d; if (!bit(isR1, st)) d = r1; else { if (!bit(isR2, st)) d = r2; else { d = r3; r3 = r2; } r2 = r1; } r1 = r0; r0 = d; }
      n = len(lenR, ps); st = st < 7 ? 8 : 11;
    } else {
      r3 = r2; r2 = r1; r1 = r0; n = len(lenM, ps); st = st < 7 ? 7 : 10;
      const s = tree(slot, Math.min(n, 3) << 6, 6);
      if (s < 4) r0 = s; else {
        const k = (s >> 1) - 1; r0 = (2 | s & 1) << k;
        if (s < 14) r0 += rtree(spec, r0 - s, k);
        else { let v = 0; for (let i = k - 4; i > 0; i--) { range >>>= 1; const b = code >= range ? 1 : 0; if (b) code = code - range >>> 0; if (range < 0x1000000) { range = range << 8 >>> 0; code = (code << 8 | src[ip++]) >>> 0; } v = v << 1 | b; } r0 = (r0 + (v << 4) + rtree(align, 0, 4)) >>> 0; if (r0 === 0xffffffff) break; }
      }
    }
    n += 2; let f = op - r0 - 1; if (f < 0) throw new Error('damaged data'); while (n-- && op < size) out[op++] = out[f++];
  }
  return out;
}

/* worker.js -- runs the machine beside the page: frames out, keys and mouse in */
'use strict';
let M = null, NET = null, ctx = null, px = null, img = null, cfg = null, data = null, last = 0, gx = 0, gy = 0, hold = null, timer = 0, gen = 0;
const chan = new MessageChannel(), say = (o, t) => postMessage(o, t || []);
/* an add-on (pack.py --add): runs of 512-byte pieces from our disk or from the add-on */
function addon(old, x) {
  const d = new DataView(x.buffer), n = d.getUint32(0, true), out = new Uint8Array(d.getUint32(4, true)); let lit = 12 + n * 8, o = 0, sum = 0x811c9dc5;
  for (let i = 0; i < old.length; i++) sum = Math.imul(sum ^ old[i], 0x01000193); if (sum >>> 0 !== d.getUint32(8, true)) return old;   /* made for another disk */
  for (let i = 0; i < n; i++) { const len = d.getUint32(12 + i * 8, true) * 512, src = d.getUint32(16 + i * 8, true); if (src === 0xffffffff) { out.set(x.subarray(lit, lit + len), o); lit += len; } else out.set(old.subarray(src * 512, src * 512 + len), o); o += len; }
  return out;
}
function boot() {
  const g = ++gen; if (hold) { hold = null; say({ grab: false }); } gx = cfg.w >> 1; gy = cfg.h >> 1;
  M = new Machine({ ram: cfg.ram, width: cfg.w, height: cfg.h, kernel: data.kernel, rdisk: data.rdisk, now: () => performance.now(),
    onSerial(l) { if (cfg.log) say({ log: l }); const k = /wl: pointer (locked|free)/.exec(l); if (k) { if (k[1] === 'locked') hold = [gx, gy]; else if (hold) { [gx, gy] = hold; hold = null; } say({ grab: k[1] === 'locked' }); } const m = /intro: done|app: launch (\S+)/.exec(l); if (m) say({ mark: m[1] || 'desktop' }); },
    onPacket(f) { NET.frame(f); } });
  NET = new Net({ send(f) { M.receive(f); wake(); }, relay: cfg.relay, site: SITE(() => M, () => NET), WebSocket: self.WebSocket, fetch: self.fetch.bind(self), note: (k, h) => say({ note: k, host: h }) });
  img = new ImageData(cfg.w, cfg.h); px = new Uint32Array(img.data.buffer);
  step(g);
}
function draw() {
  const s = M.u32, o = M.fbHost >> 2, n = px.length; for (let i = 0; i < n; i++) { const v = s[o + i]; px[i] = 0xff000000 | (v & 0xff) << 16 | v & 0xff00 | v >>> 16 & 0xff; }
  ctx.putImageData(img, 0, 0);
}
function step(g) {
  if (g !== gen) return; timer = 0; const w = M.run(8), now = performance.now();
  if (now - last >= 15 && M.takeFrame()) { last = now; draw(); }
  if (w < 0) { draw(); const why = M.dead; M = null; if (why === 'restart') boot(); else say({ stopped: why }); return; }
  if (w > 0) timer = setTimeout(step, Math.min(w, 16), g); else chan.port2.postMessage(g);
}
chan.port1.onmessage = (e) => step(e.data);
function wake() { if (timer) { clearTimeout(timer); timer = 0; chan.port2.postMessage(gen); } }
onmessage = (e) => {
  const d = e.data;
  if (d.start) {
    cfg = d.start; ctx = cfg.canvas.getContext('2d', { alpha: false });
    try {
      const parts = cfg.packs.map((p, i) => unlzma(p, (f) => say({ progress: (i + f) / cfg.packs.length })));
      const all = parts[0], dv = new DataView(all.buffer), kn = dv.getUint32(0, true); let rd = all.subarray(4 + kn);
      if (parts[1]) rd = addon(rd, parts[1]);
      data = { kernel: all.slice(4, 4 + kn), rdisk: rd }; say({ progress: 1 }); boot();
    } catch (x) { say({ failed: String(x && x.stack || x) }); }
    return;
  }
  if (d.restart) { boot(); return; }
  if (!M) return;
  if (d.ask) say({ stats: Object.assign({ net: NET.stats, conns: NET.conns.size }, M.stats) });
  if (d.key) M.key(d.key, d.down);
  else if (!M.ks.mon) return;          /* DeviOS does not listen to the mouse yet: do not count the way it goes */
  else if (d.enter) { /* into the corner and out again: whatever came before, the two pointers agree now */
    if (!hold) { M.mouse(-9999, -9999, 0, 0); M.mousePacket(true); M.mouse(d.enter[0], d.enter[1], 0, 0); [gx, gy] = d.enter; } }
  else if (d.m) { const [x, y, b, z] = d.m; M.mouse(x - gx, y - gy, z || 0, b); gx = x; gy = y; }
  else if (d.rel) M.mouse(d.rel[0], d.rel[1], 0, d.rel[2]);
  wake();
};

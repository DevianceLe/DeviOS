/* net.js -- the network inside the page.  DeviOS sees an ordinary cable:
 * 10.0.2.15 by DHCP, router 10.0.2.2, DNS 10.0.2.3.  Behind it:
 *   - every name gets an address of its own from 198.18.0.0/15, so a TCP
 *     connection says which name it is for;
 *   - "devios.web" (and 10.0.2.2) is a small site made here, in the page;
 *   - other sites go through the relay when the page came from serve.py (a
 *     WebSocket per connection, so HTTPS is DeviOS's own from end to end);
 *   - without a relay, plain http is asked for with fetch(), which only works
 *     for sites that allow other pages to read them.
 * net = new Net({ send(frame), relay: 'ws://...' | null, site: { path: [type, text] }, WebSocket, fetch }) */
'use strict';
const GW = [10, 0, 2, 2], DNS = [10, 0, 2, 3], GUEST = [10, 0, 2, 15], GWMAC = [0x52, 0x55, 10, 0, 2, 2];
class Net {
  constructor(o) { this.o = o; this.names = new Map(); this.addrs = new Map(); this.next = 10; this.conns = new Map(); this.gmac = [255, 255, 255, 255, 255, 255]; this.id = 1; this.stats = { up: 0, down: 0, conns: 0 }; }
  sum(b, s = 0) { for (let i = 0; i < b.length; i += 2) s += b[i] << 8 | (b[i + 1] || 0); while (s >> 16) s = (s & 0xffff) + (s >> 16); return s; }
  eth(type, pay) { const f = new Uint8Array(14 + pay.length); f.set(this.gmac); f.set(GWMAC, 6); f[12] = type >> 8; f[13] = type & 255; f.set(pay, 14); this.stats.down += f.length; this.o.send(f); }
  ip(proto, src, dst, pay) {
    const p = new Uint8Array(20 + pay.length), id = this.id++ & 0xffff; p.set([0x45, 0, p.length >> 8, p.length & 255, id >> 8, id & 255, 0x40, 0, 64, proto, 0, 0, ...src, ...dst]);
    const c = ~this.sum(p.subarray(0, 20)) & 0xffff; p[10] = c >> 8; p[11] = c & 255; p.set(pay, 20); this.eth(0x800, p);
  }
  l4sum(proto, src, dst, seg, at) { seg[at] = seg[at + 1] = 0; let c = ~this.sum(seg, this.sum(new Uint8Array([...src, ...dst, 0, proto, seg.length >> 8, seg.length & 255]))) & 0xffff; if (proto === 17 && !c) c = 0xffff; seg[at] = c >> 8; seg[at + 1] = c & 255; }
  udp(src, sp, dst, dp, data) { const s = new Uint8Array(8 + data.length); s.set([sp >> 8, sp & 255, dp >> 8, dp & 255, s.length >> 8, s.length & 255]); s.set(data, 8); this.l4sum(17, src, dst, s, 6); this.ip(17, src, dst, s); }
  /* a frame from the guest */
  frame(f) {
    this.stats.up += f.length; const t = f[12] << 8 | f[13], p = f.subarray(14); this.gmac = [...f.subarray(6, 12)];
    if (t === 0x806) { if (p[7] === 1 && !(p[24] === GUEST[0] && p[27] === GUEST[3] && p[26] === GUEST[2])) this.eth(0x806, new Uint8Array([0, 1, 8, 0, 6, 4, 0, 2, ...GWMAC, ...p.subarray(24, 28), ...p.subarray(8, 18)])); return; }
    if (t !== 0x800 || p[0] >> 4 !== 4) return;
    const hl = (p[0] & 15) * 4, len = p[2] << 8 | p[3], src = [...p.subarray(12, 16)], dst = [...p.subarray(16, 20)], d = p.slice(hl, len);
    if (p[9] === 17) this.onUdp(src, dst, d); else if (p[9] === 6) this.onTcp(src, dst, d);
    else if (p[9] === 1 && d[0] === 8 && dst[0] === 10) { d[0] = 0; d[2] = d[3] = 0; const c = ~this.sum(d) & 0xffff; d[2] = c >> 8; d[3] = c & 255; this.ip(1, dst, src, d); }
  }
  onUdp(src, dst, d) {
    const sp = d[0] << 8 | d[1], dp = d[2] << 8 | d[3], q = d.subarray(8);
    if (dp === 67) this.dhcp(q);
    else if (dp === 53) { const r = this.dns(q); if (r) this.udp(dst, 53, src, sp, r); }
    else if (dp === 123 && q.length >= 48) {
      const r = new Uint8Array(48), v = new DataView(r.buffer), n = (this.o.wall ? this.o.wall() : Date.now()) / 1000 + 2208988800; r[0] = 0x24; r[1] = 1; r[2] = 6; r[3] = 0xEC; r.set([0x44, 0x56, 0x4F, 0x53], 12);
      r.set(q.subarray(40, 48), 24); for (const o of [16, 32, 40]) { v.setUint32(o, Math.floor(n)); v.setUint32(o + 4, Math.floor(n % 1 * 4294967296)); } this.udp(dst, 123, src, sp, r);
    }
  }
  dhcp(q) {
    let t = 0; for (let i = 240; i < q.length && q[i] !== 255;) { if (!q[i]) { i++; continue; } if (q[i] === 53) t = q[i + 2]; i += 2 + q[i + 1]; }
    const a = { 1: 2, 3: 5 }[t]; if (!a) return;
    const r = new Uint8Array(300); r.set([2, 1, 6, 0, ...q.subarray(4, 8)]); r.set(GUEST, 16); r.set(GW, 20); r.set(q.subarray(28, 44), 28); r.set([99, 130, 83, 99, 53, 1, a, 54, 4, ...GW, 51, 4, 0, 1, 81, 128, 1, 4, 255, 255, 255, 0, 3, 4, ...GW, 6, 4, ...DNS, 42, 4, ...GW, 255], 236);
    this.udp(GW, 67, [255, 255, 255, 255], 68, r);
  }
  addrOf(name) {
    if (name === 'devios.web') return GW; let a = this.names.get(name);
    if (!a) { const n = this.next++; a = [198, 18 + (n >> 16 & 1), n >> 8 & 255, n & 255]; this.names.set(name, a); this.addrs.set(a.join('.'), name); } return a;
  }
  dns(q) {
    let i = 12; const l = []; while (q[i]) { l.push(String.fromCharCode(...q.subarray(i + 1, i + 1 + q[i]))); i += 1 + q[i]; if (i > q.length) return null; }
    const name = l.join('.').toLowerCase(), type = q[i + 1] << 8 | q[i + 2], end = i + 5, ok = type === 1 && l.length > 1 && !/\.(local|arpa|lan)$/.test(name);
    const h = [q[0], q[1], 0x81, type === 1 && !ok || type === 12 ? 0x83 : 0x80, 0, 1, 0, ok ? 1 : 0, 0, 0, 0, 0];
    return new Uint8Array([...h, ...q.subarray(12, end), ...(ok ? [0xC0, 12, 0, 1, 0, 1, 0, 0, 0, 60, 0, 4, ...this.addrOf(name)] : [])]);
  }
  /* ---------------------------------------------- TCP: this end never loses anything, so there is nothing to resend */
  onTcp(src, dst, d) {
    const sp = d[0] << 8 | d[1], dp = d[2] << 8 | d[3], v = new DataView(d.buffer, d.byteOffset, d.length), seq = v.getUint32(4), ack = v.getUint32(8), fl = d[13], key = sp + '>' + dst.join('.') + ':' + dp, data = d.subarray((d[12] >> 4) * 4);
    let c = this.conns.get(key);
    if (fl & 4) { if (c) { this.conns.delete(key); c.up.close(); } return; }
    if (fl & 2) {
      if (c && c.isn === seq) { if (c.open) this.seg(c, 0x12, null, c.iss); return; }
      if (c) { this.conns.delete(key); c.up.close(); }          /* the port is used again */
      let ws = 0; for (let i = 20; i < (d[12] >> 4) * 4 && d[i];) { if (d[i] === 1) { i++; continue; } if (d[i] === 3) ws = d[i + 2] + 1; if (!d[i + 1]) break; i += d[i + 1]; }
      c = { key, isn: seq, src, dst, sp, dp, rcv: seq + 1 >>> 0, iss: 0x10000000, snd: 0x10000001, una: 0x10000001, win: d[14] << 8 | d[15], ws: ws ? ws - 1 : 0, wsOn: ws > 0, q: [], qn: 0, fin: 0, open: false };
      this.conns.set(key, c); this.stats.conns++; c.up = this.connect(c); return;
    }
    if (!c) { if (fl & 0x10) this.seg({ src, dst, sp, dp, rcv: seq, snd: ack }, 4, null, ack); return; }
    if (fl & 0x10) { if ((ack - c.una | 0) > 0) c.una = ack; c.win = (d[14] << 8 | d[15]) << (c.wsOn ? c.ws : 0); }
    if (data.length || fl & 1) {
      const off = c.rcv - seq | 0;
      if (off >= 0 && off <= data.length) { const n = data.subarray(off); if (n.length) { c.rcv = c.rcv + n.length >>> 0; c.up.send(n.slice()); } if (fl & 1 && off <= data.length && !c.gfin) { c.gfin = 1; c.rcv = c.rcv + 1 >>> 0; c.up.end(); } }
      this.seg(c, 0x10);
    }
    this.pump(c); if (c.gfin && c.fin === 2 && c.una === c.snd) this.conns.delete(key);
  }
  seg(c, fl, data, seq) {
    const opt = fl & 2 ? [2, 4, 5, 180, ...(c.wsOn ? [1, 3, 3, 7] : [])] : [], n = 20 + opt.length, s = new Uint8Array(n + (data ? data.length : 0)), v = new DataView(s.buffer);
    v.setUint16(0, c.dp); v.setUint16(2, c.sp); v.setUint32(4, seq === undefined ? c.snd : seq); if (fl & 0x10) v.setUint32(8, c.rcv); s[12] = n / 4 << 4; s[13] = fl; v.setUint16(14, fl & 2 ? 65535 : c.wsOn ? 2048 : 65535); s.set(opt, 20); if (data) s.set(data, n);
    this.l4sum(6, c.dst, c.src, s, 16); this.ip(6, c.dst, c.src, s);
  }
  /* what the other side calls */
  opened(c) { c.open = true; this.seg(c, 0x12, null, c.iss); }
  refused(c) { this.conns.delete(c.key); this.seg(c, 0x14, null, 0); }
  feed(c, u) { if (u.length) { c.q.push(u); c.qn += u.length; } this.pump(c); }
  ended(c) { if (!c.fin) c.fin = 1; this.pump(c); }
  pump(c) {
    if (!c.open) return; const lim = Math.min(c.win, 262144);
    while (c.q.length) {
      const room = lim - (c.snd - c.una >>> 0); if (room <= 0) return;
      const h = c.q[0], n = Math.min(1460, h.length, room), s = h.subarray(0, n); if (n === h.length) c.q.shift(); else c.q[0] = h.subarray(n); c.qn -= n;
      this.seg(c, 0x18, s); c.snd = c.snd + n >>> 0;
    }
    if (c.fin === 1) { c.fin = 2; this.seg(c, 0x11); c.snd = c.snd + 1 >>> 0; }
  }
  connect(c) {
    const ip = c.dst.join('.'), host = this.addrs.get(ip) || ip, local = ip === GW.join('.');
    if (local) { if (c.dp !== 80) { this.refused(c); return { send() {}, end() {}, close() {} }; } this.opened(c); return this.http(c, (q) => this.site(q)); }
    if (this.o.relay) return this.viaRelay(c, host);
    if (c.dp === 80) { this.opened(c); return this.http(c, (q) => this.viaFetch(host, q)); }
    if (this.o.note) this.o.note('norelay', host);
    this.refused(c); return { send() {}, end() {}, close() {} };
  }
  viaRelay(c, host) {
    const w = new this.o.WebSocket(this.o.relay), wait = []; let up = false; w.binaryType = 'arraybuffer';
    w.onopen = () => w.send(JSON.stringify({ host, port: c.dp }));
    w.onmessage = (e) => { if (typeof e.data === 'string') { if (e.data === 'ok') { up = true; this.opened(c); for (const x of wait) w.send(x); wait.length = 0; } else if (!c.open) this.refused(c); return; } this.feed(c, new Uint8Array(e.data)); };
    w.onclose = w.onerror = () => { if (!c.open) { if (this.conns.has(c.key)) this.refused(c); } else this.ended(c); };
    return { send(b) { if (up) w.send(b); else wait.push(b); }, end() { if (up) w.send('end'); else wait.push('end'); }, close() { w.close(); } };
  }
  /* plain HTTP answered in the page: one request at a time, closed after each */
  http(c, answer) {
    let buf = new Uint8Array(0), done = false;
    const self = this, take = async () => {
      let e = -1; for (let i = 0; i + 3 < buf.length; i++) if (buf[i] === 13 && buf[i + 1] === 10 && buf[i + 2] === 13 && buf[i + 3] === 10) { e = i; break; }
      if (e < 0 || done) return; const head = new TextDecoder('latin1').decode(buf.subarray(0, e)).split('\r\n'), [method, path] = head[0].split(' '), hd = {}; for (const l of head.slice(1)) { const k = l.indexOf(':'); hd[l.slice(0, k).toLowerCase()] = l.slice(k + 1).trim(); }
      const n = +(hd['content-length'] || 0); if (buf.length < e + 4 + n) return; done = true;
      let r; try { r = await answer({ method, path, head: hd, body: buf.subarray(e + 4, e + 4 + n) }); } catch (x) { r = [502, 'text/html', page('This site can\u2019t be opened here', 'A web page may only read sites that allow it. Start DeviOS from its own small server to reach the whole web.')]; }
      const body = typeof r[2] === 'string' ? new TextEncoder().encode(r[2]) : r[2], h = `HTTP/1.1 ${r[0]} ${r[0] < 400 ? 'OK' : 'Error'}\r\nContent-Type: ${r[1] === 'text/html' ? 'text/html; charset=utf-8' : r[1]}\r\nContent-Length: ${body.length}\r\nConnection: close\r\n\r\n`;
      self.feed(c, new TextEncoder().encode(h)); if (method !== 'HEAD') self.feed(c, body); self.ended(c);
    };
    return { send(b) { const n = new Uint8Array(buf.length + b.length); n.set(buf); n.set(b, buf.length); buf = n; take(); }, end() {}, close() {} };
  }
  site(q) { const p = q.path.split('?')[0], s = this.o.site || {}, e = s[p] || s[p + 'index.html']; if (!e) return [404, 'text/html', page('Not found', 'There is no such page on this site.')]; const b = typeof e[1] === 'function' ? e[1](q) : e[1]; return [200, e[0], b]; }
  async viaFetch(host, q) {
    if (q.method !== 'GET' && q.method !== 'HEAD') throw new Error('method'); let r; try { r = await this.o.fetch('https://' + host + q.path, { credentials: 'omit' }); } catch (e) { if (this.o.note) this.o.note('norelay', host); throw e; }
    return [r.status, r.headers.get('content-type') || 'text/html', new Uint8Array(await r.arrayBuffer())];
  }
}
function page(t, x) { return `<!DOCTYPE html><html><head><title>${t}</title></head><body style="background:#0e2e2e;color:#d8f0ee"><h1>${t}</h1><p>${x}</p></body></html>`; }

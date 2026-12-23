/* site.js -- http://devios.web/, the site that lives in the page */
'use strict';
const CSS = 'body{background:#0f1f1e;color:#dff8f7;margin:0}.b{padding:22px 30px}h1{color:#b6fffe;margin:0 0 6px}h2{color:#b6fffe;border-bottom:1px solid #275856}a{color:#a8fffd}p{color:#b5dcdb}td{padding:4px 14px 4px 0;border-bottom:1px solid #275856}.f{color:#88b0ae}';
const doc = (t, b) => `<!DOCTYPE html><html><head><title>${t}</title><style>${CSS}</style></head><body><div class="b">${b}</div></body></html>`;
function SITE(mach, net) {
  const n = (v) => Math.round(v).toLocaleString('en-US');
  return {
    '/index.html': ['text/html', () => doc('devios.web', `<h1>Hello from inside the page</h1><p>This website is served by the web page that DeviOS is running in. The request went through a real network card driver, DHCP, DNS and TCP on the way here.</p>
<h2>Look around</h2><p><a href="/machine.html">The machine right now</a><br><a href="/how.html">How this works</a></p>`)],
    '/machine.html': ['text/html', () => { const m = mach(), s = m.stats, k = net(); return doc('The machine', `<h1>The machine right now</h1><table><tr><td>Running for</td><td>${n((m.o.now() - m.t0) / 1000)} seconds</td></tr><tr><td>Screen</td><td>${m.w} x ${m.h}</td></tr>
<tr><td>Pieces of code translated</td><td>${n(s.regions)}</td></tr><tr><td>WebAssembly made</td><td>${n(s.bytes / 1024)} KB</td></tr><tr><td>Interrupts</td><td>${n(s.ints)}</td></tr><tr><td>Network connections</td><td>${n(k.stats.conns)}</td></tr><tr><td>Bytes received</td><td>${n(k.stats.down)}</td></tr></table><p>Press Reload for new numbers. <a href="/">Back</a></p>`); }],
    '/how.html': ['text/html', () => doc('How this works', `<h1>How this works</h1><p>The web page contains a small PC written in JavaScript: a 64-bit processor, memory, a screen, a keyboard, a mouse and a network card. It turns DeviOS's machine code into WebAssembly while it runs.</p><p>DeviOS itself is not changed. It is the same kernel, desktop and programs that run on a real computer.</p><p><a href="/">Back</a></p>`)],
  };
}

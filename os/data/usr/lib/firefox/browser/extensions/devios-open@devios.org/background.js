// DeviOS links (docs/firefox-alpine.md, "One Firefox"): dv-session hands a web address that a program or a click opens to the
// running Firefox through dv-firefox-open (native messaging host devios_open, the command of dv-session), as Firefox's own
// D-Bus remote would; DeviOS has no session bus.  It opens a tab in the last window used, or a window when there is none.
"use strict";
let port = null;

async function openUrl(url) {
  if (typeof url !== "string" || !/^https?:\/\//i.test(url)) return false;
  let win = null;
  try { win = await browser.windows.getLastFocused({ windowTypes: ["normal"] }); } catch (e) { win = null; }
  if (win && win.id !== undefined && !win.incognito) {
    await browser.tabs.create({ url, windowId: win.id, active: true });
    await browser.windows.update(win.id, { focused: true });
  } else {
    await browser.windows.create({ url });
  }
  return true;
}

function connect() {
  port = browser.runtime.connectNative("devios_open");
  port.onMessage.addListener(async (m) => {
    let ok = false;
    try { ok = await openUrl(m && m.url); } catch (e) { ok = false; }
    try { port.postMessage({ ok }); } catch (e) { }
  });
  port.onDisconnect.addListener(() => {
    port = null;
    setTimeout(connect, 10000);       // the host ended (an update of dv-session): start it again
  });
}
connect();

// pdfworker.js -- the PDF Viewer's reader (dv-pdf, docs/pdf.md), run as `mutool run pdfworker.js` (package mupdf-tools).
// MuPDF's own JavaScript: one request a line on stdin, answers a line each on stdout, then a padding line (flush below).
// Nothing here writes a file name, a password or the document's text anywhere but to dv-pdf through stdout.
//   open PATH              -> pages N, size I W H (each page, hundredths of a point), ready | password | error KIND
//   auth PASSWORD          -> auth-ok, then as open | auth-bad
//   render SEQ I K OUT     -> done SEQ I W H (page I at K/1000 pixels a point, written to OUT as a PNM) | fail SEQ I
//   find SEQ TEXT          -> hit SEQ I X0 Y0 X1 Y1[;...] (each match, hundredths of a point from the page's corner),
//                             scan SEQ I now and then, found SEQ MATCHES PAGES
// KIND: unreadable (no such file, no permission), broken (not a PDF MuPDF can read), empty (no pages).
var M = typeof mupdf !== "undefined" ? mupdf : this;
var doc = null;
var SIZES_MAX = 4000;          // pages whose size is sent at once; dv-pdf takes the last one for the rest
// print() does not flush: mutool's stdout is a pipe, so musl buffers it whole.  A line longer than any stdio buffer makes
// musl write out what it holds and the line itself; dv-pdf skips lines that start with a space.
var PAD = new Array(4200).join(" ");
function flush() { print(PAD); }

function r100(v) { return Math.round(v * 100); }

function opened() {
    var n = doc.countPages();
    if (n < 1) { print("error\tempty"); return; }
    print("pages\t" + n);
    for (var i = 0; i < n && i < SIZES_MAX; i++) {
        var b = null;
        try { b = doc.loadPage(i).getBounds(); } catch (e) { b = null; }
        if (b) print("size\t" + i + "\t" + r100(b[2] - b[0]) + "\t" + r100(b[3] - b[1]));
    }
    print("ready");
}

function open(path) {
    doc = null;
    try {
        doc = M.Document.openDocument(path);
    } catch (e) {
        var m = String(e);
        if (/cannot open|No such file|Permission denied|cannot find/i.test(m)) { print("error\tunreadable"); return; }
        try { doc = M.Document.openDocument(path, "application/pdf"); } catch (e2) { doc = null; }
        if (!doc) { print("error\tbroken"); return; }
    }
    try {
        if (doc.needsPassword()) { print("password"); return; }
        opened();
    } catch (e) {
        doc = null;
        print("error\tbroken");
    }
}

function render(a) {
    var seq = a[1], i = parseInt(a[2], 10), k = parseInt(a[3], 10) / 1000, out = a.slice(4).join("\t");
    try {
        var p = doc.loadPage(i);
        var pix = p.toPixmap(M.Matrix.scale(k, k), M.ColorSpace.DeviceRGB, false, true);
        pix.saveAsPNM(out);
        print("done\t" + seq + "\t" + i + "\t" + pix.getWidth() + "\t" + pix.getHeight());
    } catch (e) {
        print("fail\t" + seq + "\t" + i);
    }
}

function find(a) {
    var seq = a[1], text = a.slice(2).join(" "), total = 0, pages = 0, n = doc.countPages();
    for (var i = 0; i < n; i++) {
        var hits = [];
        try {
            var p = doc.loadPage(i), b = p.getBounds();
            hits = p.search(text) || [];        // case ignored (MuPDF 1.28: a second argument is options, not a count)
        } catch (e) { hits = []; }
        if (hits.length) pages++;
        for (var h = 0; h < hits.length; h++) {
            var parts = [];
            for (var q = 0; q < hits[h].length; q++) {
                var v = hits[h][q];
                var x0 = Math.min(v[0], v[2], v[4], v[6]) - b[0], x1 = Math.max(v[0], v[2], v[4], v[6]) - b[0];
                var y0 = Math.min(v[1], v[3], v[5], v[7]) - b[1], y1 = Math.max(v[1], v[3], v[5], v[7]) - b[1];
                parts.push(r100(x0) + " " + r100(y0) + " " + r100(x1) + " " + r100(y1));
            }
            if (parts.length) { print("hit\t" + seq + "\t" + i + "\t" + parts.join(";")); total++; }
        }
        if (i % 20 == 19) print("scan\t" + seq + "\t" + (i + 1));
        if (i % 20 == 19 || hits.length) flush();
    }
    print("found\t" + seq + "\t" + total + "\t" + pages);
}

for (;;) {
    var line;
    try { line = readline(); } catch (e) { break; }      // stdin closed: dv-pdf went away
    if (line === null || line === undefined) break;
    var a = String(line).split("\t");
    if (a[0] == "open") open(a.slice(1).join("\t"));
    else if (a[0] == "auth") {
        var ok = false;
        try { ok = doc && doc.authenticatePassword(a.slice(1).join("\t")); } catch (e) { ok = false; }
        if (ok) { print("auth-ok"); try { opened(); } catch (e) { print("error\tbroken"); } }
        else print("auth-bad");
    }
    else if (!doc) print("error\tnone");
    else if (a[0] == "render") render(a);
    else if (a[0] == "find") find(a);
    else if (a[0] == "quit") break;
    flush();
}
quit();

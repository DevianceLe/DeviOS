# The PDF Viewer (dv-pdf, package app-pdf)

DeviOS's own PDF viewer. Printing is a package of its own, `print` (`/usr/bin/dv-print`, [printing.md](printing.md)).

## What it does

A window on DeviOS's own toolkit (`user/pdf/pdf.c`, C, one source file in `mk/apps.mk`), in the desktop's look:

- opens a `.pdf` given on its command line, from Files (a double click), from Settings > Programs (it is the program for
  the PDF kind: its desktop entry has `X-DeviOS-Extensions=.pdf` and `MimeType=application/pdf`), or with Open (Ctrl+O);
- shows the pages one under the other and scrolls (wheel, arrows, Space); Page Up and Page Down go a page, Home and End
  to the first and last; the page field (Ctrl+G) goes to a page; the status bar says the file's name, "Page N of M" and
  the zoom;
- zooms: Fit width, Fit page, 25% to 400% (100% is 96 pixels an inch), `-` and `+`, Ctrl+= and Ctrl+-, Ctrl+wheel,
  Ctrl+0 (100%), Ctrl+1 (fit width), Ctrl+2 (fit page); the point in the middle stays in the middle;
- finds text (Ctrl+F, Enter): case ignored, every match marked on its page (the one shown in the accent colour, the
  others amber), Enter or F3 for the next, Shift+F3 or the left arrow for the one before, Escape clears them;
- a locked PDF asks for its password in the window; a wrong one says so; a broken file, a file that is not a PDF, a
  file that is gone and a missing MuPDF each get a plain-English message; a page that cannot be drawn says so on the page;
- Print (Ctrl+P) is there only when `/usr/bin/dv-print` exists: it runs `dv-print --dialog FILE` on its own (a new
  session, detached) and does nothing else; dv-print asks for the printer, copies and pages;
- comes back after a restart at its file, page and zoom (the saved state, `X-DeviOS-Restore=state`); each file opens in
  a window of its own (`X-DeviOS-Instance=multi`).

**Nothing private in the log:** the title is "PDF Viewer" only (the toolkit and dv-compositor log titles); the file's name
is painted in the status bar, a canvas, which is never logged; the file dialog is `UI_FD_PRIVATE`; the find field and the
password box are private widgets; the readers' stderr goes to `/dev/null`; the path and the password go to them through
their pipe, never on a command line. The password stays in memory while the file is open (a reader that is started again
needs it) and is wiped when the file closes; it is never saved. The log lines (`pdf: open pages=N`,
`pdf: page N drawn WxH in T ms`, `pdf: find matches=N pages=M`, `pdf: locked`, `pdf: error KIND` ...) carry numbers only.

## How it draws

MuPDF draws the pages: Alpine's `mutool` (package `mupdf-tools`) runs DeviOS's reader script
`/usr/share/dv-pdf/pdfworker.js` (`mutool run`, MuPDF's own JavaScript) as a Linux program. One request a line on its
stdin, one answer a line on its stdout; the protocol is at the top of the script (`open`, `auth`, `render`, `find`).

- **Two readers** a window: one draws pages, one finds text (started for each search, so drawing goes on meanwhile).
- **Lazily:** only the visible pages are drawn, from the middle out, at the zoom and the screen's own pixels (the
  display scale), then the page after and the page before; while a new zoom is drawn the old picture is shown scaled.
  A page is drawn at most 12 million pixels; past that it is enlarged. Up to 24 pages (40 million pixels) stay decoded.
- **Never waiting:** the answers come through `ui_watch_fd`; the window draws "Page N..." until a page is there.
- A drawn page is a PNM file in a private folder (`$XDG_RUNTIME_DIR` or `/tmp`, `dv-pdf.<pid>`, mode 700), read at once
  and deleted; a folder that a killed viewer left is removed at the next start.
- **A reader that ends** (a file that crashes MuPDF) is started again with the file (and its password) up to three times
  in a row; the page it was drawing is marked "could not be drawn" and not asked for again.
- **Flushing:** `print()` in `mutool run` does not flush a pipe (musl buffers it whole), so the script ends each answer
  with a line of 4,200 spaces, which makes musl write out what it holds; dv-pdf skips lines that start with a space.

Why mutool and not MuPDF's library linked in: DeviOS's own programs are static, freestanding C without libc or floating
point ([c-dialect.md](c-dialect.md)), and MuPDF needs libc, floating point and a dozen libraries; as a Linux program from
Alpine it comes and updates through the catalog, and a broken file can crash only the reader, never the window.

## The packages

| Package | Kind | What |
|---|---|---|
| `app-pdf` | app, default | `/usr/bin/dv-pdf`, `/usr/share/dv-pdf/pdfworker.js`, `/usr/share/applications/pdf.desktop`, the icon `pdf-viewer` (48 and 128, drawn by `tools/mkpdficon.py`); depends on `mupdf-tools` |
| `mupdf-tools` | meta | no files: `apk:mupdf-tools` (Alpine v3.25: mupdf-tools 1.28.5-r1 and what it needs, 22 packages, 11.7 MB to fetch, 25.6 MB on the drive where none is there yet). Printing (package `print`) uses its mutool too |

Alpine's x86_64 builds are plain x86-64; libjpeg-turbo and OpenSSL's libcrypto pick their AVX2 code at run time.

## Switches for testing

`DV_PDF_MUTOOL=`, `DV_PDF_WORKER=` and `DV_PDF_PRINT=` point dv-pdf at another mutool, reader script and dv-print;
`DV_PDF_DEBUG=1` logs the first word of each answer.

## Not done yet

Very large files (thousands of pages) are only partly measured: the sizes of the first 4,000 pages are read at the start,
the rest take the last one's.

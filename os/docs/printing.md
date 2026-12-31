# Printing: DeviOS's own driverless printing (package `print`)

DeviOS prints the way every network printer since about 2013 expects: **IPP Everywhere**, the driverless IPP of the Printer
Working Group (RFC 8010/8011, PWG 5100.14). AirPrint and Mopria printers speak it too. There is **no CUPS and no printer driver**:
one program of DeviOS's own, in C, `dv-print`. The PDF viewer is a package of its own ([pdf.md](pdf.md)).

| Piece | Where |
|---|---|
| `dv-print`: the command, finding printers, IPP, preparing the document, its print window | `user/print/` (`print.c` the command line and printers.conf, `pr_net.c` IPP over HTTP and mDNS, `pr_doc.c` the document, `pr_dialog.c` the window, `pr_core.c` everything that needs no system call), `mk/print.mk`, build.dv step `print`, `pkg/print.pkg` |
| Settings > Printers | `user/settings/pg_printers.c` (package app-settings), over `dv-print` |
| Firefox, Thunderbird, GTK's print dialog, `lp`: the print service that answers like CUPS | `user/print/pr_serve.c` (`dv-print --serve`, on 127.0.0.1:631), the boot job `/usr/share/devios/boot-jobs.d/print` (package print) |
| "Print this file" for other programs | `user/include/dvprint.h`: `ui_print_available()`, `ui_print_file(path)` |
| The printers | `/etc/devios/printers.conf` (the computer's: all accounts share the printers) |

## What it does

- **Finds printers by itself** (mDNS / DNS-SD, `_ipp._tcp` and `_ipps._tcp`) and takes one **by its address** (`ipp://HOST[:631]/ipp/print`,
  `ipps://` too; a bare address in Settings becomes `ipp://ADDRESS/ipp/print`). A host ending in `.local` is looked up by mDNS too.
- **Asks the printer** what it is and can (Get-Printer-Attributes): formats, paper, one or two sides, colour, resolutions, its state and
  why, its ink or toner (marker-names/levels), its queue (Get-Jobs).
- **Prints** with Print-Job: copies, pages, one or two sides (long or short edge), colour or black and white, paper. Then it follows the
  job (Get-Job-Attributes every 1.5 s) to completed, canceled or aborted; `--no-wait` only sends it. Cancel-Job cancels one.
- **Files:** PDF, plain text (UTF-8), JPEG, PNG, GIF, BMP.

| The file | A printer that takes PDF | A printer that takes no PDF (PWG raster) |
|---|---|---|
| PDF | as it is (pages it can't pick itself: `mutool merge` cuts them first) | mutool draws each page, dv-print writes PWG raster |
| text | DeviOS's own PDF (Courier 10 pt, the printer's paper, tabs every 8, form feed = new page) | that PDF as raster |
| JPEG | as it is when it takes image/jpeg (`print-scaling=fit`), else a PDF of DeviOS's own around it (DCT data kept) | as it is (every IPP Everywhere printer takes JPEG) |
| PNG | as it is when it takes image/png, else the toolkit decodes it into a PDF (fitted, turned when that fits better) | that PDF as raster |
| GIF, BMP | the toolkit decodes it into a PDF | that PDF as raster |
| the test page | DeviOS's own PDF (below) | that PDF as raster |

**PWG raster** (image/pwg-raster, PWG 5102.4; every IPP Everywhere printer must take it): MuPDF's `mutool draw` (package
`mupdf-tools`) draws one page at a time at the printer's resolution (300 dpi when it offers it, else the next higher, else the
highest) into a picture, sRGB or sGray as the printer lists (`pwg-raster-document-type-supported`); dv-print puts it in the middle of the
paper, turns a page that lies the other way, makes it smaller when it does not fit, and for two-sided printing turns the back sides the
way the printer asks (`pwg-raster-document-sheet-back`: rotated, flipped, manual-tumble; CrossFeedTransform/FeedTransform say so in the
page's header). Copies a printer can't make itself (`copies-supported` 1..1) are the pages again in the raster, and a PDF or JPEG job is sent
again. A printer that takes only **PCLm** gets mutool's own PCLm. Without `mupdf-tools`, a printer that takes PDF still prints PDF, text,
JPEG and pictures; only raster printers need it, and dv-print and Settings say so.

**The test page** is DeviOS's own drawing (`pdf_testpage` in pr_core.c): a teal band with "DeviOS" and three rings, five waves, the
four inks and red, green, blue, teal, eleven grey steps, line widths from 0.25 to 8 pt, a circle that should be round, a frame half
an inch inside the paper, small type, and the printer's facts (name, model, address, formats, colour, two-sided, when, which DeviOS).

## The command

```
dv-print --list [--raw]                 the printers of this computer (the default has a *) and those found on the network
dv-print --find [--raw]                 only look on the network (2 s)
dv-print --add URI [NAME] [--force]     asks the printer first; the first one added is the default; --force adds one that does not answer
dv-print --remove NAME | --default NAME
dv-print --info [NAME]                  state, reasons, model, formats, colour, two-sided, paper, raster facts, "marker" and "job" lines
dv-print [--printer NAME|URI] [--copies N] [--pages 2-5,7] [--sides one|two|two-short] [--mono] [--media a4|letter|PWG-NAME] [--no-wait] FILE
dv-print --test [--printer NAME]        the test page
dv-print --jobs                         what waits at each printer (NAME:ID)
dv-print --cancel [NAME:]ID
dv-print --dialog FILE                  the print window
dv-print --write-test-page OUT.pdf [PWG-NAME]   the test page as a file (made-up printer facts)
dv-print --serve [--port N]             the print service for CUPS programs (below); a boot job starts it
```

Without `--printer`: the default printer, else the only one; with none set up, the one printer found on the network (it is not added).
`--raw` lines are tab-separated (`printer NAME URI INFO DEFAULT`, `found NAME URI MODEL`); `--info` lines are `key value` (Settings reads
both). Exit status 0, 1 when it did not work (the reason on stderr), 2 wrong use.

**printers.conf** (`/etc/devios/printers.conf`; `$DV_PRINT_CONF` instead, for tests):

```
default=Office
[Office]
uri=ipp://192.0.2.10:631/ipp/print
info=Printer Model 9
media=iso_a4_210x297mm        (optional: this printer's paper unless the command says)
sides=two-sided-long-edge     (optional)
mono=1                        (optional)
```

DeviOS's programs all run as uid 0 today ([accounts.md](accounts.md)), so any account may change it; Settings shows the Printers page
to administrators only (like Devices). The print window is for every account.

## The print window

`dv-print --dialog FILE` (app id `print`): the printers (the computer's, then those found on the network, "(on the network)"), the
printer's state, copies, pages (empty or "all" for all), sides and colour (only what the printer can), paper (the printer's own
among A4, Letter, Legal, A5, A3, Executive, B5, photo sizes, envelopes), a "Printers" button that opens Settings > Printers. Print
sends it on a worker thread; the bar and the line under it say what happens (preparing the pages, sending, printing, done); the window
closes itself 2.5 s after the printer said done. Cancel during a job cancels it at the printer.

**For other programs** (the PDF viewer's Print button, any app): `#include "dvprint.h"`, then `ui_print_file(path)`: it starts
`dv-print --dialog path` in a session of its own (the window outlives the caller; nothing waits); -ENOENT when the package print is not
installed (`ui_print_available()` asks first, to hide a Print button). It is a header only so that no other program, the toolkit or an
add-on changes with it (a function in the toolkit, like ui_open_url in kernel/ui_app.c, would relink every app and the desktop add-on).

## Settings > Printers

The printers set up (the default marked; a click selects one), the selected printer's state and why, what it says, model, address,
what it takes, a bar for each ink or toner (or "Some left" / "The printer does not say"), Test page, Make default, Remove (asks first),
its queue with Cancel for each job; printers found on the network with Add; Look again; Add a printer by its address. Every value is
dv-print's answer (`--list --raw` when the page opens and after a change, `--info NAME` every 10 s while it is open), asked on Settings'
job threads. Without the package print the page says so and opens Software. Log: `settings: printer ...` with printer names only.

## Firefox, Thunderbird and other CUPS programs

Firefox, Thunderbird and every GTK program print through **libcups** (Alpine's `/usr/lib/libcups.so.2`, package alpine-base; Chrome's is
Debian's): Firefox's print window lists printers with cupsEnumDests/cupsGetDests and asks each one with cupsCopyDestInfo, then hands the
PDF it made to GTK's CUPS backend as a GtkPrintJob. libcups looks for its server in `$CUPS_SERVER`, `~/.cups/client.conf`,
`/etc/cups/client.conf`, then `/run/cups/cups.sock` if that exists, then **localhost:631**. DeviOS has no CUPS, no `/etc/cups` and no
socket there, so **`dv-print --serve`** listens on **127.0.0.1:631** (only there) and answers like CUPS's cupsd, with dv-print's printing
behind it. It is DeviOS's own code, written from the IPP specifications and what the CUPS programs send; no code of CUPS is in it.
The boot job starts it at every start, and when the package is installed; a second one finds the port taken and ends. When
the package brings a new dv-print, the service starts itself again (it looks once a minute, and waits for running jobs).

| A program sends | The service answers |
|---|---|
| CUPS-Get-Printers (lpstat, GTK, Firefox; with printer-type/-mask from cupsEnumDests) | the printers of printers.conf, the default first; with none set up, those found on the network (mDNS, looked again after a minute), so a new computer works with no setting up |
| CUPS-Get-Default | the default printer (printers.conf's, else the first) |
| Get-Printer-Attributes on `/printers/NAME` (lp, cupsCopyDestInfo with "all" and media-col-database) | what the printer itself says (asked again after 30 s; one that does not answer: stopped, `offline-report`, asked again after 2 minutes), told as cupsd tells it: printer-uri-supported `ipp://localhost:631/printers/NAME`, device-uri the printer's own address, state and reasons, make and model, ink levels, printer-type, **document-format-supported** application/pdf, image/jpeg, png, gif, bmp, text/plain, octet-stream (dv-print makes of it what the printer takes), copies 1-999, page-ranges, sides and colour as the printer can, media-supported/-default/-ready, media-col-database/-default with 3 mm margins, every `*-default` when libcups asks for `printer-defaults` |
| `GET /printers/NAME.ppd`, CUPS-Get-PPD (GTK's dialog asks for it) | a PPD made from the same answers: PageSize/PageRegion (A4, Letter ... by their PPD names, else the PWG name), ImageableArea, PaperDimension, Duplex when it has two sides, ColorModel Gray/RGB when it has colour, `*cupsFilter2: "application/pdf ..."`; `cupstestppd` passes it |
| Print-Job (GTK, so Firefox and Thunderbird), Create-Job + Send-Document (lp), Close-Job, Validate-Job | job-id, job-uri `ipp://localhost:631/jobs/ID`; the document goes to the spool folder, a worker prints the jobs in turn with `pr_print` (print.c), follows each at the printer, and deletes the file once it is at the printer. PostScript and PCL are refused at once (document-format-not-supported) |
| the job's options | `copies`; `page-ranges`; `sides` or GTK's `Duplex` (None, DuplexNoTumble, DuplexTumble); `print-color-mode`, `output-mode` or GTK's `ColorModel` (Gray); `media`, GTK's `PageSize`/`PageRegion` (A4, Letter, or a PWG name), `media-col` (its size matched to the printer's paper); over printers.conf's own `media=`, `sides=`, `mono=`. `number-up`, `orientation-requested`, `Collate`, `job-sheets` are taken and left alone (the PDF has its orientation) |
| Get-Jobs, Get-Job-Attributes | the service's jobs (the last 64): pending, processing (at the printer: its words in job-state-message), completed, canceled, aborted; `which-jobs`, `limit`, `requested-attributes` |
| Cancel-Job, Cancel-Jobs, Cancel-My-Jobs, Purge-Jobs (`cancel ID`, `cancel -a`) | a waiting job is dropped; a running one is canceled at the printer |
| CUPS-Get-Classes | not-found (no classes); anything else: operation-not-supported |

What they really send was read from the service's own trace (`DV_PRINT_TRACE=1`: each operation and its attributes' **names**, to stderr):
lpstat sends CUPS-Get-Printers and CUPS-Get-Default; lp Get-Printer-Attributes, then Create-Job (copies, job-sheets, media, number-up,
orientation-requested, output-mode, print-color-mode, sides) and Send-Document with the file (chunked, last-document); Firefox's libcups
calls add Get-Printer-Attributes "all"; GTK sends CUPS-Get-Printers, `GET /printers/NAME.ppd` and a Print-Job with `Duplex`, `copies`,
`PageSize`, `ColorModel`, `Collate` (Content-Length, the PDF after the request). GTK passes no page-ranges for a file job: Firefox and
Thunderbird put only the chosen pages in the PDF themselves.

HTTP/1.1 with keep-alive, Content-Length or chunked bodies, `Expect: 100-continue`; a request may be 256 MiB at most. The spool folder is
`/var/spool/dv-print` (0700, emptied at the start); `$DV_PRINT_SPOOL`, `$DV_PRINT_PORT` (or `--port`) for tests.
Log: `print: serving on 127.0.0.1:631`, `print: served job ID on PRINTER completed|canceled|aborted`: printer names only, never a
document's name (job-name stays in the service's memory, for Get-Jobs on this computer).

## How it talks

- **IPP over HTTP/1.1**: `POST /ipp/print` with `Content-Type: application/ipp` and `Content-Length` (the IPP request, then the
  document streamed from its file in 64 KiB pieces); the answer with Content-Length, chunked, or until the printer closes; `100
  Continue` skipped. HTTP 401 (a password), 426 (wants TLS) and 404 are said in plain words. `requesting-user-name` is always
  `devios` (no account name leaves the computer); `job-name` is the file's name (the printer's panel shows it), "DeviOS test page"
  for the test page.
- **ipps**: lib/net's TLS client (TLS 1.2/1.3), **without checking the certificate**: printers make their own certificates, and nothing
  better than trust on first use exists for them (CUPS does the same). The documents go encrypted, but a machine that pretends to be the
  printer is not noticed. TLS writes its own two lines to stderr (`tls: WARNING verification off ...`).
- **mDNS**: DeviOS's network stack sends to a multicast group (kernel/addons/net/net_mcast.h: the group's own Ethernet address, TTL 1)
  but `ip_input` drops frames sent to a group, and there is no IP_ADD_MEMBERSHIP. So dv-print asks the way RFC 6762 section 6.7 calls
  "legacy unicast": the question goes from an ordinary UDP port (not 5353) to 224.0.0.251:5353 (sent twice, 2 s), and every responder
  answers that port directly with a unicast packet, which the stack takes. A responder that gives the PTR alone is asked again for
  the SRV, TXT and A records. The printer's address becomes `ipp://ADDRESS:PORT/rp` (rp from TXT; ipp preferred when both ipp and ipps
  answer). A real mDNS listener (multicast receive in net.ko and IP_ADD_MEMBERSHIP in linux.ko) would add announcements as printers come
  and go; this does not need it.
- `$DV_PRINT_MDNS=ADDR:PORT` sends the question there instead, `$DV_PRINT_MUTOOL` another mutool, `$DV_PRINT_CONF` another
  printers.conf, `$DV_PRINT_BIN` (Settings) another dv-print: for tests.

**Log:** the command prints to its terminal only. The window logs `print: dialog up (N printers set up)`, `print: job PRINTER ID completed`,
`print: failed PRINTER (why)`; TLS logs the printer's address. Never a document's name or what is in it.

## How far it was tried

The print service was tried against Alpine's own lpstat, lp and cancel, against what Firefox asks libcups, and against GTK's own print
job, with stand-in printers on 127.0.0.1 (PDF; raster only, mono, one-sided, no copies; raster two-sided with back sides rotated; PCLm
only) found through a stand-in mDNS responder; every document they got was checked (PDF byte for byte, page counts, page ranges, copies,
PWG headers and every line decoded). Against a real printer (an inkjet that takes PWG raster at 600 dpi, URF and JPEG, no PDF) only with
questions that change nothing: mDNS, Get-Printer-Attributes over ipp and ipps, Get-Jobs. Nothing has been printed on a real printer yet.

## Not done

- **Firefox and Thunderbird** print through the print service (above). Tried with Alpine's libcups, lp/lpstat and GTK's own CUPS
  backend against stand-ins; Firefox's and Thunderbird's windows themselves were not driven in a test (no headless way to press Print),
  nor Chrome (Debian's libcups, the same requests). Qt programs' CUPS plugin goes the same way, untried. Printers shared by a CUPS server
  elsewhere, classes, n-up, banner pages, held jobs: none; jobs are kept in memory only (a restart forgets finished ones).
- **URF** (Apple raster): printers that take only image/urf (AirPrint printers before IPP Everywhere, about 2010-2013) are told so;
  most of them take JPEG too, which works.
- Printers on USB (IPP-over-USB), LPD, raw port 9100, PostScript or PCL printers without IPP: none.
- Passwords (HTTP 401 printers), the certificate of ipps printers (above), holding jobs, finishing (staples), trays,
  print quality, borderless photos, N-up, scaling choices other than fitting pictures.
- The print window's pages field takes 3, 2-5, 1,4-6 but shows no page count of the document.
- Fax, scanning (eSCL).

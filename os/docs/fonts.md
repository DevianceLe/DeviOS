# Fonts

DeviOS's own programs (the taskbar, Settings, Files, the Terminal and the others) draw Greek, Cyrillic, Chinese, Japanese,
Korean, Arabic, symbols and colour emoji, not only Latin letters. This document says where the fonts come from, how to choose
your own, and how the font engine works. Read it if text shows boxes, or if you want to change how text is drawn.

Linux programs (Firefox, Chrome, Telegram ...) draw their own text through fontconfig. They find the same fonts in the same
places, so they need nothing extra.

## Using it

The three font packages are installed by default:

| Package | What is in it | Size |
|---|---|---|
| `font-noto` | Noto Sans, Serif and Mono (Latin, Greek, Cyrillic), Symbols, Symbols2, Math, Arabic, Hebrew, Thai, Devanagari, Bengali, Tamil, Armenian, Georgian, regular and bold | about 13 MB |
| `font-noto-emoji` | Noto Color Emoji | about 11 MB |
| `font-noto-cjk` | Noto Sans CJK, regular and bold (Chinese, Japanese, Korean, in all five regional forms and monospace) | about 40 MB |

A computer without them draws boxes for anything outside Latin-1, as DeviOS did before. Software, or `pkg install font-noto`
in the Terminal, brings them back. All three are under the SIL Open Font License 1.1.

The files go into `/usr/share/fonts/noto/` and fontconfig's `/etc/fonts/conf.avail` and `conf.d`: Alpine Linux's own paths,
so Linux programs find them by themselves. Alpine's `58-noto.conf` is left out on purpose: it would make Noto the first
choice of every Linux program, and the programs should keep the faces they prefer.

### Your own list: `fonts.conf`

DeviOS's programs read the first of these that exists:

1. `/etc/devios/fonts.conf`: this computer's own list.
2. `/usr/share/devios/fonts.conf`: the list that comes with the package `data-fonts`.
3. The same list, built into the toolkit.

One font per line, tried in order:

```
[mono] [bold] [emoji] PATH [INDEX]   one font; a file that is not there is skipped
scan DIR                             the other fonts in DIR and one level of its folders, by name, after the listed ones
# a comment
```

- `mono`: only for the monospace faces (Terminal, Editor). `bold`: only for the bold faces. A line with neither serves
  every face, and a bold face falls back to regular fonts too.
- `emoji`: the colour emoji font.
- `INDEX`: the face inside a `.ttc` collection. Noto Sans CJK has 0 Japanese, 1 Korean, 2 Simplified Chinese,
  3 Traditional Chinese, 4 Hong Kong, and 5 to 9 the same in monospace.
- `scan` takes only regular faces (nothing with Bold, Italic, Light, Thin, Black, Medium, Condensed or Oblique in the
  name) and never an emoji font.

The shipped order is: Noto Sans Mono and Noto Sans; Symbols, Symbols2, Math; CJK (Simplified Chinese forms, and Mono SC for
the monospace faces); Arabic, Hebrew, Thai, Devanagari, Bengali, Tamil, Armenian, Georgian; emoji; then
`scan /usr/share/fonts`.

**Example:** on a Japanese computer, copy `/usr/share/devios/fonts.conf` to `/etc/devios/fonts.conf` and put
`/usr/share/fonts/noto/NotoSansCJK-Regular.ttc 0` before the other CJK lines, so that shared characters take their Japanese
forms. Programs read the list when they start.

## How it works

### How a character is drawn

| Step | Where the glyph comes from |
|---|---|
| 1 | **The interface face**, DeviOS's own packed fonts (`/usr/share/fonts/devios-ui*.dvf`, made by [`tools/mkfont.py`](../tools/mkfont.py)), if it has the character. ASCII and Latin-1 cost exactly what they always did. |
| 2 | **The fallback chain** ([`lib/ui/font_fb.c`](../lib/ui/font_fb.c)): the first font in `fonts.conf` whose `cmap` has the character, for the face's kind (regular, bold, mono, mono bold). |
| 3 | **Colour emoji** (Noto Color Emoji) for an emoji cluster, and for a character no text font has. |
| 4 | **A box**, only when no installed font has the character. |

- **Placement.** A fallback glyph sits on the interface face's baseline at the em size of the face as shown. With
  [display scaling](desktop.md#display-size) that is the larger size, so text stays sharp at 175 %.
- **Layout.** Programs lay out in logical pixels. `ui_text_width`, `ui_text_fit`, `ui_text_box` (wrapping, the
  ellipsis) and `ui_text` measure and draw the same widths.
- **Bold.** Bold faces use the chain's `bold` fonts. A bold face without one is drawn with a one-pixel smear.
- **Monospace (Terminal, Editor).** The cell grid stays. A fallback glyph takes one cell, or two when it is wider than
  1.5 cells (CJK, emoji), centred in them. The Terminal's own `vt_wcwidth` gives CJK two cells as well.
- **Combining marks.** A mark on a base from the same font takes the font's own position. A mark on a base from another
  face is centred over the base: `e` from the interface face plus U+0301 from Noto Sans looks like the composed `é`.

### Clusters

Text is measured, drawn and cut one grapheme cluster at a time (`fx_cluster_end`). A cluster is a code point with what
belongs to it: its combining marks (also the marks and signs of Hebrew, Arabic, Devanagari, Bengali, Tamil and Thai),
variation selectors, emoji skin tones, a ZWJ (U+200D) and the code point after it, tag characters (flags such as
England's), a regional-indicator pair (a flag), and CR LF. A cluster holds at most 32 code points. The ellipsis never cuts
inside one; wrapping breaks at spaces.

A cluster counts as **emoji** when its first code point is emoji by default, or when it holds U+FE0F, a keycap (U+20E3), a
skin tone, or a ZWJ followed by an emoji. U+FE0E (text style) turns this off. An emoji cluster:

1. loses its variation selectors (Noto Color Emoji has no glyph for U+FE0F),
2. is mapped to glyphs,
3. goes through the font's **GSUB ligatures** (lookup type 4, also inside type 7, of the features `ccmp`, `liga` and
   `rlig`, in lookup order), which turn family and profession sequences, skin tones, keycaps, flags and tag sequences into
   one glyph each,
4. loses any joiners left over.

U+FE0F, U+FE0E, ZWJ, ZWNJ, tags and the other default-ignorable characters never draw a box. Emoji are blended in their own
colours; the text colour's alpha still applies, so a faded label fades its emoji too.

### The font engine

[`lib/ui/font_tt.c`](../lib/ui/font_tt.c) and [`font_tt.h`](../lib/ui/font_tt.h) are DeviOS's own code: integer arithmetic only
(DeviOS's compiler has no floating point, see [c-dialect.md](c-dialect.md)), plain x86-64 without AVX, in programs only. The
kernel keeps its own small face for its rescue and panic screens.

- **Files.** `.ttf`, `.otf` and `.ttc` collections, a face chosen by index. They are mapped read-only; when mapping fails, a
  file up to 32 MiB is read whole. Every read is bounds-checked, so a damaged font gives missing glyphs, never a fault.
- **Tables.** `cmap` formats 4 and 12, `head` (its bold bit), `hhea`, `maxp`, `hmtx`.
- **Outlines.** TrueType `glyf` (simple glyphs, and composites with scale and offset), and CFF Type 2 charstrings with local
  and global subroutines, CID-keyed fonts with FDArray and FDSelect (Noto Sans CJK), flex; hint masks are skipped.
- **Rasteriser.** Curves are flattened to lines with an error under 0.1 pixel. Coverage is the exact area per pixel by the
  signed-area method in 1/256 pixel steps; overlaps count as non-zero winding, approximated by clamping. Coverage goes
  through the same gamma (0.9) as the packed faces, so a Greek word has the weight of the Latin around it. There is no
  hinting.
- **Colour emoji.** CBLC/CBDT: index formats 1 to 5, image formats 17 to 19 (PNG, decoded by
  [`lib/ui/img_png.c`](../lib/ui/img_png.c)). The largest strike is scaled to the em with an area filter in premultiplied
  colour.
- **Caches** (in `font_fb.c`): which font draws a code point, per face kind (2048 entries); the drawn glyphs, first in first
  out, at most 1024 glyphs and 3 MiB. A program that draws only ASCII opens no font and caches nothing. A mapped font costs
  address space; only the pages actually read take memory.
- **Threads.** One `dv_mutex` guards the chain and the caches, so programs that draw from several threads are safe.

### How the packages are made

[`tools/alpine/fontpkg.py`](../tools/alpine/fontpkg.py) builds the three packages from Alpine Linux's signed packages. It
checks the signature of Alpine's index and each package's checksum (as the other Alpine tools do), writes the files to the
package store by their SHA-256, writes `pkg/font-*.pkg`, and adds their lines to `pkg/alpine-files.txt`:

```bash
python3 -I tools/alpine/fontpkg.py . CACHE --store DIR [--fetch] [--root DIR]
```

`--fetch` downloads missing packages from Alpine's mirror; `--root DIR` also unpacks the files into DIR to look at them. A
release needs the store files in its update feed, as for every Alpine file ([packages-alpine.md](packages-alpine.md)).
Making `font-noto-cjk` an optional package instead of a default one is one word in the script's `PKGS` table.

## Limits

- **No shaping and no bidi.** Arabic, Hebrew, the Indic scripts and Thai are drawn left to right with each character's
  isolated form. You can read them letter by letter, but it is not correct typography: Arabic and Hebrew run in reverse
  order, Devanagari's vowel sign I comes after its consonant, and there are no conjuncts.
- **GSUB:** only ligature lookups, which is what emoji need. No contextual lookups (types 5 and 6): a lone regional
  indicator shows its letter.
- **No GPOS:** no kerning; marks are placed as described above.
- **No hinting.** CFF `seac` accents are not drawn (Noto does not use them); `glyf` point matching is not done.
- **The kernel's screens** (panic, rescue) still draw boxes outside ASCII.

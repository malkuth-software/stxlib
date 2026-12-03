# Glyphs: fonts, shaping, hinting and rasterizing

Headers: `font_file.hpp`, `glyph_store.hpp`, `glyph_shape.hpp`,
`glyph_hinter.hpp`, `glyph_mask.hpp`, `glyph_face.hpp` (all under
`include/stxlib/`). Namespace: `stxlib::glyphs`. Tests:
`tests/font_file_tests.cpp`, `tests/glyph_*_tests.cpp`.

STXlib's own text pipeline, in place of FreeType and HarfBuzz: it reads a
font, shapes a run of text into positioned glyphs, fits each glyph's
outline to the pixel grid, and draws a coverage mask. None of it runs a font
program.

## The pieces, in order of use

| Piece | What it does |
|---|---|
| font reader (`font_file.hpp`) | reads TrueType and OpenType files: the table directory and collections, `head`, `maxp`, `hhea`, `hmtx`, `OS/2`, `name`, `cmap` formats 0, 4, 6 and 12, `loca` and `glyf` (composites included) and CFF outlines |
| glyph store (`glyph_store.hpp`) | keeps the outlines in use in memory of a fixed size, so a glyph is read from the font once |
| shaper (`glyph_shape.hpp`) | turns a run of characters (one font, script and direction) into glyphs, advances, offsets and clusters, from the font's own substitution and positioning lookups |
| hinter (`glyph_hinter.hpp`) | moves an outline's points at a size so stems and the tops and bottoms of letters fall on whole pixels, from the outline alone |
| rasterizer (`glyph_mask.hpp`) | writes one byte of coverage per pixel from lines and quadratic and cubic curves |
| faces (`glyph_face.hpp`) | `Typeface` (one per face for the whole program, any threads) and `Face` (one per drawing thread) tie it together |

A caller that has glyph numbers and positions from shaping needs nothing
else but a `Face`.

## Guarantees

- **A font is untrusted.** Every offset and count in it is checked against
  the bytes before use. A font that is not well formed where it is read is
  refused, there or (for one glyph) when that glyph is loaded. A CFF
  charstring is drawing operators with fixed limits; TrueType instructions
  are skipped.
- **Measured against references.** The font reader's numbers are the ones
  FreeType 2.14.2 gives for the same file. The shaper is a conversion of
  harfrust 0.16.0 held to HarfBuzz 14.6: for the scripts it shapes, glyphs,
  clusters, advances and offsets match HarfBuzz for an unhinted FreeType
  font at the same size. The rasterizer's curve subdivision is FreeType's
  smooth rasterizer's, in its own units, so the two draw the same chords;
  its rule is written in the header as a definition.
- **Bounded memory.** The glyph store has a fixed size (`StoreLimits`):
  kept glyphs (named in advance) plus recent glyphs in two halves, so a
  glyph in use is never forgotten and one unused while a half fills twice
  is. Shaping plans are kept up to `ShaperLimits::plans`, least recently
  used given up.
- **Threads.** A `Typeface` may be used from any threads at once; a `Face`
  belongs to one thread.
- **Hinting modes.** `HintMode::light` moves points along y only (crisp
  line heights, widths as designed); `HintMode::monochrome` moves both axes
  and makes stems whole pixels wide, for one-bit masks.

## Limits

- Scripts whose letters must be reordered or joined by rules outside the
  font (Arabic, the Indic scripts, Khmer, Myanmar, Hangul as jamo) get the
  font's default lookups only: their text is drawn, not shaped.
- No font program runs, so a font that relies on its TrueType instructions
  is hinted by the auto-hinter instead.
- Masks are not cached: text is drawn at positions to 1/64 of a pixel, so a
  `Face` keeps the outline fitted to a size and makes the mask each time.

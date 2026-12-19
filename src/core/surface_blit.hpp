#pragma once

// The display surface's present (surface.hpp): which rows of the caller's
// BGRA8 pixels to copy, and the copy to the framebuffer's own format.
//
// Pure code: no system call, no allocation. Tested on every host
// (tests/surface_tests.cpp):
// - copy_rect: every rectangle of a 5 by 4 surface, in every format,
//   against a per-pixel reference, with every pixel outside the rectangle
//   checked untouched;
// - plan_rows and copy_bands: every set of one or two rectangles on a 6 by
//   5 surface and a fixed pseudo-random sample of three and four, checked
//   for the band rules below and for the copy (every damaged pixel
//   converted, every row no rectangle touches untouched), in every format;
// - two pages: random frame sequences, each frame's band set carried to the
//   next, checked so the shown page equals the caller's pixels after every
//   flip.
//
// The formats are what the framebuffers offer on the reference machines:
// 32-bit pixels with blue in the lowest byte (UEFI GOP's
// PixelBlueGreenRedReserved8BitPerColor on x86, most Linux fbdev drivers),
// 32-bit with red in the lowest byte (the Raspberry Pi firmware's
// framebuffer under FreeBSD's bcm2835 driver, "fbswap: 1"), and 16-bit
// RGB565 (a small panel). Linux reports the channel offsets; fbd(4) reports
// only the depth, so on FreeBSD the order is the caller's
// (SurfaceOptions::pixel_order).

#include "stxlib/surface.hpp"
#include "stxlib/types.hpp"

namespace stxlib::surface_blit {

enum class FramebufferFormat : u8 {
    bgrx8888 = 0,
    rgb565 = 1,
    rgbx8888 = 2,
};

struct FramebufferView final {
    Byte* pixels;
    usize row_bytes;
    u32 width;
    u32 height;
    FramebufferFormat format;
};

// Rows top..bottom - 1 of the surface, columns left..right - 1 of each:
// the rows some damaged rectangle touches, and the span from the leftmost
// to the rightmost column any of them damages there.
struct RowBand final {
    u32 top;
    u32 bottom;
    u32 left;
    u32 right;
};

// Whether `rect` is non-empty and lies within width by height (no
// overflow in the sums).
[[nodiscard]] bool rect_within(const SurfaceRect& rect, u32 width, u32 height) noexcept;

// The bands to copy for `count` rectangles and `carried_count` bands of an
// earlier plan (a flipped page's previous frame; 0 for none), written to
// `bands` (room for `capacity`). Each rectangle requires rect_within;
// carried bands came from this function for the same surface. The rules:
// - the bands are sorted by top and apart: each band's top is above the
//   next band's top less one (rows that touch or overlap are one band), so
//   no row is copied twice;
// - every damaged pixel (of a rectangle or a carried band) lies in a band;
// - every row of a band is a row some input damages: no row is copied that
//   nothing damaged;
// - a band's columns run from the least left to the greatest right of the
//   inputs that touch its rows.
// When the inputs would need more than `capacity` bands, an input with no
// band to join joins the band below it (the last band when none is below),
// which then also covers the undamaged rows between them; the bands stay
// sorted and apart. Returns how many bands were written (0 for no input or
// no room).
[[nodiscard]] usize plan_rows(const SurfaceRect* rects, usize count, const RowBand* carried, usize carried_count,
                              RowBand* bands, usize capacity) noexcept;

// Copies each band of `from` to the same place in `to`, converting. Each
// band from plan_rows for a surface of `from`'s size, and `to` the same
// size. A band as wide as the surface whose rows are packed the same in
// both, in BGRX, is one copy.
void copy_bands(const SurfacePixels& from, const FramebufferView& to, const RowBand* bands, usize count) noexcept;

// Copies `rect` of `from` to the same place in `to`, converting. Requires
// rect_within for both, and from's row_bytes at least width * 4, to's at
// least width times its pixel size.
void copy_rect(const SurfacePixels& from, const FramebufferView& to, const SurfaceRect& rect) noexcept;

// One BGRA8 pixel as RGB565: the top 5, 6 and 5 bits of red, green, blue.
[[nodiscard]] u16 rgb565_of(Byte blue, Byte green, Byte red) noexcept;

} // namespace stxlib::surface_blit

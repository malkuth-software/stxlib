#include "core/surface_blit.hpp"

#include <cstring>

namespace stxlib::surface_blit {

namespace {

// One row's columns left..right - 1 of `source` (BGRA8) into `target`, in
// `format`. The format is chosen once per row, outside the column loops.
void copy_row(const Byte* const source, Byte* const target, const u32 columns, const FramebufferFormat format) noexcept {
    switch (format) {
    case FramebufferFormat::bgrx8888:
        std::memcpy(target, source, static_cast<usize>(columns) * 4U);
        return;
    case FramebufferFormat::rgbx8888:
        for (u32 column = 0U; column < columns; ++column) {
            const usize at = static_cast<usize>(column) * 4U;
            target[at] = source[at + 2U];
            target[at + 1U] = source[at + 1U];
            target[at + 2U] = source[at];
            target[at + 3U] = source[at + 3U];
        }
        return;
    case FramebufferFormat::rgb565:
        for (u32 column = 0U; column < columns; ++column) {
            const Byte* const pixel = source + static_cast<usize>(column) * 4U;
            const u16 value = rgb565_of(pixel[0], pixel[1], pixel[2]);
            // Little-endian, as both reference machines store it.
            target[static_cast<usize>(column) * 2U] = static_cast<Byte>(value & 0xFFU);
            target[static_cast<usize>(column) * 2U + 1U] = static_cast<Byte>(value >> 8U);
        }
        return;
    default:
        // A value outside the enumeration: nothing is copied.
        return;
    }
}

[[nodiscard]] usize pixel_bytes(const FramebufferFormat format) noexcept {
    return format == FramebufferFormat::rgb565 ? 2U : 4U;
}

[[nodiscard]] RowBand band_of(const SurfaceRect& rect) noexcept {
    const RowBand band{rect.y, rect.y + rect.height, rect.x, rect.x + rect.width};
    return band;
}

void widen(RowBand& band, const RowBand& input) noexcept {
    if (input.top < band.top) band.top = input.top;
    if (input.bottom > band.bottom) band.bottom = input.bottom;
    if (input.left < band.left) band.left = input.left;
    if (input.right > band.right) band.right = input.right;
}

// Adds `input` to the sorted, apart bands bands[0..count): merged into
// every band it touches or overlaps (a band whose rows end where the
// input's begin, or the other way round, touches it), the merged bands
// closed up. Returns the new count. With no room for a separate band, the
// input joins the band below it (the last band when there is none below),
// which keeps the bands sorted and apart.
usize add_band(RowBand* const bands, usize count, const usize capacity, const RowBand& input) noexcept {
    // The first band whose rows reach the input's (its bottom at or below
    // the input's top: bottoms are exclusive, so equal rows touch).
    usize first = 0U;
    while (first < count && bands[first].bottom < input.top) first += 1U;
    // One past the last band that touches: its top at or above the input's bottom.
    usize last = first;
    while (last < count && bands[last].top <= input.bottom) last += 1U;
    if (first == last) {
        if (count == capacity) {
            const usize joined = first < count ? first : count - 1U;
            widen(bands[joined], input);
            return count;
        }
        for (usize index = count; index > first; --index) bands[index] = bands[index - 1U];
        bands[first] = input;
        return count + 1U;
    }
    RowBand merged = input;
    for (usize index = first; index < last; ++index) widen(merged, bands[index]);
    bands[first] = merged;
    const usize removed = last - first - 1U;
    for (usize index = first + 1U; index + removed < count; ++index) bands[index] = bands[index + removed];
    return count - removed;
}

} // namespace

bool rect_within(const SurfaceRect& rect, const u32 width, const u32 height) noexcept {
    if (rect.width == 0U || rect.height == 0U) return false;
    if (rect.x >= width || rect.y >= height) return false;
    const bool fits = rect.width <= width - rect.x && rect.height <= height - rect.y;
    return fits;
}

u16 rgb565_of(const Byte blue, const Byte green, const Byte red) noexcept {
    const u32 value = ((static_cast<u32>(red) >> 3U) << 11U) | ((static_cast<u32>(green) >> 2U) << 5U) |
                      (static_cast<u32>(blue) >> 3U);
    return static_cast<u16>(value);
}

usize plan_rows(const SurfaceRect* const rects, const usize count, const RowBand* const carried,
                const usize carried_count, RowBand* const bands, const usize capacity) noexcept {
    if (capacity == 0U) return 0U;
    usize written = 0U;
    for (usize index = 0U; index < count; ++index) written = add_band(bands, written, capacity, band_of(rects[index]));
    for (usize index = 0U; index < carried_count; ++index) written = add_band(bands, written, capacity, carried[index]);
    return written;
}

void copy_bands(const SurfacePixels& from, const FramebufferView& to, const RowBand* const bands,
                const usize count) noexcept {
    const usize target_pixel = pixel_bytes(to.format);
    const bool packed_alike = to.format == FramebufferFormat::bgrx8888 && from.row_bytes == to.row_bytes;
    for (usize index = 0U; index < count; ++index) {
        const RowBand& band = bands[index];
        const u32 columns = band.right - band.left;
        if (packed_alike && band.left == 0U && band.right == from.width) {
            // Whole rows, packed the same: the band is one run of bytes.
            const usize offset = static_cast<usize>(band.top) * from.row_bytes;
            std::memcpy(to.pixels + offset, from.pixels + offset,
                        static_cast<usize>(band.bottom - band.top) * from.row_bytes);
            continue;
        }
        for (u32 y = band.top; y < band.bottom; ++y) {
            const Byte* const source =
                from.pixels + static_cast<usize>(y) * from.row_bytes + static_cast<usize>(band.left) * 4U;
            Byte* const target =
                to.pixels + static_cast<usize>(y) * to.row_bytes + static_cast<usize>(band.left) * target_pixel;
            copy_row(source, target, columns, to.format);
        }
    }
}

void copy_rect(const SurfacePixels& from, const FramebufferView& to, const SurfaceRect& rect) noexcept {
    const usize target_pixel = pixel_bytes(to.format);
    for (u32 row = 0U; row < rect.height; ++row) {
        const usize y = static_cast<usize>(rect.y) + row;
        const Byte* const source = from.pixels + y * from.row_bytes + static_cast<usize>(rect.x) * 4U;
        Byte* const target = to.pixels + y * to.row_bytes + static_cast<usize>(rect.x) * target_pixel;
        copy_row(source, target, rect.width, to.format);
    }
}

} // namespace stxlib::surface_blit

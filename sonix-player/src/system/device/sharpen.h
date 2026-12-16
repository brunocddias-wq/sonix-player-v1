#ifndef SHARPEN_H
#define SHARPEN_H

#include <stdbool.h>
#include <stdint.h>

// Screen sharpness (Settings -> Appearance -> Sharpness).
//
// An unsharp mask on the whole RGB565 picture, applied as the finished frame
// is copied to the panel -- never inside the frame LVGL keeps, which must
// stay clean: LVGL blends new drawing over what it already has and copies
// areas between its pages, so a filter written back into its own buffer would
// be sharpened again on every redraw until the picture fell apart.
//
// Per channel: out = c + amount * (4c - up - down - left - right), amount
// from the level. Flat pixels (all four neighbours equal) are copied as they
// are, which is nearly every pixel of an interface, so the cost tracks the
// edges on screen rather than its size. Integers only, no allocation.

#define SHARPEN_MAX 3

// Filters the rectangle x1..x2, y1..y2 (inclusive, clamped to the page) of
// `src` into `dst`. Both are whole pages of `width` x `height` pixels: the
// neighbours outside the rectangle are read from `src`. With `rotate180`
// the pixel at (x, y) lands at (W-1-x, H-1-y), for "Rotate screen".
// `level` 0 is a plain copy.
void sharpen_rgb565(uint16_t *dst, const uint16_t *src, int width, int height, int x1, int y1, int x2, int y2,
					int level, bool rotate180);

#endif /* SHARPEN_H */

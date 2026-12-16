#include "sharpen.h"

#include <string.h>

// amount = AMOUNT[level] / 8: a quarter, a half, the full Laplacian.
static const int AMOUNT[SHARPEN_MAX + 1] = {0, 2, 4, 8};

static inline int clampi(int v, int hi) { return v < 0 ? 0 : (v > hi ? hi : v); }

static inline uint16_t sharpen_px(uint16_t c, uint16_t u, uint16_t d, uint16_t l, uint16_t r, int amount) {
	if (u == c && d == c && l == c && r == c) {
		return c;
	}
	int cr = c >> 11, cg = (c >> 5) & 0x3F, cb = c & 0x1F;
	int lr = 4 * cr - (u >> 11) - (d >> 11) - (l >> 11) - (r >> 11);
	int lg = 4 * cg - ((u >> 5) & 0x3F) - ((d >> 5) & 0x3F) - ((l >> 5) & 0x3F) - ((r >> 5) & 0x3F);
	int lb = 4 * cb - (u & 0x1F) - (d & 0x1F) - (l & 0x1F) - (r & 0x1F);
	cr = clampi(cr + lr * amount / 8, 31);
	cg = clampi(cg + lg * amount / 8, 63);
	cb = clampi(cb + lb * amount / 8, 31);
	return (uint16_t)((cr << 11) | (cg << 5) | cb);
}

void sharpen_rgb565(uint16_t *dst, const uint16_t *src, int width, int height, int x1, int y1, int x2, int y2,
					int level, bool rotate180) {
	if (x1 < 0) {
		x1 = 0;
	}
	if (y1 < 0) {
		y1 = 0;
	}
	if (x2 >= width) {
		x2 = width - 1;
	}
	if (y2 >= height) {
		y2 = height - 1;
	}
	if (x1 > x2 || y1 > y2) {
		return;
	}
	int amount = AMOUNT[level < 0 ? 0 : (level > SHARPEN_MAX ? SHARPEN_MAX : level)];

	for (int y = y1; y <= y2; y++) {
		const uint16_t *row = src + (size_t)y * width;
		const uint16_t *up = y > 0 ? row - width : row;
		const uint16_t *down = y < height - 1 ? row + width : row;
		uint16_t *out = rotate180 ? dst + (size_t)(height - 1 - y) * width : dst + (size_t)y * width;

		if (amount == 0) {
			if (rotate180) {
				for (int x = x1; x <= x2; x++) {
					out[width - 1 - x] = row[x];
				}
			} else {
				memcpy(out + x1, row + x1, (size_t)(x2 - x1 + 1) * sizeof(uint16_t));
			}
			continue;
		}

		for (int x = x1; x <= x2; x++) {
			uint16_t l = x > 0 ? row[x - 1] : row[x];
			uint16_t r = x < width - 1 ? row[x + 1] : row[x];
			uint16_t v = sharpen_px(row[x], up[x], down[x], l, r, amount);
			out[rotate180 ? width - 1 - x : x] = v;
		}
	}
}

// The H.264 path's BGRX -> NV12 conversion: the SIMD rows against the arithmetic they stand for,
// and converting only a rectangle against converting everything.
#include "wsm/h264_encoder.hpp"

#include <cstdint>
#include <cstdlib>
#include <iostream>
#include <vector>

using wsm::remote::bgrx_to_nv12;
using wsm::remote::bgrx_to_nv12_rect;

static int failures = 0;
#define CHECK(c) do { if (!(c)) { std::cerr << "FAILED " << __LINE__ << ": " #c "\n"; ++failures; } } while (0)

// BT.709 limited range, as h264_encoder.cpp documents it.
static void reference(const std::vector<uint8_t>& src, int w, int h, std::vector<uint8_t>& out) {
    out.assign(static_cast<size_t>(w) * h * 3 / 2, 0);
    uint8_t* uv = out.data() + static_cast<size_t>(w) * h;
    for (int y = 0; y < h; y += 2) {
        for (int x = 0; x < w; x += 2) {
            int rs = 0, gs = 0, bs = 0;
            for (int dy = 0; dy < 2; ++dy) {
                for (int dx = 0; dx < 2; ++dx) {
                    const uint8_t* p = &src[(static_cast<size_t>(y + dy) * w + x + dx) * 4];
                    const int B = p[0], G = p[1], R = p[2];
                    out[static_cast<size_t>(y + dy) * w + x + dx] = static_cast<uint8_t>(((47 * R + 157 * G + 16 * B + 128) >> 8) + 16);
                    rs += R; gs += G; bs += B;
                }
            }
            const int R = rs >> 2, G = gs >> 2, B = bs >> 2;
            uv[static_cast<size_t>(y / 2) * w + x] = static_cast<uint8_t>(((-26 * R - 87 * G + 112 * B + 128) >> 8) + 128);
            uv[static_cast<size_t>(y / 2) * w + x + 1] = static_cast<uint8_t>(((112 * R - 102 * G - 10 * B + 128) >> 8) + 128);
        }
    }
}

int main() {
    std::srand(7);
    // Widths around the SIMD block size (8 pixels), with extremes and noise.
    for (int w : {2, 6, 8, 10, 16, 30, 64, 126, 258}) {
        const int h = 12;
        std::vector<uint8_t> src(static_cast<size_t>(w) * h * 4);
        for (size_t i = 0; i < src.size(); ++i) src[i] = static_cast<uint8_t>(std::rand());
        for (int i = 0; i < w * 4 && i < 64; ++i) src[i] = (i / 4) % 2 ? 255 : 0;                 // black / white
        for (int i = 0; i < w && i < 12; ++i) { uint8_t* p = &src[(static_cast<size_t>(w) * 2 + i) * 4]; p[0] = i % 3 == 0 ? 255 : 0; p[1] = i % 3 == 1 ? 255 : 0; p[2] = i % 3 == 2 ? 255 : 0; p[3] = 255; }
        std::vector<uint8_t> want, got(static_cast<size_t>(w) * h * 3 / 2, 0);
        reference(src, w, h, want);
        bgrx_to_nv12(src.data(), w, h, w * 4, got.data(), got.data() + static_cast<size_t>(w) * h, w, h);
        CHECK(got == want);
    }
    // A rectangle only: what is inside matches the whole conversion, the rest is untouched.
    {
        const int w = 128, h = 64;
        std::vector<uint8_t> src(static_cast<size_t>(w) * h * 4);
        for (auto& b : src) b = static_cast<uint8_t>(std::rand());
        std::vector<uint8_t> whole, part(static_cast<size_t>(w) * h * 3 / 2, 0x55);
        reference(src, w, h, whole);
        const int x0 = 33, y0 = 17, x1 = 71, y1 = 40;   // widened to 32..72, 16..40
        bgrx_to_nv12_rect(src.data(), w, h, w * 4, part.data(), part.data() + static_cast<size_t>(w) * h, w, h, x0, y0, x1, y1);
        bool inside_ok = true, outside_ok = true;
        for (int y = 0; y < h; ++y) {
            for (int x = 0; x < w; ++x) {
                const bool in = x >= 32 && x < 72 && y >= 16 && y < 40;
                const size_t yi = static_cast<size_t>(y) * w + x, ci = static_cast<size_t>(w) * h + static_cast<size_t>(y / 2) * w + x;
                if (in) inside_ok = inside_ok && part[yi] == whole[yi] && part[ci] == whole[ci];
                else outside_ok = outside_ok && part[yi] == 0x55 && part[ci] == 0x55;
            }
        }
        CHECK(inside_ok);
        CHECK(outside_ok);
        // Out of range and empty rectangles do nothing (and don't crash).
        std::vector<uint8_t> same = part;
        bgrx_to_nv12_rect(src.data(), w, h, w * 4, part.data(), part.data() + static_cast<size_t>(w) * h, w, h, 500, 500, 900, 900);
        bgrx_to_nv12_rect(src.data(), w, h, w * 4, part.data(), part.data() + static_cast<size_t>(w) * h, w, h, 10, 10, 10, 10);
        CHECK(part == same);
    }
    // Scaled: a rectangle of the scaled picture equals the same pixels of the whole scaled picture.
    {
        const int sw = 200, sh = 120, dw = 150, dh = 90;
        std::vector<uint8_t> src(static_cast<size_t>(sw) * sh * 4);
        for (auto& b : src) b = static_cast<uint8_t>(std::rand());
        std::vector<uint8_t> whole(static_cast<size_t>(dw) * dh * 3 / 2, 0), part(whole.size(), 0);
        bgrx_to_nv12(src.data(), sw, sh, sw * 4, whole.data(), whole.data() + static_cast<size_t>(dw) * dh, dw, dh);
        bgrx_to_nv12_rect(src.data(), sw, sh, sw * 4, part.data(), part.data() + static_cast<size_t>(dw) * dh, dw, dh, 40, 20, 110, 70);
        bool ok = true;
        for (int y = 20; y < 70; ++y)
            for (int x = 40; x < 110; ++x) {
                const size_t yi = static_cast<size_t>(y) * dw + x, ci = static_cast<size_t>(dw) * dh + static_cast<size_t>(y / 2) * dw + x;
                ok = ok && part[yi] == whole[yi] && part[ci] == whole[ci];
            }
        CHECK(ok);
        // A flat colour stays flat through the scaler (grey 128 -> Y 126, U = V = 128).
        std::vector<uint8_t> flat(static_cast<size_t>(sw) * sh * 4, 128);
        bgrx_to_nv12(flat.data(), sw, sh, sw * 4, whole.data(), whole.data() + static_cast<size_t>(dw) * dh, dw, dh);
        bool flat_ok = true;
        for (size_t i = 0; i < whole.size(); ++i) flat_ok = flat_ok && whole[i] == (i < static_cast<size_t>(dw) * dh ? 126 : 128);
        CHECK(flat_ok);
    }
    if (failures) return 1;
    std::cout << "h264 convert tests passed\n";
    return 0;
}

#pragma once
// Low-latency H.264 for `wsm remote`: Media Foundation's encoder MFT, the GPU's (NVENC, Quick
// Sync, AMF) when there is one, else Microsoft's software encoder. Settings are those of game
// streaming: no B-frames, low-delay rate control, an IDR frame only when asked for, every input
// frame comes out at once.
//
// Input is the VNC framebuffer (BGRX); it is scaled and converted to NV12 (BT.709, limited range)
// here. Output is one Annex B access unit per input frame, with SPS/PPS before each IDR frame.

#include <cstdint>
#include <memory>
#include <string>
#include <vector>

namespace wsm::remote {

class H264Encoder {
public:
    H264Encoder();
    ~H264Encoder();
    H264Encoder(const H264Encoder&) = delete;
    H264Encoder& operator=(const H264Encoder&) = delete;

    // w, h: output size (rounded down to even). kbps: target bitrate.
    bool open(int w, int h, int fps, int kbps, std::string& err);
    void close();
    bool is_open() const;
    int width() const;
    int height() const;
    bool hardware() const;          // a GPU encoder
    std::string name() const;       // the encoder's friendly name

    void set_bitrate(int kbps);
    void request_keyframe();

    // Encodes one frame of `bgrx` (src_w x src_h, `stride` bytes per row), scaled to the open
    // size. ts_ms: capture time. Returns false on an encoder error (then reopen). `out` gets the
    // access units that came out (normally this frame's; none if the encoder still holds it).
    struct Unit { std::string data; bool key = false; int64_t ts_ms = 0; };
    bool encode(const uint8_t* bgrx, int src_w, int src_h, int stride, int64_t ts_ms, std::vector<Unit>& out);

    // The same in two steps, for a caller that holds the screen only briefly: update() converts
    // the screen (or only `rect`: x0, y0, x1, y1 in source pixels, what changed since the last
    // update) into the encoder's own picture; encode_picture() encodes that picture as it is.
    void update(const uint8_t* bgrx, int src_w, int src_h, int stride, const int* rect);
    bool has_picture() const;
    bool encode_picture(int64_t ts_ms, std::vector<Unit>& out);

private:
    struct Impl;
    std::unique_ptr<Impl> d_;
};

// BGRX (any size) -> NV12 at dst_w x dst_h (even), bilinear when scaling. BT.709 limited range.
void bgrx_to_nv12(const uint8_t* src, int sw, int sh, int sstride, uint8_t* y, uint8_t* uv, int dw, int dh);
// Only the destination rectangle x0, y0 .. x1, y1 (exclusive; widened to even pixels).
void bgrx_to_nv12_rect(const uint8_t* src, int sw, int sh, int sstride, uint8_t* y, uint8_t* uv, int dw, int dh,
                       int x0, int y0, int x1, int y1);

} // namespace wsm::remote

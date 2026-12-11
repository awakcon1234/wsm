#pragma once
// The guest's frames on the GPU, for wsm remote's H.264 encoder (frame_shm.hpp's mapping, protocol
// version 2): WSM makes BGRA textures on the GPU QEMU's library draws on, shares them with QEMU,
// and QEMU's reads of the display copy each frame into one of them on the GPU. The encoder takes
// a frame from there, converts it to NV12 on the GPU (Nv12Converter) and hands the encoder a GPU
// surface: no read-back, conversion or upload through the CPU. Where any of it is missing (an
// older QEMU, another adapter, a refused import, a frame QEMU did not copy), the CPU's frame is
// used as before.

#include <cstdint>
#include <memory>
#include <string>

struct ID3D11Device;
struct ID3D11DeviceContext;
struct ID3D11Texture2D;

namespace wsm::remote {

// A Direct3D 11 device on the DXGI adapter of `luid` (8 bytes, as Vulkan's deviceLUID; nullptr:
// the default adapter), with video support and multithread protection (Media Foundation's
// encoder uses it from its own threads). nullptr, with `err`, where there is none.
ID3D11Device* make_d3d11_device(const uint8_t* luid, std::string& err);

// BGRA -> NV12 on the GPU (ID3D11VideoProcessor): BT.709, limited range, scaled when the sizes
// differ, as bgrx_to_nv12 does on the CPU.
class Nv12Converter {
public:
    Nv12Converter();
    ~Nv12Converter();
    Nv12Converter(const Nv12Converter&) = delete;
    Nv12Converter& operator=(const Nv12Converter&) = delete;

    bool open(ID3D11Device* device, std::string& err);
    void close();
    // Queues the conversion of `src` (BGRA, sw x sh) into `dst` (NV12, dw x dh, made with
    // D3D11_BIND_RENDER_TARGET) on the device's immediate context.
    bool convert(ID3D11Texture2D* src, int sw, int sh, ID3D11Texture2D* dst, int dw, int dh);
    // Waits up to timeout_ms for the GPU to finish what was queued so far (an event query).
    bool finish(int timeout_ms = 200);

private:
    struct Impl;
    std::unique_ptr<Impl> d_;
};

// The consumer's side of the GPU frames (wsm-frame-shm.h, "GPU frames").
class GpuFrames {
public:
    explicit GpuFrames(std::string base, uint32_t display = 0);
    ~GpuFrames();
    GpuFrames(const GpuFrames&) = delete;
    GpuFrames& operator=(const GpuFrames&) = delete;

    // Opens the mapping, takes the consumer's place, and makes a device on the writer's adapter.
    // False where there is no mapping, its writer exports no GPU frames (an older QEMU, a version
    // 1 header), another consumer holds the place, or no device could be made.
    bool open(std::string& err);
    void close();
    bool is_open() const;
    ID3D11Device* device() const;
    ID3D11DeviceContext* context() const;
    // The writer is the one the textures were given to, and is alive.
    bool alive();
    // The consumer wants GPU frames (call at least every WSM_FRAME_SHM_ACTIVE_MS / 2).
    void want();
    // Textures of width x height given to the writer, unless the ones it has are. False where they
    // could not be made or given.
    bool ensure(int width, int height);
    // The writer imported the current textures (a refused import stays refused for them).
    bool imported() const;
    // The texture of the slot that holds frame `frame`, taken for reading; nullptr where none does.
    ID3D11Texture2D* acquire(uint64_t frame, int& slot);
    // Gives slot `slot` back, once the GPU work that read it has completed.
    void release(int slot);

private:
    struct Impl;
    std::unique_ptr<Impl> d_;
};

} // namespace wsm::remote

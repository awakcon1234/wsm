// The guest's frames on the GPU (gpu_frames.cpp): BGRA -> NV12 on the GPU against the CPU's
// conversion (bgrx_to_nv12), the GPU's H.264 encoder taking those surfaces, and the consumer's
// side of the protocol (wsm-frame-shm.h, "GPU frames") against a writer in this process that does
// what QEMU's does: imports the textures by the handles it was given, writes a frame into one, and
// makes the slot READY. Needs a Direct3D 11 GPU; parts that need the GPU's encoder say so and skip.
#include "wsm/frame_shm.hpp"
#include "wsm/gpu_frames.hpp"
#include "wsm/h264_encoder.hpp"

#include <windows.h>
#include <d3d11_1.h>
#include <dxgi1_2.h>
#include <wrl/client.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <iostream>
#include <string>
#include <vector>

using Microsoft::WRL::ComPtr;
using namespace wsm::remote;

static int failures = 0;
#define CHECK(c) do { if (!(c)) { std::cerr << "FAILED " << __LINE__ << ": " #c "\n"; ++failures; } } while (0)

namespace {

// A smooth picture with solid blocks: a GPU's chroma filter and the CPU's 2x2 mean agree on it.
std::vector<uint8_t> picture(int w, int h, int seed) {
    std::vector<uint8_t> px(static_cast<size_t>(w) * h * 4);
    for (int y = 0; y < h; ++y)
        for (int x = 0; x < w; ++x) {
            uint8_t* p = &px[(static_cast<size_t>(y) * w + x) * 4];
            p[0] = static_cast<uint8_t>((x * 255) / std::max(1, w - 1));
            p[1] = static_cast<uint8_t>((y * 255) / std::max(1, h - 1));
            p[2] = static_cast<uint8_t>(((x + y + seed * 37) * 255) / std::max(1, w + h - 2) & 0xFF);
            p[3] = 255;
            const int bx = x / 64, by = y / 64;
            if ((bx + by + seed) % 5 == 0) { p[0] = 30; p[1] = 200; p[2] = 90; }   // solid blocks
        }
    return px;
}

ComPtr<ID3D11Texture2D> bgra_texture(ID3D11Device* d, int w, int h, const uint8_t* px, UINT misc = 0) {
    D3D11_TEXTURE2D_DESC td{};
    td.Width = static_cast<UINT>(w); td.Height = static_cast<UINT>(h);
    td.MipLevels = 1; td.ArraySize = 1;
    td.Format = DXGI_FORMAT_B8G8R8A8_UNORM;
    td.SampleDesc.Count = 1;
    td.Usage = D3D11_USAGE_DEFAULT;
    td.BindFlags = D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_RENDER_TARGET;
    td.MiscFlags = misc;
    D3D11_SUBRESOURCE_DATA data{px, static_cast<UINT>(w * 4), 0};
    ComPtr<ID3D11Texture2D> t;
    d->CreateTexture2D(&td, px ? &data : nullptr, &t);
    return t;
}

ComPtr<ID3D11Texture2D> nv12_texture(ID3D11Device* d, int w, int h) {
    D3D11_TEXTURE2D_DESC td{};
    td.Width = static_cast<UINT>(w); td.Height = static_cast<UINT>(h);
    td.MipLevels = 1; td.ArraySize = 1;
    td.Format = DXGI_FORMAT_NV12;
    td.SampleDesc.Count = 1;
    td.Usage = D3D11_USAGE_DEFAULT;
    td.BindFlags = D3D11_BIND_RENDER_TARGET;
    ComPtr<ID3D11Texture2D> t;
    d->CreateTexture2D(&td, nullptr, &t);
    return t;
}

// A texture's bytes through a staging copy: BGRA rows (w * 4), or NV12's Y rows then UV rows (w).
std::vector<uint8_t> read_back(ID3D11Device* d, ID3D11Texture2D* t) {
    D3D11_TEXTURE2D_DESC td{};
    t->GetDesc(&td);
    td.Usage = D3D11_USAGE_STAGING;
    td.BindFlags = 0;
    td.MiscFlags = 0;
    td.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
    ComPtr<ID3D11Texture2D> staging;
    ComPtr<ID3D11DeviceContext> ctx;
    d->GetImmediateContext(&ctx);
    if (FAILED(d->CreateTexture2D(&td, nullptr, &staging))) return {};
    ctx->CopyResource(staging.Get(), t);
    D3D11_MAPPED_SUBRESOURCE m{};
    if (FAILED(ctx->Map(staging.Get(), 0, D3D11_MAP_READ, 0, &m))) return {};
    const bool nv12 = td.Format == DXGI_FORMAT_NV12;
    const size_t row = nv12 ? td.Width : static_cast<size_t>(td.Width) * 4;
    const size_t rows = nv12 ? td.Height * 3 / 2 : td.Height;
    std::vector<uint8_t> out(row * rows);
    for (size_t y = 0; y < rows; ++y)
        std::memcpy(&out[y * row], static_cast<const uint8_t*>(m.pData) + y * m.RowPitch, row);
    ctx->Unmap(staging.Get(), 0);
    return out;
}

struct Diff { double y_mean = 0, uv_mean = 0; int y_max = 0, uv_max = 0; };
Diff compare_nv12(const std::vector<uint8_t>& a, const std::vector<uint8_t>& b, int w, int h) {
    Diff d;
    const size_t ys = static_cast<size_t>(w) * h;
    double ysum = 0, uvsum = 0;
    for (size_t i = 0; i < ys; ++i) { const int e = std::abs(a[i] - b[i]); ysum += e; d.y_max = std::max(d.y_max, e); }
    for (size_t i = ys; i < a.size(); ++i) { const int e = std::abs(a[i] - b[i]); uvsum += e; d.uv_max = std::max(d.uv_max, e); }
    d.y_mean = ysum / ys;
    d.uv_mean = uvsum / (a.size() - ys);
    return d;
}

void test_convert(ID3D11Device* device) {
    Nv12Converter conv;
    std::string err;
    CHECK(conv.open(device, err));
    for (auto [sw, sh, dw, dh] : {std::tuple{640, 360, 640, 360}, std::tuple{1920, 1080, 1920, 1080}, std::tuple{1920, 1080, 1440, 810}}) {
        const auto px = picture(sw, sh, sw);
        auto src = bgra_texture(device, sw, sh, px.data());
        auto dst = nv12_texture(device, dw, dh);
        CHECK(src && dst);
        if (!src || !dst) continue;
        CHECK(conv.convert(src.Get(), sw, sh, dst.Get(), dw, dh));
        CHECK(conv.finish());
        const auto got = read_back(device, dst.Get());
        std::vector<uint8_t> want(static_cast<size_t>(dw) * dh * 3 / 2);
        bgrx_to_nv12(px.data(), sw, sh, sw * 4, want.data(), want.data() + static_cast<size_t>(dw) * dh, dw, dh);
        CHECK(got.size() == want.size());
        if (got.size() != want.size()) continue;
        const Diff d = compare_nv12(got, want, dw, dh);
        std::cout << "convert " << sw << "x" << sh << " -> " << dw << "x" << dh << ": Y mean " << d.y_mean << " max " << d.y_max
                  << ", UV mean " << d.uv_mean << " max " << d.uv_max << "\n";
        // The same colours: BT.709 limited range, the GPU's rounding and chroma filter aside.
        CHECK(d.y_mean < 1.5);
        CHECK(d.uv_mean < 2.5);
        if (sw == dw) { CHECK(d.y_max <= 4); }
    }
    // Timing: a 1080p conversion, queued and waited for.
    const auto px = picture(1920, 1080, 3);
    auto src = bgra_texture(device, 1920, 1080, px.data());
    auto dst = nv12_texture(device, 1920, 1080);
    const auto t0 = std::chrono::steady_clock::now();
    for (int i = 0; i < 100; ++i) { conv.convert(src.Get(), 1920, 1080, dst.Get(), 1920, 1080); conv.finish(); }
    const double ms = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - t0).count() / 100;
    std::cout << "convert 1920x1080 on the GPU, waited for: " << ms << " ms\n";
}

void test_encoder(ID3D11Device* device) {
    H264Encoder enc;
    std::string err;
    if (!enc.open_gpu(device, 1920, 1080, 60, 12000, err)) {
        std::cout << "skipped: no GPU encoder takes Direct3D 11 surfaces here (" << err << ")\n";
        return;
    }
    CHECK(enc.gpu() && enc.hardware());
    std::cout << "GPU encoder: " << enc.name() << "\n";
    Nv12Converter conv;
    CHECK(conv.open(device, err));
    std::vector<ComPtr<ID3D11Texture2D>> frames;
    for (int i = 0; i < 4; ++i) {
        const auto px = picture(1920, 1080, i);
        frames.push_back(bgra_texture(device, 1920, 1080, px.data()));
    }
    std::vector<H264Encoder::Unit> units;
    size_t bytes = 0, keys = 0, out_frames = 0;
    double total_ms = 0;
    const int n = 120;
    for (int i = 0; i < n; ++i) {
        const auto t0 = std::chrono::steady_clock::now();
        ID3D11Texture2D* s = enc.next_surface();
        CHECK(s != nullptr);
        CHECK(conv.convert(frames[i % 4].Get(), 1920, 1080, s, 1920, 1080));
        CHECK(conv.finish());
        units.clear();
        CHECK(enc.encode_surface(s, i * 16, units));
        total_ms += std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - t0).count();
        for (auto& u : units) { bytes += u.data.size(); keys += u.key; ++out_frames; }
        if (i == 0) CHECK(!units.empty() && units[0].key);
    }
    // A repeat of the last surface (an unchanged screen's refinement).
    units.clear();
    CHECK(enc.last_surface() != nullptr);
    CHECK(enc.encode_surface(enc.last_surface(), n * 16, units));
    std::cout << "GPU encode: " << out_frames << " units of " << n << " frames, " << keys << " key, " << bytes / 1024
              << " KiB, convert + encode " << total_ms / n << " ms a frame\n";
    CHECK(out_frames >= static_cast<size_t>(n) - 2);
    CHECK(keys >= 1);

    // The CPU's path for the same frames, for comparison: the whole frame converted on the CPU
    // and uploaded by the encoder.
    H264Encoder cpu;
    if (!cpu.open(1920, 1080, 60, 12000, err)) return;
    std::vector<std::vector<uint8_t>> pics;
    for (int i = 0; i < 4; ++i) pics.push_back(picture(1920, 1080, i));
    double cpu_ms = 0;
    for (int i = 0; i < n; ++i) {
        const auto t0 = std::chrono::steady_clock::now();
        cpu.update(pics[i % 4].data(), 1920, 1080, 1920 * 4, nullptr);
        units.clear();
        CHECK(cpu.encode_picture(i * 16, units));
        cpu_ms += std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - t0).count();
    }
    std::cout << "CPU path (" << cpu.name() << "): convert + encode " << cpu_ms / n << " ms a frame\n";
}

// ---- the protocol, with a writer in this process that does what QEMU's does

void writer_init(WsmFrameShmHeader* h, const uint8_t luid[8]) {
    std::memset(h, 0, sizeof(*h));
    h->version = WSM_FRAME_SHM_VERSION;
    h->header_size = sizeof(WsmFrameShmHeader);
    h->pixels_offset = WSM_FRAME_SHM_PIXELS_OFFSET;
    h->mapping_size = WSM_FRAME_SHM_SIZE;
    h->writer_pid = GetCurrentProcessId();
    h->writer_start = GetTickCount64();
    h->seq = 2;
    std::memcpy(h->gpu.luid, luid, 8);
    h->gpu.caps = WSM_FRAME_SHM_GPU_EXPORTS;
    h->heartbeat_ms = GetTickCount64();
    std::atomic_ref<uint32_t>(h->magic).store(WSM_FRAME_SHM_MAGIC);
}

void test_protocol(ID3D11Device* writer_device, const uint8_t luid[8]) {
    const std::string base = "wsm-frame-gputest-" + std::to_string(GetCurrentProcessId());
    const std::string name = "Local\\" + base;
    HANDLE mapping = CreateFileMappingA(INVALID_HANDLE_VALUE, nullptr, PAGE_READWRITE, static_cast<DWORD>(WSM_FRAME_SHM_SIZE >> 32),
                                        static_cast<DWORD>(WSM_FRAME_SHM_SIZE), name.c_str());
    CHECK(mapping != nullptr);
    auto* h = static_cast<WsmFrameShmHeader*>(MapViewOfFile(mapping, FILE_MAP_ALL_ACCESS, 0, 0, 0));
    CHECK(h != nullptr);
    if (!h) return;
    // A version 1 writer, or one without GPU frames: no consumer.
    writer_init(h, luid);
    h->version = 1;
    std::string err;
    GpuFrames gone(base);
    CHECK(!gone.open(err));
    h->version = WSM_FRAME_SHM_VERSION;
    h->gpu.caps = 0;
    CHECK(!gone.open(err));
    h->gpu.caps = WSM_FRAME_SHM_GPU_EXPORTS;

    GpuFrames gpu(base);
    CHECK(gpu.open(err));
    if (!gpu.is_open()) { std::cerr << "open: " << err << "\n"; return; }
    CHECK(h->gpu.consumer_pid == GetCurrentProcessId());
    GpuFrames second(base);
    CHECK(!second.open(err));                    // one consumer at a time
    CHECK(gpu.alive());
    gpu.want();
    CHECK(h->gpu.active_ms != 0);
    const int W = 320, H = 200;
    CHECK(gpu.ensure(W, H));
    CHECK(h->gpu.generation != 0 && h->gpu.width == W && h->gpu.height == H && h->gpu.format == WSM_FRAME_SHM_GPU_FORMAT);
    CHECK(!gpu.imported());                      // the writer has not looked yet
    const uint32_t gen = h->gpu.generation;
    CHECK(gpu.ensure(W, H));                     // the same: nothing new
    CHECK(h->gpu.generation == gen);

    // The writer imports: each handle is its own (the consumer gave it to this process), opened
    // on its own device, then closed.
    ComPtr<ID3D11Device1> wd;
    CHECK(SUCCEEDED(writer_device->QueryInterface(IID_PPV_ARGS(&wd))));
    ComPtr<ID3D11DeviceContext> wctx;
    writer_device->GetImmediateContext(&wctx);
    ComPtr<ID3D11Texture2D> imported[WSM_FRAME_SHM_GPU_SLOTS];
    for (uint32_t i = 0; i < WSM_FRAME_SHM_GPU_SLOTS; ++i) {
        HANDLE hd = reinterpret_cast<HANDLE>(static_cast<uintptr_t>(h->gpu.slots[i].handle));
        CHECK(hd != nullptr);
        CHECK(SUCCEEDED(wd->OpenSharedResource1(hd, IID_PPV_ARGS(&imported[i]))));
        CloseHandle(hd);
    }
    std::atomic_ref<uint32_t>(h->gpu.imported).store(gen);
    CHECK(gpu.imported());

    // Frame 5 into slot 1, waited for on the GPU, then READY.
    const auto px = picture(W, H, 5);
    std::atomic_ref<uint32_t>(h->gpu.slots[1].state).store(WSM_FRAME_SHM_SLOT_WRITING);
    wctx->UpdateSubresource(imported[1].Get(), 0, nullptr, px.data(), W * 4, 0);
    wctx->Flush();
    (void)read_back(writer_device, imported[1].Get());   // a wait for the GPU's copy
    h->gpu.slots[1].frame = 5;
    std::atomic_ref<uint32_t>(h->gpu.slots[1].state).store(WSM_FRAME_SHM_SLOT_READY);

    int slot = -1;
    CHECK(gpu.acquire(4, slot) == nullptr && slot == -1);   // no slot holds frame 4
    ID3D11Texture2D* t = gpu.acquire(5, slot);
    CHECK(t != nullptr && slot == 1);
    CHECK(h->gpu.slots[1].state == WSM_FRAME_SHM_SLOT_READING);
    if (t) CHECK(read_back(gpu.device(), t) == px);
    int again = -1;
    CHECK(gpu.acquire(5, again) == nullptr);                // taken already
    gpu.release(slot);
    CHECK(h->gpu.slots[1].state == WSM_FRAME_SHM_SLOT_READY);

    // A new size: a new generation, every slot free, the import owed again.
    CHECK(gpu.ensure(W * 2, H * 2));
    CHECK(h->gpu.generation != gen && h->gpu.generation != 0 && h->gpu.width == W * 2);
    for (auto& s : h->gpu.slots) CHECK(s.state == WSM_FRAME_SHM_SLOT_FREE);
    CHECK(!gpu.imported());
    // The writer refuses them: the consumer stays on the CPU's frames.
    for (auto& s : h->gpu.slots) CloseHandle(reinterpret_cast<HANDLE>(static_cast<uintptr_t>(s.handle)));
    std::atomic_ref<int32_t>(h->gpu.import_status).store(3);
    std::atomic_ref<uint32_t>(h->gpu.imported).store(h->gpu.generation);
    CHECK(!gpu.imported());
    CHECK(gpu.acquire(5, slot) == nullptr);

    // The writer stops beating: not alive.
    std::atomic_ref<uint64_t>(h->heartbeat_ms).store(0);
    CHECK(!gpu.alive());
    gpu.close();
    CHECK(h->gpu.consumer_pid == 0 && h->gpu.generation == 0);
    UnmapViewOfFile(h);
    CloseHandle(mapping);
}

} // namespace

int main() {
    std::string err;
    ComPtr<ID3D11Device> device;
    device.Attach(make_d3d11_device(nullptr, err));
    if (!device) { std::cout << "skipped: no Direct3D 11 device (" << err << ")\n"; return 0; }
    // The adapter's LUID, as QEMU publishes Vulkan's.
    uint8_t luid[8] = {};
    {
        ComPtr<IDXGIDevice> dx;
        ComPtr<IDXGIAdapter> ad;
        DXGI_ADAPTER_DESC desc{};
        if (SUCCEEDED(device.As(&dx)) && SUCCEEDED(dx->GetAdapter(&ad)) && SUCCEEDED(ad->GetDesc(&desc))) {
            std::memcpy(luid, &desc.AdapterLuid.LowPart, 4);
            std::memcpy(luid + 4, &desc.AdapterLuid.HighPart, 4);
            char name[128] = {};
            WideCharToMultiByte(CP_UTF8, 0, desc.Description, -1, name, sizeof(name) - 1, nullptr, nullptr);
            std::cout << "adapter: " << name << "\n";
        }
    }
    ComPtr<ID3D11Device> by_luid;
    by_luid.Attach(make_d3d11_device(luid, err));
    CHECK(by_luid != nullptr);   // the device a consumer makes from QEMU's LUID
    test_convert(device.Get());
    test_encoder(device.Get());
    test_protocol(device.Get(), luid);
    if (failures) { std::cerr << failures << " failures\n"; return 1; }
    std::cout << "ok\n";
    return 0;
}

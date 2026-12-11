// The guest's frames on the GPU for wsm remote's H.264 encoder (gpu_frames.hpp).

#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#include <d3d11_4.h>
#include <dxgi1_6.h>
#include <wrl/client.h>

#include "wsm/gpu_frames.hpp"
#include "wsm/frame_shm.hpp"

#include <atomic>
#include <cstring>
#include <map>

using Microsoft::WRL::ComPtr;

namespace wsm::remote {

namespace {

template <class T> T load(const T& v, std::memory_order o = std::memory_order_acquire) {
    return std::atomic_ref<T>(const_cast<T&>(v)).load(o);
}
template <class T> void store(T& v, T x, std::memory_order o = std::memory_order_release) {
    std::atomic_ref<T>(v).store(x, o);
}
bool cas(uint32_t& v, uint32_t from, uint32_t to) {
    return std::atomic_ref<uint32_t>(v).compare_exchange_strong(from, to, std::memory_order_acq_rel);
}

std::string hr_text(const char* what, HRESULT hr) {
    char b[96];
    std::snprintf(b, sizeof(b), "%s failed: 0x%08lx", what, static_cast<unsigned long>(hr));
    return b;
}

bool process_runs(HANDLE p) { return p && WaitForSingleObject(p, 0) == WAIT_TIMEOUT; }

// The consumer's place is one a process too: one viewer's encoder takes the GPU frames, the others
// the CPU's.
std::atomic<bool> g_consumer_here{false};

} // namespace

ID3D11Device* make_d3d11_device(const uint8_t* luid, std::string& err) {
    ComPtr<IDXGIAdapter> adapter;
    if (luid) {
        ComPtr<IDXGIFactory4> factory;
        HRESULT hr = CreateDXGIFactory1(IID_PPV_ARGS(&factory));
        if (FAILED(hr)) { err = hr_text("CreateDXGIFactory1", hr); return nullptr; }
        LUID id{};
        std::memcpy(&id.LowPart, luid, 4);
        std::memcpy(&id.HighPart, luid + 4, 4);
        hr = factory->EnumAdapterByLuid(id, IID_PPV_ARGS(&adapter));
        if (FAILED(hr)) { err = hr_text("EnumAdapterByLuid", hr); return nullptr; }
    }
    ComPtr<ID3D11Device> device;
    const D3D_FEATURE_LEVEL levels[] = {D3D_FEATURE_LEVEL_11_1, D3D_FEATURE_LEVEL_11_0};
    HRESULT hr = D3D11CreateDevice(adapter.Get(), adapter ? D3D_DRIVER_TYPE_UNKNOWN : D3D_DRIVER_TYPE_HARDWARE, nullptr,
                                   D3D11_CREATE_DEVICE_BGRA_SUPPORT | D3D11_CREATE_DEVICE_VIDEO_SUPPORT, levels,
                                   static_cast<UINT>(std::size(levels)), D3D11_SDK_VERSION, &device, nullptr, nullptr);
    if (FAILED(hr)) { err = hr_text("D3D11CreateDevice", hr); return nullptr; }
    ComPtr<ID3D10Multithread> mt;
    if (SUCCEEDED(device.As(&mt))) mt->SetMultithreadProtected(TRUE);
    return device.Detach();
}

// ------------------------------------------------------------------------------- Nv12Converter

struct Nv12Converter::Impl {
    ComPtr<ID3D11Device> device;
    ComPtr<ID3D11DeviceContext> context;
    ComPtr<ID3D11VideoDevice> video;
    ComPtr<ID3D11VideoContext> vctx;
    ComPtr<ID3D11VideoProcessorEnumerator> enumerator;
    ComPtr<ID3D11VideoProcessor> processor;
    ComPtr<ID3D11Query> done;
    int sw = 0, sh = 0, dw = 0, dh = 0;
    // Views of the textures seen, by texture: the few the caller keeps converting from and into.
    std::map<ID3D11Texture2D*, ComPtr<ID3D11VideoProcessorInputView>> inputs;
    std::map<ID3D11Texture2D*, ComPtr<ID3D11VideoProcessorOutputView>> outputs;

    bool make(int nsw, int nsh, int ndw, int ndh) {
        if (processor && nsw == sw && nsh == sh && ndw == dw && ndh == dh) return true;
        processor.Reset(); enumerator.Reset(); inputs.clear(); outputs.clear();
        D3D11_VIDEO_PROCESSOR_CONTENT_DESC cd{};
        cd.InputFrameFormat = D3D11_VIDEO_FRAME_FORMAT_PROGRESSIVE;
        cd.InputWidth = static_cast<UINT>(nsw); cd.InputHeight = static_cast<UINT>(nsh);
        cd.OutputWidth = static_cast<UINT>(ndw); cd.OutputHeight = static_cast<UINT>(ndh);
        cd.InputFrameRate = {60, 1}; cd.OutputFrameRate = {60, 1};
        cd.Usage = D3D11_VIDEO_USAGE_PLAYBACK_NORMAL;
        if (FAILED(video->CreateVideoProcessorEnumerator(&cd, &enumerator))) return false;
        if (FAILED(video->CreateVideoProcessor(enumerator.Get(), 0, &processor))) { enumerator.Reset(); return false; }
        sw = nsw; sh = nsh; dw = ndw; dh = ndh;
        // BT.709: full-range RGB in, limited-range YCbCr out, as bgrx_to_nv12.
        ComPtr<ID3D11VideoContext1> v1;
        if (SUCCEEDED(vctx.As(&v1))) {
            v1->VideoProcessorSetStreamColorSpace1(processor.Get(), 0, DXGI_COLOR_SPACE_RGB_FULL_G22_NONE_P709);
            v1->VideoProcessorSetOutputColorSpace1(processor.Get(), DXGI_COLOR_SPACE_YCBCR_STUDIO_G22_LEFT_P709);
        } else {
            D3D11_VIDEO_PROCESSOR_COLOR_SPACE in{}, out{};
            in.RGB_Range = 0; in.YCbCr_Matrix = 1;
            out.RGB_Range = 0; out.YCbCr_Matrix = 1; out.Nominal_Range = D3D11_VIDEO_PROCESSOR_NOMINAL_RANGE_16_235;
            vctx->VideoProcessorSetStreamColorSpace(processor.Get(), 0, &in);
            vctx->VideoProcessorSetOutputColorSpace(processor.Get(), &out);
        }
        vctx->VideoProcessorSetStreamAutoProcessingMode(processor.Get(), 0, FALSE);
        vctx->VideoProcessorSetStreamFrameFormat(processor.Get(), 0, D3D11_VIDEO_FRAME_FORMAT_PROGRESSIVE);
        const RECT src{0, 0, nsw, nsh}, dst{0, 0, ndw, ndh};
        vctx->VideoProcessorSetStreamSourceRect(processor.Get(), 0, TRUE, &src);
        vctx->VideoProcessorSetStreamDestRect(processor.Get(), 0, TRUE, &dst);
        vctx->VideoProcessorSetOutputTargetRect(processor.Get(), TRUE, &dst);
        return true;
    }
};

Nv12Converter::Nv12Converter() : d_(std::make_unique<Impl>()) {}
Nv12Converter::~Nv12Converter() { close(); }

bool Nv12Converter::open(ID3D11Device* device, std::string& err) {
    close();
    if (!device) { err = "no device"; return false; }
    d_->device = device;
    device->GetImmediateContext(&d_->context);
    HRESULT hr = device->QueryInterface(IID_PPV_ARGS(&d_->video));
    if (SUCCEEDED(hr)) hr = d_->context->QueryInterface(IID_PPV_ARGS(&d_->vctx));
    if (FAILED(hr)) { err = hr_text("ID3D11VideoDevice", hr); close(); return false; }
    D3D11_QUERY_DESC qd{D3D11_QUERY_EVENT, 0};
    hr = device->CreateQuery(&qd, &d_->done);
    if (FAILED(hr)) { err = hr_text("CreateQuery", hr); close(); return false; }
    return true;
}

void Nv12Converter::close() {
    d_->inputs.clear(); d_->outputs.clear();
    d_->processor.Reset(); d_->enumerator.Reset(); d_->done.Reset();
    d_->vctx.Reset(); d_->video.Reset(); d_->context.Reset(); d_->device.Reset();
    d_->sw = d_->sh = d_->dw = d_->dh = 0;
}

bool Nv12Converter::convert(ID3D11Texture2D* src, int sw, int sh, ID3D11Texture2D* dst, int dw, int dh) {
    Impl& e = *d_;
    if (!e.vctx || !src || !dst || sw <= 0 || sh <= 0 || dw <= 0 || dh <= 0) return false;
    if (!e.make(sw, sh, dw, dh)) return false;
    auto& in = e.inputs[src];
    if (!in) {
        D3D11_VIDEO_PROCESSOR_INPUT_VIEW_DESC iv{};
        iv.ViewDimension = D3D11_VPIV_DIMENSION_TEXTURE2D;
        if (FAILED(e.video->CreateVideoProcessorInputView(src, e.enumerator.Get(), &iv, &in))) { e.inputs.erase(src); return false; }
    }
    auto& out = e.outputs[dst];
    if (!out) {
        D3D11_VIDEO_PROCESSOR_OUTPUT_VIEW_DESC ov{};
        ov.ViewDimension = D3D11_VPOV_DIMENSION_TEXTURE2D;
        if (FAILED(e.video->CreateVideoProcessorOutputView(dst, e.enumerator.Get(), &ov, &out))) { e.outputs.erase(dst); return false; }
    }
    D3D11_VIDEO_PROCESSOR_STREAM stream{};
    stream.Enable = TRUE;
    stream.pInputSurface = in.Get();
    return SUCCEEDED(e.vctx->VideoProcessorBlt(e.processor.Get(), out.Get(), 0, 1, &stream));
}

bool Nv12Converter::finish(int timeout_ms) {
    Impl& e = *d_;
    if (!e.context || !e.done) return false;
    e.context->End(e.done.Get());
    e.context->Flush();
    const ULONGLONG end = GetTickCount64() + static_cast<ULONGLONG>(timeout_ms);
    for (int spins = 0;; ++spins) {
        BOOL ok = FALSE;
        const HRESULT hr = e.context->GetData(e.done.Get(), &ok, sizeof(ok), 0);
        if (hr == S_OK && ok) return true;
        if (FAILED(hr) || GetTickCount64() > end) return false;
        if (spins < 64) YieldProcessor(); else Sleep(0);
    }
}

// ------------------------------------------------------------------------------- GpuFrames

struct GpuFrames::Impl {
    std::string base;
    uint32_t display = 0;
    HANDLE mapping = nullptr;
    WsmFrameShmHeader* h = nullptr;
    HANDLE writer = nullptr;            // PROCESS_DUP_HANDLE | SYNCHRONIZE
    uint32_t writer_pid = 0;
    uint64_t writer_start = 0;
    ComPtr<ID3D11Device> device;
    ComPtr<ID3D11DeviceContext> context;
    ComPtr<ID3D11Texture2D> textures[WSM_FRAME_SHM_GPU_SLOTS];
    uint64_t dup[WSM_FRAME_SHM_GPU_SLOTS] = {};   // the handles given, in the writer's process
    int width = 0, height = 0;
    uint32_t generation = 0;
    bool consumer = false;
    bool here = false;                  // holds g_consumer_here

    WsmFrameShmGpu& g() { return h->gpu; }

    // Takes every slot from the writer (step 2 of the protocol). False where the writer kept one
    // WRITING past the wait (a stuck read): the textures stay as they are.
    bool take_all() {
        const ULONGLONG end = GetTickCount64() + 2000;
        for (auto& s : g().slots) {
            for (;;) {
                if (cas(s.state, WSM_FRAME_SHM_SLOT_FREE, WSM_FRAME_SHM_SLOT_READING) ||
                    cas(s.state, WSM_FRAME_SHM_SLOT_READY, WSM_FRAME_SHM_SLOT_READING) ||
                    load(s.state) == WSM_FRAME_SHM_SLOT_READING)
                    break;
                if (GetTickCount64() > end) return false;
                Sleep(1);
            }
        }
        return true;
    }

    // The handles of the last textures given, where the writer never imported them: closed in its
    // process (it closes those it imports).
    void close_given() {
        const bool imported = generation && load(g().imported) == generation;
        for (auto& d : dup) {
            if (d && !imported && writer)
                DuplicateHandle(writer, reinterpret_cast<HANDLE>(static_cast<uintptr_t>(d)), nullptr, nullptr, 0, FALSE,
                                DUPLICATE_CLOSE_SOURCE);
            d = 0;
        }
    }

    void drop_textures() {
        for (auto& t : textures) t.Reset();
        width = height = 0;
    }
};

GpuFrames::GpuFrames(std::string base, uint32_t display) : d_(std::make_unique<Impl>()) {
    d_->base = std::move(base);
    d_->display = display;
}
GpuFrames::~GpuFrames() { close(); }

bool GpuFrames::open(std::string& err) {
    close();
    Impl& e = *d_;
    const std::string name = "Local\\" + e.base + (e.display ? "-d" + std::to_string(e.display) : std::string());
    e.mapping = OpenFileMappingA(FILE_MAP_READ | FILE_MAP_WRITE, FALSE, name.c_str());
    if (!e.mapping) { err = "no mapping"; return false; }
    e.h = static_cast<WsmFrameShmHeader*>(MapViewOfFile(e.mapping, FILE_MAP_READ | FILE_MAP_WRITE, 0, 0, WSM_FRAME_SHM_PIXELS_OFFSET));
    if (!e.h) { err = "the mapping does not map"; close(); return false; }
    if (load(e.h->magic) != WSM_FRAME_SHM_MAGIC || load(e.h->version) < 2 || load(e.h->header_size) < WSM_FRAME_SHM_HEADER_SIZE) {
        err = "QEMU writes no GPU frames (protocol version 1)"; close(); return false;
    }
    if (!(load(e.g().caps) & WSM_FRAME_SHM_GPU_EXPORTS)) { err = "QEMU's library exports no GPU frames"; close(); return false; }
    e.writer_pid = load(e.h->writer_pid);
    e.writer_start = load(e.h->writer_start);
    e.writer = OpenProcess(PROCESS_DUP_HANDLE | SYNCHRONIZE, FALSE, e.writer_pid);
    if (!e.writer) { err = "QEMU's process does not open for its handles"; close(); return false; }
    if (g_consumer_here.exchange(true)) { err = "another viewer takes the GPU frames"; close(); return false; }
    e.here = true;
    // The consumer's place: free, or its last holder gone.
    const uint32_t me = GetCurrentProcessId();
    uint32_t was = load(e.g().consumer_pid);
    if (was != 0 && was != me) {
        HANDLE p = OpenProcess(SYNCHRONIZE, FALSE, was);
        const bool runs = p ? process_runs(p) : GetLastError() == ERROR_ACCESS_DENIED;
        if (p) CloseHandle(p);
        if (runs) { err = "another consumer takes the GPU frames"; close(); return false; }
    }
    if (!cas(e.g().consumer_pid, was, me)) { err = "another consumer takes the GPU frames"; close(); return false; }
    e.consumer = true;
    uint8_t luid[8];
    std::memcpy(luid, e.g().luid, sizeof(luid));
    e.device.Attach(make_d3d11_device(luid, err));
    if (!e.device) { close(); return false; }
    e.device->GetImmediateContext(&e.context);
    return true;
}

void GpuFrames::close() {
    Impl& e = *d_;
    if (e.h && e.consumer) {
        store(e.g().generation, 0u);
        e.take_all();
        e.close_given();
        for (auto& s : e.g().slots) store(s.state, WSM_FRAME_SHM_SLOT_FREE);
        store(e.g().active_ms, uint64_t{0}, std::memory_order_relaxed);
        cas(e.g().consumer_pid, GetCurrentProcessId(), 0);
    }
    e.consumer = false;
    if (e.here) g_consumer_here.store(false);
    e.here = false;
    e.generation = 0;
    e.drop_textures();
    e.context.Reset();
    e.device.Reset();
    if (e.writer) CloseHandle(e.writer);
    e.writer = nullptr;
    if (e.h) UnmapViewOfFile(e.h);
    e.h = nullptr;
    if (e.mapping) CloseHandle(e.mapping);
    e.mapping = nullptr;
}

bool GpuFrames::is_open() const { return d_->h != nullptr; }
ID3D11Device* GpuFrames::device() const { return d_->device.Get(); }
ID3D11DeviceContext* GpuFrames::context() const { return d_->context.Get(); }

bool GpuFrames::alive() {
    Impl& e = *d_;
    if (!e.h || load(e.h->magic) != WSM_FRAME_SHM_MAGIC) return false;
    if (load(e.h->writer_pid) != e.writer_pid || load(e.h->writer_start) != e.writer_start) return false;
    if (load(e.g().consumer_pid) != GetCurrentProcessId()) return false;
    const uint64_t now = GetTickCount64(), beat = load(e.h->heartbeat_ms);
    if (beat == 0 || (now > beat && now - beat > WSM_FRAME_SHM_STALE_MS)) return false;
    return process_runs(e.writer);
}

void GpuFrames::want() {
    if (d_->h && d_->consumer) store(d_->g().active_ms, static_cast<uint64_t>(GetTickCount64()), std::memory_order_relaxed);
}

bool GpuFrames::ensure(int width, int height) {
    Impl& e = *d_;
    if (!e.h || !e.consumer || !e.device || width <= 0 || height <= 0) return false;
    if (e.generation && width == e.width && height == e.height && load(e.g().generation) == e.generation) return true;
    // Step 2: no generation, every slot the consumer's.
    store(e.g().generation, 0u);
    if (!e.take_all()) return false;
    e.close_given();
    e.drop_textures();
    // Step 3: the textures, their handles in the writer's process.
    D3D11_TEXTURE2D_DESC td{};
    td.Width = static_cast<UINT>(width); td.Height = static_cast<UINT>(height);
    td.MipLevels = 1; td.ArraySize = 1;
    td.Format = DXGI_FORMAT_B8G8R8A8_UNORM;
    td.SampleDesc.Count = 1;
    td.Usage = D3D11_USAGE_DEFAULT;
    td.BindFlags = D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_RENDER_TARGET;
    td.MiscFlags = D3D11_RESOURCE_MISC_SHARED | D3D11_RESOURCE_MISC_SHARED_NTHANDLE;
    for (uint32_t i = 0; i < WSM_FRAME_SHM_GPU_SLOTS; ++i) {
        ComPtr<IDXGIResource1> res;
        HANDLE shared = nullptr, given = nullptr;
        if (FAILED(e.device->CreateTexture2D(&td, nullptr, &e.textures[i])) || FAILED(e.textures[i].As(&res)) ||
            FAILED(res->CreateSharedHandle(nullptr, DXGI_SHARED_RESOURCE_READ | DXGI_SHARED_RESOURCE_WRITE, nullptr, &shared))) {
            e.close_given(); e.drop_textures();
            return false;
        }
        const BOOL ok = DuplicateHandle(GetCurrentProcess(), shared, e.writer, &given, 0, FALSE, DUPLICATE_SAME_ACCESS);
        CloseHandle(shared);
        if (!ok) { e.close_given(); e.drop_textures(); return false; }
        e.dup[i] = reinterpret_cast<uintptr_t>(given);
        store(e.g().slots[i].handle, e.dup[i], std::memory_order_relaxed);
        store(e.g().slots[i].frame, uint64_t{0}, std::memory_order_relaxed);
    }
    store(e.g().width, static_cast<uint32_t>(width), std::memory_order_relaxed);
    store(e.g().height, static_cast<uint32_t>(height), std::memory_order_relaxed);
    store(e.g().format, static_cast<uint32_t>(WSM_FRAME_SHM_GPU_FORMAT), std::memory_order_relaxed);
    store(e.g().bind_flags, static_cast<uint32_t>(td.BindFlags), std::memory_order_relaxed);
    e.width = width; e.height = height;
    for (auto& s : e.g().slots) store(s.state, WSM_FRAME_SHM_SLOT_FREE);
    // A number no writer saw: the tick's, never 0.
    static std::atomic<uint32_t> next{static_cast<uint32_t>(GetTickCount64()) | 1u};
    e.generation = next.fetch_add(2);
    if (!e.generation) e.generation = next.fetch_add(2);
    store(e.g().generation, e.generation);
    return true;
}

bool GpuFrames::imported() const {
    const Impl& e = *d_;
    return e.h && e.generation && load(e.h->gpu.imported) == e.generation && load(e.h->gpu.import_status) == 0;
}

ID3D11Texture2D* GpuFrames::acquire(uint64_t frame, int& slot) {
    Impl& e = *d_;
    slot = -1;
    if (!imported() || frame == 0) return nullptr;
    for (uint32_t i = 0; i < WSM_FRAME_SHM_GPU_SLOTS; ++i) {
        auto& s = e.g().slots[i];
        if (load(s.state) != WSM_FRAME_SHM_SLOT_READY || load(s.frame) != frame) continue;
        if (!cas(s.state, WSM_FRAME_SHM_SLOT_READY, WSM_FRAME_SHM_SLOT_READING)) continue;
        // READING: the writer changes it no more. Still the frame asked for?
        if (load(s.frame) != frame) { store(s.state, WSM_FRAME_SHM_SLOT_READY); continue; }
        slot = static_cast<int>(i);
        return e.textures[i].Get();
    }
    return nullptr;
}

void GpuFrames::release(int slot) {
    Impl& e = *d_;
    if (!e.h || slot < 0 || slot >= static_cast<int>(WSM_FRAME_SHM_GPU_SLOTS)) return;
    store(e.g().slots[slot].state, WSM_FRAME_SHM_SLOT_READY);
}

} // namespace wsm::remote

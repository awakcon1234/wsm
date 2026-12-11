// Low-latency H.264 through a Media Foundation encoder MFT (see h264_encoder.hpp).
//
// Tuned like game-streaming hosts (Sunshine/Apollo with NVENC): CBR with a one-frame VBV buffer
// so no frame waits behind a big one, no B-frames, low-latency mode (each input frame comes out
// before the next goes in), and no periodic IDR frames: the stream travels over TCP, nothing is
// lost, so an IDR frame is made only when a viewer starts or asks for one.

#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <winsock2.h>
#include <windows.h>
#include <initguid.h>
#include <d3d11.h>
#include <mfapi.h>
#include <mferror.h>
#include <mfidl.h>
#include <mftransform.h>
#include <strmif.h>
#include <codecapi.h>
#include <wrl/client.h>
#include <timeapi.h>

#include "wsm/h264_encoder.hpp"

#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstring>
#include <mutex>
#include <vector>

#include <immintrin.h>
#include <intrin.h>

using Microsoft::WRL::ComPtr;

namespace wsm::remote {

namespace {

int64_t now_us() {
    return std::chrono::duration_cast<std::chrono::microseconds>(std::chrono::steady_clock::now().time_since_epoch()).count();
}

bool mf_ready() {
    static std::once_flag once;
    static bool ok = false;
    std::call_once(once, [] { ok = SUCCEEDED(MFStartup(MF_VERSION, MFSTARTUP_LITE)); });
    return ok;
}

void set_u32(ICodecAPI* c, const GUID& key, ULONG value) {
    if (!c) return;
    VARIANT v; VariantInit(&v);
    v.vt = VT_UI4; v.ulVal = value;
    c->SetValue(&key, &v);
}

void set_bool(ICodecAPI* c, const GUID& key, bool value) {
    if (!c) return;
    VARIANT v; VariantInit(&v);
    v.vt = VT_BOOL; v.boolVal = value ? VARIANT_TRUE : VARIANT_FALSE;
    c->SetValue(&key, &v);
}

// NAL unit types present in an Annex B buffer (bit n set = type n seen).
uint32_t nal_types(const uint8_t* p, size_t n) {
    uint32_t seen = 0;
    for (size_t i = 0; i + 3 < n; ++i) {
        if (p[i] == 0 && p[i + 1] == 0 && p[i + 2] == 1) {
            seen |= 1u << (p[i + 3] & 0x1F);
            i += 2;
        }
    }
    return seen;
}

void color_attrs(IMFMediaType* t) {
    t->SetUINT32(MF_MT_YUV_MATRIX, MFVideoTransferMatrix_BT709);
    t->SetUINT32(MF_MT_VIDEO_NOMINAL_RANGE, MFNominalRange_16_235);
    t->SetUINT32(MF_MT_VIDEO_PRIMARIES, MFVideoPrimaries_BT709);
    t->SetUINT32(MF_MT_TRANSFER_FUNCTION, MFVideoTransFunc_709);
}

// An async MFT's events, as they come: Media Foundation calls Invoke on one of its threads, the
// encoding thread waits on `ready`. (Polling GetEvent with Sleep(1) between tries cost 1-2 ms a
// frame: an encode of 3 ms was noticed after 5.)
class EventSink : public IMFAsyncCallback {
public:
    explicit EventSink(IMFMediaEventGenerator* gen) : gen_(gen), ready_(CreateEventW(nullptr, FALSE, FALSE, nullptr)) {}
    bool start() { return ready_ && SUCCEEDED(gen_->BeginGetEvent(this, nullptr)); }
    // No more events are wanted (before the MFT is shut down, which ends the pending request).
    void stop() { std::lock_guard<std::mutex> l(mu_); gen_.Reset(); }
    // The next event, waiting up to timeout_us. False on timeout or when the MFT failed.
    bool next(int64_t timeout_us, MediaEventType& type) {
        const int64_t end = now_us() + timeout_us;
        for (;;) {
            {
                std::lock_guard<std::mutex> l(mu_);
                if (!queue_.empty()) { type = queue_.front(); queue_.erase(queue_.begin()); return true; }
                if (failed_) return false;
            }
            const int64_t left = end - now_us();
            if (left <= 0) return false;
            WaitForSingleObject(ready_, static_cast<DWORD>((left + 999) / 1000));
        }
    }

    STDMETHODIMP QueryInterface(REFIID iid, void** out) override {
        if (!out) return E_POINTER;
        if (iid == IID_IUnknown || iid == IID_IMFAsyncCallback) { *out = static_cast<IMFAsyncCallback*>(this); AddRef(); return S_OK; }
        *out = nullptr;
        return E_NOINTERFACE;
    }
    STDMETHODIMP_(ULONG) AddRef() override { return static_cast<ULONG>(InterlockedIncrement(&refs_)); }
    STDMETHODIMP_(ULONG) Release() override {
        const LONG n = InterlockedDecrement(&refs_);
        if (n == 0) delete this;
        return static_cast<ULONG>(n);
    }
    STDMETHODIMP GetParameters(DWORD*, DWORD*) override { return E_NOTIMPL; }
    STDMETHODIMP Invoke(IMFAsyncResult* result) override {
        ComPtr<IMFMediaEventGenerator> gen;
        { std::lock_guard<std::mutex> l(mu_); gen = gen_; }
        ComPtr<IMFMediaEvent> ev;
        MediaEventType type = MEUnknown;
        const bool ok = gen && SUCCEEDED(gen->EndGetEvent(result, &ev)) && ev && SUCCEEDED(ev->GetType(&type));
        {
            std::lock_guard<std::mutex> l(mu_);
            if (ok) queue_.push_back(type); else failed_ = true;
        }
        if (ok && FAILED(gen->BeginGetEvent(this, nullptr))) { std::lock_guard<std::mutex> l(mu_); failed_ = true; }
        SetEvent(ready_);
        return S_OK;
    }

private:
    ~EventSink() { if (ready_) CloseHandle(ready_); }
    LONG refs_ = 1;
    std::mutex mu_;
    ComPtr<IMFMediaEventGenerator> gen_;
    std::vector<MediaEventType> queue_;
    bool failed_ = false;
    HANDLE ready_;
};

} // namespace

// ------------------------------------------------------------------------------- colour

namespace {

bool cpu_has_avx2() {
    static const bool ok = [] {
        int r[4] = {};
        __cpuid(r, 0);
        if (r[0] < 7) return false;
        __cpuid(r, 1);
        if (!(r[2] & (1 << 27)) || !(r[2] & (1 << 28))) return false;   // OSXSAVE, AVX
        if ((_xgetbv(0) & 6) != 6) return false;                          // the OS saves YMM
        __cpuidex(r, 7, 0);
        return (r[1] & (1 << 5)) != 0;
    }();
    return ok;
}

// Two rows of BGRX -> two rows of Y and one of UV, `n` pixels (even). The scalar form is the
// reference; the AVX2 form gives the same bytes.
void nv12_rows_scalar(const uint8_t* a, const uint8_t* b, uint8_t* y0, uint8_t* y1, uint8_t* uv, int n) {
    for (int x = 0; x < n; x += 2) {
        int rs = 0, gs = 0, bs = 0;
        auto px = [&](const uint8_t* p, uint8_t* yo) {
            const int B = p[0], G = p[1], R = p[2];
            *yo = static_cast<uint8_t>(((47 * R + 157 * G + 16 * B + 128) >> 8) + 16);
            rs += R; gs += G; bs += B;
        };
        px(a + x * 4, y0 + x);
        px(a + (x + 1) * 4, y0 + x + 1);
        px(b + x * 4, y1 + x);
        px(b + (x + 1) * 4, y1 + x + 1);
        const int R = rs >> 2, G = gs >> 2, B = bs >> 2;
        uv[x] = static_cast<uint8_t>(((-26 * R - 87 * G + 112 * B + 128) >> 8) + 128);
        uv[x + 1] = static_cast<uint8_t>(((112 * R - 102 * G - 10 * B + 128) >> 8) + 128);
    }
}

void nv12_rows_avx2(const uint8_t* a, const uint8_t* b, uint8_t* y0, uint8_t* y1, uint8_t* uv, int n) {
    // Y: 16 B + 157 G + 47 R with 8-bit signed coefficients: G's 157 as 79 + 78 (bytes B,G,R,G).
    const __m256i shuf = _mm256_setr_epi8(0, 1, 2, 1, 4, 5, 6, 5, 8, 9, 10, 9, 12, 13, 14, 13,
                                          0, 1, 2, 1, 4, 5, 6, 5, 8, 9, 10, 9, 12, 13, 14, 13);
    const __m256i cy = _mm256_setr_epi8(16, 79, 47, 78, 16, 79, 47, 78, 16, 79, 47, 78, 16, 79, 47, 78,
                                        16, 79, 47, 78, 16, 79, 47, 78, 16, 79, 47, 78, 16, 79, 47, 78);
    const __m256i cu = _mm256_setr_epi8(112, -87, -26, 0, 112, -87, -26, 0, 112, -87, -26, 0, 112, -87, -26, 0,
                                        112, -87, -26, 0, 112, -87, -26, 0, 112, -87, -26, 0, 112, -87, -26, 0);
    const __m256i cv = _mm256_setr_epi8(-10, -102, 112, 0, -10, -102, 112, 0, -10, -102, 112, 0, -10, -102, 112, 0,
                                        -10, -102, 112, 0, -10, -102, 112, 0, -10, -102, 112, 0, -10, -102, 112, 0);
    const __m256i ones = _mm256_set1_epi16(1), c128 = _mm256_set1_epi32(128), c16 = _mm256_set1_epi32(16);
    const __m256i zero = _mm256_setzero_si256();
    auto store4x2 = [](__m256i v32, uint8_t* out) {   // 8 x int32 (0..255) -> 8 bytes
        __m256i w = _mm256_packus_epi32(v32, v32);
        w = _mm256_packus_epi16(w, w);
        const uint32_t lo = static_cast<uint32_t>(_mm_cvtsi128_si32(_mm256_castsi256_si128(w)));
        const uint32_t hi = static_cast<uint32_t>(_mm_cvtsi128_si32(_mm256_extracti128_si256(w, 1)));
        std::memcpy(out, &lo, 4); std::memcpy(out + 4, &hi, 4);
    };
    int x = 0;
    for (; x + 8 <= n; x += 8) {
        const __m256i pa = _mm256_loadu_si256(reinterpret_cast<const __m256i*>(a + x * 4));
        const __m256i pb = _mm256_loadu_si256(reinterpret_cast<const __m256i*>(b + x * 4));
        auto luma = [&](__m256i p, uint8_t* out) {
            __m256i t = _mm256_madd_epi16(_mm256_maddubs_epi16(_mm256_shuffle_epi8(p, shuf), cy), ones);
            t = _mm256_add_epi32(_mm256_srli_epi32(_mm256_add_epi32(t, c128), 8), c16);
            store4x2(t, out);
        };
        luma(pa, y0 + x);
        luma(pb, y1 + x);
        // Chroma of each 2x2 block's mean colour. Per 128-bit lane: pixels 0,1 | 2,3 (and 4,5 | 6,7).
        __m256i lo = _mm256_add_epi16(_mm256_unpacklo_epi8(pa, zero), _mm256_unpacklo_epi8(pb, zero));
        __m256i hi = _mm256_add_epi16(_mm256_unpackhi_epi8(pa, zero), _mm256_unpackhi_epi8(pb, zero));
        lo = _mm256_add_epi16(lo, _mm256_srli_si256(lo, 8));
        hi = _mm256_add_epi16(hi, _mm256_srli_si256(hi, 8));
        __m256i mean = _mm256_srli_epi16(_mm256_unpacklo_epi64(lo, hi), 2);   // B,G,R,X of two blocks per lane
        mean = _mm256_packus_epi16(mean, mean);
        __m256i u = _mm256_madd_epi16(_mm256_maddubs_epi16(mean, cu), ones);
        __m256i v = _mm256_madd_epi16(_mm256_maddubs_epi16(mean, cv), ones);
        u = _mm256_add_epi32(_mm256_srai_epi32(_mm256_add_epi32(u, c128), 8), c128);
        v = _mm256_add_epi32(_mm256_srai_epi32(_mm256_add_epi32(v, c128), 8), c128);
        store4x2(_mm256_unpacklo_epi32(u, v), uv + x);   // u0 v0 u1 v1 per lane
    }
    if (x < n) nv12_rows_scalar(a + x * 4, b + x * 4, y0 + x, y1 + x, uv + x, n - x);
}

} // namespace

void bgrx_to_nv12(const uint8_t* src, int sw, int sh, int sstride, uint8_t* yp, uint8_t* uvp, int dw, int dh) {
    bgrx_to_nv12_rect(src, sw, sh, sstride, yp, uvp, dw, dh, 0, 0, dw, dh);
}

void bgrx_to_nv12_rect(const uint8_t* src, int sw, int sh, int sstride, uint8_t* yp, uint8_t* uvp, int dw, int dh,
                       int x0, int y0, int x1, int y1) {
    x0 = std::clamp(x0 & ~1, 0, dw); y0 = std::clamp(y0 & ~1, 0, dh);
    x1 = std::clamp((x1 + 1) & ~1, 0, dw); y1 = std::clamp((y1 + 1) & ~1, 0, dh);
    if (x0 >= x1 || y0 >= y1) return;
    const int n = x1 - x0;
    const auto rows_fn = cpu_has_avx2() ? nv12_rows_avx2 : nv12_rows_scalar;
    // Scaled rows (BGRX) are made two at a time when the size differs; same size reads in place.
    const bool scale = sw != dw || sh != dh;
    std::vector<uint8_t> rows;
    std::vector<int> xa, xb, xf;   // per column of the rectangle: byte offsets of the two source pixels, weight of the second (0..256)
    if (scale) {
        rows.resize(static_cast<size_t>(n) * 8 + 64);
        xa.resize(n); xb.resize(n); xf.resize(n);
        for (int x = 0; x < n; ++x) {
            const double s = (x0 + x + 0.5) * sw / dw - 0.5;
            int i = static_cast<int>(std::floor(s));
            int f = static_cast<int>((s - i) * 256 + 0.5);
            if (i < 0) { i = 0; f = 0; }
            if (i >= sw - 1) { i = sw - 1; f = 0; }
            xa[x] = i * 4; xb[x] = std::min(i + 1, sw - 1) * 4; xf[x] = f;
        }
    }
    auto scaled_row = [&](int y, uint8_t* out) {
        const double s = (y + 0.5) * sh / dh - 0.5;
        int i = static_cast<int>(std::floor(s));
        int f = static_cast<int>((s - i) * 256 + 0.5);
        if (i < 0) { i = 0; f = 0; }
        if (i >= sh - 1) { i = sh - 1; f = 0; }
        const uint8_t* r0 = src + static_cast<size_t>(i) * sstride;
        const uint8_t* r1 = src + static_cast<size_t>(std::min(i + 1, sh - 1)) * sstride;
        for (int x = 0; x < n; ++x) {
            const int a = xa[x], b = xb[x], fx = xf[x];
            for (int c = 0; c < 3; ++c) {
                const int top = r0[a + c] * (256 - fx) + r0[b + c] * fx;
                const int bot = r1[a + c] * (256 - fx) + r1[b + c] * fx;
                out[x * 4 + c] = static_cast<uint8_t>((top * (256 - f) + bot * f + (1 << 15)) >> 16);
            }
        }
    };
    for (int y = y0; y < y1; y += 2) {
        const uint8_t* a;
        const uint8_t* b;
        if (scale) {
            scaled_row(y, rows.data());
            scaled_row(std::min(y + 1, dh - 1), rows.data() + static_cast<size_t>(n) * 4);
            a = rows.data(); b = rows.data() + static_cast<size_t>(n) * 4;
        } else {
            a = src + static_cast<size_t>(y) * sstride + static_cast<size_t>(x0) * 4;
            b = src + static_cast<size_t>(std::min(y + 1, dh - 1)) * sstride + static_cast<size_t>(x0) * 4;
        }
        rows_fn(a, b, yp + static_cast<size_t>(y) * dw + x0, yp + static_cast<size_t>(std::min(y + 1, dh - 1)) * dw + x0,
                uvp + static_cast<size_t>(y / 2) * dw + x0, n);
    }
}

// ------------------------------------------------------------------------------- encoder

struct H264Encoder::Impl {
    // open_gpu: the device, Media Foundation's manager of it, and the NV12 surfaces it takes.
    ComPtr<ID3D11Device> d3d;
    ComPtr<IMFDXGIDeviceManager> manager;
    ComPtr<ID3D11Texture2D> surfaces[3];
    int next_surface = 0;
    ID3D11Texture2D* last_surface = nullptr;
    ComPtr<IMFActivate> act;
    ComPtr<IMFTransform> mft;
    ComPtr<ICodecAPI> codec;
    ComPtr<IMFMediaEventGenerator> events;
    ComPtr<EventSink> sink;
    bool async = false, hw = false, provides = false, com = false, timer = false;
    DWORD in_id = 0, out_id = 0, out_cb = 0;
    int w = 0, h = 0, fps = 30, kbps = 0;
    std::string name, seq;   // seq: SPS/PPS (Annex B) from the output type
    int need_input = 0;
    bool force_key = true;
    std::vector<uint8_t> nv12;   // the picture as last converted (update), w x h
    bool nv12_valid = false;     // nv12 holds a whole picture

    bool configure(int ow, int oh) {
        ComPtr<IMFAttributes> attrs;
        if (SUCCEEDED(mft->GetAttributes(&attrs)) && attrs) {
            UINT32 a = 0;
            if (SUCCEEDED(attrs->GetUINT32(MF_TRANSFORM_ASYNC, &a)) && a) {
                async = true;
                attrs->SetUINT32(MF_TRANSFORM_ASYNC_UNLOCK, TRUE);
            }
            attrs->SetUINT32(MF_LOW_LATENCY, TRUE);
        }
        // GPU input: the encoder takes the device's textures, before any media type.
        if (manager) {
            UINT32 aware = 0;
            if (!attrs || FAILED(attrs->GetUINT32(MF_SA_D3D11_AWARE, &aware)) || !aware) return false;
            if (FAILED(mft->ProcessMessage(MFT_MESSAGE_SET_D3D_MANAGER, reinterpret_cast<ULONG_PTR>(manager.Get())))) return false;
        }
        if (mft->GetStreamIDs(1, &in_id, 1, &out_id) == E_NOTIMPL) { in_id = 0; out_id = 0; }
        mft.As(&codec);
        set_u32(codec.Get(), CODECAPI_AVEncCommonRateControlMode, eAVEncCommonRateControlMode_CBR);
        set_u32(codec.Get(), CODECAPI_AVEncCommonMeanBitRate, static_cast<ULONG>(kbps) * 1000);
        // One frame of buffer: a frame never waits behind a bigger one (Sunshine's VBV choice).
        set_u32(codec.Get(), CODECAPI_AVEncCommonBufferSize, static_cast<ULONG>(kbps) * 1000 / static_cast<ULONG>(fps));
        set_bool(codec.Get(), CODECAPI_AVLowLatencyMode, true);
        set_u32(codec.Get(), CODECAPI_AVEncMPVDefaultBPictureCount, 0);
        set_u32(codec.Get(), CODECAPI_AVEncMPVGOPSize, 0x7FFFFFFF);   // IDR only on request
        set_u32(codec.Get(), CODECAPI_AVEncCommonQualityVsSpeed, 33);  // favour speed
        set_bool(codec.Get(), CODECAPI_AVEncH264CABACEnable, true);

        ComPtr<IMFMediaType> out;
        MFCreateMediaType(&out);
        out->SetGUID(MF_MT_MAJOR_TYPE, MFMediaType_Video);
        out->SetGUID(MF_MT_SUBTYPE, MFVideoFormat_H264);
        out->SetUINT32(MF_MT_AVG_BITRATE, static_cast<UINT32>(kbps) * 1000);
        MFSetAttributeSize(out.Get(), MF_MT_FRAME_SIZE, ow, oh);
        MFSetAttributeRatio(out.Get(), MF_MT_FRAME_RATE, fps, 1);
        MFSetAttributeRatio(out.Get(), MF_MT_PIXEL_ASPECT_RATIO, 1, 1);
        out->SetUINT32(MF_MT_INTERLACE_MODE, MFVideoInterlace_Progressive);
        out->SetUINT32(MF_MT_MPEG2_PROFILE, eAVEncH264VProfile_High);
        color_attrs(out.Get());
        if (FAILED(mft->SetOutputType(out_id, out.Get(), 0))) {
            out->SetUINT32(MF_MT_MPEG2_PROFILE, eAVEncH264VProfile_Main);
            if (FAILED(mft->SetOutputType(out_id, out.Get(), 0))) return false;
        }
        ComPtr<IMFMediaType> in;
        MFCreateMediaType(&in);
        in->SetGUID(MF_MT_MAJOR_TYPE, MFMediaType_Video);
        in->SetGUID(MF_MT_SUBTYPE, MFVideoFormat_NV12);
        MFSetAttributeSize(in.Get(), MF_MT_FRAME_SIZE, ow, oh);
        MFSetAttributeRatio(in.Get(), MF_MT_FRAME_RATE, fps, 1);
        MFSetAttributeRatio(in.Get(), MF_MT_PIXEL_ASPECT_RATIO, 1, 1);
        in->SetUINT32(MF_MT_INTERLACE_MODE, MFVideoInterlace_Progressive);
        color_attrs(in.Get());
        if (FAILED(mft->SetInputType(in_id, in.Get(), 0))) return false;

        MFT_OUTPUT_STREAM_INFO si{};
        if (SUCCEEDED(mft->GetOutputStreamInfo(out_id, &si))) {
            provides = (si.dwFlags & (MFT_OUTPUT_STREAM_PROVIDES_SAMPLES | MFT_OUTPUT_STREAM_CAN_PROVIDE_SAMPLES)) != 0;
            out_cb = si.cbSize;
        }
        if (async && FAILED(mft.As(&events))) return false;
        read_seq();
        mft->ProcessMessage(MFT_MESSAGE_COMMAND_FLUSH, 0);
        if (async) {
            sink.Attach(new EventSink(events.Get()));
            if (!sink->start()) { sink->stop(); sink.Reset(); return false; }
        }
        mft->ProcessMessage(MFT_MESSAGE_NOTIFY_BEGIN_STREAMING, 0);
        mft->ProcessMessage(MFT_MESSAGE_NOTIFY_START_OF_STREAM, 0);
        w = ow; h = oh;
        return true;
    }

    void read_seq() {
        ComPtr<IMFMediaType> cur;
        if (FAILED(mft->GetOutputCurrentType(out_id, &cur))) return;
        UINT32 n = 0;
        if (FAILED(cur->GetBlobSize(MF_MT_MPEG_SEQUENCE_HEADER, &n)) || !n) return;
        std::string b(n, '\0');
        if (SUCCEEDED(cur->GetBlob(MF_MT_MPEG_SEQUENCE_HEADER, reinterpret_cast<UINT8*>(b.data()), n, nullptr))) seq = b;
    }

    // One ProcessOutput. 1: got a unit, 0: needs more input, -1: error.
    int pull(std::vector<Unit>& out) {
        MFT_OUTPUT_DATA_BUFFER ob{};
        ob.dwStreamID = out_id;
        ComPtr<IMFSample> mine;
        if (!provides) {
            ComPtr<IMFMediaBuffer> buf;
            if (FAILED(MFCreateSample(&mine)) ||
                FAILED(MFCreateMemoryBuffer(std::max<DWORD>(out_cb, static_cast<DWORD>(w * h * 3 / 2)), &buf))) return -1;
            mine->AddBuffer(buf.Get());
            ob.pSample = mine.Get();
        }
        DWORD status = 0;
        HRESULT hr = mft->ProcessOutput(0, 1, &ob, &status);
        if (ob.pEvents) ob.pEvents->Release();
        ComPtr<IMFSample> sample;
        if (provides) sample.Attach(ob.pSample);   // the MFT's sample, our reference
        else sample = mine;
        if (hr == MF_E_TRANSFORM_NEED_MORE_INPUT) return 0;
        if (hr == MF_E_TRANSFORM_STREAM_CHANGE) {
            ComPtr<IMFMediaType> t;
            if (SUCCEEDED(mft->GetOutputAvailableType(out_id, 0, &t)) && SUCCEEDED(mft->SetOutputType(out_id, t.Get(), 0))) {
                read_seq();
                return 0;
            }
            return -1;
        }
        if (FAILED(hr) || !sample) return -1;
        ComPtr<IMFMediaBuffer> buf;
        if (FAILED(sample->ConvertToContiguousBuffer(&buf))) return -1;
        BYTE* p = nullptr; DWORD len = 0;
        if (FAILED(buf->Lock(&p, nullptr, &len))) return -1;
        Unit u;
        const uint32_t types = nal_types(p, len);
        u.key = (types & (1u << 5)) != 0;
        if (u.key && !(types & (1u << 7)) && !seq.empty()) u.data = seq;   // SPS/PPS before every IDR
        u.data.append(reinterpret_cast<const char*>(p), len);
        buf->Unlock();
        LONGLONG t = 0;
        if (SUCCEEDED(sample->GetSampleTime(&t))) u.ts_ms = t / 10000;
        if (!u.data.empty()) out.push_back(std::move(u));
        return 1;
    }

    // Async MFTs: the next event, waiting up to `timeout_us`. False on timeout or error.
    bool next_event(int64_t timeout_us, MediaEventType& type) { return sink && sink->next(timeout_us, type); }

    bool handle(MediaEventType type, std::vector<Unit>& out, bool& got) {
        if (type == METransformNeedInput) ++need_input;
        else if (type == METransformHaveOutput) { if (pull(out) < 0) return false; got = true; }
        return true;
    }

    // One input sample in, its output out (encode_picture's and encode_surface's).
    bool submit(IMFSample* sample, int64_t ts_ms, std::vector<Unit>& out) {
        sample->SetSampleTime(ts_ms * 10000);
        sample->SetSampleDuration(10000000LL / fps);
        if (force_key) {
            set_u32(codec.Get(), CODECAPI_AVEncVideoForceKeyFrame, 1);
            force_key = false;
        }
        if (!async) {
            HRESULT hr = mft->ProcessInput(in_id, sample, 0);
            if (hr == MF_E_NOTACCEPTING) {
                for (int r; (r = pull(out)) == 1;) {}
                hr = mft->ProcessInput(in_id, sample, 0);
            }
            if (FAILED(hr)) return false;
            int r;
            while ((r = pull(out)) == 1) {}
            return r == 0;
        }
        // Async (hardware): wait for the MFT to want input, give it the frame, then wait (briefly)
        // for that frame's output so it is sent now, not with the next one.
        MediaEventType type;
        bool got = false;
        const int64_t deadline = now_us() + 500000;
        while (need_input == 0) {
            if (!next_event(std::max<int64_t>(0, deadline - now_us()), type)) return false;
            if (!handle(type, out, got)) return false;
        }
        if (FAILED(mft->ProcessInput(in_id, sample, 0))) return false;
        --need_input;
        got = false;
        const int64_t out_deadline = now_us() + 100000;
        while (!got && now_us() < out_deadline) {
            if (!next_event(out_deadline - now_us(), type)) break;
            if (!handle(type, out, got)) return false;
        }
        return true;
    }
};

H264Encoder::H264Encoder() : d_(std::make_unique<Impl>()) {}
H264Encoder::~H264Encoder() { close(); }

bool H264Encoder::is_open() const { return d_->mft != nullptr; }
int H264Encoder::width() const { return d_->w; }
int H264Encoder::height() const { return d_->h; }
bool H264Encoder::hardware() const { return d_->hw; }
std::string H264Encoder::name() const { return d_->name; }

bool H264Encoder::gpu() const { return d_->manager != nullptr; }

bool H264Encoder::open_gpu(ID3D11Device* device, int w, int h, int fps, int kbps, std::string& err) {
    close();
    if (!device) { err = "no device"; return false; }
    if (!mf_ready()) { err = "Media Foundation is unavailable"; return false; }
    UINT token = 0;
    ComPtr<IMFDXGIDeviceManager> manager;
    HRESULT hr = MFCreateDXGIDeviceManager(&token, &manager);
    if (SUCCEEDED(hr)) hr = manager->ResetDevice(device, token);
    if (FAILED(hr)) { err = "no DXGI device manager"; return false; }
    // The surfaces: NV12 render targets the encoder reads (D3D11_BIND_VIDEO_ENCODER where the
    // driver takes it).
    D3D11_TEXTURE2D_DESC td{};
    td.Width = static_cast<UINT>(w & ~1); td.Height = static_cast<UINT>(h & ~1);
    td.MipLevels = 1; td.ArraySize = 1;
    td.Format = DXGI_FORMAT_NV12;
    td.SampleDesc.Count = 1;
    td.Usage = D3D11_USAGE_DEFAULT;
    for (auto& s : d_->surfaces) {
        td.BindFlags = D3D11_BIND_RENDER_TARGET | D3D11_BIND_VIDEO_ENCODER;
        if (FAILED(device->CreateTexture2D(&td, nullptr, &s))) {
            td.BindFlags = D3D11_BIND_RENDER_TARGET;
            if (FAILED(device->CreateTexture2D(&td, nullptr, &s))) { err = "no NV12 surfaces"; close(); return false; }
        }
    }
    d_->d3d = device;
    d_->manager = manager;
    if (!open(w, h, fps, kbps, err) || !d_->hw) {
        if (err.empty()) err = "no hardware encoder takes Direct3D 11 surfaces";
        close();
        return false;
    }
    return true;
}

bool H264Encoder::open(int w, int h, int fps, int kbps, std::string& err) {
    // open_gpu's device and surfaces stay; a plain open has none.
    if (!d_->manager) close(); else close_encoder();
    if (!mf_ready()) { err = "Media Foundation is unavailable"; return false; }
    d_->com = SUCCEEDED(CoInitializeEx(nullptr, COINIT_MULTITHREADED));
    // Waits for the GPU's output are a few ms: at Windows' default 15.6 ms timer tick they cost a
    // whole frame (measured 14 ms a frame at 1080p, 6 ms with a 1 ms tick).
    timeBeginPeriod(1);
    d_->timer = true;
    w &= ~1; h &= ~1;
    if (w < 16 || h < 16) { err = "frame too small"; return false; }
    d_->fps = std::clamp(fps, 1, 120);
    d_->kbps = std::clamp(kbps, 200, 200000);
    MFT_REGISTER_TYPE_INFO in{MFMediaType_Video, MFVideoFormat_NV12}, out{MFMediaType_Video, MFVideoFormat_H264};
    char env[4] = {};
    const bool sw_only = GetEnvironmentVariableA("WSM_REMOTE_SOFTWARE_ENCODER", env, sizeof(env)) > 0 && env[0] == '1';
    // GPU input: the hardware encoders alone.
    const int passes = d_->manager ? 1 : 2;
    if (d_->manager && sw_only) { err = "software encoder asked"; return false; }
    for (int pass = sw_only ? 1 : 0; pass < passes; ++pass) {
        IMFActivate** acts = nullptr;
        UINT32 n = 0;
        const UINT32 flags = pass == 0 ? (MFT_ENUM_FLAG_HARDWARE | MFT_ENUM_FLAG_SORTANDFILTER)
                                       : (MFT_ENUM_FLAG_SYNCMFT | MFT_ENUM_FLAG_SORTANDFILTER);
        if (FAILED(MFTEnumEx(MFT_CATEGORY_VIDEO_ENCODER, flags, &in, &out, &acts, &n))) continue;
        for (UINT32 i = 0; i < n; ++i) {
            ComPtr<IMFActivate> act;
            act.Attach(acts[i]);
            if (is_open()) continue;   // release the rest
            if (FAILED(act->ActivateObject(IID_PPV_ARGS(&d_->mft)))) { d_->mft.Reset(); continue; }
            d_->act = act;
            d_->hw = pass == 0;
            d_->async = false; d_->need_input = 0; d_->seq.clear();
            wchar_t* nm = nullptr; UINT32 nl = 0;
            if (SUCCEEDED(act->GetAllocatedString(MFT_FRIENDLY_NAME_Attribute, &nm, &nl)) && nm) {
                d_->name.clear();
                for (UINT32 k = 0; k < nl; ++k) d_->name += nm[k] < 128 ? static_cast<char>(nm[k]) : '?';
                CoTaskMemFree(nm);
            }
            if (!d_->configure(w, h)) {
                act->ShutdownObject();
                if (d_->sink) { d_->sink->stop(); d_->sink.Reset(); }
                d_->mft.Reset(); d_->codec.Reset(); d_->events.Reset(); d_->act.Reset();
            }
        }
        CoTaskMemFree(acts);
        if (is_open()) break;
    }
    if (!is_open()) { err = "no H.264 encoder accepted " + std::to_string(w) + "x" + std::to_string(h); return false; }
    d_->force_key = true;
    d_->nv12_valid = false;
    return true;
}

void H264Encoder::close() {
    close_encoder();
    for (auto& s : d_->surfaces) s.Reset();
    d_->last_surface = nullptr;
    d_->manager.Reset();
    d_->d3d.Reset();
}

void H264Encoder::close_encoder() {
    if (d_->sink) { d_->sink->stop(); d_->sink.Reset(); }
    if (d_->mft) {
        d_->mft->ProcessMessage(MFT_MESSAGE_NOTIFY_END_OF_STREAM, 0);
        d_->mft->ProcessMessage(MFT_MESSAGE_NOTIFY_END_STREAMING, 0);
    }
    d_->events.Reset(); d_->codec.Reset(); d_->mft.Reset();
    if (d_->act) { d_->act->ShutdownObject(); d_->act.Reset(); }
    if (d_->com) { CoUninitialize(); d_->com = false; }
    if (d_->timer) { timeEndPeriod(1); d_->timer = false; }
    d_->w = d_->h = 0;
    d_->nv12_valid = false;
}

void H264Encoder::set_bitrate(int kbps) {
    kbps = std::clamp(kbps, 200, 200000);
    if (kbps == d_->kbps || !d_->codec) return;
    d_->kbps = kbps;
    set_u32(d_->codec.Get(), CODECAPI_AVEncCommonMeanBitRate, static_cast<ULONG>(kbps) * 1000);
    set_u32(d_->codec.Get(), CODECAPI_AVEncCommonBufferSize, static_cast<ULONG>(kbps) * 1000 / static_cast<ULONG>(d_->fps));
}

void H264Encoder::request_keyframe() { d_->force_key = true; }

void H264Encoder::update(const uint8_t* bgrx, int src_w, int src_h, int stride, const int* rect) {
    Impl& e = *d_;
    if (!e.mft || src_w <= 0 || src_h <= 0) return;
    const size_t size = static_cast<size_t>(e.w) * e.h * 3 / 2;
    if (e.nv12.size() != size) { e.nv12.assign(size, 0); e.nv12_valid = false; }
    int x0 = 0, y0 = 0, x1 = e.w, y1 = e.h;
    if (rect && e.nv12_valid) {
        if (src_w == e.w && src_h == e.h) { x0 = rect[0]; y0 = rect[1]; x1 = rect[2]; y1 = rect[3]; }
        else {
            // Scaled: every destination pixel the rectangle's source pixels contribute to (bilinear,
            // and the 2x2 chroma blocks), so two more on each side.
            x0 = static_cast<int>(static_cast<int64_t>(rect[0]) * e.w / src_w) - 2;
            y0 = static_cast<int>(static_cast<int64_t>(rect[1]) * e.h / src_h) - 2;
            x1 = static_cast<int>((static_cast<int64_t>(rect[2]) * e.w + src_w - 1) / src_w) + 2;
            y1 = static_cast<int>((static_cast<int64_t>(rect[3]) * e.h + src_h - 1) / src_h) + 2;
        }
    }
    bgrx_to_nv12_rect(bgrx, src_w, src_h, stride, e.nv12.data(), e.nv12.data() + static_cast<size_t>(e.w) * e.h, e.w, e.h,
                      x0, y0, x1, y1);
    e.nv12_valid = true;
}

bool H264Encoder::has_picture() const { return d_->nv12_valid; }

bool H264Encoder::encode(const uint8_t* bgrx, int src_w, int src_h, int stride, int64_t ts_ms, std::vector<Unit>& out) {
    update(bgrx, src_w, src_h, stride, nullptr);
    return encode_picture(ts_ms, out);
}

ID3D11Texture2D* H264Encoder::next_surface() {
    Impl& e = *d_;
    if (!e.manager) return nullptr;
    e.next_surface = (e.next_surface + 1) % static_cast<int>(std::size(e.surfaces));
    return e.surfaces[e.next_surface].Get();
}

ID3D11Texture2D* H264Encoder::last_surface() const { return d_->last_surface; }

bool H264Encoder::encode_surface(ID3D11Texture2D* nv12, int64_t ts_ms, std::vector<Unit>& out) {
    Impl& e = *d_;
    if (!e.mft || !e.manager || !nv12) return false;
    ComPtr<IMFMediaBuffer> buf;
    ComPtr<IMFSample> sample;
    if (FAILED(MFCreateDXGISurfaceBuffer(__uuidof(ID3D11Texture2D), nv12, 0, FALSE, &buf)) || FAILED(MFCreateSample(&sample)))
        return false;
    ComPtr<IMF2DBuffer> b2;
    DWORD len = 0;
    if (SUCCEEDED(buf.As(&b2)) && SUCCEEDED(b2->GetContiguousLength(&len))) buf->SetCurrentLength(len);
    sample->AddBuffer(buf.Get());
    e.last_surface = nv12;
    e.nv12_valid = false;   // the CPU's picture is not this one
    return e.submit(sample.Get(), ts_ms, out);
}

bool H264Encoder::encode_picture(int64_t ts_ms, std::vector<Unit>& out) {
    Impl& e = *d_;
    if (!e.mft || !e.nv12_valid) return false;
    const DWORD size = static_cast<DWORD>(e.w * e.h * 3 / 2);
    ComPtr<IMFMediaBuffer> buf;
    ComPtr<IMFSample> sample;
    if (FAILED(MFCreateMemoryBuffer(size, &buf)) || FAILED(MFCreateSample(&sample))) return false;
    BYTE* p = nullptr;
    if (FAILED(buf->Lock(&p, nullptr, nullptr))) return false;
    std::memcpy(p, e.nv12.data(), size);
    buf->Unlock();
    buf->SetCurrentLength(size);
    sample->AddBuffer(buf.Get());
    return e.submit(sample.Get(), ts_ms, out);
}

} // namespace wsm::remote

#include "wsm/mcp_image.hpp"

#include <windows.h>
#include <objbase.h>
#include <wincodec.h>
#include <wrl/client.h>

#include <algorithm>
#include <cstdio>
#include <cstring>
#include <fstream>
#include <sstream>

using Microsoft::WRL::ComPtr;

namespace wsm::mcp::image {
namespace {

struct ComScope {
    bool owned = false;
    ComScope() {
        const HRESULT hr = CoInitializeEx(nullptr, COINIT_MULTITHREADED);
        owned = SUCCEEDED(hr);   // S_FALSE (already initialized) also needs the matching uninit
    }
    ~ComScope() { if (owned) CoUninitialize(); }
};

bool factory(ComPtr<IWICImagingFactory>& f, std::string& error) {
    const HRESULT hr = CoCreateInstance(CLSID_WICImagingFactory, nullptr, CLSCTX_INPROC_SERVER, IID_PPV_ARGS(&f));
    if (FAILED(hr)) { error = "Windows Imaging Component is unavailable"; return false; }
    return true;
}

std::string hr_text(const char* what, HRESULT hr) {
    char buf[96];
    std::snprintf(buf, sizeof(buf), "%s failed (0x%08lx)", what, static_cast<unsigned long>(hr));
    return buf;
}

} // namespace

bool load_ppm(const std::string& path, Image& out, std::string& error) {
    std::ifstream f(path, std::ios::binary);
    if (!f) { error = "screendump file missing"; return false; }
    std::string magic;
    int w = 0, h = 0, maxval = 0;
    auto skip = [&f] {
        for (;;) {
            int c = f.peek();
            if (c == '#') { std::string line; std::getline(f, line); }
            else if (c == ' ' || c == '\n' || c == '\r' || c == '\t') f.get();
            else break;
        }
    };
    f >> magic; skip();
    f >> w; skip();
    f >> h; skip();
    f >> maxval;
    f.get();   // the single whitespace before the pixels
    if (magic != "P6" || w <= 0 || h <= 0 || w > 16384 || h > 16384 || maxval != 255) {
        error = "unexpected screendump format";
        return false;
    }
    std::vector<uint8_t> rgb(static_cast<size_t>(w) * h * 3);
    f.read(reinterpret_cast<char*>(rgb.data()), static_cast<std::streamsize>(rgb.size()));
    if (f.gcount() != static_cast<std::streamsize>(rgb.size())) { error = "truncated screendump"; return false; }
    out.width = w; out.height = h;
    out.bgr.resize(rgb.size());
    for (size_t i = 0; i < rgb.size(); i += 3) {
        out.bgr[i] = rgb[i + 2]; out.bgr[i + 1] = rgb[i + 1]; out.bgr[i + 2] = rgb[i];
    }
    return true;
}

bool decode(const std::string& bytes, Image& out, std::string& error) {
    ComScope com;
    ComPtr<IWICImagingFactory> f;
    if (!factory(f, error)) return false;
    ComPtr<IWICStream> stream;
    HRESULT hr = f->CreateStream(&stream);
    if (SUCCEEDED(hr)) hr = stream->InitializeFromMemory(reinterpret_cast<BYTE*>(const_cast<char*>(bytes.data())),
                                                         static_cast<DWORD>(bytes.size()));
    ComPtr<IWICBitmapDecoder> dec;
    if (SUCCEEDED(hr)) hr = f->CreateDecoderFromStream(stream.Get(), nullptr, WICDecodeMetadataCacheOnDemand, &dec);
    if (FAILED(hr)) { error = "not an image Windows can decode"; return false; }
    ComPtr<IWICBitmapFrameDecode> frame;
    hr = dec->GetFrame(0, &frame);
    ComPtr<IWICFormatConverter> conv;
    if (SUCCEEDED(hr)) hr = f->CreateFormatConverter(&conv);
    if (SUCCEEDED(hr)) hr = conv->Initialize(frame.Get(), GUID_WICPixelFormat24bppBGR, WICBitmapDitherTypeNone,
                                             nullptr, 0.0, WICBitmapPaletteTypeCustom);
    UINT w = 0, h = 0;
    if (SUCCEEDED(hr)) hr = conv->GetSize(&w, &h);
    if (FAILED(hr) || w == 0 || h == 0 || w > 32768 || h > 32768) { error = hr_text("image decode", hr); return false; }
    out.width = static_cast<int>(w); out.height = static_cast<int>(h);
    out.bgr.assign(static_cast<size_t>(w) * h * 3, 0);
    hr = conv->CopyPixels(nullptr, w * 3, static_cast<UINT>(out.bgr.size()), out.bgr.data());
    if (FAILED(hr)) { error = hr_text("image copy", hr); return false; }
    return true;
}

bool encode(const Image& img, const std::string& format, int quality, std::string& out, std::string& error) {
    if (img.empty()) { error = "empty image"; return false; }
    ComScope com;
    ComPtr<IWICImagingFactory> f;
    if (!factory(f, error)) return false;
    const bool jpeg = format == "jpeg" || format == "jpg";
    ComPtr<IStream> stream;
    HRESULT hr = CreateStreamOnHGlobal(nullptr, TRUE, &stream);
    ComPtr<IWICBitmapEncoder> enc;
    if (SUCCEEDED(hr)) hr = f->CreateEncoder(jpeg ? GUID_ContainerFormatJpeg : GUID_ContainerFormatPng, nullptr, &enc);
    if (SUCCEEDED(hr)) hr = enc->Initialize(stream.Get(), WICBitmapEncoderNoCache);
    ComPtr<IWICBitmapFrameEncode> frame;
    ComPtr<IPropertyBag2> props;
    if (SUCCEEDED(hr)) hr = enc->CreateNewFrame(&frame, &props);
    if (SUCCEEDED(hr) && jpeg && props) {
        PROPBAG2 option{};
        option.pstrName = const_cast<LPOLESTR>(L"ImageQuality");
        VARIANT v;
        VariantInit(&v);
        v.vt = VT_R4;
        v.fltVal = std::clamp(quality, 1, 100) / 100.0f;
        props->Write(1, &option, &v);
    }
    if (SUCCEEDED(hr)) hr = frame->Initialize(props.Get());
    if (SUCCEEDED(hr)) hr = frame->SetSize(static_cast<UINT>(img.width), static_cast<UINT>(img.height));
    WICPixelFormatGUID fmt = GUID_WICPixelFormat24bppBGR;
    if (SUCCEEDED(hr)) hr = frame->SetPixelFormat(&fmt);
    if (SUCCEEDED(hr) && fmt != GUID_WICPixelFormat24bppBGR) hr = E_FAIL;
    if (SUCCEEDED(hr)) hr = frame->WritePixels(static_cast<UINT>(img.height), static_cast<UINT>(img.width * 3),
                                               static_cast<UINT>(img.bgr.size()), const_cast<BYTE*>(img.bgr.data()));
    if (SUCCEEDED(hr)) hr = frame->Commit();
    if (SUCCEEDED(hr)) hr = enc->Commit();
    if (FAILED(hr)) { error = hr_text("image encode", hr); return false; }
    HGLOBAL mem = nullptr;
    hr = GetHGlobalFromStream(stream.Get(), &mem);
    STATSTG st{};
    if (SUCCEEDED(hr)) hr = stream->Stat(&st, STATFLAG_NONAME);
    if (FAILED(hr)) { error = hr_text("image buffer", hr); return false; }
    const void* p = GlobalLock(mem);
    if (!p) { error = "image buffer unavailable"; return false; }
    out.assign(static_cast<const char*>(p), static_cast<size_t>(st.cbSize.QuadPart));
    GlobalUnlock(mem);
    return true;
}

Image crop(const Image& img, int x, int y, int w, int h) {
    x = std::clamp(x, 0, std::max(0, img.width - 1));
    y = std::clamp(y, 0, std::max(0, img.height - 1));
    w = std::clamp(w, 1, img.width - x);
    h = std::clamp(h, 1, img.height - y);
    Image out;
    out.width = w; out.height = h;
    out.bgr.resize(static_cast<size_t>(w) * h * 3);
    for (int row = 0; row < h; ++row)
        std::memcpy(&out.bgr[static_cast<size_t>(row) * w * 3],
                    &img.bgr[(static_cast<size_t>(y + row) * img.width + x) * 3], static_cast<size_t>(w) * 3);
    return out;
}

Image scale(const Image& img, int w, int h) {
    if (w <= 0 || h <= 0 || (w == img.width && h == img.height)) return img;
    Image out;
    out.width = w; out.height = h;
    out.bgr.resize(static_cast<size_t>(w) * h * 3);
    const double sx = static_cast<double>(img.width) / w, sy = static_cast<double>(img.height) / h;
    for (int oy = 0; oy < h; ++oy) {
        const int y0 = static_cast<int>(oy * sy);
        const int y1 = std::max(y0 + 1, std::min(img.height, static_cast<int>((oy + 1) * sy)));
        for (int ox = 0; ox < w; ++ox) {
            const int x0 = static_cast<int>(ox * sx);
            const int x1 = std::max(x0 + 1, std::min(img.width, static_cast<int>((ox + 1) * sx)));
            unsigned long long sum[3] = {0, 0, 0};
            for (int yy = y0; yy < y1; ++yy) {
                const uint8_t* row = &img.bgr[(static_cast<size_t>(yy) * img.width) * 3];
                for (int xx = x0; xx < x1; ++xx)
                    for (int c = 0; c < 3; ++c) sum[c] += row[xx * 3 + c];
            }
            const unsigned long long n = static_cast<unsigned long long>(y1 - y0) * (x1 - x0);
            for (int c = 0; c < 3; ++c)
                out.bgr[(static_cast<size_t>(oy) * w + ox) * 3 + c] = static_cast<uint8_t>(sum[c] / n);
        }
    }
    return out;
}

void fit(int w, int h, int max_width, int max_height, int& out_w, int& out_h) {
    double s = 1.0;
    if (max_width > 0 && w > max_width) s = std::min(s, static_cast<double>(max_width) / w);
    if (max_height > 0 && h > max_height) s = std::min(s, static_cast<double>(max_height) / h);
    out_w = std::max(1, static_cast<int>(w * s + 0.5));
    out_h = std::max(1, static_cast<int>(h * s + 0.5));
}

std::string base64_encode(const std::string& bytes) {
    static const char* k = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
    std::string out;
    out.reserve((bytes.size() + 2) / 3 * 4);
    size_t i = 0;
    const auto* p = reinterpret_cast<const unsigned char*>(bytes.data());
    for (; i + 2 < bytes.size(); i += 3) {
        const unsigned v = (p[i] << 16) | (p[i + 1] << 8) | p[i + 2];
        out += k[v >> 18]; out += k[(v >> 12) & 63]; out += k[(v >> 6) & 63]; out += k[v & 63];
    }
    if (i + 1 == bytes.size()) {
        const unsigned v = p[i] << 16;
        out += k[v >> 18]; out += k[(v >> 12) & 63]; out += "==";
    } else if (i + 2 == bytes.size()) {
        const unsigned v = (p[i] << 16) | (p[i + 1] << 8);
        out += k[v >> 18]; out += k[(v >> 12) & 63]; out += k[(v >> 6) & 63]; out += '=';
    }
    return out;
}

bool base64_decode(const std::string& text, std::string& out) {
    out.clear();
    unsigned v = 0;
    int bits = 0;
    for (char c : text) {
        int d;
        if (c >= 'A' && c <= 'Z') d = c - 'A';
        else if (c >= 'a' && c <= 'z') d = c - 'a' + 26;
        else if (c >= '0' && c <= '9') d = c - '0' + 52;
        else if (c == '+' || c == '-') d = 62;
        else if (c == '/' || c == '_') d = 63;
        else if (c == '=') break;
        else if (c == ' ' || c == '\n' || c == '\r' || c == '\t') continue;
        else return false;
        v = ((v << 6) | static_cast<unsigned>(d)) & 0xFFFFFFu;
        bits += 6;
        if (bits >= 8) {
            bits -= 8;
            out += static_cast<char>((v >> bits) & 0xFF);
        }
    }
    return true;
}

} // namespace wsm::mcp::image

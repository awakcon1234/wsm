// wsm remote: the macOS runtime in a browser, and the MCP server over HTTP (docs/REMOTE.md).
//
//   browser ──HTTP(S)/WebSocket──> wsm remote ──VNC (127.0.0.1:5915)──> QEMU's display + input
//                                             ──SSH──> macOS (clipboard, files)
//   agent   ──HTTP(S) POST /mcp──>            ──the same tools as `wsm mcp`
//
// http:// and https:// share the port (remote_tls.cpp: SChannel, the server's own CA).
//
// The display: one VNC connection of our own (shared, beside WSM's), opened while a viewer is
// connected. Each VNC update is applied to our copy of the screen as a whole, so a viewer never
// gets half of one (tearing); the next update is asked for as soon as one begins to arrive, so
// QEMU sends every frame the Mac shows (its display's refresh rate: 60-120 Hz). Each viewer has
// its own encoder thread:
//   - H.264 (when the browser can decode it): the GPU's encoder, tuned like game streaming
//     (h264_encoder.cpp); a frame as soon as something changed, at most the viewer's frame rate,
//     plus two refinement frames once the picture settles. Only the changed part of the screen
//     is converted, straight into the encoder's picture. Bitrate adapts to a slow connection.
//     The rate follows the Mac's display (Displays > Refresh Rate, read with ioreg) unless the
//     viewer picks one; above the display's rate (a stress test) frames repeat while it moves.
//   - Stats once a second: updates captured, frames sent, and where a frame's time goes.
//   - Otherwise the changed 64x64 tiles as JPEG (or PNG), merged into rectangles.
// A slow viewer simply gets fewer frames (changes accumulate while its socket is busy).
// Input goes back over the same VNC connection (QEMU's extended key events carry raw scancodes),
// so it needs neither of the QMP sockets WSM holds.

#include <winsock2.h>
#include <ws2tcpip.h>
#include <iphlpapi.h>

#include "mcp_internal.hpp"
#include "wsm/daemon_client.hpp"
#include "wsm/frame_shm.hpp"
#include "wsm/h264_encoder.hpp"
#include "wsm/gpu_frames.hpp"
#include "wsm/mcp_server.hpp"
#include "wsm/remote_server.hpp"
#include "wsm/remote_tls.hpp"
#include "wsm/version.hpp"

#include <objidl.h>
#include <d3d11.h>
#include <timeapi.h>
#include <wincodec.h>
#include <wrl/client.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <map>
#include <memory>
#include <mutex>
#include <set>
#include <cctype>
#include <sstream>
#include <string>
#include <thread>
#include <vector>

namespace fs = std::filesystem;
using Microsoft::WRL::ComPtr;

namespace wsm::remote {
using namespace wsm::mcp;

namespace {

// ===================================================================================== state

std::string g_root, g_web, g_token, g_bind = "127.0.0.1";
int g_port = kDefaultPort;
std::atomic<int> g_viewers{0};
std::atomic<int> g_requests{0};
const auto g_started = std::chrono::steady_clock::now();

int64_t now_ms() {
    return std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now().time_since_epoch()).count();
}
int64_t now_us() {
    return std::chrono::duration_cast<std::chrono::microseconds>(std::chrono::steady_clock::now().time_since_epoch()).count();
}

// Waits to a fraction of a millisecond (frame pacing at 60-120 fps; Sleep() rounds up to the
// timer tick). Windows 10 1803+ has the high-resolution timer; before that, Sleep.
class PreciseTimer {
public:
    PreciseTimer() : h_(CreateWaitableTimerExW(nullptr, nullptr, 0x00000002 /*CREATE_WAITABLE_TIMER_HIGH_RESOLUTION*/, TIMER_ALL_ACCESS)) {}
    ~PreciseTimer() { if (h_) CloseHandle(h_); }
    PreciseTimer(const PreciseTimer&) = delete;
    PreciseTimer& operator=(const PreciseTimer&) = delete;
    void wait_us(int64_t us) {
        if (us <= 0) return;
        LARGE_INTEGER due;
        due.QuadPart = -us * 10;
        if (h_ && SetWaitableTimer(h_, &due, 0, nullptr, nullptr, FALSE)) WaitForSingleObject(h_, INFINITE);
        else Sleep(static_cast<DWORD>((us + 999) / 1000));
    }
private:
    HANDLE h_;
};

// ===================================================================================== sockets

bool send_all(SOCKET s, const void* data, size_t n) {
    const char* p = static_cast<const char*>(data);
    while (n > 0) {
        const int k = send(s, p, static_cast<int>(std::min<size_t>(n, 1 << 20)), 0);
        if (k <= 0) return false;
        p += k; n -= static_cast<size_t>(k);
    }
    return true;
}

bool recv_all(SOCKET s, void* data, size_t n) {
    char* p = static_cast<char*>(data);
    while (n > 0) {
        const int k = recv(s, p, static_cast<int>(std::min<size_t>(n, 1 << 20)), 0);
        if (k <= 0) return false;
        p += k; n -= static_cast<size_t>(k);
    }
    return true;
}

// A browser's or agent's connection: plain HTTP or TLS (remote_tls.cpp). Only the VNC
// connection to QEMU uses the socket functions above directly.
using tls::Conn;
tls::Server g_tls;
bool g_tls_wanted = true;   // --no-tls: http only

bool send_all(Conn* c, const void* data, size_t n) { return c->send_all(data, n); }
bool recv_all(Conn* c, void* data, size_t n) { return c->recv_all(data, n); }

uint16_t be16(const uint8_t* p) { return static_cast<uint16_t>((p[0] << 8) | p[1]); }
uint32_t be32(const uint8_t* p) { return (uint32_t(p[0]) << 24) | (uint32_t(p[1]) << 16) | (uint32_t(p[2]) << 8) | p[3]; }
void put16(std::string& o, uint16_t v) { o += static_cast<char>(v >> 8); o += static_cast<char>(v & 0xFF); }
void put32(std::string& o, uint32_t v) { put16(o, static_cast<uint16_t>(v >> 16)); put16(o, static_cast<uint16_t>(v)); }
void le16(std::string& o, int v) { o += static_cast<char>(v & 0xFF); o += static_cast<char>((v >> 8) & 0xFF); }

// ===================================================================================== text

std::string lower(std::string s) { for (auto& c : s) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c))); return s; }

std::string url_decode(const std::string& s) {
    std::string o;
    for (size_t i = 0; i < s.size(); ++i) {
        if (s[i] == '+') o += ' ';
        else if (s[i] == '%' && i + 2 < s.size() && std::isxdigit(static_cast<unsigned char>(s[i + 1])) &&
                 std::isxdigit(static_cast<unsigned char>(s[i + 2]))) {
            o += static_cast<char>(std::stoi(s.substr(i + 1, 2), nullptr, 16));
            i += 2;
        } else o += s[i];
    }
    return o;
}

std::string url_encode(const std::string& s) {
    static const char* hex = "0123456789ABCDEF";
    std::string o;
    for (unsigned char c : s) {
        if (std::isalnum(c) || c == '-' || c == '_' || c == '.' || c == '~') o += static_cast<char>(c);
        else { o += '%'; o += hex[c >> 4]; o += hex[c & 15]; }
    }
    return o;
}

std::map<std::string, std::string> parse_query(const std::string& q) {
    std::map<std::string, std::string> m;
    size_t i = 0;
    while (i <= q.size()) {
        size_t amp = q.find('&', i);
        if (amp == std::string::npos) amp = q.size();
        const std::string part = q.substr(i, amp - i);
        const size_t eq = part.find('=');
        if (!part.empty()) m[url_decode(part.substr(0, eq))] = eq == std::string::npos ? "" : url_decode(part.substr(eq + 1));
        i = amp + 1;
    }
    return m;
}

bool same_token(const std::string& a, const std::string& b) {
    if (a.size() != b.size() || a.empty()) return false;
    unsigned char d = 0;
    for (size_t i = 0; i < a.size(); ++i) d |= static_cast<unsigned char>(a[i] ^ b[i]);
    return d == 0;
}

std::string sha1(const std::string& data) {
    BCRYPT_ALG_HANDLE alg = nullptr;
    std::string out(20, '\0');
    if (BCryptOpenAlgorithmProvider(&alg, BCRYPT_SHA1_ALGORITHM, nullptr, 0) != 0) return {};
    BCryptHash(alg, nullptr, 0, reinterpret_cast<PUCHAR>(const_cast<char*>(data.data())), static_cast<ULONG>(data.size()),
               reinterpret_cast<PUCHAR>(out.data()), 20);
    BCryptCloseAlgorithmProvider(alg, 0);
    return out;
}

// ===================================================================================== HTTP

struct Request {
    Conn* s = nullptr;
    std::string peer;           // client IP
    std::string method, target, path, query;
    std::map<std::string, std::string> headers;   // lower-case names
    std::map<std::string, std::string> params;    // query string
    std::string pending;        // body bytes already received with the headers
    size_t content_length = 0;

    std::string header(const std::string& name) const {
        auto it = headers.find(name);
        return it == headers.end() ? std::string() : it->second;
    }
    std::string param(const std::string& name) const {
        auto it = params.find(name);
        return it == params.end() ? std::string() : it->second;
    }
};

bool read_request(Conn* s, Request& r) {
    std::string buf;
    char tmp[8192];
    size_t end = std::string::npos;
    while ((end = buf.find("\r\n\r\n")) == std::string::npos) {
        if (buf.size() > 64 * 1024) return false;
        const int k = s->recv_some(tmp, sizeof(tmp));
        if (k <= 0) return false;
        buf.append(tmp, static_cast<size_t>(k));
    }
    std::istringstream in(buf.substr(0, end));
    std::string line, version;
    std::getline(in, line);
    if (!line.empty() && line.back() == '\r') line.pop_back();
    std::istringstream rl(line);
    rl >> r.method >> r.target >> version;
    if (r.method.empty() || r.target.empty()) return false;
    while (std::getline(in, line)) {
        if (!line.empty() && line.back() == '\r') line.pop_back();
        const size_t c = line.find(':');
        if (c == std::string::npos) continue;
        std::string v = line.substr(c + 1);
        v.erase(0, v.find_first_not_of(" \t"));
        r.headers[lower(line.substr(0, c))] = v;
    }
    const size_t qm = r.target.find('?');
    r.path = url_decode(r.target.substr(0, qm));
    r.query = qm == std::string::npos ? "" : r.target.substr(qm + 1);
    r.params = parse_query(r.query);
    r.pending = buf.substr(end + 4);
    const std::string cl = r.header("content-length");
    r.content_length = cl.empty() ? 0 : static_cast<size_t>(std::strtoull(cl.c_str(), nullptr, 10));
    return true;
}

// The whole body, up to `limit` bytes.
bool read_body(Request& r, std::string& body, size_t limit = 32u << 20) {
    if (r.content_length > limit) return false;
    body = r.pending.substr(0, r.content_length);
    if (body.size() < r.content_length) {
        const size_t have = body.size();
        body.resize(r.content_length);
        if (!recv_all(r.s, body.data() + have, r.content_length - have)) return false;
    }
    return true;
}

std::string status_text(int code) {
    switch (code) {
        case 200: return "OK"; case 202: return "Accepted"; case 204: return "No Content";
        case 400: return "Bad Request"; case 401: return "Unauthorized"; case 403: return "Forbidden";
        case 404: return "Not Found"; case 405: return "Method Not Allowed"; case 413: return "Payload Too Large";
        case 500: return "Internal Server Error"; case 502: return "Bad Gateway"; case 503: return "Service Unavailable";
        default: return "Status";
    }
}

std::string head(int code, const std::string& type, uint64_t length, const std::string& extra = {}) {
    std::string h = "HTTP/1.1 " + std::to_string(code) + " " + status_text(code) + "\r\n";
    if (!type.empty()) h += "Content-Type: " + type + "\r\n";
    h += "Content-Length: " + std::to_string(length) + "\r\n"
         "Cache-Control: no-store\r\n"
         "X-Content-Type-Options: nosniff\r\n"
         "Referrer-Policy: no-referrer\r\n"
         "Connection: close\r\n" + extra + "\r\n";
    return h;
}

void respond(Conn* s, int code, const std::string& body, const std::string& type = "application/json; charset=utf-8",
             const std::string& extra = {}) {
    const std::string h = head(code, type, body.size(), extra);
    send_all(s, h.data(), h.size());
    if (!body.empty()) send_all(s, body.data(), body.size());
}

void respond_json(Conn* s, const Value& v, int code = 200) { respond(s, code, v.dump()); }
void respond_error(Conn* s, int code, const std::string& msg) { respond_json(s, obj({{"ok", false}, {"error", msg}}), code); }

std::string token_of(const Request& r) {
    const std::string auth = r.header("authorization");
    if (auth.size() > 7 && lower(auth.substr(0, 7)) == "bearer ") return auth.substr(7);
    const std::string cookie = r.header("cookie");
    const std::string key = "wsm_remote=";
    for (size_t i = cookie.find(key); i != std::string::npos; i = cookie.find(key, i + 1)) {
        if (i == 0 || cookie[i - 1] == ' ' || cookie[i - 1] == ';') {
            const size_t start = i + key.size();
            const size_t stop = cookie.find(';', start);
            return cookie.substr(start, stop == std::string::npos ? std::string::npos : stop - start);
        }
    }
    return r.param("token");
}

bool authorized(const Request& r) { return same_token(token_of(r), g_token); }
bool from_this_pc(const Request& r) { return r.peer == "127.0.0.1" || r.peer == "::1"; }

// ===================================================================================== WebSocket

class WebSocket {
public:
    explicit WebSocket(Conn* s) : s_(s) {}
    bool open() const { return open_.load(); }
    void close() {
        if (open_.exchange(false)) {
            std::lock_guard<std::mutex> l(wmu_);
            const uint8_t frame[4] = {0x88, 2, 0x03, 0xE8};
            s_->send_all(frame, sizeof(frame));
            s_->shutdown_both();
        }
    }
    bool send_text(const std::string& t) { return send_frame(0x1, t.data(), t.size()); }
    bool send_binary(const std::string& b) { return send_frame(0x2, b.data(), b.size()); }

    // One whole message; false once the connection is closed.
    bool read(std::string& msg, bool& binary) {
        msg.clear();
        int opcode = -1;
        for (;;) {
            uint8_t h[2];
            if (!recv_all(s_, h, 2)) return fail();
            const bool fin = h[0] & 0x80;
            const int op = h[0] & 0x0F;
            const bool masked = h[1] & 0x80;
            uint64_t len = h[1] & 0x7F;
            if (len == 126) { uint8_t e[2]; if (!recv_all(s_, e, 2)) return fail(); len = be16(e); }
            else if (len == 127) {
                uint8_t e[8]; if (!recv_all(s_, e, 8)) return fail();
                len = 0; for (int i = 0; i < 8; ++i) len = (len << 8) | e[i];
            }
            if (!masked || len > (64ull << 20)) return fail();   // clients must mask
            uint8_t mask[4];
            if (!recv_all(s_, mask, 4)) return fail();
            std::string payload(static_cast<size_t>(len), '\0');
            if (len && !recv_all(s_, payload.data(), payload.size())) return fail();
            for (size_t i = 0; i < payload.size(); ++i) payload[i] = static_cast<char>(payload[i] ^ mask[i & 3]);
            if (op == 0x8) { close(); return false; }
            if (op == 0x9) { send_frame(0xA, payload.data(), payload.size()); continue; }
            if (op == 0xA) continue;
            if (op != 0) opcode = op;
            msg += payload;
            if (fin) { binary = opcode == 0x2; return true; }
        }
    }

private:
    bool fail() { open_.store(false); return false; }
    bool send_frame(uint8_t opcode, const void* data, size_t n) {
        if (!open_.load()) return false;
        std::string h;
        h += static_cast<char>(0x80 | opcode);
        if (n < 126) h += static_cast<char>(n);
        else if (n < 65536) { h += static_cast<char>(126); put16(h, static_cast<uint16_t>(n)); }
        else { h += static_cast<char>(127); for (int i = 7; i >= 0; --i) h += static_cast<char>((uint64_t(n) >> (8 * i)) & 0xFF); }
        std::lock_guard<std::mutex> l(wmu_);
        // Header and payload in one write: with TLS, one stream of records (not a record for
        // the few header bytes, sent on its own).
        if (!s_->send_two(h.data(), h.size(), data, n)) { open_.store(false); return false; }
        return true;
    }
    Conn* s_;
    std::mutex wmu_;
    std::atomic<bool> open_{true};
};

bool websocket_accept(const Request& r) {
    const std::string key = r.header("sec-websocket-key");
    if (key.empty() || lower(r.header("upgrade")) != "websocket") return false;
    const std::string accept = image::base64_encode(sha1(key + "258EAFA5-E914-47DA-95CA-C5AB0DC85B11"));
    const std::string h = "HTTP/1.1 101 Switching Protocols\r\nUpgrade: websocket\r\nConnection: Upgrade\r\n"
                          "Sec-WebSocket-Accept: " + accept + "\r\n\r\n";
    return send_all(r.s, h.data(), h.size());
}

// A cross-site page must not drive the Mac with the visitor's cookie.
bool same_origin(const Request& r) {
    const std::string origin = r.header("origin");
    if (origin.empty()) return true;   // not a browser
    const std::string host = r.header("host");
    return origin == "http://" + host || origin == "https://" + host;
}

// ===================================================================================== image encoding

class Encoder {
public:
    Encoder() {
        CoInitializeEx(nullptr, COINIT_MULTITHREADED);
        CoCreateInstance(CLSID_WICImagingFactory, nullptr, CLSCTX_INPROC_SERVER, IID_PPV_ARGS(&f_));
    }
    ~Encoder() { f_.Reset(); CoUninitialize(); }

    // bgr: 24-bit rows, `stride` bytes apart.
    bool encode(const uint8_t* bgr, int w, int h, int stride, bool png, int quality, std::string& out) {
        if (!f_) return false;
        ComPtr<IStream> st;
        if (FAILED(CreateStreamOnHGlobal(nullptr, TRUE, &st))) return false;
        ComPtr<IWICBitmapEncoder> enc;
        HRESULT hr = f_->CreateEncoder(png ? GUID_ContainerFormatPng : GUID_ContainerFormatJpeg, nullptr, &enc);
        if (SUCCEEDED(hr)) hr = enc->Initialize(st.Get(), WICBitmapEncoderNoCache);
        ComPtr<IWICBitmapFrameEncode> frame;
        ComPtr<IPropertyBag2> bag;
        if (SUCCEEDED(hr)) hr = enc->CreateNewFrame(&frame, &bag);
        if (SUCCEEDED(hr) && !png) {
            PROPBAG2 o{}; VARIANT v; VariantInit(&v);
            o.pstrName = const_cast<LPOLESTR>(L"ImageQuality");
            v.vt = VT_R4; v.fltVal = std::clamp(quality, 1, 100) / 100.0f;
            bag->Write(1, &o, &v);
            if (quality >= 90) {   // full-resolution colour: sharper coloured text
                PROPBAG2 o2{}; VARIANT v2; VariantInit(&v2);
                o2.pstrName = const_cast<LPOLESTR>(L"JpegYCrCbSubsampling");
                v2.vt = VT_UI1; v2.bVal = WICJpegYCrCbSubsampling444;
                bag->Write(1, &o2, &v2);
            }
        }
        if (SUCCEEDED(hr)) hr = frame->Initialize(bag.Get());
        if (SUCCEEDED(hr)) hr = frame->SetSize(static_cast<UINT>(w), static_cast<UINT>(h));
        WICPixelFormatGUID fmt = GUID_WICPixelFormat24bppBGR;
        if (SUCCEEDED(hr)) hr = frame->SetPixelFormat(&fmt);
        if (SUCCEEDED(hr) && fmt != GUID_WICPixelFormat24bppBGR) hr = E_FAIL;
        if (SUCCEEDED(hr)) hr = frame->WritePixels(static_cast<UINT>(h), static_cast<UINT>(stride), static_cast<UINT>(stride * h),
                                                   const_cast<BYTE*>(bgr));
        if (SUCCEEDED(hr)) hr = frame->Commit();
        if (SUCCEEDED(hr)) hr = enc->Commit();
        if (FAILED(hr)) return false;
        STATSTG ss{};
        HGLOBAL hg = nullptr;
        if (FAILED(st->Stat(&ss, STATFLAG_NONAME)) || FAILED(GetHGlobalFromStream(st.Get(), &hg))) return false;
        const void* p = GlobalLock(hg);
        out.assign(static_cast<const char*>(p), static_cast<size_t>(ss.cbSize.QuadPart));
        GlobalUnlock(hg);
        return true;
    }

private:
    ComPtr<IWICImagingFactory> f_;
};

// ===================================================================================== the display

constexpr int kTile = 64;
constexpr uint16_t kVncPort = 5915;   // the runtime's -vnc 127.0.0.1:15

struct Viewer {
    std::shared_ptr<WebSocket> ws;
    std::mutex mu;
    std::condition_variable cv;
    std::vector<uint8_t> dirty;   // one per tile
    int tiles_x = 0, tiles_y = 0;
    bool resized = true;
    bool wake = false;
    // settings
    std::atomic<int> quality{70};
    std::atomic<int> fps{0};              // 0 = the Mac display's refresh rate (stream_fps)
    std::atomic<int> scale{100};      // 100, 75 or 50 (whole tiles stay whole pixels)
    std::atomic<bool> lossless{false};
    std::atomic<bool> view_only{false};
    std::atomic<int> codec{0};          // 0: JPEG/PNG tiles, 1: H.264 (the browser said it decodes it)
    std::atomic<int> bitrate_kbps{0};   // H.264 target, 0 = automatic (and adaptive)
    std::atomic<bool> want_key{true};   // H.264: next frame an IDR (new decoder, or it asked)
    // stats
    std::atomic<uint64_t> bytes{0};
    std::atomic<int> frames{0};
};

class Display {
public:
    void attach(const std::shared_ptr<Viewer>& v) {
        {
            std::lock_guard<std::mutex> l(mu_);
            viewers_.insert(v);
            mark_all_locked(*v);
        }
        std::lock_guard<std::mutex> l(life_mu_);
        if (!running_.exchange(true)) {
            if (thread_.joinable()) thread_.join();
            if (shm_thread_.joinable()) shm_thread_.join();
            thread_ = std::thread(&Display::loop, this);
            shm_thread_ = std::thread(&Display::shm_loop, this);
        }
    }

    void detach(const std::shared_ptr<Viewer>& v) {
        bool last = false;
        {
            std::lock_guard<std::mutex> l(mu_);
            viewers_.erase(v);
            last = viewers_.empty();
        }
        if (!last) return;
        std::lock_guard<std::mutex> l(life_mu_);
        {
            std::lock_guard<std::mutex> l2(mu_);
            if (!viewers_.empty()) return;
        }
        running_.store(false);
        close_socket();
        if (thread_.joinable()) thread_.join();
        if (shm_thread_.joinable()) shm_thread_.join();
    }

    bool live() const { return live_.load(); }
    bool have_frame() { std::lock_guard<std::mutex> l(mu_); return have_frame_; }
    void size(int& w, int& h) { std::lock_guard<std::mutex> l(mu_); w = w_; h = h_; }

    // Takes the viewer's changed tiles as rectangles (in framebuffer pixels) and copies their
    // pixels out as BGR. Returns false when nothing changed.
    struct Rect { int x, y, w, h; std::vector<uint8_t> bgr; };
    bool take(Viewer& v, std::vector<Rect>& out, int& fw, int& fh, bool& resized) {
        std::lock_guard<std::mutex> l(mu_);
        std::lock_guard<std::mutex> lv(v.mu);
        fw = w_; fh = h_;
        resized = v.resized;
        v.resized = false;
        out.clear();
        if (w_ <= 0 || h_ <= 0 || v.dirty.empty() || !have_frame_) return resized;   // nothing real to show yet
        size_t count = 0;
        for (uint8_t d : v.dirty) count += d;
        if (count == 0) return resized;
        std::vector<std::tuple<int, int, int, int>> rects;   // in tiles: x0, y0, x1 (excl), y1 (excl)
        if (count * 2 > v.dirty.size()) {
            rects.emplace_back(0, 0, v.tiles_x, v.tiles_y);
        } else {
            // Runs of dirty tiles per row, then runs with the same span merged downwards.
            std::vector<std::tuple<int, int, int, int>> open;   // spans still growing
            for (int ty = 0; ty <= v.tiles_y; ++ty) {
                std::vector<std::pair<int, int>> spans;
                if (ty < v.tiles_y) {
                    for (int tx = 0; tx < v.tiles_x;) {
                        if (!v.dirty[static_cast<size_t>(ty) * v.tiles_x + tx]) { ++tx; continue; }
                        int e = tx;
                        while (e < v.tiles_x && v.dirty[static_cast<size_t>(ty) * v.tiles_x + e]) ++e;
                        spans.emplace_back(tx, e);
                        tx = e;
                    }
                }
                std::vector<std::tuple<int, int, int, int>> next;
                for (auto& o : open) {
                    auto it = std::find(spans.begin(), spans.end(), std::make_pair(std::get<0>(o), std::get<2>(o)));
                    if (it != spans.end()) { std::get<3>(o) = ty + 1; next.push_back(o); spans.erase(it); }
                    else rects.push_back(o);
                }
                for (auto& s : spans) next.emplace_back(s.first, ty, s.second, ty + 1);
                open.swap(next);
            }
        }
        std::fill(v.dirty.begin(), v.dirty.end(), uint8_t{0});
        for (auto& [x0, y0, x1, y1] : rects) {
            Rect r;
            r.x = x0 * kTile; r.y = y0 * kTile;
            r.w = std::min(x1 * kTile, w_) - r.x;
            r.h = std::min(y1 * kTile, h_) - r.y;
            if (r.w <= 0 || r.h <= 0) continue;
            r.bgr.resize(static_cast<size_t>(r.w) * r.h * 3);
            for (int y = 0; y < r.h; ++y) {
                const uint8_t* src = &fb_[(static_cast<size_t>(r.y + y) * w_ + r.x) * 4];
                uint8_t* dst = &r.bgr[static_cast<size_t>(y) * r.w * 3];
                for (int x = 0; x < r.w; ++x) { dst[0] = src[0]; dst[1] = src[1]; dst[2] = src[2]; dst += 3; src += 4; }
            }
            out.push_back(std::move(r));
        }
        return true;
    }

    // H.264: hands the screen (BGRX, w x h) to `fn` when it changed for this viewer since its last
    // frame, or when `force` (a refinement, repeat or IDR frame of an unchanged screen). `fn` runs
    // under the display's lock (no update lands meanwhile), so it only converts what changed:
    // rect is x0, y0, x1, y1 around this viewer's changed tiles (empty when nothing changed).
    // dirty: it had changed. stamp_us: when the newest update in the picture began to arrive.
    template <class Fn>
    bool with_frame(Viewer& v, int& fw, int& fh, bool& resized, bool force, bool& dirty, int64_t& stamp_us, Fn&& fn) {
        std::lock_guard<std::mutex> l(mu_);
        int rect[4] = {0, 0, 0, 0};
        {
            std::lock_guard<std::mutex> lv(v.mu);
            fw = w_; fh = h_;
            resized = v.resized;
            v.resized = false;
            dirty = false;
            if (w_ <= 0 || h_ <= 0 || !have_frame_) return false;
            int tx0 = v.tiles_x, ty0 = v.tiles_y, tx1 = -1, ty1 = -1;
            for (int ty = 0; ty < v.tiles_y; ++ty) {
                const uint8_t* row = &v.dirty[static_cast<size_t>(ty) * v.tiles_x];
                for (int tx = 0; tx < v.tiles_x; ++tx) {
                    if (!row[tx]) continue;
                    tx0 = std::min(tx0, tx); tx1 = std::max(tx1, tx);
                    ty0 = std::min(ty0, ty); ty1 = ty;
                }
            }
            dirty = tx1 >= 0;
            if (!dirty && !force) return false;
            if (dirty) {
                rect[0] = tx0 * kTile; rect[1] = ty0 * kTile;
                rect[2] = std::min((tx1 + 1) * kTile, w_); rect[3] = std::min((ty1 + 1) * kTile, h_);
            }
        }
        if (!fn(fb_.data(), w_, h_, rect)) return false;   // the tiles stay marked
        std::lock_guard<std::mutex> lv(v.mu);
        std::fill(v.dirty.begin(), v.dirty.end(), uint8_t{0});
        stamp_us = stamp_us_;
        return true;
    }
    uint64_t updates() const { return updates_.load(); }   // VNC updates with pixels, ever
    bool shm_live() const { return shm_live_.load(); }
    // The number QEMU's shared memory gives the frame in fb_ (frame_shm.hpp), 0 where fb_ holds no
    // frame of it (VNC's). Set under mu_ with fb_: read inside with_frame's fn, it is that frame's.
    uint64_t shm_frame() const { return shm_frame_.load(); }

    // ---- input (VNC client messages) ----
    void pointer(int x, int y, int mask) {
        std::string m;
        m += static_cast<char>(5); m += static_cast<char>(mask & 0xFF);
        int w, h; size(w, h);
        put16(m, static_cast<uint16_t>(std::clamp(x, 0, std::max(0, w - 1))));
        put16(m, static_cast<uint16_t>(std::clamp(y, 0, std::max(0, h - 1))));
        write(m);
    }
    // keycode: an XT scancode, 0xE0-prefixed ones as 0x80 | code (QEMU's extended key event).
    void key(uint32_t keysym, uint32_t keycode, bool down) {
        std::string m;
        if (ext_keys_.load() && keycode) {
            m += static_cast<char>(255); m += static_cast<char>(0);
            put16(m, down ? 1 : 0); put32(m, keysym); put32(m, keycode);
        } else if (keysym) {
            m += static_cast<char>(4); m += static_cast<char>(down ? 1 : 0); m += '\0'; m += '\0';
            put32(m, keysym);
        } else return;
        write(m);
    }
    void refresh() {
        std::lock_guard<std::mutex> l(mu_);
        for (auto& v : viewers_) mark_all_locked(*v);
        notify_locked();
    }

private:
    void write(const std::string& m) {
        std::lock_guard<std::mutex> l(wmu_);
        if (sock_ != INVALID_SOCKET) send_all(sock_, m.data(), m.size());
    }
    void close_socket() {
        std::lock_guard<std::mutex> l(wmu_);
        if (sock_ != INVALID_SOCKET) { shutdown(sock_, SD_BOTH); closesocket(sock_); sock_ = INVALID_SOCKET; }
    }
    void mark_all_locked(Viewer& v) {
        std::lock_guard<std::mutex> lv(v.mu);
        const int tx = (w_ + kTile - 1) / kTile, ty = (h_ + kTile - 1) / kTile;
        if (tx != v.tiles_x || ty != v.tiles_y) { v.tiles_x = tx; v.tiles_y = ty; v.resized = true; }
        v.dirty.assign(static_cast<size_t>(tx) * ty, uint8_t{1});
        v.wake = true;
    }
    void mark_locked(int x, int y, int w, int h) {
        if (w <= 0 || h <= 0) return;
        for (auto& v : viewers_) {
            std::lock_guard<std::mutex> lv(v->mu);
            if (v->dirty.empty()) continue;
            const int x0 = std::max(0, x / kTile), y0 = std::max(0, y / kTile);
            const int x1 = std::min(v->tiles_x - 1, (x + w - 1) / kTile), y1 = std::min(v->tiles_y - 1, (y + h - 1) / kTile);
            for (int ty = y0; ty <= y1; ++ty)
                for (int tx = x0; tx <= x1; ++tx) v->dirty[static_cast<size_t>(ty) * v->tiles_x + tx] = 1;
            v->wake = true;
        }
    }
    void notify_locked() { for (auto& v : viewers_) v->cv.notify_all(); }

    void status(bool live) {
        if (live_.exchange(live) == live) return;
        std::lock_guard<std::mutex> l(mu_);
        const std::string msg = obj({{"t", "display"}, {"live", live}}).dump();
        for (auto& v : viewers_) v->ws->send_text(msg);
    }

    // The screen from QEMU's shared memory (frame_shm.hpp), where WSM's QEMU makes it: what changed
    // of each frame is copied once from QEMU's mapping into fb_, where VNC's updates came out of a
    // socket QEMU's main loop fed. The VNC connection stays, for input, and asks for no frames
    // meanwhile; when the mapping is gone or its writer stopped, it asks for the whole screen again.
    // WSM_FRAME_SHM=0 keeps VNC.
    void shm_loop() {
        static const bool off = [] {
            char v[4]{};
            return GetEnvironmentVariableA("WSM_FRAME_SHM", v, sizeof(v)) > 0 && v[0] == '0';
        }();
        if (off) return;
        SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_ABOVE_NORMAL);
        wsm::frame_shm::Reader reader(wsm::frame_shm::base_name("wsm-default"));
        std::vector<wsm::frame_shm::Rect> changed;
        auto pause = [&](int tenths) { for (int i = 0; i < tenths && running_.load(); ++i) Sleep(100); };
        while (running_.load()) {
            if (!reader.is_open() && !reader.open()) { shm_off(); pause(30); continue; }
            if (!reader.alive()) { reader.close(); shm_off(); pause(20); continue; }
            reader.want();
            reader.wait(100);
            const int64_t began_us = now_us();
            bool no_frame = false;
            {
                std::lock_guard<std::mutex> l(mu_);
                int w = 0, h = 0;
                const auto t = reader.take(fb_, w, h, changed);
                if (t == wsm::frame_shm::Take::Frame) {
                    const bool whole = !shm_live_.exchange(true) || w != w_ || h != h_ || !have_frame_;
                    w_ = w; h_ = h;
                    have_frame_ = true;
                    shm_frame_.store(reader.frame());
                    if (whole) for (auto& v : viewers_) mark_all_locked(*v);
                    else for (const auto& r : changed) mark_locked(r.x, r.y, r.w, r.h);
                    stamp_us_ = began_us;
                    updates_.fetch_add(1);
                    notify_locked();
                } else if (t == wsm::frame_shm::Take::NoFrame) {
                    no_frame = true;   // larger than QEMU's mapping: VNC's
                }
            }
            if (no_frame) shm_off();
        }
        reader.close();
        shm_off();
    }

    // Frames are VNC's again: the whole screen, asked of the session (if one is open).
    void shm_off() {
        if (!shm_live_.exchange(false)) return;
        { std::lock_guard<std::mutex> l(mu_); shm_frame_.store(0); }
        int w, h; size(w, h);
        if (w <= 0 || h <= 0) return;
        std::string r;
        r += static_cast<char>(3); r += '\0';
        put16(r, 0); put16(r, 0); put16(r, static_cast<uint16_t>(w)); put16(r, static_cast<uint16_t>(h));
        write(r);
    }

    void loop() {
        // The screen's megabytes are taken off QEMU's hands at once, also on a busy PC (the
        // macOS runtime alone can keep every core busy): QEMU's next frame waits for it.
        SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_ABOVE_NORMAL);
        while (running_.load()) {
            if (!session()) {
                status(false);
                for (int i = 0; i < 20 && running_.load(); ++i) Sleep(100);
            }
        }
        status(false);
    }

    // One VNC connection, until it ends. False if it never got going.
    bool session() {
        SOCKET s = WSASocketW(AF_INET, SOCK_STREAM, IPPROTO_TCP, nullptr, 0, WSA_FLAG_OVERLAPPED | WSA_FLAG_NO_HANDLE_INHERIT);
        if (s == INVALID_SOCKET) return false;
        sockaddr_in a{}; a.sin_family = AF_INET; a.sin_port = htons(kVncPort);
        inet_pton(AF_INET, "127.0.0.1", &a.sin_addr);
        if (connect(s, reinterpret_cast<sockaddr*>(&a), sizeof(a)) != 0) { closesocket(s); return false; }
        BOOL nd = TRUE;
        setsockopt(s, IPPROTO_TCP, TCP_NODELAY, reinterpret_cast<const char*>(&nd), sizeof(nd));
        int rcv = 8 << 20;
        setsockopt(s, SOL_SOCKET, SO_RCVBUF, reinterpret_cast<const char*>(&rcv), sizeof(rcv));
        { std::lock_guard<std::mutex> l(wmu_); sock_ = s; }
        if (!running_.load()) { close_socket(); return false; }

        uint8_t b[64];
        bool ok = recv_all(s, b, 12) && std::memcmp(b, "RFB ", 4) == 0 && send_all(s, "RFB 003.008\n", 12);
        uint8_t n = 0;
        ok = ok && recv_all(s, &n, 1) && n > 0 && recv_all(s, b, n);
        const uint8_t none = 1, shared = 1;
        ok = ok && send_all(s, &none, 1) && recv_all(s, b, 4) && be32(b) == 0;
        ok = ok && send_all(s, &shared, 1) && recv_all(s, b, 24);
        int w = ok ? be16(b) : 0, h = ok ? be16(b + 2) : 0;
        const uint32_t name_len = ok ? be32(b + 20) : 0;
        std::string name(name_len, '\0');
        ok = ok && (name_len == 0 || recv_all(s, name.data(), name_len));
        // 32-bit true colour, little-endian, red at bit 16: B,G,R,X in memory.
        const uint8_t fmt[20] = {0, 0, 0, 0, 32, 24, 0, 1, 0, 255, 0, 255, 0, 255, 16, 8, 0, 0, 0, 0};
        ok = ok && send_all(s, fmt, sizeof(fmt));
        std::string enc;
        enc += static_cast<char>(2); enc += '\0';
        const int32_t encodings[] = {1 /*CopyRect*/, 0 /*Raw*/, -223 /*DesktopSize*/, -258 /*QEMU extended keys*/};
        put16(enc, static_cast<uint16_t>(std::size(encodings)));
        for (int32_t e : encodings) put32(enc, static_cast<uint32_t>(e));
        ok = ok && send_all(s, enc.data(), enc.size());
        if (!ok) { close_socket(); return false; }
        // The screen is shm_loop's: its frame stays as it is.
        if (!shm_live_.load()) resize(w, h, true);
        ext_keys_.store(false);
        auto request = [&](bool incremental) {
            int cw, ch; size(cw, ch);
            std::string r;
            r += static_cast<char>(3); r += static_cast<char>(incremental ? 1 : 0);
            put16(r, 0); put16(r, 0); put16(r, static_cast<uint16_t>(cw)); put16(r, static_cast<uint16_t>(ch));
            write(r);
        };
        if (!shm_live_.load()) request(false);
        status(true);

        // Pixel buffers of the updates, kept from one to the next (an animation is megabytes per
        // update: no allocating and zero-filling them each time).
        std::vector<std::vector<uint8_t>> pool;
        struct Op { bool copy; int x, y, w, h, sx, sy; std::vector<uint8_t> px; };
        std::vector<Op> ops;
        std::vector<std::tuple<int, int, int, int>> changed;
        while (running_.load()) {
            uint8_t type = 0;
            if (!recv_all(s, &type, 1)) break;
            if (type == 0) {   // FramebufferUpdate
                if (!recv_all(s, b, 3)) break;
                const int64_t began_us = now_us();
                const int rects = be16(b + 1);
                // An update asked for before shm_loop took over: read, and thrown away.
                const bool discard = shm_live_.load();
                // Ask for the next update now, not after this one is read and applied: QEMU sends
                // a frame only to a client that has asked, at the refresh that finds the change,
                // and a request arriving after it waited for the one after (measured 46 updates
                // a second for a 58 fps animation; with the early request, each frame).
                const bool asked_early = have_frame();
                if (asked_early && !discard) request(true);
                // The whole update is read first and applied in one go: an encoder copying the
                // screen meanwhile saw half of it (tearing). In VNC order (CopyRect reads what
                // the rectangles before it wrote).
                for (auto& op : ops) if (op.px.capacity()) pool.push_back(std::move(op.px));
                ops.clear();
                changed.clear();
                bool bad = false, resized_here = false;
                for (int i = 0; i < rects && !bad; ++i) {
                    if (!recv_all(s, b, 12)) { bad = true; break; }
                    const int rx = be16(b), ry = be16(b + 2), rw = be16(b + 4), rh = be16(b + 6);
                    const int32_t e = static_cast<int32_t>(be32(b + 8));
                    if (e == 0) {
                        int fw, fh; size(fw, fh);
                        if (!discard && (rx + rw > fw || ry + rh > fh)) { bad = true; break; }
                        Op op{false, rx, ry, rw, rh, 0, 0, {}};
                        if (!pool.empty()) { op.px = std::move(pool.back()); pool.pop_back(); }
                        op.px.resize(static_cast<size_t>(rw) * rh * 4);
                        if (!op.px.empty() && !recv_all(s, op.px.data(), op.px.size())) { bad = true; break; }
                        ops.push_back(std::move(op));
                    } else if (e == 1) {
                        if (!recv_all(s, b, 4)) { bad = true; break; }
                        ops.push_back(Op{true, rx, ry, rw, rh, be16(b), be16(b + 2), {}});
                    } else if (e == -223) {
                        if (!discard) resize(rw, rh);
                        ops.clear();
                        changed.clear();
                        resized_here = true;
                    } else if (e == -258) {
                        ext_keys_.store(true);
                    } else {
                        bad = true;
                    }
                }
                if (bad) break;
                {
                    std::lock_guard<std::mutex> l(mu_);
                    if (shm_live_.load()) ops.clear();   // fb_ is shm_loop's (set under mu_)
                    for (auto& op : ops) {
                        if (op.x + op.w > w_ || op.y + op.h > h_) { bad = true; break; }
                        const size_t row_bytes = static_cast<size_t>(op.w) * 4;
                        if (!op.copy) {
                            for (int y = 0; y < op.h; ++y)
                                std::memcpy(&fb_[(static_cast<size_t>(op.y + y) * w_ + op.x) * 4], &op.px[y * row_bytes], row_bytes);
                        } else {
                            if (op.sx + op.w > w_ || op.sy + op.h > h_) { bad = true; break; }
                            std::vector<uint8_t> tmp(row_bytes * op.h);
                            for (int y = 0; y < op.h; ++y)
                                std::memcpy(&tmp[y * row_bytes], &fb_[(static_cast<size_t>(op.sy + y) * w_ + op.sx) * 4], row_bytes);
                            for (int y = 0; y < op.h; ++y)
                                std::memcpy(&fb_[(static_cast<size_t>(op.y + y) * w_ + op.x) * 4], &tmp[y * row_bytes], row_bytes);
                        }
                        changed.emplace_back(op.x, op.y, op.w, op.h);
                    }
                }
                if (bad) break;
                {
                    std::lock_guard<std::mutex> l(mu_);
                    if (!have_frame_ && !changed.empty()) {   // the first pixels of a session: the whole screen
                        have_frame_ = true;
                        for (auto& v : viewers_) mark_all_locked(*v);
                    }
                    for (auto& [x, y, cw, ch] : changed) mark_locked(x, y, cw, ch);
                    if (!changed.empty()) { stamp_us_ = began_us; updates_.fetch_add(1); }
                    notify_locked();
                }
                // A new size (or the session's first answer, which is only the size) needs a full
                // update; after that, only what changes (asked for above).
                if (!discard && !shm_live_.load() && (resized_here || !asked_early)) request(!resized_here && have_frame());
            } else if (type == 1) {   // colour map (not used with true colour)
                if (!recv_all(s, b, 5)) break;
                std::vector<uint8_t> skip(static_cast<size_t>(be16(b + 3)) * 6);
                if (!skip.empty() && !recv_all(s, skip.data(), skip.size())) break;
            } else if (type == 2) {   // bell
            } else if (type == 3) {   // server cut text
                if (!recv_all(s, b, 7)) break;
                std::string skip(be32(b + 3), '\0');
                if (!skip.empty() && !recv_all(s, skip.data(), skip.size())) break;
            } else {
                break;
            }
        }
        close_socket();
        return true;
    }

    void resize(int w, int h, bool new_session = false) {
        std::lock_guard<std::mutex> l(mu_);
        if (new_session) have_frame_ = false;
        if (w != w_ || h != h_) {
            w_ = w; h_ = h;
            fb_.assign(static_cast<size_t>(w) * h * 4, 0);
        }
        for (auto& v : viewers_) mark_all_locked(*v);
        notify_locked();
    }

    std::mutex mu_;                 // fb_, w_, h_, viewers_
    std::vector<uint8_t> fb_;
    int w_ = 0, h_ = 0;
    bool have_frame_ = false;      // QEMU has sent this session's first update
    int64_t stamp_us_ = 0;          // when the newest update in fb_ began to arrive
    std::atomic<uint64_t> updates_{0};
    std::set<std::shared_ptr<Viewer>> viewers_;
    std::mutex life_mu_;
    std::thread thread_;
    std::atomic<bool> running_{false}, live_{false}, ext_keys_{false};
    std::atomic<bool> shm_live_{false};   // set under mu_ with shm_loop's first frame in fb_
    std::atomic<uint64_t> shm_frame_{0};  // shm_frame()
    std::thread shm_thread_;
    std::mutex wmu_;
    SOCKET sock_ = INVALID_SOCKET;
};

Display g_display;

// ===================================================================================== clipboard + keep-awake

// While anyone views the desktop: one SSH session into macOS that reports the clipboard when it
// changes. It also counts as an open SSH session, so WSM doesn't pause the runtime meanwhile.
class ClipboardWatch {
public:
    void set_wanted(bool wanted) {
        std::lock_guard<std::mutex> l(mu_);
        if (wanted && !proc_) start_locked();
        if (!wanted && proc_) stop_locked();
        if (proc_ && WaitForSingleObject(proc_, 0) == WAIT_OBJECT_0) {   // ended (runtime slept, network)
            stop_locked();
            if (wanted) start_locked();
        }
    }
    std::string last() { std::lock_guard<std::mutex> l(text_mu_); return text_; }
    void remember(const std::string& t) { std::lock_guard<std::mutex> l(text_mu_); text_ = t; }
    std::function<void(const std::string&)> on_change;
    std::function<void(int)> on_rate;        // the Mac display's refresh rate, Hz, when it changes

private:
    void start_locked() {
        const std::string script =
            "export LANG=en_US.UTF-8; p=; q=; i=0; while :; do "
            "c=$(pbpaste 2>/dev/null | head -c 1048576 | base64); "
            "if [ \"$c\" != \"$p\" ]; then echo \"C $c\" || exit; p=$c; fi; "
            // The display's refresh rate (pixel clock / pixels per frame), every 3 s: ioreg costs ~25 ms.
            "if [ $((i % 3)) -eq 0 ]; then "
            "r=$(ioreg -r -c IOFramebuffer -d 1 -w0 2>/dev/null | awk -F' = ' "
            "'/\"IOFBCurrentPixelClock\"/{c=$2+0} /\"IOFBCurrentPixelCount\"/{n=$2+0} c>0&&n>0{printf \"%d\\n\",c/n+0.5; exit}'); "
            "if [ -n \"$r\" ] && [ \"$r\" != \"$q\" ]; then echo \"R $r\" || exit; q=$r; fi; fi; "
            "i=$((i+1)); sleep 1; done";
        std::wstring cmd;
        try { cmd = guest_ssh_command({"-T"}, script); } catch (...) { return; }
        SECURITY_ATTRIBUTES sa{sizeof(sa), nullptr, TRUE};
        HANDLE rd = nullptr, wr = nullptr;
        if (!CreatePipe(&rd, &wr, &sa, 0)) return;
        SetHandleInformation(rd, HANDLE_FLAG_INHERIT, 0);
        HANDLE nul = CreateFileW(L"NUL", GENERIC_READ | GENERIC_WRITE, FILE_SHARE_READ | FILE_SHARE_WRITE, &sa, OPEN_EXISTING, 0, nullptr);
        SIZE_T attr_size = 0;
        InitializeProcThreadAttributeList(nullptr, 1, 0, &attr_size);
        std::vector<char> attr_buf(attr_size);
        auto* attrs = reinterpret_cast<LPPROC_THREAD_ATTRIBUTE_LIST>(attr_buf.data());
        InitializeProcThreadAttributeList(attrs, 1, 0, &attr_size);
        HANDLE inherit[2] = {nul, wr};
        UpdateProcThreadAttribute(attrs, 0, PROC_THREAD_ATTRIBUTE_HANDLE_LIST, inherit, sizeof(inherit), nullptr, nullptr);
        STARTUPINFOEXW si{};
        si.StartupInfo.cb = sizeof(si);
        si.StartupInfo.dwFlags = STARTF_USESTDHANDLES;
        si.StartupInfo.hStdInput = nul;
        si.StartupInfo.hStdOutput = wr;
        si.StartupInfo.hStdError = nul;
        si.lpAttributeList = attrs;
        PROCESS_INFORMATION pi{};
        const BOOL ok = CreateProcessW(nullptr, cmd.data(), nullptr, nullptr, TRUE,
                                       CREATE_NO_WINDOW | EXTENDED_STARTUPINFO_PRESENT, nullptr, nullptr, &si.StartupInfo, &pi);
        DeleteProcThreadAttributeList(attrs);
        CloseHandle(wr);
        CloseHandle(nul);
        if (!ok) { CloseHandle(rd); return; }
        CloseHandle(pi.hThread);
        proc_ = pi.hProcess;
        reader_ = std::thread([this, rd] {
            std::string buf;
            char tmp[65536];
            DWORD n = 0;
            while (ReadFile(rd, tmp, sizeof(tmp), &n, nullptr) && n > 0) {
                buf.append(tmp, n);
                size_t nl;
                while ((nl = buf.find('\n')) != std::string::npos) {
                    std::string line = buf.substr(0, nl);
                    buf.erase(0, nl + 1);
                    if (!line.empty() && line.back() == '\r') line.pop_back();
                    if (line.rfind("R ", 0) == 0) {
                        const int hz = std::atoi(line.c_str() + 2);
                        if (hz >= 1 && hz <= 240 && on_rate) on_rate(hz);
                        continue;
                    }
                    if (line.rfind("C ", 0) != 0 && line != "C") continue;
                    std::string text;
                    if (line.size() > 2) image::base64_decode(line.substr(2), text);
                    {
                        std::lock_guard<std::mutex> l(text_mu_);
                        if (text == text_) continue;
                        text_ = text;
                    }
                    if (on_change) on_change(text);
                }
            }
            CloseHandle(rd);
        });
    }
    void stop_locked() {
        TerminateProcess(proc_, 0);
        WaitForSingleObject(proc_, 3000);
        CloseHandle(proc_);
        proc_ = nullptr;
        if (reader_.joinable()) reader_.join();
    }
    std::mutex mu_, text_mu_;
    HANDLE proc_ = nullptr;
    std::thread reader_;
    std::string text_;
};

ClipboardWatch g_clip;
std::mutex g_viewers_mu;
std::set<std::shared_ptr<Viewer>> g_all_viewers;

void broadcast(const std::string& msg) {
    std::lock_guard<std::mutex> l(g_viewers_mu);
    for (auto& v : g_all_viewers) v->ws->send_text(msg);
}

// The Mac display's refresh rate (0 = not known yet), from the clipboard watcher's session.
std::atomic<int> g_guest_hz{0};

// The frame rate a viewer streams at: what it asked for, or with 0 ("match macOS") the Mac
// display's refresh rate (60 until it's known).
int stream_fps(const Viewer& v) {
    const int f = v.fps.load();
    const int hz = g_guest_hz.load();
    return std::clamp(f > 0 ? f : hz > 0 ? hz : 60, 1, 120);
}

void set_guest_hz(int hz) {
    if (g_guest_hz.exchange(hz) == hz) return;
    std::lock_guard<std::mutex> l(g_viewers_mu);
    const std::string msg = obj({{"t", "rate"}, {"hz", hz}}).dump();
    for (auto& v : g_all_viewers) {
        v->ws->send_text(msg);
        std::lock_guard<std::mutex> vl(v->mu);
        v->wake = true;
        v->cv.notify_all();
    }
}

std::string vm_state() {
    const auto r = wsm::daemon::get("/api/vm/status", 3000);
    Value v;
    if (r.status != 200 || !Value::parse(r.body, v)) return "unknown";
    return v.get_string("state", "unknown");
}

bool set_guest_clipboard(const std::string& text) {
    GuestOptions o;
    o.stdin_data = text;
    o.timeout_s = 20;
    const ProcResult r = guest("export LANG=en_US.UTF-8; pbcopy", o);
    if (r.exit_code == 0) g_clip.remember(text);
    return r.exit_code == 0;
}

// ===================================================================================== viewers

// JPEG/PNG tiles. Returns when the socket closed or the viewer switched to H.264.
void jpeg_loop(const std::shared_ptr<Viewer>& v) {
    Encoder enc;
    PreciseTimer timer;
    std::vector<Display::Rect> rects;
    int64_t next_due = 0, stat_at = now_ms();
    uint64_t sent = 0, cap_at = g_display.updates();
    int frames = 0;
    double enc_ms = 0;
    std::string out, data;
    g_display.refresh();   // a whole picture to start from
    while (v->ws->open() && v->codec.load() == 0) {
        {
            std::unique_lock<std::mutex> l(v->mu);
            v->cv.wait_for(l, std::chrono::milliseconds(500), [&] { return v->wake || !v->ws->open(); });
            v->wake = false;
        }
        if (!v->ws->open() || v->codec.load() != 0) break;
        const int64_t now = now_ms();
        if (now - stat_at >= 1000) {
            const uint64_t cap = g_display.updates();
            v->ws->send_text(obj({{"t", "stats"}, {"codec", "jpeg"}, {"fps", frames * 1000.0 / (now - stat_at)},
                                  {"cap_fps", static_cast<double>(cap - cap_at) * 1000.0 / (now - stat_at)},
                                  {"kbps", sent * 8.0 / (now - stat_at)}, {"enc_ms", frames ? enc_ms / frames : 0.0}}).dump());
            stat_at = now; cap_at = cap; sent = 0; frames = 0; enc_ms = 0;
        }
        // At most fps frames a second, counted from each frame's start (from its end, the time
        // to encode it came on top: 60 asked for gave 37).
        const int64_t interval = 1000000 / std::min(stream_fps(*v), 60);
        int64_t start = now_us();
        if (start < next_due) { timer.wait_us(next_due - start); start = now_us(); }
        int fw = 0, fh = 0;
        bool resized = false;
        if (!g_display.take(*v, rects, fw, fh, resized)) continue;
        const int sc = v->scale.load();
        const int sw = fw * sc / 100, sh = fh * sc / 100;
        if (resized) v->ws->send_text(obj({{"t", "size"}, {"w", fw}, {"h", fh}, {"sw", sw}, {"sh", sh}}).dump());
        if (rects.empty()) continue;
        next_due = std::max(next_due, start - interval) + interval;
        const bool png = v->lossless.load();
        const int q = v->quality.load();
        const int64_t t0 = now_ms();
        out.clear();
        for (auto& r : rects) {
            int x = r.x, y = r.y, w = r.w, h = r.h;
            const uint8_t* px = r.bgr.data();
            image::Image scaled;
            if (sc != 100) {
                image::Image src;
                src.width = r.w; src.height = r.h; src.bgr = std::move(r.bgr);
                x = r.x * sc / 100; y = r.y * sc / 100;
                w = std::max(1, (r.x + r.w) * sc / 100 - x);
                h = std::max(1, (r.y + r.h) * sc / 100 - y);
                scaled = image::scale(src, w, h);
                px = scaled.bgr.data();
            }
            if (!enc.encode(px, w, h, w * 3, png, q, data)) continue;
            std::string msg;
            msg += static_cast<char>(1);
            le16(msg, x); le16(msg, y); le16(msg, w); le16(msg, h);
            msg += static_cast<char>(png ? 1 : 0);
            msg += data;
            sent += msg.size();
            if (!v->ws->send_binary(msg)) break;
        }
        v->ws->send_binary(std::string(1, '\x02'));   // end of frame
        enc_ms += static_cast<double>(now_ms() - t0);
        ++frames;
    }
}

// Automatic H.264 bitrate: ~0.065 bits per pixel per frame (a desktop compresses well). Above
// 60 fps the frames are closer to each other, so the rate grows by a quarter of the extra frames.
int auto_kbps(int w, int h, int fps) {
    const double f = fps <= 60 ? fps : 60 + (fps - 60) / 4.0;
    return std::clamp(static_cast<int>(static_cast<double>(w) * h * f * 0.065 / 1000), 1500, 25000);
}

// H.264. Returns when the socket closed, the viewer switched to tiles, or no encoder works
// (then the viewer is switched to tiles and told so).
//
// A frame is encoded when the screen changed, at most `fps` a second on average (a frame that
// came late lets the next one come early, so a 58 fps animation isn't cut to 30 by a 60 fps
// limit that waits a whole interval after each frame). Faster than the Mac's display refreshes
// (a stress test) every tick is encoded while the screen moves, changed or not.
void h264_loop(const std::shared_ptr<Viewer>& v) {
    SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_ABOVE_NORMAL);   // short bursts, on time
    H264Encoder enc;
    // GPU frames (gpu_frames.hpp): where QEMU copies each frame into a texture of ours on the GPU,
    // the encoder takes it from there, converted to NV12 on the GPU: no read-back of the frame,
    // conversion or upload through the CPU. A frame QEMU did not copy (VNC's, or one the GPU
    // missed) is uploaded from the CPU's copy, what changed of it, and converted on the GPU too.
    // WSM_REMOTE_GPU_FRAMES=0 keeps the CPU's path.
    static const bool gpu_off = [] {
        char e[4] = {};
        return GetEnvironmentVariableA("WSM_REMOTE_GPU_FRAMES", e, sizeof(e)) > 0 && e[0] == '0';
    }();
    std::unique_ptr<GpuFrames> gpu;
    Nv12Converter conv;
    Microsoft::WRL::ComPtr<ID3D11Texture2D> cpu_bgra;   // the CPU's frame, on the GPU
    int cpu_w = 0, cpu_h = 0;
    bool cpu_bgra_valid = false;
    int64_t gpu_retry_at = 0;
    std::string gpu_error;                // why the GPU path isn't taken (stats' gpu_error)
    int gpu_used = 0;                     // frames taken from QEMU's textures, this second
    auto drop_gpu = [&](int64_t retry_ms) {
        if (enc.gpu()) enc.close();
        conv.close();
        cpu_bgra.Reset(); cpu_bgra_valid = false;
        gpu.reset();
        gpu_retry_at = now_ms() + retry_ms;
    };
    PreciseTimer timer;
    std::vector<H264Encoder::Unit> units;
    int ew = 0, eh = 0, efps = 0, kbps = 0;
    int ceiling = 0;                      // adaptive cap while the connection is slow (0 = none)
    int slow = 0;
    int64_t stat_at = now_ms(), last_change = 0, calm_since = now_ms();
    int64_t next_due = 0;                 // us: the earliest start of the next frame
    uint64_t sent = 0, cap_at = g_display.updates();
    int frames = 0, fresh = 0, timed = 0, refines = 0;
    int64_t grab_us = 0, enc_us = 0, send_us = 0, lat_us = 0;
    v->want_key.store(true);
    while (v->ws->open() && v->codec.load() == 1) {
        const int fps = stream_fps(*v);
        const int64_t interval = 1000000 / fps;
        // Faster than the Mac's display: repeat frames while it moves (the stress test).
        const bool repeat = fps > std::max(60, g_guest_hz.load()) && now_ms() - last_change < 250;
        {
            std::unique_lock<std::mutex> l(v->mu);
            int64_t wait_ms = refines > 0 ? 40 : 500;
            if (repeat) wait_ms = std::clamp<int64_t>((next_due - now_us()) / 1000, 0, wait_ms);
            if (wait_ms > 0) v->cv.wait_for(l, std::chrono::milliseconds(wait_ms), [&] { return v->wake || !v->ws->open(); });
            v->wake = false;
        }
        if (!v->ws->open() || v->codec.load() != 1) break;
        const int64_t now = now_ms();
        if (now - stat_at >= 1000) {
            const double secs = (now - stat_at) / 1000.0;
            const uint64_t cap = g_display.updates();
            v->ws->send_text(obj({{"t", "stats"}, {"codec", "h264"}, {"fps", frames / secs}, {"new_fps", fresh / secs},
                                  {"cap_fps", static_cast<double>(cap - cap_at) / secs},
                                  {"kbps", sent * 8.0 / (now - stat_at)},
                                  {"grab_ms", frames ? grab_us / 1000.0 / frames : 0.0},
                                  {"enc_ms", frames ? enc_us / 1000.0 / frames : 0.0},
                                  {"send_ms", frames ? send_us / 1000.0 / frames : 0.0},
                                  {"lat_ms", timed ? lat_us / 1000.0 / timed : 0.0},
                                  {"bitrate", kbps}, {"target_fps", fps},
                                  {"path", enc.gpu() ? "gpu" : "cpu"}, {"gpu_fps", gpu_used / secs},
                                  {"gpu_error", enc.gpu() ? std::string() : gpu_error}}).dump());
            stat_at = now; cap_at = cap; sent = 0; frames = 0; fresh = 0; timed = 0; gpu_used = 0;
            grab_us = enc_us = send_us = lat_us = 0;
        }
        int64_t start = now_us();
        if (start < next_due) { timer.wait_us(next_due - start); start = now_us(); }
        // Once the picture stops changing, two more frames of it: the encoder spends their bits
        // on what the last fast frames left soft (text after a scroll).
        const bool refine = refines > 0 && now_ms() - last_change >= 60;
        const bool key = v->want_key.exchange(false);
        int fw = 0, fh = 0;
        g_display.size(fw, fh);
        const int sc = v->scale.load();
        const int ow = (fw * sc / 100) & ~1, oh = (fh * sc / 100) & ~1;
        int target = v->bitrate_kbps.load() > 0 ? v->bitrate_kbps.load() : auto_kbps(ow, oh, fps);
        if (v->bitrate_kbps.load() == 0 && ceiling > 0) target = std::min(target, ceiling);
        // QEMU's writer gone (a restart), or our textures no longer its: the CPU's path for now.
        if (gpu && !gpu->alive()) drop_gpu(3000);
        // Frames in QEMU's shared memory, and no GPU frames yet: asked of QEMU's mapping (an older
        // QEMU has none: asked again in minutes), the encoder reopened on the GPU where it has.
        if (!gpu && !gpu_off && g_display.shm_live() && now_ms() >= gpu_retry_at) {
            std::string why;
            gpu = std::make_unique<GpuFrames>(wsm::frame_shm::base_name("wsm-default"));
            if (!gpu->open(why) || !conv.open(gpu->device(), why)) { gpu_error = why; drop_gpu(120000); }
            else if (enc.is_open()) enc.close();
        }
        if (ow >= 16 && oh >= 16 && (!enc.is_open() || ow != ew || oh != eh || fps != efps)) {
            std::string err;
            bool opened = false;
            if (gpu) {
                std::string why;
                opened = enc.open_gpu(gpu->device(), ow, oh, fps, target, why);
                if (!opened) { gpu_error = "encoder: " + why; drop_gpu(600000); }   // no encoder takes its surfaces: not soon again
            }
            cpu_bgra.Reset(); cpu_bgra_valid = false;
            if (!opened && !enc.open(ow, oh, fps, target, err)) {
                v->ws->send_text(obj({{"t", "codec"}, {"codec", "jpeg"}, {"error", err}}).dump());
                v->codec.store(0);
                return;
            }
            ew = enc.width(); eh = enc.height(); efps = fps; kbps = target;
            v->ws->send_text(obj({{"t", "codec"}, {"codec", "h264"}, {"encoder", enc.name()}, {"hw", enc.hardware()},
                                  {"gpu", enc.gpu()}, {"w", ew}, {"h", eh}, {"fps", fps}}).dump());
        }
        // The changed part of the screen goes straight into the encoder's picture (no copy of
        // the whole screen, and what didn't change isn't converted again).
        bool resized = false, dirty = false;
        int64_t stamp = 0;
        int gw = 0, gh = 0;
        const int64_t grab_from = now_us();
        const bool gpu_path = enc.gpu() && gpu;
        if (gpu_path) { gpu->want(); gpu->ensure(fw, fh); }
        ID3D11Texture2D* gpu_tex = nullptr;
        int gpu_slot = -1;
        const bool have_picture = gpu_path ? enc.last_surface() != nullptr : enc.has_picture();
        const bool got = g_display.with_frame(*v, gw, gh, resized, refine || key || repeat || !have_picture, dirty, stamp,
            [&](const uint8_t* fb, int w, int h, const int* rect) {
                if (!enc.is_open() || w != fw || h != fh) return false;   // resized meanwhile: next round
                if (!gpu_path) { enc.update(fb, w, h, w * 4, rect); return true; }
                // QEMU's copy of this very frame on the GPU, where it made one.
                const uint64_t frame = g_display.shm_frame();
                if (frame && (gpu_tex = gpu->acquire(frame, gpu_slot)) != nullptr) { cpu_bgra_valid = false; return true; }
                // Else the CPU's frame, what changed of it, into a texture of its own.
                if (!cpu_bgra || cpu_w != w || cpu_h != h) {
                    D3D11_TEXTURE2D_DESC td{};
                    td.Width = static_cast<UINT>(w); td.Height = static_cast<UINT>(h);
                    td.MipLevels = 1; td.ArraySize = 1; td.Format = DXGI_FORMAT_B8G8R8A8_UNORM; td.SampleDesc.Count = 1;
                    td.Usage = D3D11_USAGE_DEFAULT; td.BindFlags = D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_RENDER_TARGET;
                    cpu_bgra.Reset();
                    if (FAILED(gpu->device()->CreateTexture2D(&td, nullptr, &cpu_bgra))) return false;
                    cpu_w = w; cpu_h = h; cpu_bgra_valid = false;
                }
                D3D11_BOX box{0, 0, 0, static_cast<UINT>(w), static_cast<UINT>(h), 1};
                if (cpu_bgra_valid) {
                    if (rect[2] <= rect[0] || rect[3] <= rect[1]) return true;   // nothing changed
                    box = {static_cast<UINT>(rect[0]), static_cast<UINT>(rect[1]), 0,
                           static_cast<UINT>(rect[2]), static_cast<UINT>(rect[3]), 1};
                }
                gpu->context()->UpdateSubresource(cpu_bgra.Get(), 0, &box,
                                                  fb + (static_cast<size_t>(box.top) * w + box.left) * 4, w * 4, 0);
                cpu_bgra_valid = true;
                return true;
            });
        if (resized) {
            const int sw = (gw * sc / 100) & ~1, sh = (gh * sc / 100) & ~1;
            v->ws->send_text(obj({{"t", "size"}, {"w", gw}, {"h", gh}, {"sw", sw}, {"sh", sh}}).dump());
        }
        if (!got) {
            if (key) v->want_key.store(true);
            if (gw != fw || gh != fh) { std::lock_guard<std::mutex> l(v->mu); v->wake = true; }   // a new size: again at once
            continue;
        }
        const int64_t grabbed = now_us();
        next_due = std::max(next_due, start - interval) + interval;
        if (dirty) { last_change = now_ms(); refines = 2; }
        else if (refine && refines > 0) --refines;

        if (key) enc.request_keyframe();
        if (target != kbps) { enc.set_bitrate(target); kbps = target; }

        units.clear();
        bool encoded_ok;
        if (gpu_path) {
            ID3D11Texture2D* surface = enc.next_surface();
            ID3D11Texture2D* from = gpu_tex ? gpu_tex : cpu_bgra.Get();
            encoded_ok = surface && from && conv.convert(from, fw, fh, surface, ew, eh);
            if (gpu_tex) {
                // QEMU may copy into its texture again once our read of it has completed.
                encoded_ok = conv.finish() && encoded_ok;
                gpu->release(gpu_slot);
                ++gpu_used;
            }
            encoded_ok = encoded_ok && enc.encode_surface(surface, start / 1000, units);
        } else {
            encoded_ok = enc.encode_picture(start / 1000, units);
        }
        if (!encoded_ok) {
            if (gpu_path) drop_gpu(10000);   // the CPU's path for a while
            enc.close();                 // reopened (with an IDR frame) for the next frame
            v->want_key.store(true);
            continue;
        }
        const int64_t encoded = now_us();
        for (auto& u : units) {
            std::string msg;
            msg.reserve(u.data.size() + 10);
            msg += static_cast<char>(3);
            msg += static_cast<char>(u.key ? 1 : 0);
            le16(msg, ew); le16(msg, eh);
            le16(msg, static_cast<int>(u.ts_ms & 0xFFFF)); le16(msg, static_cast<int>((u.ts_ms >> 16) & 0xFFFF));
            msg += u.data;
            sent += msg.size();
            if (!v->ws->send_binary(msg)) break;
        }
        const int64_t done = now_us();
        ++frames;
        grab_us += grabbed - grab_from; enc_us += encoded - grabbed; send_us += done - encoded;
        if (dirty) { ++fresh; if (stamp > 0) { lat_us += done - stamp; ++timed; } }
        // Automatic bitrate: a frame that takes over two frame times to leave means the
        // connection can't keep up (frames would queue up: latency). Back off, then creep up.
        if (v->bitrate_kbps.load() == 0) {
            const int64_t last = done / 1000;
            if (done - encoded > 2 * std::max<int64_t>(interval, 16667)) {
                if (++slow >= 3) { ceiling = std::max(1000, kbps * 3 / 4); slow = 0; calm_since = last; }
            } else {
                slow = 0;
                if (ceiling > 0 && last - calm_since > 3000) {
                    ceiling = ceiling * 115 / 100;
                    calm_since = last;
                    if (ceiling >= auto_kbps(ow, oh, fps)) ceiling = 0;
                }
            }
        }
    }
}

void encode_loop(std::shared_ptr<Viewer> v) {
    while (v->ws->open()) {
        if (v->codec.load() == 1) h264_loop(v);
        else jpeg_loop(v);
    }
}
void handle_viewer_message(Viewer& v, const std::string& text) {
    Value m;
    if (!Value::parse(text, m)) return;
    const std::string t = m.get_string("t");
    if (t == "m") {          // pointer: x, y in framebuffer pixels, b = button mask
        if (!v.view_only.load()) g_display.pointer(static_cast<int>(m.get_int("x")), static_cast<int>(m.get_int("y")), static_cast<int>(m.get_int("b")));
    } else if (t == "k") {   // key: ks = keysym, kc = QEMU key code, d = down
        if (!v.view_only.load())
            g_display.key(static_cast<uint32_t>(m.get_int("ks")), static_cast<uint32_t>(m.get_int("kc")), m.get_bool("d"));
    } else if (t == "cfg") {
        if (m.contains("quality")) v.quality = static_cast<int>(std::clamp<long long>(m.get_int("quality"), 10, 100));
        if (m.contains("fps")) {   // 0 = match the Mac's display; up to 120 (h264_loop)
            const int f = static_cast<int>(std::clamp<long long>(m.get_int("fps"), 0, 120));
            if (v.fps.exchange(f) != f) { std::lock_guard<std::mutex> l(v.mu); v.wake = true; v.cv.notify_all(); }
        }
        if (m.contains("lossless")) v.lossless = m.get_bool("lossless");
        if (m.contains("view_only")) v.view_only = m.get_bool("view_only");
        if (m.contains("bitrate_kbps")) v.bitrate_kbps = static_cast<int>(std::clamp<long long>(m.get_int("bitrate_kbps"), 0, 100000));
        if (m.contains("codec")) {
            // The page asks for "h264" only when its browser can decode it.
            const int c = m.get_string("codec") == "h264" ? 1 : 0;
            if (v.codec.exchange(c) != c) { std::lock_guard<std::mutex> l(v.mu); v.resized = true; v.wake = true; v.cv.notify_all(); }
        }
        if (m.contains("scale")) {
            const long long s = m.get_int("scale");
            const int ns = s >= 100 ? 100 : s >= 75 ? 75 : 50;
            if (ns != v.scale.exchange(ns)) { std::lock_guard<std::mutex> l(v.mu); v.resized = true; }
            g_display.refresh();
        }
    } else if (t == "key") {   // H.264 decoder (re)started or lost its place: next frame an IDR
        v.want_key = true;
        { std::lock_guard<std::mutex> l(v.mu); v.wake = true; }
        v.cv.notify_all();
    } else if (t == "refresh") {
        g_display.refresh();
    } else if (t == "clip") {
        const std::string clip = m.get_string("text");
        std::thread([clip] { set_guest_clipboard(clip); }).detach();
    } else if (t == "ping") {
        v.ws->send_text(obj({{"t", "pong"}, {"ts", m["ts"]}}).dump());
    }
}

void serve_viewer(Request& r) {
    if (!same_origin(r)) { respond_error(r.s, 403, "Cross-origin connection refused"); return; }
    if (!websocket_accept(r)) return;
    // A small send buffer: when the connection is slower than the stream, the encoder waits (and
    // sends fewer, newer frames) instead of Windows queueing seconds of video ahead of the viewer.
    int sndbuf = 256 * 1024;
    setsockopt(r.s->socket(), SOL_SOCKET, SO_SNDBUF, reinterpret_cast<const char*>(&sndbuf), sizeof(sndbuf));
    BOOL nodelay = TRUE;
    setsockopt(r.s->socket(), IPPROTO_TCP, TCP_NODELAY, reinterpret_cast<const char*>(&nodelay), sizeof(nodelay));
    auto v = std::make_shared<Viewer>();
    v->ws = std::make_shared<WebSocket>(r.s);
    {
        std::lock_guard<std::mutex> l(g_viewers_mu);
        g_all_viewers.insert(v);
    }
    ++g_viewers;
    v->ws->send_text(obj({{"t", "hello"}, {"version", wsm::kWsmVersion}, {"vm", vm_state()}, {"display", g_display.live()},
                          {"hz", g_guest_hz.load()}}).dump());
    const std::string clip = g_clip.last();
    if (!clip.empty()) v->ws->send_text(obj({{"t", "clip"}, {"text", clip}}).dump());
    g_display.attach(v);
    std::thread encoder(encode_loop, v);
    std::string msg;
    bool binary = false;
    while (v->ws->read(msg, binary)) {
        if (!binary) handle_viewer_message(*v, msg);
    }
    v->ws->close();
    v->cv.notify_all();
    encoder.join();
    g_display.detach(v);
    {
        std::lock_guard<std::mutex> l(g_viewers_mu);
        g_all_viewers.erase(v);
    }
    --g_viewers;
}

// ===================================================================================== files

std::string temp_file(const std::string& tag) {
    return (fs::path(scratch_dir()) / ("remote-" + tag + "-" + new_token().substr(0, 12))).string();
}

void files_list(Request& r) {
    const std::string path = r.param("path").empty() ? "~" : r.param("path");
    std::string dir;
    try { dir = gpath(path); } catch (const std::exception& e) { respond_error(r.s, 400, e.what()); return; }
    GuestOptions o; o.timeout_s = 30;
    const ProcResult p = guest("cd " + dir + " || exit 3\npwd\nls -1A | while IFS= read -r f; do stat -f '%HT\t%z\t%m\t%N' -- \"$f\"; done", o);
    if (p.exit_code != 0) { respond_error(r.s, p.exit_code == 3 ? 404 : 502, trim(p.err).empty() ? "Can't list that folder" : trim(p.err)); return; }
    auto lines = split_lines(p.out);
    Value entries = Value::array();
    std::string cwd = lines.empty() ? "" : trim(lines[0]);
    for (size_t i = 1; i < lines.size(); ++i) {
        std::vector<std::string> f;
        std::string cur;
        for (char c : lines[i]) { if (c == '\t' && f.size() < 3) { f.push_back(cur); cur.clear(); } else cur += c; }
        f.push_back(cur);
        if (f.size() < 4) continue;
        const std::string type = f[0] == "Directory" ? "dir" : f[0] == "Symbolic Link" ? "link" : "file";
        entries.push(obj({{"name", f[3]}, {"type", type}, {"size", std::strtod(f[1].c_str(), nullptr)},
                          {"mtime", std::strtod(f[2].c_str(), nullptr)}}));
    }
    respond_json(r.s, obj({{"ok", true}, {"path", cwd}, {"entries", entries}}));
}

void files_download(Request& r) {
    const std::string path = r.param("path");
    std::string gp;
    try { gp = gpath(path); } catch (const std::exception& e) { respond_error(r.s, 400, e.what()); return; }
    const std::string tmp = temp_file("down");
    HANDLE h = CreateFileA(tmp.c_str(), GENERIC_WRITE, FILE_SHARE_READ, nullptr, CREATE_ALWAYS, FILE_ATTRIBUTE_TEMPORARY, nullptr);
    if (h == INVALID_HANDLE_VALUE) { respond_error(r.s, 500, "Can't make a temporary file"); return; }
    GuestOptions o; o.stdout_file = h; o.timeout_s = 3600;
    const ProcResult p = guest("[ -f " + gp + " ] || exit 3\ncat -- " + gp, o);
    CloseHandle(h);
    if (p.exit_code != 0) {
        DeleteFileA(tmp.c_str());
        respond_error(r.s, p.exit_code == 3 ? 404 : 502, p.exit_code == 3 ? "Not a file" : "Download failed");
        return;
    }
    std::string name = path;
    const size_t slash = name.find_last_of("/\\");
    if (slash != std::string::npos) name = name.substr(slash + 1);
    std::string ascii;
    for (char c : name) ascii += (static_cast<unsigned char>(c) < 0x20 || static_cast<unsigned char>(c) > 0x7E || c == '"' || c == '\\') ? '_' : c;
    std::ifstream f(tmp, std::ios::binary);
    const uint64_t size = fs::file_size(tmp);
    const std::string hdr = head(200, "application/octet-stream", size,
                                 "Content-Disposition: attachment; filename=\"" + ascii + "\"; filename*=UTF-8''" + url_encode(name) + "\r\n");
    send_all(r.s, hdr.data(), hdr.size());
    std::vector<char> buf(1 << 20);
    while (f) {
        f.read(buf.data(), static_cast<std::streamsize>(buf.size()));
        const auto n = f.gcount();
        if (n <= 0 || !send_all(r.s, buf.data(), static_cast<size_t>(n))) break;
    }
    f.close();
    DeleteFileA(tmp.c_str());
}

// Streams the request body into a file in macOS (via a temporary file here, then one ssh
// cat), atomically: a .part file renamed when complete. Answers {ok, path, size, sha256}.
// expect_sha256: refuse (and delete) the upload when the content doesn't match.
void receive_into_guest(Request& r, const std::string& target, const std::string& expect_sha256, const std::string& mode) {
    if (lower(r.header("transfer-encoding")).find("chunked") != std::string::npos) {
        respond_error(r.s, 411, "Send a Content-Length (curl -T file or --data-binary @file)"); return;
    }
    if (lower(r.header("expect")) == "100-continue") {
        static const char kContinue[] = "HTTP/1.1 100 Continue\r\n\r\n";
        send_all(r.s, kContinue, sizeof(kContinue) - 1);
    }
    const std::string tmp = temp_file("up");
    {
        std::ofstream f(tmp, std::ios::binary);
        size_t left = r.content_length;
        const size_t first = std::min(left, r.pending.size());
        f.write(r.pending.data(), static_cast<std::streamsize>(first));
        left -= first;
        std::vector<char> buf(1 << 20);
        while (left > 0) {
            const int k = r.s->recv_some(buf.data(), std::min(left, buf.size()));
            if (k <= 0) { f.close(); DeleteFileA(tmp.c_str()); return; }
            f.write(buf.data(), k);
            left -= static_cast<size_t>(k);
        }
    }
    std::string sha;
    for (char c : expect_sha256) sha += static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
    if (!sha.empty() && (sha.size() != 64 || sha.find_first_not_of("0123456789abcdef") != std::string::npos)) {
        DeleteFileA(tmp.c_str()); respond_error(r.s, 400, "sha256 must be 64 hex digits"); return;
    }
    if (!mode.empty() && (mode.size() > 4 || mode.find_first_not_of("01234567") != std::string::npos)) {
        DeleteFileA(tmp.c_str()); respond_error(r.s, 400, "mode must be octal, e.g. 755"); return;
    }
    const std::string script =
        "f=" + target + "\n"
        "[ -d \"$f\" ] && { echo 'That path is a folder' >&2; exit 4; }\n"
        "mkdir -p \"$(dirname \"$f\")\" || exit 1\n"
        "p=\"$f.wsm-part.$$\"\n"
        "cat > \"$p\" || { rm -f \"$p\"; exit 1; }\n"
        "h=$(shasum -a 256 \"$p\" | cut -c1-64)\n"
        "[ -z " + q(sha) + " ] || [ \"$h\" = " + q(sha) + " ] || { rm -f \"$p\"; echo \"sha256 mismatch: got $h\" >&2; exit 5; }\n" +
        (mode.empty() ? std::string() : "chmod " + mode + " \"$p\"\n") +
        "mv -f \"$p\" \"$f\" || { rm -f \"$p\"; exit 1; }\n"
        "printf '%s\\n%s\\n%s\\n' \"$h\" \"$(stat -f %z \"$f\")\" \"$(cd \"$(dirname \"$f\")\" && pwd -P)/$(basename \"$f\")\"";
    HANDLE h = CreateFileA(tmp.c_str(), GENERIC_READ, FILE_SHARE_READ, nullptr, OPEN_EXISTING, 0, nullptr);
    GuestOptions o; o.stdin_file = h; o.timeout_s = 3600;
    const ProcResult p = guest(script, o);
    CloseHandle(h);
    DeleteFileA(tmp.c_str());
    if (p.exit_code != 0) {
        respond_error(r.s, p.exit_code == 5 ? 422 : p.exit_code == 4 ? 409 : 502, trim(p.err).empty() ? "Upload failed" : trim(p.err));
        return;
    }
    std::istringstream lines(p.out);
    std::string got, size, where;
    std::getline(lines, got); std::getline(lines, size); std::getline(lines, where);
    respond_json(r.s, obj({{"ok", true}, {"path", where}, {"size", static_cast<double>(std::strtoull(size.c_str(), nullptr, 10))},
                           {"sha256", got}}));
}

// The page's upload: dir + name.
void files_upload(Request& r) {
    const std::string dir = r.param("dir").empty() ? "~/Downloads" : r.param("dir");
    const std::string name = r.param("name");
    if (name.empty() || name == "." || name == ".." || name.find('/') != std::string::npos || name.find('\\') != std::string::npos) {
        respond_error(r.s, 400, "Bad file name"); return;
    }
    std::string gd;
    try { gd = gpath(dir); } catch (const std::exception& e) { respond_error(r.s, 400, e.what()); return; }
    receive_into_guest(r, gd + "/" + q(name), r.param("sha256"), r.param("mode"));
}

// For agents and scripts: PUT /api/files?path=~/dir/file[&sha256=...][&mode=755] with the raw
// bytes as the body (curl -T file -H "Authorization: Bearer TOKEN" "https://host:17430/api/files?path=...").
void files_put(Request& r) {
    const std::string path = r.param("path");
    if (path.empty() || path.back() == '/' || path.back() == '\\') { respond_error(r.s, 400, "path (the file to write) is required"); return; }
    std::string gp;
    try { gp = gpath(path); } catch (const std::exception& e) { respond_error(r.s, 400, e.what()); return; }
    receive_into_guest(r, gp, r.param("sha256"), r.param("mode"));
}

void files_action(Request& r, const std::string& action) {
    std::string body;
    Value a;
    if (!read_body(r, body, 1 << 20) || !Value::parse(body, a)) { respond_error(r.s, 400, "Bad request"); return; }
    std::string gp;
    try { gp = gpath(a.get_string("path")); } catch (const std::exception& e) { respond_error(r.s, 400, e.what()); return; }
    std::string script;
    if (action == "mkdir") script = "mkdir -p " + gp;
    else if (action == "trash") script = "[ -e " + gp + " ] || exit 3\nmv -- " + gp + " \"$HOME/.Trash/\"";
    else if (action == "open") script = "open " + gp;
    GuestOptions o; o.timeout_s = 60;
    const ProcResult p = guest(script, o);
    if (p.exit_code != 0) { respond_error(r.s, 502, trim(p.err).empty() ? "Failed" : trim(p.err)); return; }
    respond_json(r.s, obj({{"ok", true}}));
}

// ===================================================================================== MCP over HTTP

// One MCP server for every HTTP client. Request ids are rewritten so that two clients using the
// same id can't receive each other's response.
class McpBridge {
public:
    std::string call(const std::string& body, int& status) {
        init();
        Value msg;
        if (!Value::parse(body, msg) || !msg.is_object()) {
            status = 400;
            return obj({{"jsonrpc", "2.0"}, {"id", Value()}, {"error", obj({{"code", -32700}, {"message", "Parse error"}})}}).dump();
        }
        if (!msg.contains("id") || msg.get_string("method").empty()) {   // notification or response
            server_->handle_line(body);
            status = 202;
            return {};
        }
        const Value original = msg["id"];
        const std::string key = "h" + std::to_string(++counter_);
        auto slot = std::make_shared<Slot>();
        { std::lock_guard<std::mutex> l(mu_); pending_[key] = slot; }
        msg.set("id", key);
        server_->handle_line(msg.dump());
        std::unique_lock<std::mutex> l(slot->mu);
        slot->cv.wait(l, [&] { return slot->done; });
        Value resp = slot->response;
        resp.set("id", original);
        status = 200;
        return resp.dump();
    }
    size_t tool_count() { init(); return server_->tools().size(); }

private:
    struct Slot { std::mutex mu; std::condition_variable cv; bool done = false; Value response; };
    void init() {
        std::call_once(once_, [this] {
            server_ = build_server();
            server_->set_sink([this](const std::string& line) {
                Value v;
                if (!Value::parse(line, v) || !v["id"].is_string()) return;   // notifications (progress): dropped
                std::shared_ptr<Slot> slot;
                {
                    std::lock_guard<std::mutex> l(mu_);
                    auto it = pending_.find(v["id"].str());
                    if (it == pending_.end()) return;
                    slot = it->second;
                    pending_.erase(it);
                }
                std::lock_guard<std::mutex> l(slot->mu);
                slot->response = v;
                slot->done = true;
                slot->cv.notify_all();
            });
            start_keep_awake();
        });
    }
    std::once_flag once_;
    std::unique_ptr<Server> server_;
    std::mutex mu_;
    std::map<std::string, std::shared_ptr<Slot>> pending_;
    std::atomic<uint64_t> counter_{0};
};

McpBridge g_mcp;

void serve_mcp(Request& r) {
    if (r.method == "GET") { respond(r.s, 405, "", "", "Allow: POST\r\n"); return; }   // no server-initiated stream
    if (r.method == "DELETE") { respond(r.s, 200, ""); return; }
    if (r.method != "POST") { respond(r.s, 405, ""); return; }
    std::string body;
    if (!read_body(r, body, 64u << 20)) { respond_error(r.s, 413, "Too large"); return; }
    int status = 200;
    const std::string out = g_mcp.call(body, status);
    if (status == 202) respond(r.s, 202, "", "");
    else respond(r.s, status, out);
}

// ===================================================================================== static files

std::string mime_of(const std::string& name) {
    const std::string ext = lower(fs::path(name).extension().string());
    if (ext == ".html") return "text/html; charset=utf-8";
    if (ext == ".js") return "application/javascript; charset=utf-8";
    if (ext == ".css") return "text/css; charset=utf-8";
    if (ext == ".png") return "image/png";
    if (ext == ".svg") return "image/svg+xml";
    if (ext == ".json") return "application/json";
    return "application/octet-stream";
}

void serve_static(Request& r) {
    std::string name = r.path == "/" ? "index.html" : r.path.substr(1);
    for (char c : name)
        if (!(std::isalnum(static_cast<unsigned char>(c)) || c == '.' || c == '-' || c == '_')) { respond(r.s, 404, "Not found", "text/plain"); return; }
    if (name.find("..") != std::string::npos) { respond(r.s, 404, "Not found", "text/plain"); return; }
    std::ifstream f(fs::path(g_web) / name, std::ios::binary);
    if (!f) { respond(r.s, 404, "Not found", "text/plain"); return; }
    std::stringstream ss;
    ss << f.rdbuf();
    respond(r.s, 200, ss.str(), mime_of(name),
            "Content-Security-Policy: default-src 'self'; img-src 'self' data: blob:; media-src 'self' blob:; style-src 'self' 'unsafe-inline'; connect-src 'self' ws: wss:\r\n");
}

// ===================================================================================== info

// IPv4 addresses of every connected adapter (Wi-Fi, Ethernet, VPNs such as OpenVPN/Tailscale),
// except loopback and link-local. The hostname lookup this replaced missed VPN adapters.
std::vector<std::string> lan_addresses() {
    std::vector<std::string> out;
    ULONG size = 16 * 1024;
    std::vector<unsigned char> buf;
    ULONG rc = ERROR_BUFFER_OVERFLOW;
    for (int i = 0; i < 3 && rc == ERROR_BUFFER_OVERFLOW; ++i) {
        buf.resize(size);
        rc = GetAdaptersAddresses(AF_INET, GAA_FLAG_SKIP_ANYCAST | GAA_FLAG_SKIP_MULTICAST | GAA_FLAG_SKIP_DNS_SERVER,
                                  nullptr, reinterpret_cast<IP_ADAPTER_ADDRESSES*>(buf.data()), &size);
    }
    if (rc != NO_ERROR) return out;
    for (auto* a = reinterpret_cast<IP_ADAPTER_ADDRESSES*>(buf.data()); a; a = a->Next) {
        if (a->OperStatus != IfOperStatusUp || a->IfType == IF_TYPE_SOFTWARE_LOOPBACK) continue;
        for (auto* u = a->FirstUnicastAddress; u; u = u->Next) {
            char ip[64] = {};
            inet_ntop(AF_INET, &reinterpret_cast<sockaddr_in*>(u->Address.lpSockaddr)->sin_addr, ip, sizeof(ip));
            const std::string s = ip;
            if (s.empty() || s.rfind("127.", 0) == 0 || s.rfind("169.254.", 0) == 0) continue;
            if (std::find(out.begin(), out.end(), s) == out.end()) out.push_back(s);
        }
    }
    return out;
}

// This PC first, then the network addresses. "https": the same addresses (one port serves
// both), when HTTPS is on (else an empty list).
Value urls(const std::string& scheme = "http") {
    Value list = Value::array();
    if (scheme == "https" && !g_tls.enabled()) return list;
    const std::string port = std::to_string(g_port);
    if (g_bind == "0.0.0.0") {
        list.push(scheme + "://127.0.0.1:" + port + "/");
        for (const auto& ip : lan_addresses()) list.push(scheme + "://" + ip + ":" + port + "/");
    } else {
        list.push(scheme + "://" + g_bind + ":" + port + "/");
    }
    return list;
}

bool g_register = true;  // false (--no-state): a second server for testing, unknown to wsmd

void write_state() {
    if (!g_register) return;
    const Value s = obj({{"pid", static_cast<double>(GetCurrentProcessId())}, {"bind", g_bind}, {"port", g_port},
                         {"clients", g_viewers.load()}, {"urls", urls()}, {"tls", g_tls.enabled()},
                         {"https_urls", urls("https")}, {"version", wsm::kWsmVersion}});
    const std::string path = state_path(g_root);
    const std::string tmp = path + ".tmp";
    { std::ofstream f(tmp, std::ios::binary | std::ios::trunc); f << s.dump(); }
    MoveFileExA(tmp.c_str(), path.c_str(), MOVEFILE_REPLACE_EXISTING);
}

void serve_info(Request& r) {
    const auto st = wsm::daemon::get("/api/vm/status", 3000);
    Value vm;
    if (st.status != 200 || !Value::parse(st.body, vm)) vm = obj({{"state", "unknown"}});
    int w = 0, h = 0;
    g_display.size(w, h);
    const double up = std::chrono::duration<double>(std::chrono::steady_clock::now() - g_started).count();
    respond_json(r.s, obj({{"ok", true}, {"version", wsm::kWsmVersion}, {"vm", vm}, {"viewers", g_viewers.load()},
                           {"display", obj({{"live", g_display.live()}, {"width", w}, {"height", h}})},
                           {"urls", urls()}, {"https_urls", urls("https")}, {"tls", g_tls.enabled()}, {"uptime_s", up}}));
}

// The CA certificate is public (it only lets a device check this PC's HTTPS certificate):
// served without the token, over http too, so a device can install it before using https.
bool serve_ca(Request& r) {
    const std::string& p = r.path;
    if (p != "/wsm-ca.crt" && p != "/wsm-ca.pem" && p != "/wsm-ca.mobileconfig") return false;
    const std::string der = g_tls.ca_der();
    if (der.empty()) { respond(r.s, 404, "HTTPS is off on this PC", "text/plain; charset=utf-8"); return true; }
    if (p == "/wsm-ca.crt")
        respond(r.s, 200, der, "application/x-x509-ca-cert", "Content-Disposition: attachment; filename=\"wsm-ca.crt\"\r\n");
    else if (p == "/wsm-ca.pem")
        respond(r.s, 200, tls::pem(der), "application/x-pem-file", "Content-Disposition: attachment; filename=\"wsm-ca.pem\"\r\n");
    else
        respond(r.s, 200, tls::mobileconfig(der, g_tls.ca_name()), "application/x-apple-aspen-config",
                "Content-Disposition: attachment; filename=\"wsm-ca.mobileconfig\"\r\n");
    return true;
}

// ===================================================================================== routing

void handle(Conn* s, const std::string& peer) {
    Request r;
    r.s = s;
    r.peer = peer;
    if (!read_request(s, r)) return;
    ++g_requests;
    const std::string& p = r.path;

    // Public: the CA certificate, whether HTTPS is on, the page itself and signing in.
    if (r.method == "GET" && serve_ca(r)) return;
    if (p == "/api/tls" && r.method == "GET") {
        respond_json(s, obj({{"ok", true}, {"enabled", g_tls.enabled()}, {"secure", s->secure()}, {"ca", g_tls.ca_name()}}));
        return;
    }
    if (r.method == "GET" && p.rfind("/api/", 0) != 0 && p != "/ws" && p != "/mcp") { serve_static(r); return; }
    if (p == "/api/login" && r.method == "POST") {
        std::string body; Value a;
        if (!read_body(r, body, 4096) || !Value::parse(body, a)) { respond_error(s, 400, "Bad request"); return; }
        if (!same_token(a.get_string("token"), g_token)) { Sleep(500); respond_error(s, 401, "Wrong token"); return; }
        respond(s, 200, obj({{"ok", true}}).dump(), "application/json; charset=utf-8",
                "Set-Cookie: wsm_remote=" + g_token + "; Path=/; HttpOnly; SameSite=Strict; Max-Age=2592000" +
                    (s->secure() ? "; Secure" : "") + "\r\n");
        return;
    }
    if (p == "/api/logout" && r.method == "POST") {
        respond(s, 200, obj({{"ok", true}}).dump(), "application/json; charset=utf-8",
                "Set-Cookie: wsm_remote=; Path=/; HttpOnly; SameSite=Strict; Max-Age=0" + std::string(s->secure() ? "; Secure" : "") + "\r\n");
        return;
    }
    if (!authorized(r)) {
        if (p == "/mcp") respond(s, 401, obj({{"error", "unauthorized"}}).dump(), "application/json", "WWW-Authenticate: Bearer\r\n");
        else respond_error(s, 401, "Sign in with the access token");
        return;
    }
    // Requests that change something must come from our own page (or a non-browser client).
    if (r.method != "GET" && !same_origin(r)) { respond_error(s, 403, "Cross-origin request refused"); return; }

    try {
        if (p == "/ws") serve_viewer(r);
        else if (p == "/mcp") serve_mcp(r);
        else if (p == "/api/session" && r.method == "GET") respond_json(s, obj({{"ok", true}}));
        else if (p == "/api/token" && r.method == "GET") respond_json(s, obj({{"ok", true}, {"token", g_token}}));
        else if (p == "/api/info" && r.method == "GET") serve_info(r);
        else if ((p == "/api/vm/start" || p == "/api/vm/stop" || p == "/api/vm/sleep") && r.method == "POST") {
            const auto resp = wsm::daemon::post(p, "{}", 120000);
            respond(s, resp.status ? resp.status : 502, resp.body.empty() ? obj({{"ok", resp.status == 200}}).dump() : resp.body);
        } else if (p == "/api/clipboard" && r.method == "GET") {
            GuestOptions o; o.timeout_s = 20;
            const ProcResult pr = guest("export LANG=en_US.UTF-8; pbpaste", o);
            if (pr.exit_code != 0) respond_error(s, 502, "Can't read the Mac's clipboard");
            else respond_json(s, obj({{"ok", true}, {"text", pr.out}}));
        } else if (p == "/api/clipboard" && r.method == "POST") {
            std::string body; Value a;
            if (!read_body(r, body, 8u << 20) || !Value::parse(body, a)) { respond_error(s, 400, "Bad request"); return; }
            if (set_guest_clipboard(a.get_string("text"))) respond_json(s, obj({{"ok", true}}));
            else respond_error(s, 502, "Can't set the Mac's clipboard");
        } else if (p.rfind("/api/mcp/jobs", 0) == 0 && (r.method == "GET" || r.method == "POST")) {
            // The Jobs tab: wsmd reads them over its persistent ssh session (fast, never wakes macOS).
            std::string body;
            if (r.method == "POST" && !read_body(r, body, 64 * 1024)) { respond_error(s, 400, "Bad request"); return; }
            const auto resp = wsm::daemon::request(r.method, r.query.empty() ? p : p + "?" + r.query, body, 45000);
            if (!resp.reached) respond_error(s, 502, "The WSM service didn't answer");
            else respond(s, resp.status ? resp.status : 502, resp.body);
        } else if (p == "/api/files" && r.method == "GET") files_list(r);
        else if (p == "/api/files/download" && r.method == "GET") files_download(r);
        else if (p == "/api/files/upload" && r.method == "POST") files_upload(r);
        else if ((p == "/api/files" || p == "/api/files/upload") && r.method == "PUT") files_put(r);
        else if (p == "/api/files/mkdir" && r.method == "POST") files_action(r, "mkdir");
        else if (p == "/api/files/trash" && r.method == "POST") files_action(r, "trash");
        else if (p == "/api/files/open" && r.method == "POST") files_action(r, "open");
        else if (p == "/api/desktop" && r.method == "POST") {
            // The Dock: WSM keeps it out of the way (app windows only); a remote desktop may want it.
            std::string body; Value a;
            if (!read_body(r, body, 4096) || !Value::parse(body, a)) { respond_error(s, 400, "Bad request"); return; }
            const bool dock = a.get_bool("dock");
            GuestOptions o; o.timeout_s = 20;
            guest(std::string("defaults write com.apple.dock autohide-delay -float ") + (dock ? "0" : "86400") + "; killall Dock", o);
            respond_json(s, obj({{"ok", true}}));
        } else if (p == "/api/shutdown" && r.method == "POST") {
            if (!from_this_pc(r)) { respond_error(s, 403, "Only from this PC"); return; }
            respond_json(s, obj({{"ok", true}}));
            s->finish();
            if (g_register) DeleteFileA(state_path(g_root).c_str());
            ExitProcess(0);
        } else respond_error(s, 404, "No such endpoint");
    } catch (const std::exception& e) {
        respond_error(s, 500, e.what());
    }
}

void housekeeping() {
    std::string last_err;
    for (;;) {
        // A new network address (Wi-Fi changed, a VPN came up) or a certificate near its end: a
        // new server certificate, before the URLs that use it are published.
        if (g_tls.enabled()) {
            std::string err;
            g_tls.refresh(lan_addresses(), err);
            if (!err.empty() && err != last_err) std::cerr << "wsm remote: can't renew the HTTPS certificate: " << err << "\n";
            last_err = err;
        }
        write_state();
        const bool watching = g_viewers.load() > 0 && vm_state() == "ready";
        g_clip.set_wanted(watching);
        Sleep(3000);
    }
}

BOOL WINAPI on_console(DWORD) {
    if (g_register) DeleteFileA(state_path(g_root).c_str());
    return FALSE;
}

} // namespace

int run(int argc, char** argv) {
    std::string token_override;
    for (int i = 2; i < argc; ++i) {
        const std::string a = argv[i];
        auto value = [&](const std::string& name) -> std::string {
            if (a.rfind(name + "=", 0) == 0) return a.substr(name.size() + 1);
            if (a == name && i + 1 < argc) return argv[++i];
            return {};
        };
        std::string v;
        if (!(v = value("--bind")).empty()) g_bind = v;
        else if (!(v = value("--port")).empty()) g_port = std::atoi(v.c_str());
        else if (!(v = value("--token")).empty()) token_override = v;
        else if (!(v = value("--web")).empty()) g_web = v;
        else if (a == "--lan") g_bind = "0.0.0.0";
        else if (a == "--no-state") g_register = false;
        else if (a == "--no-tls") g_tls_wanted = false;
        else if (a == "--help" || a == "-h") {
            std::cerr << "wsm remote [--port N] [--lan | --bind ADDR] [--token T] [--web DIR] [--no-state] [--no-tls]\n"
                         "Serves the macOS desktop (keyboard, mouse, clipboard, files) to a browser, and the MCP\n"
                         "server over HTTP at /mcp. Default: http://127.0.0.1:" << kDefaultPort << "/ (this PC only);\n"
                         "--lan listens on every network interface. The port speaks both http:// and https://\n"
                         "(a certificate from WSM's own CA, /wsm-ca.crt); --no-tls: http only. See docs/REMOTE.md.\n";
            return 0;
        } else { std::cerr << "wsm remote: unknown option " << a << "\n"; return 2; }
    }
    if (g_port <= 0 || g_port > 65535) { std::cerr << "wsm remote: bad port\n"; return 2; }

    g_root = wsm_root();
    g_token = token_override.empty() ? load_or_create_token(g_root) : token_override;
    if (g_web.empty()) {
        std::vector<fs::path> candidates = {fs::path(g_root) / "remote", fs::path(g_root) / "src" / "wsm-remote"};
        wchar_t exe[MAX_PATH] = {};
        GetModuleFileNameW(nullptr, exe, MAX_PATH);
        for (fs::path d = fs::path(exe).parent_path(); !d.empty() && d != d.parent_path(); d = d.parent_path())
            candidates.push_back(d / "src" / "wsm-remote");
        for (const auto& c : candidates)
            if (fs::exists(c / "index.html")) { g_web = c.string(); break; }
    }
    if (g_web.empty()) { std::cerr << "wsm remote: the web page (remote\\index.html) is missing. Reinstall WSM.\n"; return 1; }

    WSADATA wsa{};
    WSAStartup(MAKEWORD(2, 2), &wsa);
    SOCKET ls = WSASocketW(AF_INET, SOCK_STREAM, IPPROTO_TCP, nullptr, 0, WSA_FLAG_OVERLAPPED | WSA_FLAG_NO_HANDLE_INHERIT);
    BOOL excl = TRUE;
    setsockopt(ls, SOL_SOCKET, SO_EXCLUSIVEADDRUSE, reinterpret_cast<const char*>(&excl), sizeof(excl));
    sockaddr_in addr{};
    addr.sin_family = AF_INET;
    addr.sin_port = htons(static_cast<u_short>(g_port));
    if (inet_pton(AF_INET, g_bind.c_str(), &addr.sin_addr) != 1) { std::cerr << "wsm remote: bad address " << g_bind << "\n"; return 2; }
    if (bind(ls, reinterpret_cast<sockaddr*>(&addr), sizeof(addr)) != 0 || listen(ls, 64) != 0) {
        std::cerr << "wsm remote: can't listen on " << g_bind << ":" << g_port << " (in use?)\n";
        return 1;
    }

    if (g_tls_wanted) {
        std::string err;
        if (!g_tls.init(g_root, lan_addresses(), err)) std::cerr << "wsm remote: HTTPS is off (" << err << "); serving http only\n";
    }

    g_clip.on_change = [](const std::string& text) { broadcast(obj({{"t", "clip"}, {"text", text}}).dump()); };
    g_clip.on_rate = set_guest_hz;
    // Frame pacing (Sleep, timed waits) to the millisecond, not Windows' default 15.6 ms tick.
    timeBeginPeriod(1);
    SetConsoleCtrlHandler(on_console, TRUE);
    write_state();
    std::thread(housekeeping).detach();

    std::cerr << "wsm remote " << wsm::kWsmVersion << " (WSM root " << g_root << ")\n";
    const Value secure_urls = urls("https"), plain_urls = urls();   // (items() of a temporary would dangle)
    for (const auto& u : secure_urls.items()) std::cerr << "  " << u.str() << "#token=" << g_token << "\n";
    for (const auto& u : plain_urls.items()) std::cerr << "  " << u.str() << "#token=" << g_token << "\n";
    std::cerr << "  MCP: " << urls().at(0).str() << "mcp  (Authorization: Bearer <token>)\n";
    if (g_tls.enabled())
        std::cerr << "  HTTPS: " << g_tls.ca_name() << ", for " << tls::describe(g_tls.names())
                  << ". Devices trust it after installing /wsm-ca.crt.\n";
    if (g_bind != "127.0.0.1") std::cerr << "  Plain http:// is not encrypted: use https://, or http:// only on a network you trust.\n";

    for (;;) {
        sockaddr_storage peer{};
        int plen = sizeof(peer);
        SOCKET c = accept(ls, reinterpret_cast<sockaddr*>(&peer), &plen);
        if (c == INVALID_SOCKET) continue;
        BOOL nd = TRUE;
        setsockopt(c, IPPROTO_TCP, TCP_NODELAY, reinterpret_cast<const char*>(&nd), sizeof(nd));
        char ip[64] = {};
        if (peer.ss_family == AF_INET) inet_ntop(AF_INET, &reinterpret_cast<sockaddr_in*>(&peer)->sin_addr, ip, sizeof(ip));
        std::thread([c, who = std::string(ip)] {
            // http:// and https:// on the same port: a TLS connection starts with a handshake
            // record (0x16), an HTTP request with a letter. Idle connections (browsers open
            // spares) give up after 20 s of silence before that.
            DWORD wait = 20000;
            setsockopt(c, SOL_SOCKET, SO_RCVTIMEO, reinterpret_cast<const char*>(&wait), sizeof(wait));
            Conn conn(c);
            uint8_t first = 0;
            bool ok = recv(c, reinterpret_cast<char*>(&first), 1, MSG_PEEK) == 1;
            if (ok && tls::looks_like_tls(first)) {
                // A failed handshake is mostly a browser that doesn't trust the certificate
                // (yet) hanging up: not worth a log line.
                std::string err;
                ok = g_tls.enabled() && conn.accept_tls(g_tls, err);
            }
            wait = 0;
            setsockopt(c, SOL_SOCKET, SO_RCVTIMEO, reinterpret_cast<const char*>(&wait), sizeof(wait));
            if (ok) handle(&conn, who);
            conn.finish();
            closesocket(c);
        }).detach();
    }
}

} // namespace wsm::remote

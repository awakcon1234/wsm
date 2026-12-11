#include "wsm/frame_shm.hpp"

#include <windows.h>

#include <algorithm>
#include <atomic>
#include <cctype>
#include <cstring>
#include <thread>

namespace wsm::frame_shm {

static_assert(sizeof(WsmFrameShmRect) == 16);
static_assert(sizeof(WsmFrameShmReader) == 16);
static_assert(sizeof(WsmFrameShmFrame) == WSM_FRAME_SHM_FRAME_SIZE);
static_assert(sizeof(WsmFrameShmHeader) == WSM_FRAME_SHM_HEADER_SIZE);
static_assert(offsetof(WsmFrameShmHeader, seq) == WSM_FRAME_SHM_OFFSET_SEQ);
static_assert(offsetof(WsmFrameShmHeader, heartbeat_ms) == WSM_FRAME_SHM_OFFSET_HEARTBEAT);
static_assert(offsetof(WsmFrameShmHeader, readers) == WSM_FRAME_SHM_OFFSET_READERS);
static_assert(offsetof(WsmFrameShmHeader, frames) == WSM_FRAME_SHM_OFFSET_FRAMES);
static_assert(offsetof(WsmFrameShmHeader, gpu) == WSM_FRAME_SHM_OFFSET_GPU);
static_assert(sizeof(WsmFrameShmGpu) == WSM_FRAME_SHM_GPU_SIZE);
static_assert(WSM_FRAME_SHM_HEADER_SIZE <= WSM_FRAME_SHM_PIXELS_OFFSET);

namespace {

// The mapping's fields that change, read and written whole, as QEMU's side does (qatomic).
template <class T> T load(const T& v, std::memory_order o = std::memory_order_relaxed) {
    return std::atomic_ref<T>(const_cast<T&>(v)).load(o);
}
template <class T> void store(T& v, T x) { std::atomic_ref<T>(v).store(x, std::memory_order_relaxed); }

int64_t area(const Rect& r) { return static_cast<int64_t>(r.w) * r.h; }
Rect bound(const Rect& a, const Rect& b) {
    const int x0 = std::min(a.x, b.x), y0 = std::min(a.y, b.y);
    const int x1 = std::max(a.x + a.w, b.x + b.w), y1 = std::max(a.y + a.h, b.y + b.h);
    return {x0, y0, x1 - x0, y1 - y0};
}

} // namespace

std::string base_name(const std::string& vm) {
    std::string b = "wsm-frame-";
    for (char c : vm) b += (std::isalnum(static_cast<unsigned char>(c)) || c == '.' || c == '_' || c == '-') ? c : '_';
    return b.substr(0, 64);
}

void merge_rects(std::vector<Rect>& rects, size_t max_rects) {
    rects.erase(std::remove_if(rects.begin(), rects.end(), [](const Rect& r) { return r.w <= 0 || r.h <= 0; }), rects.end());
    if (rects.size() <= 1) return;
    // Same rows, overlapping or touching columns: one. QEMU's rectangles are bands of whole rows,
    // so a frame's and the frames after it often share their rows.
    std::sort(rects.begin(), rects.end(), [](const Rect& a, const Rect& b) {
        return a.y != b.y ? a.y < b.y : a.h != b.h ? a.h < b.h : a.x < b.x;
    });
    std::vector<Rect> out;
    out.reserve(rects.size());
    for (const Rect& r : rects) {
        if (!out.empty()) {
            Rect& l = out.back();
            if (l.y == r.y && l.h == r.h && r.x <= l.x + l.w) { l = bound(l, r); continue; }
        }
        out.push_back(r);
    }
    // Same columns, touching or overlapping rows: one.
    std::sort(out.begin(), out.end(), [](const Rect& a, const Rect& b) {
        return a.x != b.x ? a.x < b.x : a.w != b.w ? a.w < b.w : a.y < b.y;
    });
    rects.clear();
    for (const Rect& r : out) {
        if (!rects.empty()) {
            Rect& l = rects.back();
            if (l.x == r.x && l.w == r.w && r.y <= l.y + l.h) { l = bound(l, r); continue; }
        }
        rects.push_back(r);
    }
    // One inside another: gone.
    if (rects.size() <= 64) {
        for (size_t i = 0; i < rects.size(); ++i)
            for (size_t j = 0; j < rects.size(); ++j) {
                if (i == j || rects[j].w == 0) continue;
                const Rect& a = rects[i]; const Rect& b = rects[j];
                if (a.w && b.x <= a.x && b.y <= a.y && a.x + a.w <= b.x + b.w && a.y + a.h <= b.y + b.h) { rects[i].w = 0; break; }
            }
        rects.erase(std::remove_if(rects.begin(), rects.end(), [](const Rect& r) { return r.w == 0; }), rects.end());
    }
    if (rects.size() <= max_rects) return;
    // Still too many: neighbours top to bottom, the cheapest pair first.
    std::sort(rects.begin(), rects.end(), [](const Rect& a, const Rect& b) { return a.y != b.y ? a.y < b.y : a.x < b.x; });
    while (rects.size() > std::max<size_t>(max_rects, 1)) {
        size_t best = 0;
        int64_t best_cost = INT64_MAX;
        for (size_t i = 0; i + 1 < rects.size(); ++i) {
            const int64_t cost = area(bound(rects[i], rects[i + 1])) - area(rects[i]) - area(rects[i + 1]);
            if (cost < best_cost) { best_cost = cost; best = i; }
        }
        rects[best] = bound(rects[best], rects[best + 1]);
        rects.erase(rects.begin() + static_cast<ptrdiff_t>(best) + 1);
    }
}

Take take(const WsmFrameShmHeader* header, const uint8_t* pixels, uint64_t pixels_room, ReaderState& st,
          std::vector<uint8_t>& dst, std::vector<Rect>& changed, int max_tries) {
    const WsmFrameShmHeader& h = *header;
    changed.clear();
    const uint32_t pid = load(h.writer_pid);
    const uint64_t start = load(h.writer_start);
    if (pid != st.writer_pid || start != st.writer_start) {
        st.last = 0; st.w = st.h = 0;
        st.writer_pid = pid; st.writer_start = start;
    }
    for (int tries = 0, waits = 0; tries < max_tries;) {
        const uint64_t s1 = load(h.seq, std::memory_order_acquire);
        if (s1 & 1) {
            // A frame is being written: a few microseconds for what changed, a millisecond or two
            // for a whole one.
            if (++waits > 2000) return Take::Busy;
            std::this_thread::yield();
            continue;
        }
        const uint64_t n = s1 / 2;
        if (n == st.last) return Take::None;
        const uint32_t w = load(h.width), hh = load(h.height), stride = load(h.stride), format = load(h.format);
        auto same = [&] {
            std::atomic_thread_fence(std::memory_order_acquire);
            return load(h.seq) == s1;
        };
        if (w == 0 || hh == 0) {
            if (!same()) { ++tries; continue; }
            st.last = n; st.w = st.h = 0;
            return Take::NoFrame;
        }
        if (w > WSM_FRAME_SHM_MAX_WIDTH || hh > WSM_FRAME_SHM_MAX_HEIGHT || stride < w * 4 ||
            format != WSM_FRAME_SHM_FORMAT_BGRX8888 || static_cast<uint64_t>(stride) * hh > pixels_room) {
            ++tries;   // torn, or not a frame of ours: the next try tells
            continue;
        }
        if (w != st.w || hh != st.h) {
            // A new size: whole, until a take of it succeeds.
            st.w = w; st.h = hh; st.last = 0;
        }
        const size_t bytes = static_cast<size_t>(w) * hh * 4;
        if (dst.size() != bytes) { dst.assign(bytes, 0); st.last = 0; }
        std::vector<Rect>& rects = st.scratch;
        rects.clear();
        bool whole = st.last == 0 || n - st.last > WSM_FRAME_SHM_HISTORY;
        for (uint64_t k = st.last + 1; !whole && k <= n; ++k) {
            const WsmFrameShmFrame& f = h.frames[k % WSM_FRAME_SHM_HISTORY];
            const uint32_t count = load(f.rect_count);
            if (load(f.seq) != k * 2 || (load(f.flags) & WSM_FRAME_SHM_FRAME_WHOLE) || count > WSM_FRAME_SHM_MAX_RECTS) {
                whole = true;
                break;
            }
            for (uint32_t i = 0; i < count; ++i) {
                const WsmFrameShmRect r = f.rects[i];
                // Clipped: a record torn by a write is thrown away at the seq check, but its
                // numbers must not take the copy outside either buffer meanwhile.
                const uint32_t x0 = std::min(r.x, w), y0 = std::min(r.y, hh);
                const uint32_t x1 = std::min(x0 + std::min(r.w, w), w), y1 = std::min(y0 + std::min(r.h, hh), hh);
                if (x1 > x0 && y1 > y0)
                    rects.push_back({static_cast<int>(x0), static_cast<int>(y0), static_cast<int>(x1 - x0), static_cast<int>(y1 - y0)});
            }
        }
        if (whole) {
            rects.assign(1, Rect{0, 0, static_cast<int>(w), static_cast<int>(hh)});
        } else {
            merge_rects(rects, 32);
        }
        const size_t dst_stride = static_cast<size_t>(w) * 4;
        if (whole && stride == dst_stride) {
            std::memcpy(dst.data(), pixels, bytes);
        } else {
            for (const Rect& r : rects)
                for (int y = r.y; y < r.y + r.h; ++y)
                    std::memcpy(&dst[y * dst_stride + static_cast<size_t>(r.x) * 4],
                                pixels + static_cast<size_t>(y) * stride + static_cast<size_t>(r.x) * 4,
                                static_cast<size_t>(r.w) * 4);
        }
        if (!same()) { ++tries; continue; }   // a write overlapped the copy: again, with what it changed
        st.last = n;
        changed = rects;
        return Take::Frame;
    }
    return Take::Busy;
}

// ------------------------------------------------------------------------------------------ Reader

namespace {

std::wstring widen(const std::string& s) { return std::wstring(s.begin(), s.end()); }

bool process_runs(HANDLE process) { return process && WaitForSingleObject(process, 0) == WAIT_TIMEOUT; }

bool pid_runs(uint32_t pid) {
    if (pid == 0) return false;
    HANDLE p = OpenProcess(SYNCHRONIZE, FALSE, pid);
    if (!p) return GetLastError() == ERROR_ACCESS_DENIED;   // there, but not ours to open
    const bool runs = process_runs(p);
    CloseHandle(p);
    return runs;
}

} // namespace

Reader::Reader(std::string base, uint32_t display) : base_(std::move(base)), display_(display) {}
Reader::~Reader() { close(); }

bool Reader::open() {
    close();
    const std::string name = "Local\\" + base_ + (display_ ? "-d" + std::to_string(display_) : std::string());
    mapping_ = OpenFileMappingW(FILE_MAP_READ | FILE_MAP_WRITE, FALSE, widen(name).c_str());
    if (!mapping_) return false;
    header_ = static_cast<WsmFrameShmHeader*>(MapViewOfFile(mapping_, FILE_MAP_READ | FILE_MAP_WRITE, 0, 0, 0));
    MEMORY_BASIC_INFORMATION mi{};
    if (!header_ || !VirtualQuery(header_, &mi, sizeof(mi)) || mi.RegionSize < WSM_FRAME_SHM_SIZE) { close(); return false; }
    if (load(header_->magic) != WSM_FRAME_SHM_MAGIC || load(header_->version) < 1 ||
        // A version 1 QEMU's header ends before the GPU frames' part, which this reader does not use.
        load(header_->header_size) < WSM_FRAME_SHM_HEADER_SIZE_V1 || load(header_->pixels_offset) != WSM_FRAME_SHM_PIXELS_OFFSET) {
        close();
        return false;
    }
    // A slot: a free one, else one whose reader has gone.
    const uint32_t me = GetCurrentProcessId();
    for (int pass = 0; pass < 2 && slot_ < 0; ++pass) {
        for (uint32_t i = 0; i < WSM_FRAME_SHM_READERS && slot_ < 0; ++i) {
            auto* pid = reinterpret_cast<volatile LONG*>(&header_->readers[i].pid);
            const LONG was = *pid;
            if (pass == 0 ? was != 0 : (was == 0 || pid_runs(static_cast<uint32_t>(was)))) continue;
            if (InterlockedCompareExchange(pid, static_cast<LONG>(me), was) == was) slot_ = static_cast<int>(i);
        }
    }
    if (slot_ < 0) { close(); return false; }
    event_ = OpenEventW(SYNCHRONIZE | EVENT_MODIFY_STATE, FALSE, widen(name + "-ev" + std::to_string(slot_)).c_str());
    wake_ = OpenEventW(EVENT_MODIFY_STATE, FALSE, widen(name + "-wake").c_str());
    if (!event_) { close(); return false; }
    ResetEvent(event_);   // a frame for the slot's last reader
    st_ = ReaderState{};
    wanted_ms_ = 0;
    return true;
}

void Reader::close() {
    if (header_ && slot_ >= 0) {
        auto* pid = reinterpret_cast<volatile LONG*>(&header_->readers[slot_].pid);
        InterlockedCompareExchange(pid, 0, static_cast<LONG>(GetCurrentProcessId()));
    }
    slot_ = -1;
    if (header_) UnmapViewOfFile(header_);
    header_ = nullptr;
    for (void** h : {&mapping_, &event_, &wake_, &writer_}) {
        if (*h) CloseHandle(static_cast<HANDLE>(*h));
        *h = nullptr;
    }
    writer_pid_ = 0;
}

bool Reader::alive() {
    if (!header_) return false;
    if (load(header_->magic) != WSM_FRAME_SHM_MAGIC) return false;
    const uint64_t now = GetTickCount64(), beat = load(header_->heartbeat_ms);
    if (beat == 0 || (now > beat && now - beat > WSM_FRAME_SHM_STALE_MS)) return false;
    const uint32_t pid = load(header_->writer_pid);
    if (pid != writer_pid_) {
        if (writer_) CloseHandle(static_cast<HANDLE>(writer_));
        writer_ = OpenProcess(SYNCHRONIZE, FALSE, pid);
        writer_pid_ = pid;
    }
    return !writer_ || process_runs(static_cast<HANDLE>(writer_));
}

void Reader::want() {
    if (!header_ || slot_ < 0) return;
    const uint64_t now = GetTickCount64();
    store(header_->readers[slot_].active_ms, now);
    // QEMU had taken this reader for gone: its next refresh is now, not in up to a second.
    if (wake_ && (wanted_ms_ == 0 || now - wanted_ms_ >= WSM_FRAME_SHM_ACTIVE_MS)) SetEvent(static_cast<HANDLE>(wake_));
    wanted_ms_ = now;
}

bool Reader::wait(unsigned ms) {
    return event_ && WaitForSingleObject(static_cast<HANDLE>(event_), ms) == WAIT_OBJECT_0;
}

Take Reader::take(std::vector<uint8_t>& dst, int& w, int& h, std::vector<Rect>& changed) {
    if (!header_) return Take::NoFrame;
    const uint8_t* pixels = reinterpret_cast<const uint8_t*>(header_) + WSM_FRAME_SHM_PIXELS_OFFSET;
    const Take t = frame_shm::take(header_, pixels, WSM_FRAME_SHM_SIZE - WSM_FRAME_SHM_PIXELS_OFFSET, st_, dst, changed);
    w = static_cast<int>(st_.w);
    h = static_cast<int>(st_.h);
    return t;
}

} // namespace wsm::frame_shm

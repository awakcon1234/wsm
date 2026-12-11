// The guest's frames in shared memory (frame_shm.cpp): the layout QEMU writes (wsm-frame-shm.h,
// QEMU's hw/display/wsm-frame-shm.h), the reader against a writer of the protocol on another
// thread (never a torn frame), the merging of rectangles, and the Windows objects: a mapping and
// events made as QEMU makes them, a reader taking frames through its slot's event, a writer gone.
#include "wsm/frame_shm.hpp"

#include <windows.h>

#include <atomic>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <iostream>
#include <random>
#include <string>
#include <thread>
#include <vector>

using namespace wsm::frame_shm;

static int failures = 0;
#define CHECK(c) do { if (!(c)) { std::cerr << "FAILED " << __LINE__ << ": " #c "\n"; ++failures; } } while (0)

// ------------------------------------------------------------------------------------ the writer
// QEMU's writer (hw/display/reims-frame-shm.h) in C++, for the reader to read.

template <class T> void put(T& v, T x) { std::atomic_ref<T>(v).store(x, std::memory_order_release); }

void writer_init(WsmFrameShmHeader* h, uint32_t pid, uint64_t start) {
    put(h->magic, 0u);
    const uint64_t seq = (std::atomic_ref<uint64_t>(h->seq).load() + 2) & ~uint64_t{1};
    put(h->seq, seq + 1);
    h->version = WSM_FRAME_SHM_VERSION;
    h->header_size = sizeof(WsmFrameShmHeader);
    h->pixels_offset = WSM_FRAME_SHM_PIXELS_OFFSET;
    h->mapping_size = WSM_FRAME_SHM_SIZE;
    h->max_width = WSM_FRAME_SHM_MAX_WIDTH;
    h->max_height = WSM_FRAME_SHM_MAX_HEIGHT;
    h->writer_pid = pid;
    h->writer_start = start;
    h->width = h->height = h->stride = 0;
    h->format = WSM_FRAME_SHM_FORMAT_BGRX8888;
    for (auto& f : h->frames) { f.seq = 0; f.flags = WSM_FRAME_SHM_FRAME_WHOLE; f.rect_count = 0; }
    put(h->heartbeat_ms, start);
    put(h->seq, seq);
    put(h->magic, WSM_FRAME_SHM_MAGIC);
}

// rects empty: whole. Returns the frame's number.
uint64_t writer_write(WsmFrameShmHeader* h, uint8_t* dst, const uint8_t* src, uint32_t w, uint32_t hh,
                      const std::vector<WsmFrameShmRect>& rects) {
    const uint64_t seq = std::atomic_ref<uint64_t>(h->seq).load();
    const uint64_t n = seq / 2 + 1;
    WsmFrameShmFrame& rec = h->frames[n % WSM_FRAME_SHM_HISTORY];
    const size_t stride = static_cast<size_t>(w) * 4;
    const bool whole = rects.empty() || h->width != w || h->height != hh || rects.size() > WSM_FRAME_SHM_MAX_RECTS;
    put(h->seq, seq + 1);
    std::atomic_thread_fence(std::memory_order_release);
    if (whole) {
        h->width = w; h->height = hh; h->stride = static_cast<uint32_t>(stride);
        std::memcpy(dst, src, stride * hh);
    } else {
        for (size_t i = 0; i < rects.size(); ++i) {
            rec.rects[i] = rects[i];
            const WsmFrameShmRect& r = rects[i];
            for (uint32_t y = r.y; y < r.y + r.h; ++y)
                std::memcpy(dst + y * stride + r.x * 4, src + y * stride + r.x * 4, static_cast<size_t>(r.w) * 4);
        }
    }
    rec.flags = whole ? WSM_FRAME_SHM_FRAME_WHOLE : 0;
    rec.rect_count = whole ? 0 : static_cast<uint32_t>(rects.size());
    rec.seq = n * 2;
    std::atomic_thread_fence(std::memory_order_release);
    put(h->seq, n * 2);
    return n;
}

// Frame k's change: a rectangle of new pixels (the value is k's own), and the rectangle.
WsmFrameShmRect change(std::vector<uint8_t>& frame, uint32_t w, uint32_t h, uint64_t k) {
    std::mt19937 rng(static_cast<uint32_t>(k * 2654435761u + 1));
    const uint32_t x0 = rng() % w, y0 = rng() % h;
    const uint32_t x1 = x0 + 1 + rng() % (w - x0), y1 = std::min(h, y0 + 1 + rng() % 64);
    const uint32_t v = static_cast<uint32_t>(k) * 0x9e3779b1u;
    for (uint32_t y = y0; y < y1; ++y)
        for (uint32_t x = x0; x < x1; ++x) std::memcpy(&frame[(static_cast<size_t>(y) * w + x) * 4], &v, 4);
    return {x0, y0, x1 - x0, y1 - y0};
}

// ------------------------------------------------------------------------------------ the tests

void test_layout() {
    // QEMU's offsets (tests/unit/test-reims-frame-shm.c checks the same): a change is a new version.
    static_assert(WSM_FRAME_SHM_MAGIC == 0x4D534657u);
    static_assert(WSM_FRAME_SHM_VERSION == 2);
    static_assert(sizeof(WsmFrameShmHeader) == 33280);
    static_assert(WSM_FRAME_SHM_HEADER_SIZE_V1 == 33152);
    static_assert(sizeof(WsmFrameShmGpuSlot) == 24);
    static_assert(sizeof(WsmFrameShmGpu) == 128);
    static_assert(offsetof(WsmFrameShmHeader, gpu) == 33152);
    static_assert(offsetof(WsmFrameShmHeader, gpu.caps) == 33152 + 8);
    static_assert(offsetof(WsmFrameShmHeader, gpu.imported) == 33152 + 12);
    static_assert(offsetof(WsmFrameShmHeader, gpu.import_status) == 33152 + 16);
    static_assert(offsetof(WsmFrameShmHeader, gpu.consumer_pid) == 33152 + 24);
    static_assert(offsetof(WsmFrameShmHeader, gpu.generation) == 33152 + 28);
    static_assert(offsetof(WsmFrameShmHeader, gpu.width) == 33152 + 32);
    static_assert(offsetof(WsmFrameShmHeader, gpu.bind_flags) == 33152 + 44);
    static_assert(offsetof(WsmFrameShmHeader, gpu.active_ms) == 33152 + 48);
    static_assert(offsetof(WsmFrameShmHeader, gpu.slots[2].handle) == 33152 + 56 + 2 * 24 + 16);
    static_assert(offsetof(WsmFrameShmHeader, version) == 4);
    static_assert(offsetof(WsmFrameShmHeader, mapping_size) == 16);
    static_assert(offsetof(WsmFrameShmHeader, writer_pid) == 32);
    static_assert(offsetof(WsmFrameShmHeader, writer_start) == 40);
    static_assert(offsetof(WsmFrameShmHeader, seq) == 48);
    static_assert(offsetof(WsmFrameShmHeader, width) == 56);
    static_assert(offsetof(WsmFrameShmHeader, height) == 60);
    static_assert(offsetof(WsmFrameShmHeader, stride) == 64);
    static_assert(offsetof(WsmFrameShmHeader, format) == 68);
    static_assert(offsetof(WsmFrameShmHeader, heartbeat_ms) == 72);
    static_assert(offsetof(WsmFrameShmHeader, readers) == 128);
    static_assert(offsetof(WsmFrameShmHeader, readers[1].active_ms) == 152);
    static_assert(offsetof(WsmFrameShmHeader, frames) == 256);
    static_assert(offsetof(WsmFrameShmHeader, frames[1].rects[2].h) == 256 + 4112 + 16 + 2 * 16 + 12);
    static_assert(WSM_FRAME_SHM_SIZE == 65536ull + 4096ull * 2160 * 4);
    CHECK(base_name("wsm-default") == "wsm-frame-wsm-default");
    CHECK(base_name("a b\\c") == "wsm-frame-a_b_c");
}

bool covers(const std::vector<Rect>& rs, int x, int y) {
    for (auto& r : rs) if (x >= r.x && x < r.x + r.w && y >= r.y && y < r.y + r.h) return true;
    return false;
}

void test_merge() {
    // A band's rectangles across frames (same rows) and bands below with the same columns: one.
    std::vector<Rect> rs = {{0, 0, 64, 32}, {64, 0, 64, 32}, {0, 32, 128, 32}, {500, 500, 10, 10}, {502, 502, 2, 2}};
    merge_rects(rs, 32);
    CHECK(rs.size() == 2);
    // Many: no more than asked, and every pixel still covered.
    std::mt19937 rng(3);
    for (int round = 0; round < 50; ++round) {
        std::vector<Rect> in;
        for (int i = 0; i < 300; ++i) in.push_back({static_cast<int>(rng() % 1800), static_cast<int>(rng() % 1000), 1 + static_cast<int>(rng() % 120), 1 + static_cast<int>(rng() % 80)});
        std::vector<Rect> out = in;
        merge_rects(out, 16);
        CHECK(out.size() <= 16);
        bool all = true;
        for (auto& r : in)
            for (int y = r.y; y < r.y + r.h; y += 7)
                for (int x = r.x; x < r.x + r.w; x += 5) all = all && covers(out, x, y) && covers(out, r.x + r.w - 1, r.y + r.h - 1);
        CHECK(all);
    }
    std::vector<Rect> none = {{5, 5, 0, 3}};
    merge_rects(none, 4);
    CHECK(none.empty());
}

struct Mem {
    std::vector<uint8_t> raw;
    WsmFrameShmHeader* h;
    uint8_t* px;
    Mem(uint32_t w, uint32_t hh) : raw(WSM_FRAME_SHM_PIXELS_OFFSET + static_cast<size_t>(w) * hh * 4 + 64) {
        h = new (raw.data()) WsmFrameShmHeader{};
        px = raw.data() + WSM_FRAME_SHM_PIXELS_OFFSET;
        writer_init(h, 77, 1000);
    }
    uint64_t room() const { return raw.size() - WSM_FRAME_SHM_PIXELS_OFFSET; }
};

void test_take() {
    const uint32_t W = 200, H = 120;
    Mem m(W, H);
    ReaderState st;
    std::vector<uint8_t> dst, frame(static_cast<size_t>(W) * H * 4, 0);
    std::vector<Rect> ch;
    CHECK(take(m.h, m.px, m.room(), st, dst, ch) == Take::NoFrame);   // none yet
    CHECK(take(m.h, m.px, m.room(), st, dst, ch) == Take::None);
    change(frame, W, H, 1);
    writer_write(m.h, m.px, frame.data(), W, H, {});
    CHECK(take(m.h, m.px, m.room(), st, dst, ch) == Take::Frame);
    CHECK(st.w == W && st.h == H && dst == frame);
    CHECK(ch.size() == 1 && ch[0].w == static_cast<int>(W) && ch[0].h == static_cast<int>(H));
    // One frame: only its rectangle, and the copy is that frame.
    const WsmFrameShmRect r = change(frame, W, H, 2);
    writer_write(m.h, m.px, frame.data(), W, H, {r});
    CHECK(take(m.h, m.px, m.room(), st, dst, ch) == Take::Frame);
    CHECK(dst == frame);
    CHECK(ch.size() == 1 && ch[0].x == static_cast<int>(r.x) && ch[0].y == static_cast<int>(r.y) && ch[0].w == static_cast<int>(r.w));
    // Three frames missed: the union of their rectangles.
    for (uint64_t k = 3; k <= 5; ++k) writer_write(m.h, m.px, frame.data(), W, H, {change(frame, W, H, k)});
    CHECK(take(m.h, m.px, m.room(), st, dst, ch) == Take::Frame);
    CHECK(dst == frame);
    CHECK(!ch.empty() && ch.size() <= 3);
    // More missed than the records hold: whole.
    for (uint64_t k = 6; k < 6 + WSM_FRAME_SHM_HISTORY + 1; ++k) writer_write(m.h, m.px, frame.data(), W, H, {change(frame, W, H, k)});
    CHECK(take(m.h, m.px, m.room(), st, dst, ch) == Take::Frame);
    CHECK(dst == frame && ch.size() == 1 && ch[0].w == static_cast<int>(W) && ch[0].h == static_cast<int>(H));
    // A new size: whole, the copy resized.
    std::vector<uint8_t> small(static_cast<size_t>(100) * 50 * 4, 9);
    writer_write(m.h, m.px, small.data(), 100, 50, {{0, 0, 1, 1}});
    CHECK(take(m.h, m.px, m.room(), st, dst, ch) == Take::Frame);
    CHECK(st.w == 100 && st.h == 50 && dst == small);
    // A frame being written (odd): never taken.
    std::atomic_ref<uint64_t>(m.h->seq).fetch_add(1);
    CHECK(take(m.h, m.px, m.room(), st, dst, ch, 4) == Take::Busy);
    std::atomic_ref<uint64_t>(m.h->seq).fetch_add(1);
    // A new writer on the same mapping: its first frame whole, whatever its number.
    writer_init(m.h, 78, 2000);
    CHECK(take(m.h, m.px, m.room(), st, dst, ch) == Take::NoFrame);
    writer_write(m.h, m.px, frame.data(), W, H, {});
    CHECK(take(m.h, m.px, m.room(), st, dst, ch) == Take::Frame);
    CHECK(dst == frame && st.writer_pid == 78);
}

// A writer thread as fast as it goes, a reader taking frames meanwhile: every frame taken is the
// writer's frame of that number, never parts of two.
void test_race() {
    const uint32_t W = 256, H = 96;
    const uint64_t frames = 20000;
    Mem m(W, H);
    std::atomic<bool> done{false};
    const uint64_t first = std::atomic_ref<uint64_t>(m.h->seq).load() / 2 + 1;
    std::thread writer([&] {
        std::vector<uint8_t> frame(static_cast<size_t>(W) * H * 4, 0);
        for (uint64_t k = 1; k <= frames; ++k) {
            const WsmFrameShmRect r = change(frame, W, H, k);
            writer_write(m.h, m.px, frame.data(), W, H, k == 1 ? std::vector<WsmFrameShmRect>{} : std::vector<WsmFrameShmRect>{r});
            if (k % 64 == 0) std::this_thread::sleep_for(std::chrono::microseconds(100));
        }
        done.store(true);
    });
    ReaderState st;
    std::vector<uint8_t> dst, truth(static_cast<size_t>(W) * H * 4, 0);
    std::vector<Rect> ch;
    uint64_t truth_k = 0, takes = 0, bad = 0;
    for (;;) {
        const bool end = done.load();
        const Take t = take(m.h, m.px, m.room(), st, dst, ch);
        if (t == Take::Frame) {
            ++takes;
            const uint64_t n = st.last;
            while (first + truth_k <= n) change(truth, W, H, ++truth_k);
            if (dst != truth) ++bad;
        }
        if (end && t == Take::None) break;
    }
    writer.join();
    CHECK(bad == 0);
    CHECK(truth_k == frames);
    CHECK(takes > 100);
    std::cout << "race: " << takes << " frames taken of " << frames << ", " << bad << " wrong\n";
}

// The Windows objects, made as QEMU makes them.
void test_reader() {
    const std::string base = "wsm-frame-test-" + std::to_string(GetCurrentProcessId());
    Reader absent(base);
    CHECK(!absent.open());          // no QEMU of ours: the caller stays on VNC
    const std::wstring name = L"Local\\" + std::wstring(base.begin(), base.end());
    HANDLE mapping = CreateFileMappingW(INVALID_HANDLE_VALUE, nullptr, PAGE_READWRITE,
                                        static_cast<DWORD>(WSM_FRAME_SHM_SIZE >> 32), static_cast<DWORD>(WSM_FRAME_SHM_SIZE), name.c_str());
    CHECK(mapping != nullptr);
    auto* h = static_cast<WsmFrameShmHeader*>(MapViewOfFile(mapping, FILE_MAP_ALL_ACCESS, 0, 0, 0));
    CHECK(h != nullptr);
    if (!h) return;
    HANDLE ev[WSM_FRAME_SHM_READERS];
    for (uint32_t i = 0; i < WSM_FRAME_SHM_READERS; ++i)
        ev[i] = CreateEventW(nullptr, FALSE, FALSE, (name + L"-ev" + std::to_wstring(i)).c_str());
    HANDLE wake = CreateEventW(nullptr, FALSE, FALSE, (name + L"-wake").c_str());
    uint8_t* px = reinterpret_cast<uint8_t*>(h) + WSM_FRAME_SHM_PIXELS_OFFSET;
    Reader early(base);
    CHECK(!early.open());           // the mapping, but no writer's header yet
    writer_init(h, GetCurrentProcessId(), GetTickCount64());

    Reader a(base), b(base);
    CHECK(a.open());
    CHECK(b.open());
    CHECK(h->readers[0].pid == GetCurrentProcessId() && h->readers[1].pid == GetCurrentProcessId());
    CHECK(a.alive());
    a.want();
    CHECK(WaitForSingleObject(wake, 0) == WAIT_OBJECT_0);   // QEMU is woken
    CHECK(h->readers[0].active_ms != 0);
    a.want();
    CHECK(WaitForSingleObject(wake, 0) == WAIT_TIMEOUT);    // once, not at every look

    const uint32_t W = 640, H = 360;
    std::vector<uint8_t> frame(static_cast<size_t>(W) * H * 4, 0);
    change(frame, W, H, 1);
    writer_write(h, px, frame.data(), W, H, {});
    for (int i = 0; i < 2; ++i) if (h->readers[i].pid) SetEvent(ev[i]);
    CHECK(a.wait(100));
    CHECK(!a.wait(0));
    std::vector<uint8_t> dst;
    std::vector<Rect> ch;
    int w = 0, hh = 0;
    CHECK(a.take(dst, w, hh, ch) == Take::Frame);
    CHECK(w == static_cast<int>(W) && hh == static_cast<int>(H) && dst == frame);
    CHECK(a.take(dst, w, hh, ch) == Take::None);
    CHECK(b.wait(0));
    std::vector<uint8_t> dst_b;
    CHECK(b.take(dst_b, w, hh, ch) == Take::Frame && dst_b == frame);

    // Closed: the slot is free again.
    b.close();
    CHECK(h->readers[1].pid == 0);
    // A slot held by a process that ended is taken over.
    for (uint32_t i = 1; i < WSM_FRAME_SHM_READERS; ++i) h->readers[i].pid = 0x7FFFFFF0;   // no such process
    Reader c(base);
    CHECK(c.open());
    c.close();

    // The writer stops beating: stale, and the caller goes back to VNC.
    std::atomic_ref<uint64_t>(h->heartbeat_ms).store(GetTickCount64() - WSM_FRAME_SHM_STALE_MS - 10);
    CHECK(!a.alive());
    std::atomic_ref<uint64_t>(h->heartbeat_ms).store(0);    // QEMU's teardown says so at once
    CHECK(!a.alive());
    std::atomic_ref<uint64_t>(h->heartbeat_ms).store(GetTickCount64());
    CHECK(a.alive());
    a.close();
    CHECK(h->readers[0].pid == 0);

    UnmapViewOfFile(h);
    CloseHandle(mapping);
    for (HANDLE e : ev) CloseHandle(e);
    CloseHandle(wake);
    Reader gone(base);
    CHECK(!gone.open());
}

int main() {
    test_layout();
    test_merge();
    test_take();
    test_race();
    test_reader();
    if (failures) { std::cerr << failures << " failures\n"; return 1; }
    std::cout << "ok\n";
    return 0;
}

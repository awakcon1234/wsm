#pragma once
// The guest's frames from QEMU in shared memory (WSM's QEMU, hw/display/reims-frame-shm.c), in
// place of its VNC server's: QEMU writes what changed of each frame into a named mapping on the
// thread that read the frame, and each reader here copies only what changed since it last looked
// into its own copy. No socket, nothing on QEMU's main loop, no frame half old and half new.
//
// The protocol is wsm-frame-shm.h, a copy of QEMU's. WSM asks QEMU for the mapping with
// WSM_FRAMEBUFFER_SHM=<base_name(vm)> in the VM's environment (RuntimeHost::apply_profile); a
// QEMU without it (an older one, or a VM not yet restarted) makes none, and readers stay on VNC.

#include "wsm/wsm-frame-shm.h"

#include <cstddef>
#include <cstdint>
#include <string>
#include <vector>

namespace wsm::frame_shm {

// The mapping's base name for a VM: Local\<base> in QEMU's session.
std::string base_name(const std::string& vm);
// What apply_profile gives the VM's environment.
constexpr const char* kEnvName = "WSM_FRAMEBUFFER_SHM";

struct Rect { int x = 0, y = 0, w = 0, h = 0; };

// Merges rectangles that overlap or touch into fewer, and then, while there are more than
// max_rects, the two neighbours (in top-to-bottom order) whose bounding box adds the least area.
// The result covers every input pixel.
void merge_rects(std::vector<Rect>& rects, size_t max_rects);

// What a reader took last: frame number `last` of the writer `writer_pid` / `writer_start`, of
// w x h pixels.
struct ReaderState {
    uint64_t last = 0;
    uint32_t w = 0, h = 0;
    uint32_t writer_pid = 0;
    uint64_t writer_start = 0;
    std::vector<Rect> scratch;
};

enum class Take {
    None,      // no new frame since the last
    Frame,     // dst holds the newest frame, `changed` says where it differs from the one before
    NoFrame,   // the writer has no frame (none yet, or larger than the mapping)
    Busy,      // every try overlapped a write: try again
};

// The protocol's reader (wsm-frame-shm.h) over a mapping's header and pixels (pixels_room bytes):
// copies what changed since st.last into dst (BGRX, w * 4 bytes a row; resized and taken whole
// when the size changed). `changed` gets the merged rectangles copied (the whole frame for a new
// size). A writer other than st's starts st over.
Take take(const WsmFrameShmHeader* header, const uint8_t* pixels, uint64_t pixels_room, ReaderState& st,
          std::vector<uint8_t>& dst, std::vector<Rect>& changed, int max_tries = 64);

// One reader of QEMU's mapping: the mapping, a reader slot and its event.
class Reader {
public:
    explicit Reader(std::string base, uint32_t display = 0);
    ~Reader();
    Reader(const Reader&) = delete;
    Reader& operator=(const Reader&) = delete;

    // Opens the mapping and takes a reader slot. False while QEMU has made none.
    bool open();
    void close();
    bool is_open() const { return header_ != nullptr; }
    // The writer is there: the header is the protocol's, its heartbeat is recent and its
    // process runs.
    bool alive();
    // This reader wants frames (call at least every WSM_FRAME_SHM_ACTIVE_MS / 2): QEMU reads the
    // display at its rate only while one does, and is woken when one starts.
    void want();
    // Waits up to `ms` for the writer's next frame. True when one came.
    bool wait(unsigned ms);
    // take() on the mapping. w, h: the frame's size.
    Take take(std::vector<uint8_t>& dst, int& w, int& h, std::vector<Rect>& changed);
    uint64_t frame() const { return st_.last; }

private:
    std::string base_;
    uint32_t display_;
    void* mapping_ = nullptr;
    WsmFrameShmHeader* header_ = nullptr;
    void* event_ = nullptr;
    void* wake_ = nullptr;
    void* writer_ = nullptr;           // the writer's process, to see it end
    uint32_t writer_pid_ = 0;
    int slot_ = -1;
    uint64_t wanted_ms_ = 0;
    ReaderState st_;
};

} // namespace wsm::frame_shm

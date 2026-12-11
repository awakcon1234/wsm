/*
 * WSM (local): a display's frames in shared memory, for WSM on the same
 * Windows host.
 *
 * WSM took the frames of the guest's display from QEMU's VNC server: QEMU
 * copied each changed part of a frame into the console's surface under the
 * BQL, the VNC server compared it with its own copy on the main loop and sent
 * it through a socket, and WSM copied it out of the socket into its own copy.
 * With the frame in shared memory, the read of the display's pool thread
 * writes what changed once, and WSM copies only what changed since it last
 * looked, with no socket and nothing on QEMU's main loop.
 *
 * This file is the protocol: the layout of the mapping, and how its writer
 * (QEMU, hw/display/reims-frame-shm.c) and its readers (WSM,
 * src/wsm-runtime/src/frame_shm.cpp) use it. WSM keeps a copy of this file,
 * src/wsm-runtime/include/wsm/wsm-frame-shm.h.
 * It is plain C99 with fixed-size fields, for any compiler on either side;
 * a test on each side checks the layout (tests/unit/test-reims-frame-shm.c
 * here, tests/wsm_frame_shm_tests.cpp in WSM).
 *
 * Names. QEMU makes the mapping when its environment holds
 * WSM_FRAMEBUFFER_SHM=<base>, <base> being 1 to 64 of A-Z a-z 0-9 . _ -.
 * Display 0's objects, in the session's Local\ namespace:
 *   Local\<base>            the file mapping, WSM_FRAME_SHM_SIZE bytes
 *   Local\<base>-ev<i>      reader slot i's event, auto-reset, i in 0..7
 *   Local\<base>-wake       auto-reset: a reader that starts looking sets it
 * Display n > 0 uses <base>-d<n> in place of <base>.
 *
 * Frames. `seq` is a sequence lock. The writer makes it odd, writes the
 * frame's size, pixels and record, then makes it even again: the frame's
 * number is seq / 2, and 0 is no frame yet. The pixels hold the whole
 * frame at all times, `stride` bytes a row from pixels_offset; a frame
 * writes only what changed since the frame before it. Record
 * frames[n % WSM_FRAME_SHM_HISTORY] says what frame n changed: its `seq`
 * is 2n once written, and its rects, or WSM_FRAME_SHM_FRAME_WHOLE for all
 * of it (a new size, the first frame, more than WSM_FRAME_SHM_MAX_RECTS
 * rectangles).
 *
 * A frame of width or height 0 is none: none was read yet, or the display's
 * is larger than the mapping holds (a reader takes its frames elsewhere).
 *
 * A reader that last took frame m (0 for none) and sees frame n:
 *   1. s1 = seq, read with acquire order. Odd: a frame is being written;
 *      try again shortly. s1 / 2 == m: nothing new. A frame of no size:
 *      nothing to take.
 *   2. What changed: the union of frames m+1..n's rects, from their records,
 *      each record's seq checked to be 2k. Everything if m is 0, the size
 *      changed, n - m > WSM_FRAME_SHM_HISTORY, a record is WHOLE or its seq
 *      is not 2k.
 *   3. Copy those parts of the pixels to its own copy.
 *   4. An acquire fence, then s2 = seq. s2 != s1: the writer wrote meanwhile;
 *      what was copied may be torn, so go back to 1 with m unchanged (the
 *      union then covers what the writer overwrote). Else its copy is frame
 *      n, whole: m = n.
 * A frame is never shown half written that way. The writer never waits for
 * a reader.
 *
 * Readers. A reader takes a free slot: readers[i].pid from 0 to its process
 * id, with an atomic compare-and-swap; a slot whose process has ended may be
 * taken from it the same way. The writer sets slot i's event after each
 * frame while its pid is not 0. A reader writes its GetTickCount64() to
 * active_ms whenever it wants frames, at least every
 * WSM_FRAME_SHM_ACTIVE_MS / 2: while no slot is that fresh, the writer reads
 * the display seldom (once a second), and sets no events. A reader that
 * starts wanting frames sets the wake event. It sets pid back to 0 when it
 * stops.
 *
 * Liveness. The writer writes its GetTickCount64() to heartbeat_ms at least
 * every second, frames or not; a reader takes a heartbeat older than
 * WSM_FRAME_SHM_STALE_MS, or writer_pid's process ended, for a mapping no one
 * writes any more. A writer that finds the mapping already there (a reader
 * kept it open past the last writer) sets magic to 0, writes the rest, then
 * magic: readers compare writer_pid and writer_start to tell a new writer.
 *
 * GPU frames (version 2). Where the writer's library copies each frame it
 * reads into Direct3D 11 textures too (rvg_graphics_device_read_display_
 * export_at), `gpu.caps` has WSM_FRAME_SHM_GPU_EXPORTS and `gpu.luid` names
 * the DXGI adapter they must be on. One consumer at a time (WSM's H.264
 * encoder) gives the writer WSM_FRAME_SHM_GPU_SLOTS such textures and takes
 * frames from them with no copy through the CPU:
 *   1. It takes gpu.consumer_pid (0, or a process that ended, to its own with
 *      a compare-and-swap), and writes active_ms as a reader does while it
 *      wants GPU frames.
 *   2. It sets gpu.generation to 0, then takes every slot: each slot's state
 *      from FREE or READY to READING with a compare-and-swap, waiting while
 *      the writer has one WRITING (the length of a read).
 *   3. It makes the textures: DXGI_FORMAT_B8G8R8A8_UNORM, gpu.width x
 *      gpu.height (the frame's), on the adapter of gpu.luid, D3D11_RESOURCE_
 *      MISC_SHARED | D3D11_RESOURCE_MISC_SHARED_NTHANDLE, no keyed mutex, bind
 *      flags gpu.bind_flags holding D3D11_BIND_SHADER_RESOURCE |
 *      D3D11_BIND_RENDER_TARGET; their NT handles go into the writer's process
 *      (DuplicateHandle), each into its slot's `handle`. Then every slot to
 *      FREE, and gpu.generation to a new number, last.
 *   4. The writer, at its next read, imports the textures of a generation it
 *      has not imported, and closes those handles; gpu.imported says which
 *      generation it has imported, and gpu.import_status how (0: imported,
 *      else the library's RvgStatus: the consumer stays on the CPU's frames).
 *   5. For each read while the consumer is active and the generation is
 *      imported, the writer takes a slot from FREE, or from READY where it is
 *      not the newest READY one, to WRITING; the read copies the frame into its
 *      texture on the GPU, and once that copy has completed the writer writes
 *      the slot's `frame` (the number the frame has, or will have once
 *      published) and makes it READY, before the frame's seq. A read that
 *      copied nothing makes it FREE.
 *   6. To use frame n on the GPU, the consumer takes the READY slot whose
 *      frame is n to READING with a compare-and-swap, uses its texture, and
 *      once its own GPU work with it has completed, gives it back to READY.
 *      No READY slot of frame n: it takes the frame's pixels as any reader.
 * The writer never waits for the consumer, and takes no slot that is READING
 * or holds the newest frame, so of 3 slots one is always there to write.
 *
 * Fields are little-endian. The 64-bit fields that change (seq,
 * heartbeat_ms, active_ms) are 8-byte aligned and read and written whole,
 * with atomic operations.
 *
 * MIT-licensed, unlike the rest of the device, so that WSM (Apache-2.0) can
 * keep a copy.
 *
 * SPDX-License-Identifier: MIT
 */

#ifndef WSM_FRAME_SHM_H
#define WSM_FRAME_SHM_H

#include <stdint.h>

#define WSM_FRAME_SHM_MAGIC 0x4D534657u /* "WFSM" */
/* 1: CPU frames; 2: and GPU frames (`gpu`). */
#define WSM_FRAME_SHM_VERSION 2u

#define WSM_FRAME_SHM_MAX_WIDTH 4096u
#define WSM_FRAME_SHM_MAX_HEIGHT 2160u
#define WSM_FRAME_SHM_BPP 4u
/* The records of this many frames are kept. */
#define WSM_FRAME_SHM_HISTORY 8u
/* Rectangles a frame's record holds; more is WHOLE. */
#define WSM_FRAME_SHM_MAX_RECTS 256u
#define WSM_FRAME_SHM_READERS 8u

/* Where the pixels start, and the mapping's size. */
#define WSM_FRAME_SHM_PIXELS_OFFSET 65536u
#define WSM_FRAME_SHM_SIZE \
    ((uint64_t)WSM_FRAME_SHM_PIXELS_OFFSET + \
     (uint64_t)WSM_FRAME_SHM_MAX_WIDTH * WSM_FRAME_SHM_MAX_HEIGHT * \
     WSM_FRAME_SHM_BPP)

/* B, G, R and a byte with no meaning, a pixel (pixman's x8r8g8b8). */
#define WSM_FRAME_SHM_FORMAT_BGRX8888 1u

/* frames[].flags: all of the frame counts as changed. */
#define WSM_FRAME_SHM_FRAME_WHOLE 1u

/* A reader active this recently gets frames at the display's rate. */
#define WSM_FRAME_SHM_ACTIVE_MS 1000u
/* A heartbeat older than this: the writer is gone. */
#define WSM_FRAME_SHM_STALE_MS 3000u

typedef struct WsmFrameShmRect {
    uint32_t x;
    uint32_t y;
    uint32_t w;
    uint32_t h;
} WsmFrameShmRect;

typedef struct WsmFrameShmFrame {
    uint64_t seq;        /* 2n once frame n's record is written */
    uint32_t flags;      /* WSM_FRAME_SHM_FRAME_* */
    uint32_t rect_count; /* rects[0..rect_count) unless WHOLE */
    WsmFrameShmRect rects[WSM_FRAME_SHM_MAX_RECTS];
} WsmFrameShmFrame;

typedef struct WsmFrameShmReader {
    uint32_t pid;       /* 0: the slot is free */
    uint32_t reserved;
    uint64_t active_ms; /* the reader's GetTickCount64() when it last looked */
} WsmFrameShmReader;

/* gpu.caps: the writer exports frames into Direct3D 11 textures. */
#define WSM_FRAME_SHM_GPU_EXPORTS 1u
#define WSM_FRAME_SHM_GPU_SLOTS 3u
/* gpu.slots[].state */
#define WSM_FRAME_SHM_SLOT_FREE 0u
#define WSM_FRAME_SHM_SLOT_WRITING 1u
#define WSM_FRAME_SHM_SLOT_READY 2u
#define WSM_FRAME_SHM_SLOT_READING 3u
/* DXGI_FORMAT_B8G8R8A8_UNORM */
#define WSM_FRAME_SHM_GPU_FORMAT 87u

typedef struct WsmFrameShmGpuSlot {
    uint32_t state;   /* WSM_FRAME_SHM_SLOT_* */
    uint32_t reserved;
    uint64_t frame;   /* the frame READY or READING holds */
    uint64_t handle;  /* the texture's NT handle, in the writer's process */
} WsmFrameShmGpuSlot;

typedef struct WsmFrameShmGpu {
    /* The writer's. */
    uint8_t luid[8];         /* its GPU's DXGI adapter, where caps says so */
    uint32_t caps;           /* WSM_FRAME_SHM_GPU_* */
    uint32_t imported;       /* the generation imported, 0 for none */
    int32_t import_status;   /* its import's RvgStatus, 0 for success */
    uint32_t reserved0;
    /* The consumer's. */
    uint32_t consumer_pid;   /* 0: none */
    uint32_t generation;     /* the textures', 0 for none: written last */
    uint32_t width;
    uint32_t height;
    uint32_t format;         /* WSM_FRAME_SHM_GPU_FORMAT */
    uint32_t bind_flags;     /* the textures' D3D11 bind flags */
    uint64_t active_ms;      /* its GetTickCount64() while it wants GPU frames */
    WsmFrameShmGpuSlot slots[WSM_FRAME_SHM_GPU_SLOTS];
} WsmFrameShmGpu;

typedef struct WsmFrameShmHeader {
    /* Set once by the writer, before magic. */
    uint32_t magic;          /* WSM_FRAME_SHM_MAGIC */
    uint32_t version;        /* WSM_FRAME_SHM_VERSION */
    uint32_t header_size;    /* sizeof(WsmFrameShmHeader) */
    uint32_t pixels_offset;  /* WSM_FRAME_SHM_PIXELS_OFFSET */
    uint64_t mapping_size;   /* WSM_FRAME_SHM_SIZE */
    uint32_t max_width;
    uint32_t max_height;
    uint32_t writer_pid;
    uint32_t display;        /* the device's display index */
    uint64_t writer_start;   /* the writer's start, GetTickCount64() */

    /* The frame: written under seq. */
    uint64_t seq;
    uint32_t width;
    uint32_t height;
    uint32_t stride;         /* bytes from a row to the next */
    uint32_t format;         /* WSM_FRAME_SHM_FORMAT_* */

    uint64_t heartbeat_ms;   /* the writer's GetTickCount64(), at its last look */
    uint8_t reserved[48];

    WsmFrameShmReader readers[WSM_FRAME_SHM_READERS];
    WsmFrameShmFrame frames[WSM_FRAME_SHM_HISTORY];
    WsmFrameShmGpu gpu;      /* version 2 */
} WsmFrameShmHeader;

/* The layout both sides rely on. */
#define WSM_FRAME_SHM_OFFSET_SEQ 48u
#define WSM_FRAME_SHM_OFFSET_HEARTBEAT 72u
#define WSM_FRAME_SHM_OFFSET_READERS 128u
#define WSM_FRAME_SHM_OFFSET_FRAMES 256u
#define WSM_FRAME_SHM_FRAME_SIZE (16u + 16u * WSM_FRAME_SHM_MAX_RECTS)
#define WSM_FRAME_SHM_OFFSET_GPU \
    (WSM_FRAME_SHM_OFFSET_FRAMES + \
     WSM_FRAME_SHM_FRAME_SIZE * WSM_FRAME_SHM_HISTORY)
#define WSM_FRAME_SHM_GPU_SIZE (56u + 24u * WSM_FRAME_SHM_GPU_SLOTS)
#define WSM_FRAME_SHM_HEADER_SIZE \
    (WSM_FRAME_SHM_OFFSET_GPU + WSM_FRAME_SHM_GPU_SIZE)
/* A version 1 writer's header ends before `gpu`. */
#define WSM_FRAME_SHM_HEADER_SIZE_V1 WSM_FRAME_SHM_OFFSET_GPU

#endif /* WSM_FRAME_SHM_H */

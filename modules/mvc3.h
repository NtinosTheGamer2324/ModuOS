#pragma once
/*
 * mvc3.h — ModuOS Video Controller v3 wire protocol
 *
 * Shared between the mvc3 SQRM kernel module and the userland gfx2d library.
 * Both sides must agree on this layout exactly; treat it as ABI.
 *
 * Packet structure
 * ────────────────
 * Every message in both directions starts with mvc3_hdr_t.
 * The kernel reads `size_bytes` to know how many bytes to consume from
 * the ring / write() call.  Userland reads `size_bytes` from response
 * packets to know how many bytes to pull from the device node.
 *
 * Ring-path (fast)
 * ────────────────
 * 1. Userland sends MVC3_CMD_MAP_RING  →  kernel kmalloc's the ring and
 *    replies with the virtual address and actual size.
 * 2. Userland writes MVC3_CMD_SUBMITs to the ring directly (no syscall).
 * 3. One MVC3_CMD_FLUSH write() per frame tells the kernel "process N
 *    ring slots then present".
 *
 * Copy-batch path (fallback)
 * ──────────────────────────
 * Userland accumulates MVC3_CMD_ENQUEUEs in a malloc'd buffer, then
 * write()s the whole buffer in one call followed by MVC3_CMD_FLUSH.
 *
 * Render targets (ABI v2)
 * ───────────────────────
 * Draw ops (FILL_RECT, BLIT, BLIT_BUF) always render into the session's
 * *current render target*.  A new session targets the screen.  The target
 * is switched in-band with MVC3_OP_SET_TARGET so that it stays ordered with
 * the draw ops queued before/after it, on both the ring and copy-batch paths.
 *
 *   MVC3_CMD_ALLOC_SURFACE  — allocate a kernel-owned ARGB8888 surface with
 *                             known geometry (usable as a target and as a
 *                             BLIT_BUF source).  Map it with MAP_BUF.
 *   MVC3_OP_SET_TARGET      — handle == MVC3_TARGET_SCREEN selects the
 *                             screen; otherwise the user VA of a surface.
 *                             An unknown handle makes the kernel drop draw
 *                             ops until the next valid SET_TARGET, so a bad
 *                             handle can never leak drawing onto the screen.
 *
 * FLUSH always presents the screen, regardless of the current target.
 * Surfaces are software-rendered by the module; GPU 2D hooks are only used
 * when the target is the screen.
 *
 * Copyright © 2027 New Technologies Software — GPL v2.0
 */

#include <stdint.h>

/* ── Magic & version ─────────────────────────────────────────────────── */

#define MVC3_MAGIC       0x4D564333u   /* 'M','V','C','3' */
#define MVC3_ABI_VERSION 2u

/* ── Command opcodes ─────────────────────────────────────────────────── */

typedef enum {
    /* Control (bidirectional, require a read() response) */
    MVC3_CMD_GET_INFO    = 0x0001u,   /* query framebuffer info & caps    */
    MVC3_CMD_MAP_RING    = 0x0002u,   /* request kernel-owned ring buffer */

    /* Render commands (write-only, no response) */
    MVC3_CMD_ENQUEUE     = 0x0010u,   /* copy-batch: one draw op          */
    MVC3_CMD_SUBMIT      = 0x0011u,   /* ring-path: commit N ring slots   */
    MVC3_CMD_FLUSH       = 0x0012u,   /* present a screen region          */

    /* Buffer management (bidirectional) */
    MVC3_CMD_ALLOC_BUF   = 0x0020u,   /* allocate an off-screen buffer    */
    MVC3_CMD_MAP_BUF     = 0x0021u,   /* map buffer into userspace        */
    MVC3_CMD_ALLOC_SURFACE = 0x0022u, /* allocate a render-target surface */

    /* Cursor (write-only) */
    MVC3_CMD_CURSOR_SET  = 0x0030u,   /* upload cursor bitmap             */
    MVC3_CMD_CURSOR_MOVE = 0x0031u,   /* reposition cursor                */
    MVC3_CMD_CURSOR_SHOW = 0x0032u,   /* show / hide cursor               */

    /* Diagnostics (bidirectional) */
    MVC3_CMD_GPU3D_SELFTEST = 0x0040u, /* run the gpu3d queue self-test   */
    MVC3_CMD_GPU3D_SHADER_VALIDATE = 0x0041u, /* validate an UMCS module */
    MVC3_CMD_GPU3D_RENDER_DEMO = 0x0042u, /* render and present a 3D cube */
    /* Generic GPU3D (see the GPU3D section below). Nothing in these commands
     * knows what the caller draws: buffers, shaders, command streams, fences. */
    MVC3_CMD_GPU3D_GET_CAPS       = 0x0050u,
    MVC3_CMD_GPU3D_BO_CREATE      = 0x0051u,
    MVC3_CMD_GPU3D_BO_MAP         = 0x0052u,
    MVC3_CMD_GPU3D_BO_DESTROY     = 0x0053u,
    MVC3_CMD_GPU3D_SHADER_CREATE  = 0x0054u,
    MVC3_CMD_GPU3D_SHADER_DESTROY = 0x0055u,
    MVC3_CMD_GPU3D_SUBMIT         = 0x0056u,
    MVC3_CMD_GPU3D_FENCE_WAIT     = 0x0057u,
    MVC3_CMD_GPU3D_PRESENT        = 0x0058u,
    MVC3_CMD_GPU3D_BO_DIRTY       = 0x0059u,
    MVC3_CMD_GPU3D_BO_EXPORT      = 0x005Au,
    MVC3_CMD_GPU3D_BO_IMPORT      = 0x005Bu,

    /* Display modes (bidirectional) */
    MVC3_CMD_GET_AVAILABLE_RESOLUTIONS = 0x0043u, /* enumerate supported modes */
    MVC3_CMD_SET_RESOLUTION            = 0x0044u, /* request a mode change     */
    MVC3_CMD_SET_TARGET_TTY            = 0x0045u, /* bind session to a VT      */
    MVC3_CMD_RELEASE_TARGET_TTY        = 0x0046u, /* unbind + hand VT back     */
} mvc3_cmd_t;

/* ── Draw operation sub-opcodes (used inside MVC3_CMD_ENQUEUE / ring) ── */

typedef enum {
    MVC3_OP_FILL_RECT = 1u,   /* fill a solid rectangle               */
    MVC3_OP_BLIT      = 2u,   /* screen-to-screen blit                */
    MVC3_OP_BLIT_BUF  = 3u,   /* buffer → current-target blit         */
    MVC3_OP_SET_TARGET = 4u,  /* select the render target (ABI v2)    */
} mvc3_draw_op_t;

/* ── Common packet header ────────────────────────────────────────────── */

typedef struct __attribute__((packed)) {
    uint32_t magic;         /* must be MVC3_MAGIC                       */
    uint32_t abi_version;   /* must be MVC3_ABI_VERSION                 */
    uint32_t cmd;           /* mvc3_cmd_t                               */
    uint32_t size_bytes;    /* total byte-length of this packet         */
} mvc3_hdr_t;

/* ── GET_INFO ─────────────────────────────────────────────────────────── */

typedef struct __attribute__((packed)) {
    mvc3_hdr_t hdr;
} mvc3_get_info_req_t;

typedef struct __attribute__((packed)) {
    mvc3_hdr_t hdr;
    uint32_t   width;
    uint32_t   height;
    uint32_t   pitch;
    uint8_t    bpp;
    uint8_t    _pad[3];
    uint32_t   fmt;           /* framebuffer_format_t value             */
    uint32_t   caps;          /* SQRM_GPU_CAP_* bitmask                 */
    char       driver[32];    /* GPU driver name string                 */
} mvc3_get_info_resp_t;

/* ── Resolution / display modes ───────────────────────────────────────── */

/*
 * Mode lists are returned in bounded chunks so the response always fits in
 * the module's 256-byte response buffer.  Callers start at index 0 and keep
 * advancing start_index by count until count == 0 or start_index >=
 * total_count.  MVC3_MODES_PER_RESP is fixed by the ABI.
 */
#define MVC3_MODES_PER_RESP 16u
#define MVC3_MAX_MODES      128u

typedef struct __attribute__((packed)) {
    uint32_t   width;
    uint32_t   height;
    uint32_t   bpp;
} mvc3_mode_t;

typedef struct __attribute__((packed)) {
    mvc3_hdr_t hdr;
    uint32_t   start_index;
    uint32_t   max_modes;
} mvc3_get_available_resolutions_req_t;

typedef struct __attribute__((packed)) {
    mvc3_hdr_t hdr;
    int32_t    status;        /* 0 = ok; negative = enumeration error   */
    uint32_t   total_count;   /* total modes reported by the GPU driver */
    uint32_t   start_index;   /* echoed from the request                */
    uint32_t   count;         /* valid entries in modes[]               */
    mvc3_mode_t modes[MVC3_MODES_PER_RESP];
} mvc3_get_available_resolutions_resp_t;

typedef struct __attribute__((packed)) {
    mvc3_hdr_t hdr;
    uint32_t   width;
    uint32_t   height;
    uint32_t   bpp;
} mvc3_set_resolution_req_t;

typedef struct __attribute__((packed)) {
    mvc3_hdr_t hdr;
    int32_t    status;        /* 0 = ok; negative = rejected/unsupported */
    uint32_t   width;         /* active geometry after the request       */
    uint32_t   height;
    uint32_t   bpp;
} mvc3_set_resolution_resp_t;

/* Target TTY: while a session is bound to a VT, that VT is held in
 * KD_GRAPHICS (the TTY stops drawing). Screen draw / flush / present /
 * cursor / mode operations of the session act on that VT: they are
 * dropped while it is not the active VT. If a session never binds
 * explicitly, it is bound lazily to the active VT before its first such
 * operation. All bindings are dropped when the session closes. */
typedef struct __attribute__((packed)) {
    mvc3_hdr_t hdr;
    int32_t    vt;            /* 1-based VT number; 0 = currently active VT */
    uint32_t   reserved;
} mvc3_set_target_tty_req_t;

typedef struct __attribute__((packed)) {
    mvc3_hdr_t hdr;
    int32_t    status;        /* 0 = ok; negative = rejected/unsupported */
    int32_t    vt;            /* VT now bound (0 = none)                 */
} mvc3_set_target_tty_resp_t;

/* RELEASE_TARGET_TTY: req is a bare header; resp is mvc3_set_target_tty_resp_t.
 * After an explicit release the session no longer auto-binds. */

/* ── MAP_RING ─────────────────────────────────────────────────────────── */

typedef struct __attribute__((packed)) {
    mvc3_hdr_t hdr;
    uint32_t   requested_size;
} mvc3_map_ring_req_t;

typedef struct __attribute__((packed)) {
    mvc3_hdr_t hdr;
    uint64_t   user_addr;     /* ring base in userspace VA; 0 = failed  */
    uint32_t   actual_size;
    uint32_t   slot_size;     /* sizeof(mvc3_ring_slot_t)               */
} mvc3_map_ring_resp_t;

/* ── Ring slot (zero-copy path) ─────────────────────────────────────── */

/*
 * Fixed-size 64-byte slot (one cache line).
 * Written directly into the mapped ring by userland.
 *
 * NOTE: blit_buf.handle is uint64_t so it can hold a full 64-bit user VA
 * on ModuOS.  User VAs live in the low canonical half (0x0000...–0x7FFF...),
 * well within 64 bits.  A 32-bit field would silently truncate any address
 * above 4 GiB and cause usercopy_from_user to read from a garbage address,
 * producing a silent no-op blit.  The slot is padded to 72 bytes to keep
 * the blit_buf union self-consistent; add 8 bytes to the _raw pad below.
 */
typedef struct __attribute__((packed)) {
    uint32_t op;          /* mvc3_draw_op_t                            */
    uint32_t _pad;

    union {
        /* MVC3_OP_FILL_RECT */
        struct {
            uint32_t x, y, w, h;
            uint32_t argb;
        } fill;

        /* MVC3_OP_BLIT */
        struct {
            uint32_t src_x, src_y;
            uint32_t dst_x, dst_y;
            uint32_t w, h;
        } blit;

        /* MVC3_OP_BLIT_BUF
         * handle is the full 64-bit USER VA of the off-screen buffer.
         * Must be 64-bit: user heap on ModuOS can live above 4 GiB and a
         * 32-bit field would silently truncate it, causing usercopy_from_user
         * to receive a garbage address and blit nothing (silent failure). */
        struct {
            uint64_t handle;   /* was uint32_t — MUST be uint64_t        */
            uint32_t src_x, src_y;
            uint32_t dst_x, dst_y;
            uint32_t w, h;
            uint32_t src_pitch;
            uint32_t src_fmt;
        } blit_buf;

        /* MVC3_OP_SET_TARGET
         * handle is MVC3_TARGET_SCREEN or the 64-bit USER VA of a surface
         * created with MVC3_CMD_ALLOC_SURFACE (same handle space as
         * blit_buf.handle). */
        struct {
            uint64_t handle;
        } set_target;

        uint8_t _raw[64];   /* pad union to 64 bytes (slot total = 72) */
    } u;
} mvc3_ring_slot_t;

/* ── SUBMIT ──────────────────────────────────────────────────────────── */

typedef struct __attribute__((packed)) {
    mvc3_hdr_t hdr;
    uint32_t   count;
} mvc3_submit_t;

/* ── ENQUEUE ─────────────────────────────────────────────────────────── */

typedef struct __attribute__((packed)) {
    mvc3_hdr_t hdr;
    mvc3_ring_slot_t slot;
} mvc3_enqueue_t;

/* ── FLUSH ───────────────────────────────────────────────────────────── */

typedef struct __attribute__((packed)) {
    mvc3_hdr_t hdr;
    uint32_t   x, y, w, h;
} mvc3_flush_t;

/* ── ALLOC_BUF ───────────────────────────────────────────────────────── */

typedef struct __attribute__((packed)) {
    mvc3_hdr_t hdr;
    uint32_t   size_bytes;
    uint32_t   fmt;
} mvc3_alloc_buf_req_t;

typedef struct __attribute__((packed)) {
    mvc3_hdr_t hdr;
    /*
     * handle is the full 64-bit kernel VA of the allocation.
     * Must be 64-bit: kernel heap lives above 4 GiB (0xFFFF800000000000+)
     * and a 32-bit field would silently truncate it, breaking mvi0_mmap's
     * mapping-table lookup.  Userland never dereferences this value directly;
     * it passes it back in MAP_BUF and the kernel maps it into user VA.
     */
    uint64_t   handle;    /* 64-bit KVA; 0 = allocation failed          */
    uint32_t   pitch;
    uint32_t   _pad;      /* keep total size 8-byte aligned             */
} mvc3_alloc_buf_resp_t;

/* ── ALLOC_SURFACE ───────────────────────────────────────────────────── */

/* Render targets are always 32bpp, 0xAARRGGBB in memory (little-endian
 * word), tightly packed: pitch == width * 4. */
#define MVC3_SURFACE_FMT_ARGB8888 2u
#define MVC3_TARGET_SCREEN        0ULL

typedef struct __attribute__((packed)) {
    mvc3_hdr_t hdr;
    uint32_t   width;
    uint32_t   height;
    uint32_t   fmt;           /* MVC3_SURFACE_FMT_ARGB8888 only          */
} mvc3_alloc_surface_req_t;

typedef struct __attribute__((packed)) {
    mvc3_hdr_t hdr;
    uint64_t   handle;        /* 64-bit KVA; 0 = allocation failed.
                                 Pass to MAP_BUF exactly like ALLOC_BUF.  */
    uint32_t   pitch;         /* bytes per row                           */
    uint32_t   size_bytes;    /* page-rounded allocation size            */
} mvc3_alloc_surface_resp_t;

/* ── MAP_BUF ─────────────────────────────────────────────────────────── */

typedef struct __attribute__((packed)) {
    mvc3_hdr_t hdr;
    uint64_t   handle;    /* 64-bit KVA returned by ALLOC_BUF           */
} mvc3_map_buf_req_t;

typedef struct __attribute__((packed)) {
    mvc3_hdr_t hdr;
    uint64_t   user_addr; /* mapped user VA; 0 = failed                 */
    uint32_t   size_bytes;
    uint32_t   pitch;
    uint32_t   fmt;
    uint32_t   _pad;
} mvc3_map_buf_resp_t;

/* ── CURSOR_SET ──────────────────────────────────────────────────────── */

typedef struct __attribute__((packed)) {
    mvc3_hdr_t hdr;
    uint32_t   w, h;
    int32_t    hot_x, hot_y;
    /* uint32_t pixels[w*h] follows in the byte stream */
} mvc3_cursor_set_t;

/* ── CURSOR_MOVE ─────────────────────────────────────────────────────── */

typedef struct __attribute__((packed)) {
    mvc3_hdr_t hdr;
    int32_t    x, y;
} mvc3_cursor_move_t;

/* ── CURSOR_SHOW ─────────────────────────────────────────────────────── */

typedef struct __attribute__((packed)) {
    mvc3_hdr_t hdr;
    uint32_t   visible;
} mvc3_cursor_show_t;

/* ── GPU3D_SELFTEST ──────────────────────────────────────────────────── */

typedef struct __attribute__((packed)) {
    mvc3_hdr_t hdr;
} mvc3_gpu3d_selftest_req_t;

/* Field meanings and GPU3D_ST_* bits: gpu3d.h (gpu3d_selftest_result_t). */
typedef struct __attribute__((packed)) {
    mvc3_hdr_t hdr;
    int32_t    status;        /* 0 = ran; negative = could not run        */
    uint32_t   ran_mask;
    uint32_t   fail_mask;
    uint32_t   jobs_submitted;
    uint64_t   last_fence;
    uint64_t   errors_total;
} mvc3_gpu3d_selftest_resp_t;

typedef struct __attribute__((packed)) {
    mvc3_hdr_t hdr;
    uint32_t stage;          /* GPU3D_STAGE_VERTEX or FRAGMENT */
    uint32_t module_bytes;
    /* UMCS module bytes follow */
} mvc3_gpu3d_shader_validate_req_t;

typedef struct __attribute__((packed)) {
    mvc3_hdr_t hdr;
    int32_t status;
} mvc3_gpu3d_shader_validate_resp_t;

typedef struct __attribute__((packed)) {
    mvc3_hdr_t hdr;
    uint32_t angle_bits; /* radians as IEEE-754 float bits */
} mvc3_gpu3d_render_demo_req_t;

typedef struct __attribute__((packed)) {
    mvc3_hdr_t hdr;
    int32_t status;
} mvc3_gpu3d_render_demo_resp_t;

/* ── Generic GPU3D ───────────────────────────────────────────────────
 * A thin, hardware-neutral window onto the GPU3D contract (gpu3d.h).
 *
 *   BO_CREATE / BO_MAP / BO_DESTROY
 *        Buffer objects (linear buffers or images). Handles are per-session
 *        and only valid in this session. BO_MAP gives userland a CPU mapping
 *        (needs GPU3D_BO_CPU_MAP in usage).
 *   SHADER_CREATE / SHADER_DESTROY
 *        UMCS modules supplied by userland, per stage.
 *   SUBMIT
 *        A GPU3D command stream (gpu3d.h, GPU3D_OP_*) in userland memory.
 *        bo / shader operands in the stream are indices into the bo_list /
 *        shader_list that come with the submit; MVC3 resolves the handles,
 *        validates every opcode, length, enum, index, usage and offset, then
 *        queues it. Returns a fence.
 *   FENCE_WAIT
 *        Blocks until a fence signals (or polls with MVC3_FENCE_POLL).
 *   PRESENT
 *        Copies a rectangle of an image BO to the screen and flushes it.
 *        This is scan-out, not composition: the caller renders, waits for
 *        the fence, then presents.
 *        Status 0: the GPU scanned the surface out itself. Status 1: the
 *        BO's CPU memory was copied (only current for a CPU-rendering
 *        backend or a BO created with GPU3D_BO_CPU_MAP). Negative: error.
 *
 * Handles are 32-bit, 0 is invalid. Any pointer in a request is a userland
 * virtual address in the calling process. */

typedef struct __attribute__((packed)) {
    mvc3_hdr_t hdr;
} mvc3_gpu3d_get_caps_req_t;

typedef struct __attribute__((packed)) {
    mvc3_hdr_t hdr;
    int32_t    status;            /* GPU3D_ERR_NOSYS: no 3D backend       */
    uint32_t   abi_version;
    uint32_t   flags;             /* GPU3D_CAPF_*                         */
    uint32_t   max_texture_dim;
    uint32_t   max_render_targets;
    uint32_t   max_vertex_attrs;
    uint32_t   max_stream_dwords;
    uint32_t   max_bos;           /* per session                          */
    uint32_t   max_shaders;       /* per session                          */
    uint32_t   reserved;
    uint64_t   max_bo_bytes;
    uint64_t   vram_bytes;
} mvc3_gpu3d_get_caps_resp_t;

/* Field meanings: gpu3d_bo_desc_t in gpu3d.h. */
typedef struct __attribute__((packed)) {
    mvc3_hdr_t hdr;
    uint64_t   size_bytes;
    uint32_t   usage;             /* GPU3D_BO_*                           */
    uint32_t   placement;         /* gpu3d_placement_t                    */
    uint32_t   format;            /* gpu3d_format_t (images)              */
    uint32_t   width, height;
    uint32_t   mip_levels;
} mvc3_gpu3d_bo_create_req_t;

typedef struct __attribute__((packed)) {
    mvc3_hdr_t hdr;
    int32_t    status;
    uint32_t   handle;
    uint64_t   size_bytes;        /* actual, page-rounded                 */
    uint32_t   pitch_bytes;       /* images                               */
    uint32_t   reserved;
} mvc3_gpu3d_bo_create_resp_t;

typedef struct __attribute__((packed)) {
    mvc3_hdr_t hdr;
    uint32_t   handle;
    uint32_t   reserved;
} mvc3_gpu3d_handle_req_t;        /* BO_MAP, BO_DESTROY, SHADER_DESTROY   */

typedef struct __attribute__((packed)) {
    mvc3_hdr_t hdr;
    int32_t    status;
    uint32_t   pitch_bytes;
    uint64_t   user_addr;
    uint64_t   size_bytes;
} mvc3_gpu3d_bo_map_resp_t;

typedef struct __attribute__((packed)) {
    mvc3_hdr_t hdr;
    uint32_t   stage;             /* GPU3D_STAGE_VERTEX / FRAGMENT        */
    uint32_t   module_bytes;
    uint64_t   module;            /* user VA of the UMCS module           */
} mvc3_gpu3d_shader_create_req_t;

typedef struct __attribute__((packed)) {
    mvc3_hdr_t hdr;
    int32_t    status;
    uint32_t   handle;
} mvc3_gpu3d_shader_create_resp_t;

typedef struct __attribute__((packed)) {
    mvc3_hdr_t hdr;
    uint64_t   stream;            /* user VA: uint32_t[stream_dwords]     */
    uint64_t   bo_list;           /* user VA: uint32_t[bo_count] handles  */
    uint64_t   shader_list;       /* user VA: uint32_t[shader_count]      */
    uint32_t   stream_dwords;
    uint32_t   bo_count;
    uint32_t   shader_count;
    uint32_t   flags;             /* reserved, 0                          */
} mvc3_gpu3d_submit_req_t;

typedef struct __attribute__((packed)) {
    mvc3_hdr_t hdr;
    int32_t    status;
    uint32_t   reserved;
    uint64_t   fence;
} mvc3_gpu3d_submit_resp_t;

#define MVC3_FENCE_POLL 1u        /* do not block; status -110 = pending  */
typedef struct __attribute__((packed)) {
    mvc3_hdr_t hdr;
    uint64_t   fence;
    uint64_t   timeout_ms;        /* 0 = wait forever                     */
    uint32_t   flags;
    uint32_t   reserved;
} mvc3_gpu3d_fence_wait_req_t;

typedef struct __attribute__((packed)) {
    mvc3_hdr_t hdr;
    uint32_t   handle;            /* image BO (B8G8R8A8 / B8G8R8X8)       */
    uint32_t   src_x, src_y, w, h;
    uint32_t   dst_x, dst_y;      /* screen position                      */
    uint32_t   reserved;
} mvc3_gpu3d_present_req_t;

/* BO_DIRTY: the CPU wrote this region of a GPU3D_BO_DIRTY_TRACKED object.
 * Images: texel rect [x0,x1) x [y0,y1). Linear buffers: bytes [x0,x1). */
typedef struct __attribute__((packed)) {
    mvc3_hdr_t hdr;
    uint32_t   handle;
    uint32_t   x0, y0, x1, y1;
    uint32_t   reserved;
} mvc3_gpu3d_bo_dirty_req_t;

/* BO_EXPORT publishes a LIVE sampled image BO for cross-session import.
 * BO_IMPORT maps that shared object into the caller's session as an
 * opaque, sampled-only handle (no CPU mapping or dirty tracking). */
typedef struct __attribute__((packed)) {
    mvc3_hdr_t hdr;
    uint32_t   handle;
    uint32_t   reserved;
} mvc3_gpu3d_bo_export_req_t;

typedef struct __attribute__((packed)) {
    mvc3_hdr_t hdr;
    int32_t    status;
    uint32_t   reserved;
    uint64_t   share_id;
    uint64_t   size_bytes;
    uint32_t   usage;
    uint32_t   placement;
    uint32_t   format;
    uint32_t   width;
    uint32_t   height;
    uint32_t   pitch_bytes;
    uint32_t   mip_levels;
} mvc3_gpu3d_bo_export_resp_t;

typedef struct __attribute__((packed)) {
    mvc3_hdr_t hdr;
    uint64_t   share_id;
} mvc3_gpu3d_bo_import_req_t;

typedef struct __attribute__((packed)) {
    mvc3_hdr_t hdr;
    int32_t    status;
    uint32_t   handle;
    uint64_t   size_bytes;
    uint32_t   pitch_bytes;
    uint32_t   usage;
    uint32_t   format;
    uint32_t   width;
    uint32_t   height;
    uint32_t   placement;
    uint32_t   reserved;
} mvc3_gpu3d_bo_import_resp_t;

typedef struct __attribute__((packed)) {
    mvc3_hdr_t hdr;
    int32_t    status;
} mvc3_gpu3d_status_resp_t;

/* ── mmap offset sentinels ───────────────────────────────────────────
 * Pass as `offset` to dev_mmap() / mvi0_mmap() to select which region
 * of the mvi0 device to map into the calling process's address space.
 *
 * MVC3_OFF_RING     — the command ring (allocated on MAP_RING).
 * MVC3_OFF_FB       — the live framebuffer (MMIO, physically contiguous).
 * MVC3_OFF_BUF_BASE — add the full 64-bit KVA handle from ALLOC_BUF to
 *                     get the per-buffer offset for dev_mmap().
 *                     e.g. offset = MVC3_OFF_BUF_BASE + resp.handle
 * ──────────────────────────────────────────────────────────────────── */
#define MVC3_OFF_RING     0x00000000ULL
#define MVC3_OFF_FB       0x10000000ULL
#define MVC3_OFF_BUF_BASE 0x20000000000ULL  /* 128 GiB — above any 32-bit addr,
                                               below typical kernel heap VA */

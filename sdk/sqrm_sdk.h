#pragma once
/*
 * ModuOS SQRM Third-Party Module SDK (single-header)
 *
 * Goal: allow building .sqrm kernel modules outside the ModuOS source tree.
 * This header intentionally contains only the stable ABI surface used between
 * the kernel module loader and third-party modules.
 *
 * Notes:
 * - A module must export:
 *     - `sqrm_module_desc` (sqrm_module_desc_t or sqrm_module_desc_v2_t)
 *     - `sqrm_module_init(const sqrm_kernel_api_t *api)`
 * - Build as ELF64 ET_DYN with entrypoint `sqrm_module_init`.
 *
 * Capability-gated API availability by module type:
 *
 *   Field                     FS  DRIVE  USB  AUDIO  GPU  NET  HID  GENERIC
 *   -----------------------  --  -----  ---  -----  ---  ---  ---  -------
 *   kmalloc/kfree             Y    Y     Y     Y     Y    Y    Y     Y
 *   com_write_string          Y    Y     Y     Y     Y    Y    Y     Y
 *   sleep_ms / ticks          Y    Y     Y     Y     Y    Y    Y     Y
 *   sqrm_service_*            Y    Y     Y     Y     Y    Y    Y     Y
 *   devfs_register_path       Y    Y     Y     Y     Y    Y    Y     Y
 *   multiboot2_header         Y    Y     Y     Y     Y    Y    Y     Y
 *   dma_alloc/free            -    Y     Y     Y     Y    Y    Y     Y
 *   inb/inw/inl/out*          -    -     -     Y     -    -    -     Y
 *   irq_install_handler       -    -     -     Y     -    -    -     Y
 *   ioremap / _guarded        -    -     -     Y     Y    Y    Y     -
 *   virt_to_phys              -    -     Y     Y     Y    Y    Y     -
 *   pci_*                     -    -     Y     Y     Y    Y    Y     -
 *   pci_cfg_read32/write32    -    -     Y     Y     Y    Y    Y     -
 *   pcie_cfg_*, pci_find_*    -    Y     Y     Y     Y    Y    Y     -     (SDK 1.1)
 *   pci_get_bar_phys/size64   -    Y     Y     Y     Y    Y    Y     -     (SDK 1.1)
 *   pci_msi_*, pci_msix_*     -    Y     Y     Y     Y    Y    Y     -     (SDK 1.2)
 *   pci_msi*_set_cpu          -    Y     Y     Y     Y    Y    Y     -     (SDK 1.3)
 *   gfx_register_framebuffer  -    -     -     -     Y    -    -     -
 *   audio_register_pcm        -    -     -     Y     -    -    -     -
 *   fs_register_driver        Y    -     -     -     -    -    -     -
 *   block_get_info/read/write  Y   -     -     -     -    -    -     Y
 *   input_push_event          -    -     -     -     -    -    Y     -
 *   gfx_get_framebuffer       -    -     -     -     -    -    -     Y
 *   gfx_get_caps              -    -     -     -     -    -    -     Y
 *   gfx_fill_rect             -    -     -     -     -    -    -     Y
 *   gfx_blit_rect             -    -     -     -     -    -    -     Y
 *   gfx_blit_buffer           -    -     -     -     -    -    -     Y
 *   gfx_cursor_move           -    -     -     -     -    -    -     Y
 *   gfx_cursor_show           -    -     -     -     -    -    -     Y
 *   gfx_flush                 -    -     -     -     -    -    -     Y
 *   gfx_set_mode              -    -     -     -     -    -    -     Y
 *   devfs_mmap_region         -    -     -     -     -    -    -     Y
 */

#include <stdint.h>
#include <stddef.h>
#include "sqrm_gpu3d.h"

#ifdef __cplusplus
extern "C" {
#endif

/* ---- SQRM core ---- */

#define SQRM_MODULE_DIR "/ModuOS/System64/md"
#define SQRM_FIRMWARE_DIR "/ModuOS/System64/md/fw"

#define SQRM_ABI_V1 1u
#define SQRM_ABI_V2 2u

/*
 * SDK revision. Separate from the descriptor ABI above (which stays v1/v2 so
 * every existing module keeps loading): this numbers the contents of
 * sqrm_kernel_api_t, which is append-only. A module built against SDK N runs
 * on any kernel >= N. The kernel reports its own revision in
 * sqrm_kernel_api_t.sdk_version.
 *
 *   1.0  base API (through tty_graphics_release)
 *   1.1  PCIe: ECAM config access (4 KiB), capability lookup, 64-bit BARs
 *   1.2  MSI and MSI-X
 *   1.3  MSI/MSI-X CPU targeting
 *   2.0  source-aware input callback signature
 *   2.1  kernel-thread and hotplug helpers
 *   2.2  write-combining framebuffer mapping
 *   2.3  IRQ-safe completion notifications for modules
 *   2.4  shutdown hooks
 *
 * Packed as (major << 16) | minor.
 *
 * IMPORTANT: sdk_version sits at the END of the table. A module built against
 * 1.1 that is loaded by a pre-1.1 kernel would read past the end of that
 * kernel's (smaller) table, so do not use it to detect an old kernel from
 * inside a 1.1 module — ship such a module alongside a kernel that is >= 1.1.
 * What it is good for: a 1.1+ module can compare it against the revision it
 * needs before touching newer members, such as the SDK 1.2 MSI/MSI-X ones.
 */
#define SQRM_SDK_VERSION_MAJOR 2u
#define SQRM_SDK_VERSION_MINOR 4u
#define SQRM_SDK_VERSION ((SQRM_SDK_VERSION_MAJOR << 16) | SQRM_SDK_VERSION_MINOR)
#define SQRM_SDK_VERSION_MAKE(maj, min) ((((uint32_t)(maj)) << 16) | ((uint32_t)(min)))

#ifndef SQRM_ABI_VERSION
// Default to v1 for maximum compatibility; modules can opt into v2.
#define SQRM_ABI_VERSION SQRM_ABI_V1
#endif

#ifndef _SSIZE_T_DEFINED
#define _SSIZE_T_DEFINED
#if defined(__SIZE_TYPE__)
typedef __PTRDIFF_TYPE__ ssize_t;
#else
typedef long ssize_t;
#endif
#endif

#define SQRM_DESC_SYMBOL "sqrm_module_desc"

typedef enum {
    SQRM_TYPE_INVALID = 0,
    SQRM_TYPE_FS      = 1,
    SQRM_TYPE_DRIVE   = 2,
    SQRM_TYPE_USB     = 3,
    SQRM_TYPE_AUDIO   = 4,
    SQRM_TYPE_GPU     = 5,
    SQRM_TYPE_NET     = 6,
    SQRM_TYPE_HID     = 7,
    SQRM_TYPE_GENERIC = 8,
} sqrm_module_type_t;

typedef struct {
    uint32_t abi_version;         /* must match SQRM_ABI_VERSION */
    sqrm_module_type_t type;
    const char *name;             /* short name (e.g., "ext2") */
} sqrm_module_desc_t;

// ABI v2 descriptor (backward-compatible extension)
// NOTE: This struct must start with the ABI v1 fields (abi_version/type/name).
typedef struct {
    // v1 prefix
    uint32_t abi_version; // must be SQRM_ABI_V2
    sqrm_module_type_t type;
    const char *name;

    // v2 additions
    uint16_t class_id;
    uint16_t subclass_id;
    uint16_t dep_count;
    uint16_t flags;
    const char * const *deps; // array of dependency names
} sqrm_module_desc_v2_t;

/* Helper macro to define the required descriptor symbol (ABI v1) */
#define SQRM_DEFINE_MODULE(_type, _name_literal) \
    const sqrm_module_desc_t sqrm_module_desc = { \
        .abi_version = SQRM_ABI_V1, \
        .type = (_type), \
        .name = (_name_literal), \
    }

/* Helper macro to define the required descriptor symbol (ABI v2) */
#define SQRM_DEFINE_MODULE_V2(_type, _name_literal, _class_id, _subclass_id, _dep_count, _deps_ptr) \
    const sqrm_module_desc_v2_t sqrm_module_desc = { \
        .abi_version = SQRM_ABI_V2, \
        .type = (_type), \
        .name = (_name_literal), \
        .class_id = (_class_id), \
        .subclass_id = (_subclass_id), \
        .dep_count = (_dep_count), \
        .flags = 0, \
        .deps = (_deps_ptr), \
    }

/* ---- Minimal blockdev ABI (optional) ---- */

typedef uint32_t blockdev_handle_t;
#define BLOCKDEV_INVALID_HANDLE 0u

typedef enum {
    BLOCKDEV_F_READONLY  = 1u << 0,
    BLOCKDEV_F_REMOVABLE = 1u << 1,
} blockdev_flags_t;

typedef struct {
    uint32_t sector_size;
    uint64_t sector_count;
    uint32_t flags;
    char model[64];
} blockdev_info_t;

typedef struct {
    int (*get_info)(void *ctx, blockdev_info_t *out);
    int (*read)(void *ctx, uint64_t lba, uint32_t count, void *buf, size_t buf_sz);
    int (*write)(void *ctx, uint64_t lba, uint32_t count, const void *buf, size_t buf_sz);
} blockdev_ops_t;

/* ---- Minimal external FS ABI (optional) ---- */

typedef enum {
    FS_TYPE_UNKNOWN   = 0,
    FS_TYPE_FAT32     = 1,
    FS_TYPE_ISO9660   = 2,
    FS_TYPE_EXTERNAL  = 3
} fs_type_t;

typedef struct {
    char name[260];
    uint32_t size;
    int is_directory;
    uint32_t cluster;
} fs_file_info_t;

struct fs_ext_driver_ops;

typedef struct {
    fs_type_t type;
    int handle;
    int valid;

    const struct fs_ext_driver_ops *ext_ops;
    void *ext_ctx;
    char ext_name[16];
} fs_mount_t;

typedef struct fs_dir fs_dir_t;

typedef struct fs_dirent {
    char name[260];
    uint32_t size;
    int is_directory;
    uint32_t reserved;
} fs_dirent_t;

/* External FS driver ops (v1.1: read-write) */
typedef struct fs_ext_driver_ops {
    int (*probe)(int vdrive_id, uint32_t partition_lba);
    int (*mount)(int vdrive_id, uint32_t partition_lba, fs_mount_t *mount);
    void (*unmount)(fs_mount_t *mount);

    int (*mkfs)(int vdrive_id, uint32_t partition_lba, uint32_t partition_sectors, const char *volume_label);

    int (*read_file)(fs_mount_t *mount, const char *path, void *buffer, size_t buffer_size, size_t *bytes_read);
    int (*write_file)(fs_mount_t *mount, const char *path, const void *buffer, size_t size);
    int (*create_file)(fs_mount_t *mount, const char *path, int truncate);
    int (*stat)(fs_mount_t *mount, const char *path, fs_file_info_t *info);
    int (*file_exists)(fs_mount_t *mount, const char *path);
    int (*directory_exists)(fs_mount_t *mount, const char *path);
    int (*list_directory)(fs_mount_t *mount, const char *path);

    int (*mkdir)(fs_mount_t *mount, const char *path);
    int (*rmdir)(fs_mount_t *mount, const char *path);
    int (*unlink)(fs_mount_t *mount, const char *path);
    int (*rename)(fs_mount_t *mount, const char *old_path,
                  const char *new_path);

    fs_dir_t* (*opendir)(fs_mount_t *mount, const char *path);
    int (*readdir)(fs_dir_t *dir, fs_dirent_t *entry);
    void (*closedir)(fs_dir_t *dir);

    // Permissions (optional; currently only used for mdfs). 0 ok, -2 not found.
    int (*get_perm)(fs_mount_t *mount, const char *path, uint32_t *mode, uint32_t *uid, uint32_t *gid);
    int (*set_perm)(fs_mount_t *mount, const char *path, uint32_t mode, uint32_t uid, uint32_t gid);

    // Offset-aware write (optional; appended for ABI compatibility).
    int (*write_file_at)(fs_mount_t *mount, const char *path, const void *buffer,
                         size_t size, size_t offset);
} fs_ext_driver_ops_t;

/* ---- Graphics structures (GPU modules) ---- */

typedef struct {
    uint32_t width;
    uint32_t height;
    uint32_t bpp;
} gfx_mode_t;

typedef enum {
    FB_MODE_TEXT = 0,
    FB_MODE_GRAPHICS = 1,
} framebuffer_mode_t;

typedef enum {
    FB_FMT_UNKNOWN = 0,
    FB_FMT_RGB565 = 1,
    FB_FMT_XRGB8888 = 2,
} framebuffer_format_t;

typedef struct {
    void *addr;             // linear framebuffer virtual address (kernel)
    uint64_t phys_addr;     // physical base address of the framebuffer
    uint64_t size_bytes;    // mapped size in bytes

    uint32_t width;
    uint32_t height;
    uint32_t pitch;         // bytes per scanline
    uint8_t bpp;            // bits per pixel
    framebuffer_format_t fmt;

    // For Multiboot2 RGB framebuffers (fb_type=1): channel field positions.
    uint8_t red_pos, red_mask_size;
    uint8_t green_pos, green_mask_size;
    uint8_t blue_pos, blue_mask_size;
} framebuffer_t;

/* Source scatter-gather descriptor for blit_from_sg32. Must stay
 * layout-identical to gfx_src_sg_t in include/moduos/kernel/gfx.h: the
 * kernel fills it, modules read it. */
typedef enum {
    GFX_SRC_FMT_INVALID  = 0,
    GFX_SRC_FMT_XRGB8888 = 1,
    GFX_SRC_FMT_RGB565   = 2,
} gfx_src_fmt_t;

typedef struct {
    gfx_src_fmt_t fmt;
    uint32_t pitch_bytes;
    uint32_t width;
    uint32_t height;

    /* 4 KiB physical page bases of the backing store. */
    const uint64_t *phys_pages;
    uint32_t page_count;

    /* Byte offset from the start of the image to its (0,0) pixel. */
    uint64_t base_offset;
} gfx_src_sg_t;

/* GPU capability flags — reported in sqrm_gpu_device_t.caps.
 * SQRM_GPU_CAP_BLIT_BUF is MANDATORY: gfx_register_framebuffer will reject
 * any GPU device that does not provide a blit_buffer implementation. */
#define SQRM_GPU_CAP_2D_ACCEL      (1u << 0)  /* Has fill_rect32/blit_rect32      */
#define SQRM_GPU_CAP_3D_TRIANGLES  (1u << 1)  /* Has draw_triangle                */
#define SQRM_GPU_CAP_3D_TEXTURES   (1u << 2)  /* Has draw_textured_triangle       */
#define SQRM_GPU_CAP_HW_CURSOR     (1u << 3)  /* Has cursor hooks                 */
#define SQRM_GPU_CAP_VSYNC         (1u << 4)  /* Supports vsync                   */
#define SQRM_GPU_CAP_BLIT_BUF      (1u << 5)  /* Has blit_buffer (MANDATORY)      */
#define SQRM_GPU_CAP_PROGRAMMABLE  (1u << 6)  /* Has shader_run (UMCS)            */
#define SQRM_GPU_CAP_3D_PIPELINE   (1u << 7)  /* gpu3d ops table is valid         */

/* Programmable shader stage — UMCS (ModuOS's shader ISA). */
typedef enum {
    SQRM_SHADER_STAGE_VERTEX   = 1,
    SQRM_SHADER_STAGE_FRAGMENT = 2,
    SQRM_SHADER_STAGE_COMPUTE  = 3,
} sqrm_shader_stage_t;

typedef uint32_t sqrm_shader_handle_t;
#define SQRM_SHADER_INVALID_HANDLE 0u

typedef struct sqrm_gpu_device {
    framebuffer_t fb;

    /* Optional: push framebuffer updates to hardware.
     * If NULL, fb.addr is assumed to be directly scanned out. */
    void (*flush)(const framebuffer_t *fb, uint32_t x, uint32_t y, uint32_t w, uint32_t h);

    /* Optional hardware cursor hooks (ARGB8888 pixels). */
    int (*cursor_set_argb32)(uint32_t w, uint32_t h, int32_t hot_x, int32_t hot_y, const uint32_t *pixels_argb);
    int (*cursor_move)(int32_t x, int32_t y);
    int (*cursor_show)(int visible);

    /* Optional 2D acceleration hooks (thread-context only, fb.bpp==32). */
    int (*fill_rect32_native)(const framebuffer_t *fb, uint32_t x, uint32_t y, uint32_t w, uint32_t h, uint32_t native_pixel);
    int (*blit_rect32)(const framebuffer_t *fb, uint32_t src_x, uint32_t src_y, uint32_t dst_x, uint32_t dst_y, uint32_t w, uint32_t h);
    int (*blit_from_sg32)(const framebuffer_t *fb, const gfx_src_sg_t *src,
                          uint32_t src_x, uint32_t src_y,
                          uint32_t dst_x, uint32_t dst_y,
                          uint32_t w, uint32_t h);

    /* Optional 3D acceleration hooks. */
    int (*draw_triangle)(const framebuffer_t *fb,
                         int32_t x0, int32_t y0, uint32_t color0,
                         int32_t x1, int32_t y1, uint32_t color1,
                         int32_t x2, int32_t y2, uint32_t color2);
    int (*draw_textured_triangle)(const framebuffer_t *fb,
                                  int32_t x0, int32_t y0, float u0, float v0,
                                  int32_t x1, int32_t y1, float u1, float v1,
                                  int32_t x2, int32_t y2, float u2, float v2,
                                  uint32_t texture_id);

    /* Optional programmable-shader hook (present iff
     * caps & SQRM_GPU_CAP_PROGRAMMABLE). Executes a UMCS shader binary
     * that has ALREADY been validated by the kernel-side loader before
     * this is called — this hook trusts umcs_binary/umcs_size and does
     * not re-check module header or instruction structure itself.
     *
     * buffers[]/buffer_count are raw I/O pointers; index meaning (which
     * slot is input vs output) is a convention agreed between the
     * caller and the shader, not interpreted here. invocation_count is
     * how many times to run the shader (once per pixel/vertex/compute
     * item); the interpreter exposes the invocation index to the
     * shader via a reserved register.
     *
     * Returns 0 on success, negative on failure (unsupported stage,
     * invocation_count too large, opcode this backend can't execute).
     * A software interpreter is an acceptable first implementation. */
    int (*shader_run)(const uint8_t *umcs_binary, size_t umcs_size,
                      sqrm_shader_stage_t stage,
                      void *buffers[], uint32_t buffer_count,
                      uint32_t invocation_count);

    /* MANDATORY: copy an external pixel buffer into the framebuffer at
     * (dst_x, dst_y) for a region of (w x h) pixels, then push the dirty
     * rect to hardware (equivalent to a flush of that region).
     *
     * src_pixels points at the first pixel to copy — the caller (MVC3/
     * compositor) has already applied any src_x/src_y offset.
     * src_pitch is the byte stride of the source buffer.
     *
     * Must not be NULL — gfx_register_framebuffer rejects devices that
     * omit this.  A simple software row-copy fallback is acceptable. */
    int (*blit_buffer)(const framebuffer_t *fb,
                       uint32_t dst_x, uint32_t dst_y,
                       const void *src_pixels, uint32_t src_pitch,
                       uint32_t w, uint32_t h);

    /* Optional mode control. */
    int (*set_mode)(uint32_t width, uint32_t height, uint32_t bpp);
    int (*enumerate_modes)(gfx_mode_t *out_modes, uint32_t max_modes);

    /* Capability flags — see SQRM_GPU_CAP_* above.
     * SQRM_GPU_CAP_BLIT_BUF is set automatically by the kernel when
     * blit_buffer is non-NULL; GPU LKMs should set it explicitly too. */
    uint32_t caps;

    /* Optional: called on shutdown/unload. */
    void (*shutdown)(void);

    /* ---- Appended members. Everything above is the frozen legacy
     * layout; the kernel copies only that much unless
     * caps & SQRM_GPU_CAP_3D_PIPELINE is set. ---- */

    /* 3D pipeline backend ops (see sqrm_gpu3d.h). Valid iff
     * caps & SQRM_GPU_CAP_3D_PIPELINE. Set ops.abi_version and ops.size. */
    sqrm_gpu3d_ops_t gpu3d;
} sqrm_gpu_device_t;

/* Kernel-owned completion object for one-to-many IRQ notifications. */
typedef struct sqrm_irq_completion {
    volatile uint32_t sequence;
    volatile uint32_t queued;
    struct sqrm_irq_completion *pending_next;
} sqrm_irq_completion_t;

/* ---- Optional shared service ABIs (exported via sqrm_service_register/get) ---- */

// Network service API (L2 NIC API). Return negative errno on failure.
typedef struct {
    int (*get_link_up)(void);
    int (*get_mtu)(uint32_t *out);
    int (*get_mac)(uint8_t out_mac[6]);
    int (*tx_frame)(const void *frame, size_t len);
    int (*rx_poll)(void *out_frame, size_t out_cap, size_t *out_len);
    int (*rx_consume)(void);
} sqrm_net_api_v1_t;

// USB service API (minimal core).
typedef struct {
    int (*get_controller_count)(void);
    int (*get_device_count)(void);
    int (*enumerate)(void);
} sqrm_usb_api_v1_t;

// HID service API (minimal).
typedef struct {
    int (*get_keyboard_present)(void);
    int (*get_mouse_present)(void);
} sqrm_hid_api_v1_t;

typedef enum {
    SQRM_USB_SPEED_LOW  = 1,
    SQRM_USB_SPEED_FULL = 2,
    SQRM_USB_SPEED_HIGH = 3,
} sqrm_usb_speed_t;

typedef enum {
    SQRM_USB_XFER_CONTROL   = 1,
    SQRM_USB_XFER_BULK      = 2,
    SQRM_USB_XFER_INTERRUPT = 3,
} sqrm_usb_xfer_type_t;

typedef struct {
    uint8_t  bmRequestType;
    uint8_t  bRequest;
    uint16_t wValue;
    uint16_t wIndex;
    uint16_t wLength;
} __attribute__((packed)) sqrm_usb_setup_packet_t;

typedef struct {
    uint8_t dev_addr;
    uint8_t endpoint;
    uint8_t speed;
    uint8_t xfer_type;
    sqrm_usb_setup_packet_t setup;
    void   *data;
    uint32_t length;
    uint8_t direction_in;
    int32_t status;
    uint32_t actual_length;
} sqrm_usb_transfer_v1_t;

typedef uint32_t sqrm_usb_xfer_handle_t;
#define SQRM_USB_XFER_INVALID_HANDLE 0u

typedef struct {
    uint8_t bus, device, function;
    uint8_t irq_line;
    uint16_t io_base;
} sqrm_uhci_controller_info_v1_t;

typedef struct {
    int (*get_controller_count)(void);
    int (*get_controller_info)(int index, sqrm_uhci_controller_info_v1_t *out);
    sqrm_usb_xfer_handle_t (*submit)(int controller_index, sqrm_usb_transfer_v1_t *xfer);
    int (*wait)(sqrm_usb_xfer_handle_t handle, uint32_t timeout_ms);
    int (*cancel)(sqrm_usb_xfer_handle_t handle);
} sqrm_usbctl_uhci_api_v1_t;

/* ---- Kernel API table passed to modules ---- */

typedef struct {
    void    *virt;
    uint64_t phys;
    size_t   size;
} sqrm_dma_buffer_t;

typedef enum {
    AUDIO_FMT_S16_LE = 1,
    AUDIO_FMT_S32_LE = 2,
    AUDIO_FMT_F32_LE = 3,
} audio_format_t;

typedef struct {
    uint32_t sample_rate;
    uint16_t channels;
    audio_format_t format;
} audio_pcm_config_t;

typedef struct {
    char name[32];
    uint32_t flags;
    audio_pcm_config_t preferred;
} audio_device_info_t;

typedef struct {
    int (*open)(void *ctx);
    int (*set_config)(void *ctx, const audio_pcm_config_t *cfg);
    long (*write)(void *ctx, const void *buf, size_t bytes);
    int (*drain)(void *ctx);
    int (*close)(void *ctx);
    int (*get_info)(void *ctx, audio_device_info_t *out);
} audio_pcm_ops_t;

/* ---- PCI / PCIe ---------------------------------------------------------
 * The PCI entry points of sqrm_kernel_api_t hand out `void *`; this is the
 * layout behind it (identical to the kernel's pci_device_t). Prefixed so it
 * cannot clash with a module's own pci_device_t. Fields from `segment` onward
 * were added in SDK 1.1 and are zero/unset on a pre-1.1 kernel.
 */
typedef struct {
    uint8_t bus;
    uint8_t device;
    uint8_t function;

    uint16_t vendor_id;
    uint16_t device_id;

    uint8_t class_code;
    uint8_t subclass;
    uint8_t prog_if;
    uint8_t revision_id;

    uint8_t header_type;
    uint8_t interrupt_line;
    uint8_t interrupt_pin;

    uint32_t bar[6];       /* masked base; 32-bit view (upper half of a 64-bit BAR is NOT merged in) */
    uint32_t bar_size[6];  /* saturates at 0xFFFFFFFF */
    uint8_t  bar_type[6];  /* 0 = memory, 1 = I/O */

    uint16_t command;
    uint16_t status;

    /* ---- SDK 1.1 ---- */
    uint16_t segment;
    uint8_t  cap_ptr;          /* first legacy capability, 0 = none */
    uint8_t  pcie_cap;         /* offset of the PCI Express capability, 0 = not PCIe */
    uint8_t  pcie_type;        /* SQRM_PCIE_TYPE_* (valid iff pcie_cap) */
    uint8_t  pcie_cap_ver;
    uint8_t  link_speed;       /* SQRM_PCIE_LINK_SPEED_*, 0 = n/a */
    uint8_t  link_width;       /* x1, x2, ... 0 = n/a */
    uint8_t  max_link_speed;
    uint8_t  max_link_width;
    uint8_t  secondary_bus;    /* bridges only */
    uint8_t  subordinate_bus;  /* bridges only */
    uint8_t  ext_cfg;          /* 1 = 4 KiB extended config space reachable */
    uint8_t  reserved0;
    uint8_t  bar_flags[6];     /* SQRM_PCI_BARF_* */
    uint64_t bar64[6];         /* full 64-bit base (bar64[i+1] == 0 for a 64-bit BAR at i) */
    uint64_t bar_size64[6];    /* full size; also set for BARs the firmware left unassigned */
} sqrm_pci_device_t;

#define SQRM_PCI_BARF_IS64        0x01u
#define SQRM_PCI_BARF_PREFETCH    0x02u
#define SQRM_PCI_BARF_UNASSIGNED  0x04u

#define SQRM_PCI_STATUS_CAP_LIST  0x0010u

/* Legacy capability IDs (pci_find_capability) */
#define SQRM_PCI_CAP_ID_PM        0x01u
#define SQRM_PCI_CAP_ID_MSI       0x05u
#define SQRM_PCI_CAP_ID_VNDR      0x09u   /* vendor specific (virtio) */
#define SQRM_PCI_CAP_ID_EXP       0x10u   /* PCI Express */
#define SQRM_PCI_CAP_ID_MSIX      0x11u

/* PCIe extended capability IDs (pci_find_ext_capability) */
#define SQRM_PCIE_EXT_CAP_ID_AER    0x0001u
#define SQRM_PCIE_EXT_CAP_ID_DSN    0x0003u
#define SQRM_PCIE_EXT_CAP_ID_ARI    0x000Eu
#define SQRM_PCIE_EXT_CAP_ID_SRIOV  0x0010u
#define SQRM_PCIE_EXT_CAP_ID_REBAR  0x0015u
#define SQRM_PCIE_EXT_CAP_ID_LTR    0x0018u
#define SQRM_PCIE_EXT_CAP_ID_L1SS   0x001Eu

/* PCI Express capability: register offsets (relative to sqrm_pci_device_t.pcie_cap) */
#define SQRM_PCIE_CAP_FLAGS   0x02u
#define SQRM_PCIE_CAP_DEVCAP  0x04u
#define SQRM_PCIE_CAP_DEVCTL  0x08u
#define SQRM_PCIE_CAP_DEVSTA  0x0Au
#define SQRM_PCIE_CAP_LNKCAP  0x0Cu
#define SQRM_PCIE_CAP_LNKCTL  0x10u
#define SQRM_PCIE_CAP_LNKSTA  0x12u

/* PCIe device/port types (sqrm_pci_device_t.pcie_type) */
#define SQRM_PCIE_TYPE_ENDPOINT         0x0u
#define SQRM_PCIE_TYPE_LEGACY_ENDPOINT  0x1u
#define SQRM_PCIE_TYPE_ROOT_PORT        0x4u
#define SQRM_PCIE_TYPE_UPSTREAM         0x5u
#define SQRM_PCIE_TYPE_DOWNSTREAM       0x6u
#define SQRM_PCIE_TYPE_PCI_BRIDGE       0x7u
#define SQRM_PCIE_TYPE_PCIE_BRIDGE      0x8u
#define SQRM_PCIE_TYPE_RC_ENDPOINT      0x9u
#define SQRM_PCIE_TYPE_RC_EVENT_COLL    0xAu

/* Link speed codes */
#define SQRM_PCIE_LINK_SPEED_2_5GT  1u
#define SQRM_PCIE_LINK_SPEED_5GT    2u
#define SQRM_PCIE_LINK_SPEED_8GT    3u
#define SQRM_PCIE_LINK_SPEED_16GT   4u
#define SQRM_PCIE_LINK_SPEED_32GT   5u
#define SQRM_PCIE_LINK_SPEED_64GT   6u

typedef struct sqrm_kernel_api {
    uint32_t abi_version;
    sqrm_module_type_t module_type;
    const char *module_name;

    /* Logging — always available */
    int (*com_write_string)(uint16_t port, const char *s);

    /* Memory — always available */
    void *(*kmalloc)(size_t sz);
    void (*kfree)(void *p);

    /* DMA — ~~AUDIO modules only; NULL for all other types.~~ 
    ALL SQRM Types can use DMA.
    */
    int (*dma_alloc)(sqrm_dma_buffer_t *out, size_t size, size_t align);
    void (*dma_free)(sqrm_dma_buffer_t *buf);

    /* Port I/O — AUDIO modules only; NULL for all other types. */
    uint8_t  (*inb)(uint16_t port);
    uint16_t (*inw)(uint16_t port);
    uint32_t (*inl)(uint16_t port);
    void (*outb)(uint16_t port, uint8_t val);
    void (*outw)(uint16_t port, uint16_t val);
    void (*outl)(uint16_t port, uint32_t val);

    /* IRQ — AUDIO modules only; NULL for all other types. */
    int (*irq_install_handler)(int irq, void (*handler)(void));
    void (*irq_uninstall_handler)(int irq);
    // Deprecated: the kernel sends the EOI after the handler returns, so
    // this is a no-op. Handlers must not rely on it.
    void (*pic_send_eoi)(uint8_t irq);

    /* Timing — always available */
    uint64_t (*get_system_ticks)(void);
    uint64_t (*ticks_to_ms)(uint64_t ticks);
    uint64_t (*ms_to_ticks)(uint64_t ms);
    void (*sleep_ms)(uint64_t ms);

    /* VFS — FS modules only */
    int (*fs_register_driver)(const char *name, const fs_ext_driver_ops_t *ops);

    /* DEVFS — always available */
    int (*devfs_register_path)(const char *path, const void *ops, void *ctx);

    /* Multiboot2 header — raw pointer to the MB2 info struct from the bootloader. */
    const void *multiboot2_header;

    /* Input injection — HID modules only */
    /* HID source IDs are 1..16 and remain stable through release events. */
    void (*input_push_event)(const void *event, uint32_t source_id);

    /* Graphics registration — GPU modules only.
     * Takes a fully populated sqrm_gpu_device_t; rejects devices with
     * NULL blit_buffer (returns non-zero on failure). */
    int (*gfx_register_framebuffer)(const sqrm_gpu_device_t *gpu_dev);
    int (*gfx_update_framebuffer)(const void *fb);

    /* PCI — AUDIO, GPU, NET, USB, HID modules; NULL for FS, DRIVE, GENERIC. */
    int (*pci_get_device_count)(void);
    void* (*pci_get_device)(int index);
    void* (*pci_find_device)(uint16_t vendor_id, uint16_t device_id);
    void (*pci_enable_memory_space)(void *dev);
    void (*pci_enable_io_space)(void *dev);
    void (*pci_enable_bus_mastering)(void *dev);

    /* PCI config space — AUDIO, NET, USB, HID only; NULL for GPU */
    uint32_t (*pci_cfg_read32)(uint8_t bus, uint8_t device, uint8_t function, uint8_t offset);
    void (*pci_cfg_write32)(uint8_t bus, uint8_t device, uint8_t function, uint8_t offset, uint32_t value);

    /* MMIO mapping — AUDIO, GPU, NET, USB, HID modules */
    void* (*ioremap)(uint64_t phys_addr, uint64_t size);
    void* (*ioremap_guarded)(uint64_t phys_addr, uint64_t size);

    /* Address translation — AUDIO, NET, USB, HID modules. */
    uint64_t (*virt_to_phys)(uint64_t virt);

    /* Blockdev — FS and GENERIC modules only */
    int (*block_get_info)(blockdev_handle_t h, blockdev_info_t *out);
    int (*block_read)(blockdev_handle_t h, uint64_t lba, uint32_t count, void *buf, size_t buf_sz);
    int (*block_write)(blockdev_handle_t h, uint64_t lba, uint32_t count, const void *buf, size_t buf_sz);
    int (*block_get_handle_for_vdrive)(int vdrive_id, blockdev_handle_t *out_handle);
    int (*block_register)(const void *ops, void *ctx, blockdev_handle_t *out_handle);

    /* Audio — AUDIO modules only */
    int (*audio_register_pcm)(const char *dev_name, const audio_pcm_ops_t *ops, void *ctx);

    /* SQRM services — always available */
    int (*sqrm_service_register)(const char *service_name, const void *api_ptr, size_t api_size);
    const void* (*sqrm_service_get)(const char *service_name, size_t *out_size);

    /* System info — always available */
    const char *(*get_gpu_driver_name)(void);
    const char *(*get_smbios_field)(int field); /* 0=mfr 1=product 2=bios_vendor 3=bios_version */
    uint64_t (*phys_total_frames)(void);
    uint64_t (*phys_count_free_frames)(void);

    /* GPU access — GENERIC modules only; NULL if no GPU registered. */
    const framebuffer_t *(*gfx_get_framebuffer)(void);
    uint32_t (*gfx_get_caps)(void);
    int (*gfx_fill_rect)(uint32_t x, uint32_t y, uint32_t w, uint32_t h, uint32_t pixel);
    int (*gfx_blit_rect)(uint32_t src_x, uint32_t src_y, uint32_t dst_x, uint32_t dst_y, uint32_t w, uint32_t h);
    int (*gfx_cursor_move)(int32_t x, int32_t y);
    int (*gfx_cursor_show)(int visible);
    int (*gfx_flush)(uint32_t x, uint32_t y, uint32_t w, uint32_t h);
    int (*gfx_set_mode)(uint32_t width, uint32_t height, uint32_t bpp);

    /* Copy an external pixel buffer into the active framebuffer — GENERIC only.
     * Kernel wrapper for the active GPU's blit_buffer hook. */
    int (*gfx_blit_buffer)(uint32_t dx, uint32_t dy, uint32_t w, uint32_t h,
                           const void *src_buf, uint32_t src_stride);

    /* Programmable shaders — GENERIC modules only; NULL if no GPU
     * registered or the active GPU lacks SQRM_GPU_CAP_PROGRAMMABLE.
     * Kernel wrapper for the active GPU's shader_run hook. The caller
     * (MVC3 or similar) is responsible for the umcs_binary having
     * already passed validation before this is called. */
    int (*gfx_shader_dispatch)(const uint8_t *umcs_binary, size_t umcs_size,
                               sqrm_shader_stage_t stage,
                               void *buffers[], uint32_t buffer_count,
                               uint32_t invocation_count);

    void *(*devfs_mmap_region)(uint64_t phys_or_virt, size_t size,
                               int prot, int is_phys);

    int (*usercopy_from_user)(void *kernel_dst, const void *user_src, size_t n);
    int (*usercopy_to_user)(void *user_dst, const void *kernel_src, size_t n);
    int (*usercopy_string_from_user)(char *kernel_dst, const char *user_src, size_t max_len);

    void (*panic_system)(const char* title, const char* message, const char* tips, const char* err_cat, const char* err_code, int reboot_delay);

    // IRQ with explicit trigger/polarity. Appended at the end to keep older
    // layouts valid. flags: bit0 = level triggered, bit1 = active low
    // (IRQ_FLAG_PCI = 0x3, what PCI INTx wants); 0 = ISA default.
    // Returns 0 on success, -1 if the line could not be claimed.
    int (*irq_install_handler_flags)(int irq, void (*handler)(void), uint32_t flags);

    /* NET firmware sidecar access, limited to SQRM_MODULE_DIR. */
    int (*fs_read_module_file)(const char *filename, void *buffer,
                               size_t capacity, size_t *bytes_read);

    int (*fs_read_firmware_file)(const char *filename, void *buffer,
                       size_t capacity, size_t *bytes_read);  

    // Shared IRQ handlers return 0 when they handled the interrupt or -1
    // when dispatch should try the next shared handler.
    int (*register_shared_irq)(int irq, int (*handler)(void), uint32_t flags);

    /* Runs the gpu3d queue/worker self-test against the active backend.
     * Thread context only: it blocks on fences. Returns 0 when the test ran
     * (inspect out->fail_mask), negative GPU3D_ERR_* when it could not. */
    int (*gpu3d_selftest)(gpu3d_selftest_result_t *out);
    int (*gpu3d_shader_validate)(uint32_t stage, const uint8_t *umcs,
                                 size_t size);
    int (*gpu3d_render_demo)(uint32_t *pixels, uint32_t width,
                             uint32_t height, uint32_t pitch_bytes,
                             uint32_t angle_bits);
    /* Generic GPU3D access for MVC3 (no knowledge of what the caller draws).
     * gpu3d_get_ops: active backend ops, or NULL when there is no 3D backend.
     * gpu3d_submit:  queues one validated job on the in-order worker; retire
     *                (may be NULL) runs on the worker before the fence
     *                signals. Returns 0 or a negative GPU3D_ERR_*.
     * gpu3d_fence_wait: timeout_ms == 0 waits forever; 0, -110 on timeout,
     *                GPU3D_ERR_INVAL for a never-issued fence.
     * gpu3d_fence_signaled: 1 signalled, 0 pending. */
    const sqrm_gpu3d_ops_t *(*gpu3d_get_ops)(void);
    int (*gpu3d_submit)(const gpu3d_job_t *job,
                        void (*retire)(void *cookie, uint64_t fence, int status),
                        void *cookie, uint64_t *out_fence);
    int (*gpu3d_fence_wait)(uint64_t fence, uint64_t timeout_ms);
    int (*gpu3d_fence_signaled)(uint64_t fence);

    /* Upload a cursor image to the active GPU; GENERIC only. */
    int (*gfx_cursor_set)(uint32_t w, uint32_t h, int32_t hot_x, int32_t hot_y,
                          const uint32_t *pixels_argb);

    /* Enumerate supported display modes; returns count or negative error. */
    int (*gfx_enumerate_modes)(gfx_mode_t *out_modes, uint32_t max_modes);

    /* TTY/VT graphics ownership — GENERIC modules only.
     * tty_vt_active: returns currently active VT number (1..TTY_NUM_VT), 0 if none.
     * tty_graphics_acquire: acquire exclusive graphics on VT `vt` (1..TTY_NUM_VT).
     * tty_graphics_release: release one graphics reference on VT `vt`. */
    int (*tty_vt_active)(void);
    void (*tty_graphics_acquire)(int vt);
    void (*tty_graphics_release)(int vt);

    /* ================================================================
     * SDK 1.1 — appended; modules built against an older SDK never see it.
     * A module that may run on an older kernel must NULL-check each pointer
     * it uses (they are NULL for module types without PCI access).
     * ================================================================ */

    /* SQRM_SDK_VERSION of the kernel that built this table. Always set. */
    uint32_t sdk_version;

    /* PCI Express config access — same module types that get pci_cfg_read32.
     * ECAM-backed (offsets 0..4095) when ACPI MCFG describes the bus, else the
     * legacy 0xCF8/0xCFC path (offsets 0..255; anything above reads as
     * all-ones and writes are dropped). `segment` must be 0 today.
     * The 8/16-bit variants are real narrow accesses: writing COMMAND via
     * pcie_cfg_write16 does not touch STATUS, unlike a dword read-modify-write
     * through pci_cfg_write32, which clears any write-1-to-clear status bits. */
    uint32_t (*pcie_cfg_read32)(uint16_t segment, uint8_t bus, uint8_t device, uint8_t function, uint16_t offset);
    uint16_t (*pcie_cfg_read16)(uint16_t segment, uint8_t bus, uint8_t device, uint8_t function, uint16_t offset);
    uint8_t  (*pcie_cfg_read8) (uint16_t segment, uint8_t bus, uint8_t device, uint8_t function, uint16_t offset);
    void (*pcie_cfg_write32)(uint16_t segment, uint8_t bus, uint8_t device, uint8_t function, uint16_t offset, uint32_t value);
    void (*pcie_cfg_write16)(uint16_t segment, uint8_t bus, uint8_t device, uint8_t function, uint16_t offset, uint16_t value);
    void (*pcie_cfg_write8) (uint16_t segment, uint8_t bus, uint8_t device, uint8_t function, uint16_t offset, uint8_t value);

    /* Non-zero when 4 KiB extended config space is reachable (ECAM mapped). */
    int (*pcie_ecam_available)(void);

    /* Capability lookup: config offset of the capability, or 0 if absent.
     * `dev` is the pointer returned by pci_get_device()/pci_find_device().
     * pci_find_ext_capability only succeeds when sqrm_pci_device_t.ext_cfg. */
    uint8_t  (*pci_find_capability)(void *dev, uint8_t cap_id);
    uint16_t (*pci_find_ext_capability)(void *dev, uint16_t cap_id);

    /* 64-bit aware BAR access (bar[]/bar_size[] stay 32-bit).
     * pci_get_bar_phys returns 0 for I/O, unimplemented or unassigned BARs;
     * map the result with ioremap(). */
    uint64_t (*pci_get_bar_phys)(void *dev, int bar_num);
    uint64_t (*pci_get_bar_size64)(void *dev, int bar_num);

    /* ---- SDK 1.2: MSI / MSI-X ----
     * Require sdk_version >= SQRM_SDK_VERSION_MAKE(1, 2). Handlers run in IRQ
     * context, receive `ctx`, and must not send an EOI. The enable functions
     * return -1 if the device or platform cannot do it; use INTx then.
     *
     * pci_msi_enable: one vector, live on return; INTx is disabled.
     * pci_msix_enable: nvec vectors (all or nothing), every entry masked until
     * pci_msix_set_handler() installs its handler and unmasks it. */
    int  (*pci_msi_enable)(void *dev, void (*handler)(void *ctx), void *ctx);
    void (*pci_msi_disable)(void *dev);
    int  (*pci_msix_table_size)(void *dev);   /* 0 = no MSI-X */
    int  (*pci_msix_enable)(void *dev, int nvec);
    int  (*pci_msix_set_handler)(void *dev, int entry,
                                 void (*handler)(void *ctx), void *ctx);
    int  (*pci_msix_set_masked)(void *dev, int entry, int masked);
    void (*pci_msix_disable)(void *dev);

    /* SDK 1.3: retarget to logical CPU `cpu` (0 = BSP). -1 if it is not
     * running; APs come up after boot-time module loading. */
    int  (*pci_msi_set_cpu)(void *dev, uint32_t cpu);
    int  (*pci_msix_set_cpu)(void *dev, int entry, uint32_t cpu);

    /* SDK 2.1: hotplug. */
    /* DRIVE modules: unmounts and removes a drive added by block_register(). */
    int  (*block_unregister)(uint32_t handle);
    /* Kernel threads. One created during module init starts once boot is
     * over; it ends when `fn` returns. Returns 0 on success. */
    int  (*kthread_create)(const char *name, void (*fn)(void *arg), void *arg);
    /* Sleeps without monopolising the CPU on such a thread. */
    void (*kthread_sleep_ms)(uint64_t ms);
    /* The filesystem lock (recursive). Hold it to keep a thread's device
     * work from interleaving with filesystem I/O. Pass fs_lock()'s result
     * to fs_unlock(). */
    int  (*fs_lock)(void);
    void (*fs_unlock)(int token);

    /* SDK 2.2: GPU modules only. Like ioremap(), but write-combining, for
     * framebuffers. NULL if the CPU has no PAT. */
    void *(*ioremap_wc)(uint64_t phys_addr, uint64_t size);

    /* SDK 2.3: one-to-many completion notifications. init and wait are for
     * process context; signal is IRQ-safe and defers wakeups to a scheduler
     * tick. Keep the object alive while a signal may be pending. A waiter
     * snapshots sequence before starting work, then waits for it to change.
     * A zero timeout waits indefinitely; wait returns 0 when signaled, 1 on
     * timeout, and -1 when sleeping is unavailable. */
    void (*irq_completion_init)(sqrm_irq_completion_t *completion);
    uint32_t (*irq_completion_snapshot)(
        const sqrm_irq_completion_t *completion);
    void (*irq_completion_signal)(sqrm_irq_completion_t *completion);
    int (*irq_completion_wait)(sqrm_irq_completion_t *completion,
                               uint32_t sequence, uint64_t timeout_ms);

    /* SDK 2.4: run `fn` before the machine powers off or reboots.
     * Returns 0 on success. The module must stay loaded. */
    int (*register_shutdown_hook)(void (*fn)(void));

} sqrm_kernel_api_t;

typedef int (*sqrm_module_init_fn)(const sqrm_kernel_api_t *api);

#ifdef __cplusplus
}
#endif

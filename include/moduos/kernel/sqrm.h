#pragma once

#include <stdint.h>
#include <stddef.h>

#ifdef __cplusplus
extern "C" {
#endif

#define SQRM_MODULE_DIR "/ModuOS/System64/md"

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

// ABI v1 module descriptor (still supported)
typedef struct {
    uint32_t abi_version;
    sqrm_module_type_t type;
    const char *name;
} sqrm_module_desc_t;

// ABI v2 module descriptor (backward-compatible extension)
// NOTE: This struct must start with the ABI v1 fields (abi_version/type/name).
typedef struct {
    // v1 prefix
    uint32_t abi_version;       // must be 2 for this struct
    sqrm_module_type_t type;
    const char *name;

    // v2 additions
    uint16_t class_id;          // optional grouping (e.g. USB core vs controllers)
    uint16_t subclass_id;       // optional sub-class identifier
    uint16_t dep_count;         // number of required dependencies
    uint16_t flags;             // reserved for future use

    // Array of required dependency module names (each must match another module's desc.name)
    const char * const *deps;
} sqrm_module_desc_v2_t;

#define SQRM_ABI_V1 1u
#define SQRM_ABI_V2 2u

#ifndef SQRM_ABI_VERSION
// In-tree modules use the kernel header; default to ABI v1.
#define SQRM_ABI_VERSION SQRM_ABI_V1
#endif

// Every module must export this symbol.
#define SQRM_DESC_SYMBOL "sqrm_module_desc"

// Convenience macros for defining module descriptors.
// (Also available in the third-party SDK header.)
#define SQRM_DEFINE_MODULE(_type, _name_literal) \
    __attribute__((used)) \
    const sqrm_module_desc_t sqrm_module_desc = { \
        .abi_version = SQRM_ABI_V1, \
        .type = (_type), \
        .name = (_name_literal), \
    }

#define SQRM_DEFINE_MODULE_V2(_type, _name_literal, _class_id, _subclass_id, _dep_count, _deps_ptr) \
    __attribute__((used)) \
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
#include "moduos/kernel/blockdev.h"

// Forward declaration to avoid pulling in full events.h here.
typedef struct Event Event;
#include "moduos/fs/fs.h" // fs_ext_driver_ops_t
#include "moduos/kernel/audio.h"
#include "moduos/kernel/dma.h"
#include "moduos/kernel/io/io.h"
#include "moduos/drivers/PCI/pci.h"

#include "moduos/drivers/graphics/framebuffer.h"
#include "moduos/drivers/graphics/gfx_mode.h"

#include "moduos/kernel/gfx.h" /* gfx_src_sg_t */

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
    // Optional: called after drawing into fb.addr to push updates to hardware.
    // If NULL, fb.addr is assumed to be directly scanned out.
    void (*flush)(const framebuffer_t *fb, uint32_t x, uint32_t y, uint32_t w, uint32_t h);

    /* ------------------------------------------------------------
     * Optional hardware cursor hooks.
     * If provided, the kernel can move/show the cursor without repainting the framebuffer.
     * Pixels are ARGB8888 (0xAARRGGBB).
     * Return 0 on success.
     * ------------------------------------------------------------ */
    int (*cursor_set_argb32)(uint32_t w, uint32_t h, int32_t hot_x, int32_t hot_y, const uint32_t *pixels_argb);
    int (*cursor_move)(int32_t x, int32_t y);
    int (*cursor_show)(int visible);

    /* ------------------------------------------------------------
     * Optional 2D acceleration hooks (thread-context only).
     * These are enabled by default when provided and fb.bpp==32.
     * All colors are native pixels for the current fb format (max speed).
     * Return 0 on success, negative on failure.
     * ------------------------------------------------------------ */
    int (*fill_rect32_native)(const framebuffer_t *fb, uint32_t x, uint32_t y, uint32_t w, uint32_t h, uint32_t native_pixel);
    int (*blit_rect32)(const framebuffer_t *fb, uint32_t src_x, uint32_t src_y, uint32_t dst_x, uint32_t dst_y, uint32_t w, uint32_t h);
    int (*blit_from_sg32)(const framebuffer_t *fb, const gfx_src_sg_t *src,
                          uint32_t src_x, uint32_t src_y,
                          uint32_t dst_x, uint32_t dst_y,
                          uint32_t w, uint32_t h);

    /* ------------------------------------------------------------
     * Optional 3D acceleration hooks (future).
     * For basic triangle rasterization and vertex processing.
     * Return 0 on success, negative on failure.
     * ------------------------------------------------------------ */
    int (*draw_triangle)(const framebuffer_t *fb, 
                        int32_t x0, int32_t y0, uint32_t color0,
                        int32_t x1, int32_t y1, uint32_t color1,
                        int32_t x2, int32_t y2, uint32_t color2);
    
    int (*draw_textured_triangle)(const framebuffer_t *fb,
                                 int32_t x0, int32_t y0, float u0, float v0,
                                 int32_t x1, int32_t y1, float u1, float v1,
                                 int32_t x2, int32_t y2, float u2, float v2,
                                 uint32_t texture_id);

    /* ------------------------------------------------------------
     * Optional programmable shader hook (thread-context only).
     * Present iff caps & SQRM_GPU_CAP_PROGRAMMABLE.
     *
     * Executes a UMCS shader binary that has ALREADY been validated
     * by the kernel-side loader before this is called — this hook
     * trusts umcs_binary/umcs_size and does not re-check module
     * header or instruction structure itself.
     *
     * buffers[]/buffer_count are raw I/O pointers; which index is
     * input vs output is a convention agreed between the caller and
     * the shader, not interpreted here. invocation_count is how many
     * times to run the shader (once per pixel/vertex/compute item);
     * the interpreter exposes the invocation index to the shader via
     * a reserved register.
     *
     * Returns 0 on success, negative on failure (unsupported stage,
     * invocation_count too large, opcode this backend can't execute).
     * A software interpreter is an acceptable first implementation.
     * ------------------------------------------------------------ */
    int (*shader_run)(const uint8_t *umcs_binary, size_t umcs_size,
                      sqrm_shader_stage_t stage,
                      void *buffers[], uint32_t buffer_count,
                      uint32_t invocation_count);

    /* Future: vertex buffer submission, transform matrices, etc */

    int (*blit_buffer)(const framebuffer_t *fb, uint32_t dst_x, uint32_t dst_y,
                       const void *src_pixels, uint32_t src_pitch,
                       uint32_t w, uint32_t h);

    // Optional: request a mode change. Returns 0 on success.
    int (*set_mode)(uint32_t width, uint32_t height, uint32_t bpp);

    // Optional: enumerate supported modes.
    // Writes up to max_modes entries into out_modes and returns number of modes written.
    // Returns negative on error.
    int (*enumerate_modes)(gfx_mode_t *out_modes, uint32_t max_modes);

    // Optional: capability flags (indicate which acceleration is supported)
    uint32_t caps;
    #define SQRM_GPU_CAP_2D_ACCEL      (1u << 0)  // Has fill_rect32/blit_rect32
    #define SQRM_GPU_CAP_3D_TRIANGLES  (1u << 1)  // Has draw_triangle
    #define SQRM_GPU_CAP_3D_TEXTURES   (1u << 2)  // Has draw_textured_triangle
    #define SQRM_GPU_CAP_HW_CURSOR     (1u << 3)  // Has cursor hooks
    #define SQRM_GPU_CAP_VSYNC         (1u << 4)  // Supports vsync
    #define SQRM_GPU_CAP_BLIT_BUF      (1u << 5)  // Has blit_buffer (mandatory for all GPU LKMs)
    #define SQRM_GPU_CAP_PROGRAMMABLE  (1u << 6)  // Has shader_run (UMCS)

    // Optional: called on shutdown/unload (not implemented yet)
    void (*shutdown)(void);
} sqrm_gpu_device_t;

// Network service API (L2 NIC API)
// Exported via sqrm_service_register("net", &api, sizeof(api)).
typedef struct {
    int (*get_link_up)(void);
    int (*get_mtu)(uint32_t *out);
    int (*get_mac)(uint8_t out_mac[6]);
    int (*tx_frame)(const void *frame, size_t len);
    int (*rx_poll)(void *out_frame, size_t out_cap, size_t *out_len);
    int (*rx_consume)(void);
} sqrm_net_api_v1_t;

typedef struct sqrm_kernel_api {
    uint32_t abi_version;
    sqrm_module_type_t module_type;
    const char *module_name;

    // logging — always available
    int (*com_write_string)(uint16_t port, const char *s);

    // memory — always available
    void *(*kmalloc)(size_t sz);
    void (*kfree)(void *p);

    // ~~DMA — AUDIO modules only; NULL for all other types.~~
    // All modules have DMA caps.
    // HDA/AC97 use this for CORB/RIRB/BDL/PCM ring buffers.
    // Always NULL-check; fall back to kmalloc+virt_to_phys if NULL.
    int (*dma_alloc)(dma_buffer_t *out, size_t size, size_t align);
    void (*dma_free)(dma_buffer_t *buf);

    // Port I/O — AUDIO modules only; NULL for all other types.
    // AUDIO modules use raw CF8/CFC PCI scanning (same pattern as AC97).
    uint8_t  (*inb)(uint16_t port);
    uint16_t (*inw)(uint16_t port);
    uint32_t (*inl)(uint16_t port);
    void (*outb)(uint16_t port, uint8_t val);
    void (*outw)(uint16_t port, uint16_t val);
    void (*outl)(uint16_t port, uint32_t val);

    // IRQ — AUDIO modules only; NULL for all other types. (Anyone can use this)
    // Install a handler for the HDA/AC97 PCI IRQ line.
    int (*irq_install_handler)(int irq, void (*handler)(void));
    void (*irq_uninstall_handler)(int irq);
    // Deprecated: the kernel sends the EOI after the handler returns, so
    // this is a no-op. Handlers must not rely on it.
    void (*pic_send_eoi)(uint8_t irq);

    // Timing — always available
    uint64_t (*get_system_ticks)(void);
    uint64_t (*ticks_to_ms)(uint64_t ticks);
    uint64_t (*ms_to_ticks)(uint64_t ms);
    void (*sleep_ms)(uint64_t ms);

    // VFS — FS modules only
    int (*fs_register_driver)(const char *name, const fs_ext_driver_ops_t *ops);

    // DEVFS — always available
    int (*devfs_register_path)(const char *path, const void *ops, void *ctx);

    /* Multiboot2 header — pointer to the raw MB2 info struct passed by the
     * bootloader. The module may parse any MB2 tag from this pointer.
     * Valid for the lifetime of the kernel. */
    const void *multiboot2_header;

    // Input injection — HID modules only.
    // Routes decoded HID events into DevFS, the active TTY, and the kernel
    // event queue. Keep injection nonblocking for controller IRQ callbacks.
    void (*input_push_event)(const Event *e);

    // Graphics — GPU modules only.
    // Returns 0 on success.
    int (*gfx_register_framebuffer)(const sqrm_gpu_device_t *dev);
    // Update framebuffer descriptor after a mode change.
    int (*gfx_update_framebuffer)(const framebuffer_t *fb);

    // PCI — AUDIO, GPU, NET, USB, HID modules; NULL for FS, DRIVE, GENERIC.
    int (*pci_get_device_count)(void);
    pci_device_t* (*pci_get_device)(int index);
    pci_device_t* (*pci_find_device)(uint16_t vendor_id, uint16_t device_id);
    void (*pci_enable_memory_space)(pci_device_t *dev);
    void (*pci_enable_io_space)(pci_device_t *dev);
    void (*pci_enable_bus_mastering)(pci_device_t *dev);

    // PCI config space
    uint32_t (*pci_cfg_read32)(uint8_t bus, uint8_t device, uint8_t function, uint8_t offset);
    void (*pci_cfg_write32)(uint8_t bus, uint8_t device, uint8_t function, uint8_t offset, uint32_t value);

    // MMIO mapping — AUDIO, GPU, NET, USB, HID modules.
    void* (*ioremap)(uint64_t phys_addr, uint64_t size);
    void* (*ioremap_guarded)(uint64_t phys_addr, uint64_t size);

    // Address translation — AUDIO, NET, USB, HID modules.
    // AUDIO fallback: if dma_alloc is NULL use kmalloc + virt_to_phys.
    // Returns physical address for a kernel virtual address, or 0 if unmapped.
    uint64_t (*virt_to_phys)(uint64_t virt);

    // Blockdev — FS and GENERIC modules only.
    int (*block_get_info)(blockdev_handle_t h, blockdev_info_t *out);
    int (*block_read)(blockdev_handle_t h, uint64_t lba, uint32_t count, void *buf, size_t buf_sz);
    int (*block_write)(blockdev_handle_t h, uint64_t lba, uint32_t count, const void *buf, size_t buf_sz);

    // Map a vDrive ID to its registered blockdev handle (if available).
    // Returns 0 on success.
    int (*block_get_handle_for_vdrive)(int vdrive_id, blockdev_handle_t *out_handle);

    // Drive modules will get a register function later (capability-gated)
    int (*block_register)(const void *ops, void *ctx, blockdev_handle_t *out_handle);

    // Audio — AUDIO modules only.
    int (*audio_register_pcm)(const char *dev_name, const audio_pcm_ops_t *ops, void *ctx);

    // SQRM services — always available.
    // Register a named service API blob. Returns 0 on success.
    int (*sqrm_service_register)(const char *service_name, const void *api_ptr, size_t api_size);
    // Lookup a named service API blob. Returns pointer or NULL if not found.
    // If out_size is non-NULL, it will be filled with the api_size.
    const void* (*sqrm_service_get)(const char *service_name, size_t *out_size);

    /* System info — always available. */
    const char *(*get_gpu_driver_name)(void);
    const char *(*get_smbios_field)(int field); /* 0=mfr 1=product 2=bios_vendor 3=bios_version */
    uint64_t (*phys_total_frames)(void);
    uint64_t (*phys_count_free_frames)(void);

    // GPU access — GENERIC modules only.
    // Kernel-side wrappers; NULL if no GPU is registered.
    const framebuffer_t *(*gfx_get_framebuffer)(void);
    uint32_t (*gfx_get_caps)(void);
    int (*gfx_fill_rect)(uint32_t x, uint32_t y, uint32_t w, uint32_t h, uint32_t pixel);
    int (*gfx_blit_rect)(uint32_t src_x, uint32_t src_y, uint32_t dst_x, uint32_t dst_y, uint32_t w, uint32_t h);
    int (*gfx_cursor_move)(int32_t x, int32_t y);
    int (*gfx_cursor_show)(int visible);
    int (*gfx_flush)(uint32_t x, uint32_t y, uint32_t w, uint32_t h);
    int (*gfx_set_mode)(uint32_t width, uint32_t height, uint32_t bpp);
    int (*gfx_blit_buffer)(uint32_t dx, uint32_t dy, uint32_t w, uint32_t h, 
                           const void *src_buf, uint32_t src_stride);

    // Programmable shaders — GENERIC modules only; NULL if no GPU
    // registered or the active GPU lacks SQRM_GPU_CAP_PROGRAMMABLE.
    // Kernel wrapper for the active GPU's shader_run hook. The caller
    // (MVC3 or similar) is responsible for the umcs_binary having
    // already passed validation before this is called.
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

    // Shared IRQ handlers return 0 when they handled the interrupt or -1
    // when dispatch should try the next shared handler.
    int (*register_shared_irq)(int irq, int (*handler)(void), uint32_t flags);
} sqrm_kernel_api_t;

typedef int (*sqrm_module_init_fn)(const sqrm_kernel_api_t *api);

// Load selected *.sqrm modules from SQRM_MODULE_DIR on the boot filesystem.
// Safe to call multiple times; already-loaded modules will be skipped.
int sqrm_load_early_drivers(void); // initmod.tpk, then GPU, then FS
int sqrm_load_late_drivers(void);  // USB/NET/AUDIO/etc
int sqrm_load_all(void);           // backwards compatible: early + late

// Load *.sqrm entries directly out of the multiboot2 "initmod.tpk" module, if
// the bootloader supplied one. Does not require a mounted boot drive. Called
// automatically as the first step of sqrm_load_early_drivers(); exposed here
// in case it needs to run standalone (e.g. before boot-drive detection).
int sqrm_load_initmod(void);

// Kernel-side service lookup for syscalls/subsystems.
// Returns NULL if not found.
const void* sqrm_service_get_kernel(const char *service_name, size_t *out_size);

#ifdef __cplusplus
}
#endif

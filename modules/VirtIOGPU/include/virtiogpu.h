/*
 * VirtIO GPU protocol, PCI layout, virtqueue and VirGL definitions.
 * Shared by the VirtIO GPU SQRM implementation fragments.
 */
#pragma once

#include "moduos/kernel/sqrm.h"

/* Serial */
#define COM1_PORT 0x3F8

#define VG_ETIMEDOUT 110

/* ------------------------------------------------------------------ */
/* VirtIO / PCI definitions                                            */
/* ------------------------------------------------------------------ */

#define PCI_VENDOR_VIRTIO 0x1AF4
#define PCI_DEVICE_GPU    0x1050   /* 0x1040 + virtio device id 16 */

typedef struct {
    uint8_t  found;
    uint8_t  bar;
    uint32_t offset;
    uint32_t length;
} virtio_pci_cap_t;

#define PCI_STATUS_CAP_LIST  (1 << 4)
#define PCI_CAP_PTR           0x34
#define PCI_CAP_VENDOR_SPEC   0x09

#define VIRTIO_PCI_CAP_COMMON  1
#define VIRTIO_PCI_CAP_NOTIFY  2
#define VIRTIO_PCI_CAP_ISR     3
#define VIRTIO_PCI_CAP_DEVICE  4

/*
 * struct virtio_pci_cap layout (config space, relative to cap_ptr):
 *   +0  u8  cap_vndr (0x09)
 *   +1  u8  cap_next
 *   +2  u8  cap_len
 *   +3  u8  cfg_type
 *   +4  u8  bar
 *   +5  u8  id
 *   +6  u8  padding[2]
 *   +8  u32 offset
 *   +12 u32 length
 *   +16 u32 notify_off_multiplier (notify cap only)
 */
#define VIRTIO_CAP_BAR_OFF         4
#define VIRTIO_CAP_OFFSET_OFF      8
#define VIRTIO_CAP_LENGTH_OFF      12
#define VIRTIO_CAP_NOTIFY_MULT_OFF 16

/* struct virtio_pci_common_cfg register offsets */
#define CC_DEVICE_FEATURE_SELECT 0x00  /* u32 */
#define CC_DEVICE_FEATURE        0x04  /* u32 */
#define CC_DRIVER_FEATURE_SELECT 0x08  /* u32 */
#define CC_DRIVER_FEATURE        0x0C  /* u32 */
#define CC_CONFIG_MSIX_VECTOR    0x10  /* u16 */
#define CC_NUM_QUEUES            0x12  /* u16 */
#define CC_DEVICE_STATUS         0x14  /* u8  */
#define CC_CONFIG_GENERATION     0x15  /* u8  */
#define CC_QUEUE_SELECT          0x16  /* u16 */
#define CC_QUEUE_SIZE            0x18  /* u16 */
#define CC_QUEUE_MSIX_VECTOR     0x1A  /* u16 */
#define CC_QUEUE_ENABLE          0x1C  /* u16 */
#define CC_QUEUE_NOTIFY_OFF      0x1E  /* u16 */
#define CC_QUEUE_DESC_LO         0x20  /* u64 as 2x u32 */
#define CC_QUEUE_DESC_HI         0x24
#define CC_QUEUE_DRIVER_LO       0x28
#define CC_QUEUE_DRIVER_HI       0x2C
#define CC_QUEUE_DEVICE_LO       0x30
#define CC_QUEUE_DEVICE_HI       0x34
#define CC_MIN_LENGTH            0x38

/* Device status bits */
#define VIRTIO_STATUS_ACKNOWLEDGE   0x01
#define VIRTIO_STATUS_DRIVER        0x02
#define VIRTIO_STATUS_DRIVER_OK     0x04
#define VIRTIO_STATUS_FEATURES_OK   0x08
#define VIRTIO_STATUS_NEEDS_RESET   0x40
#define VIRTIO_STATUS_FAILED        0x80

/* Feature bits */
#define VIRTIO_F_VERSION_1_HI       (1u << 0)   /* bit 32 == bit 0 of select 1 */
#define VIRTIO_GPU_F_VIRGL          (1u << 0)
#define VIRTIO_GPU_F_EDID           (1u << 1)
#define VIRTIO_GPU_F_CONTEXT_INIT   (1u << 4)

#define VIRTIO_MSI_NO_VECTOR        0xFFFFu

/* virtio-gpu device config (cap_device region) */
#define VGCFG_EVENTS_READ    0x00
#define VGCFG_EVENTS_CLEAR   0x04
#define VGCFG_NUM_SCANOUTS   0x08
#define VGCFG_NUM_CAPSETS    0x0C
#define VGCFG_MIN_LENGTH     0x10

/* ------------------------------------------------------------------ */
/* Split virtqueue layout                                              */
/* ------------------------------------------------------------------ */

#define VIRTQ_DESC_F_NEXT        1
#define VIRTQ_DESC_F_WRITE       2
#define VIRTQ_AVAIL_F_NO_INTERRUPT 1

#define VG_QUEUE_CONTROL 0
#define VG_QUEUE_CURSOR  1
#define VG_QUEUE_WANT    64          /* ring entries (power of two) */

typedef struct {
    uint64_t addr;
    uint32_t len;
    uint16_t flags;
    uint16_t next;
} vq_desc_t;                         /* 16 bytes */

typedef struct {
    uint32_t id;
    uint32_t len;
} vq_used_elem_t;

typedef struct {
    uint16_t        index;           /* virtio queue number */
    uint16_t        size;            /* negotiated ring entries */
    uint16_t        last_used;       /* driver's consumed used->idx */
    uint16_t        avail_shadow;    /* driver's avail->idx */
    uint8_t         ready;

    dma_buffer_t    mem;             /* desc + avail + used, one contiguous block */
    volatile vq_desc_t *desc;
    volatile uint16_t  *avail;       /* [0]=flags [1]=idx [2..]=ring */
    volatile uint16_t  *used;        /* [0]=flags [1]=idx, elems follow */
    volatile vq_used_elem_t *used_ring;

    volatile uint8_t *notify_addr;   /* where to write the queue index */
} vq_t;

/* ------------------------------------------------------------------ */
/* VirtIO GPU protocol                                                 */
/* ------------------------------------------------------------------ */

#define VIRTIO_GPU_CMD_GET_DISPLAY_INFO        0x0100
#define VIRTIO_GPU_CMD_RESOURCE_CREATE_2D      0x0101
#define VIRTIO_GPU_CMD_RESOURCE_UNREF          0x0102
#define VIRTIO_GPU_CMD_SET_SCANOUT             0x0103
#define VIRTIO_GPU_CMD_RESOURCE_FLUSH          0x0104
#define VIRTIO_GPU_CMD_TRANSFER_TO_HOST_2D     0x0105
#define VIRTIO_GPU_CMD_RESOURCE_ATTACH_BACKING 0x0106
#define VIRTIO_GPU_CMD_RESOURCE_DETACH_BACKING 0x0107
#define VIRTIO_GPU_CMD_GET_CAPSET_INFO         0x0108
#define VIRTIO_GPU_CMD_GET_CAPSET              0x0109
#define VIRTIO_GPU_CMD_GET_EDID                0x010A

#define VIRTIO_GPU_CMD_CTX_CREATE              0x0200
#define VIRTIO_GPU_CMD_CTX_DESTROY             0x0201
#define VIRTIO_GPU_CMD_CTX_ATTACH_RESOURCE     0x0202
#define VIRTIO_GPU_CMD_CTX_DETACH_RESOURCE     0x0203
#define VIRTIO_GPU_CMD_RESOURCE_CREATE_3D      0x0204
#define VIRTIO_GPU_CMD_TRANSFER_TO_HOST_3D     0x0205
#define VIRTIO_GPU_CMD_TRANSFER_FROM_HOST_3D   0x0206
#define VIRTIO_GPU_CMD_SUBMIT_3D               0x0207

#define VIRTIO_GPU_CMD_UPDATE_CURSOR           0x0300
#define VIRTIO_GPU_CMD_MOVE_CURSOR             0x0301

#define VIRTIO_GPU_RESP_OK_NODATA              0x1100
#define VIRTIO_GPU_RESP_OK_DISPLAY_INFO        0x1101
#define VIRTIO_GPU_RESP_OK_CAPSET_INFO         0x1102
#define VIRTIO_GPU_RESP_OK_CAPSET              0x1103
#define VIRTIO_GPU_RESP_OK_EDID                0x1104
#define VIRTIO_GPU_RESP_OK_RESOURCE_UUID       0x1105
#define VIRTIO_GPU_RESP_OK_MAP_INFO            0x1106

#define VIRTIO_GPU_RESP_ERR_UNSPEC             0x1200
#define VIRTIO_GPU_RESP_ERR_OUT_OF_MEMORY      0x1201
#define VIRTIO_GPU_RESP_ERR_INVALID_SCANOUT_ID 0x1202
#define VIRTIO_GPU_RESP_ERR_INVALID_RESOURCE_ID 0x1203
#define VIRTIO_GPU_RESP_ERR_INVALID_CONTEXT_ID 0x1204
#define VIRTIO_GPU_RESP_ERR_INVALID_PARAMETER  0x1205

#define VIRTIO_GPU_FLAG_FENCE                  (1u << 0)

#define VIRTIO_GPU_MAX_SCANOUTS 16

typedef struct {
    uint32_t type;
    uint32_t flags;
    uint64_t fence_id;
    uint32_t ctx_id;
    uint8_t  ring_idx;
    uint8_t  padding[3];
} vg_ctrl_hdr_t;                     /* 24 bytes */

typedef struct {
    uint32_t x, y, width, height;
} vg_rect_t;

typedef struct {
    vg_rect_t r;
    uint32_t  enabled;
    uint32_t  flags;
} vg_display_one_t;                  /* 24 bytes */

typedef struct {
    vg_ctrl_hdr_t    hdr;
    vg_display_one_t pmodes[VIRTIO_GPU_MAX_SCANOUTS];
} vg_resp_display_info_t;            /* 408 bytes */

#define VIRTIO_GPU_FORMAT_B8G8R8A8_UNORM       1   /* == ARGB8888 in memory */
#define VIRTIO_GPU_FORMAT_B8G8R8X8_UNORM       2   /* == XRGB8888 in memory */
#define VIRTIO_GPU_FORMAT_A8R8G8B8_UNORM       3
#define VIRTIO_GPU_FORMAT_X8R8G8B8_UNORM       4
#define VIRTIO_GPU_FORMAT_R8G8B8A8_UNORM       67
#define VIRTIO_GPU_FORMAT_X8B8G8R8_UNORM       68
#define VIRTIO_GPU_FORMAT_A8B8G8R8_UNORM       121
#define VIRTIO_GPU_FORMAT_R8G8B8X8_UNORM       134

#define VIRTIO_GPU_CAPSET_VIRGL                1u
#define VIRTIO_GPU_CAPSET_VIRGL2               2u
#define VIRTIO_GPU_CONTEXT_INIT_CAPSET_ID_MASK 0x000000FFu
#define VIRTIO_GPU_RESOURCE_FLAG_Y_0_TOP       (1u << 0)

/* VirGL details that live in the 3D command stream, not in virtio-gpu. */
#define VIRGL_TARGET_TEXTURE_2D                2u
#define VIRGL_BIND_RENDER_TARGET               (1u << 1)
#define VIRGL_BIND_SAMPLER_VIEW                (1u << 3)
#define VIRGL_CCMD_NOP                         0u
/* 8-bit cmd, 8-bit object type, 16-bit payload length in dwords. */
#define VIRGL_CMD0(cmd, obj, len) \
    ((uint32_t)(cmd) | ((uint32_t)(obj) << 8) | ((uint32_t)(len) << 16))

typedef struct {
    vg_ctrl_hdr_t hdr;
    uint32_t resource_id, format, width, height;
} vg_resource_create_2d_t;

/* ATTACH_BACKING followed by its memory entries. The framebuffer is one
 * physically contiguous DMA block, so exactly one entry is needed. */
typedef struct {
    vg_ctrl_hdr_t hdr;
    uint32_t resource_id, nr_entries;
    uint64_t addr;
    uint32_t length, padding;
} vg_attach_backing_t;

typedef struct {
    vg_ctrl_hdr_t hdr;
    vg_rect_t     r;
    uint32_t      scanout_id, resource_id;
} vg_set_scanout_t;

typedef struct {
    vg_ctrl_hdr_t hdr;
    vg_rect_t     r;
    uint64_t      offset;            /* byte offset of r.x,r.y in backing */
    uint32_t      resource_id, padding;
} vg_transfer_2d_t;

typedef struct {
    vg_ctrl_hdr_t hdr;
    vg_rect_t     r;
    uint32_t      resource_id, padding;
} vg_resource_flush_t;

typedef struct {
    vg_ctrl_hdr_t hdr;
    uint32_t scanout_id, x, y, pos_padding;
    uint32_t resource_id, hot_x, hot_y, padding;
} vg_cursor_cmd_t;

typedef struct {
    vg_ctrl_hdr_t hdr;
    uint32_t resource_id, padding;
} vg_resource_unref_t;

typedef struct {
    vg_ctrl_hdr_t hdr;
    uint32_t resource_id, padding;
} vg_resource_detach_t;

typedef struct {
    uint32_t x, y, z;
    uint32_t w, h, d;
} vg_box_t;

typedef struct {
    vg_ctrl_hdr_t hdr;
    vg_box_t      box;
    uint64_t      offset;
    uint32_t      resource_id, level, stride, layer_stride;
} vg_transfer_host_3d_t;

typedef struct {
    vg_ctrl_hdr_t hdr;
    uint32_t resource_id, target, format, bind;
    uint32_t width, height, depth, array_size;
    uint32_t last_level, nr_samples, flags, padding;
} vg_resource_create_3d_t;

typedef struct {
    vg_ctrl_hdr_t hdr;
    uint32_t      nlen, context_init;
    char          debug_name[64];
} vg_ctx_create_t;

typedef struct {
    vg_ctrl_hdr_t hdr;
    uint32_t      resource_id, padding;
} vg_ctx_resource_t;

typedef struct {
    vg_ctrl_hdr_t hdr;
    uint32_t      size, padding;
} vg_cmd_submit_t;

typedef struct {
    vg_ctrl_hdr_t hdr;
    uint32_t      capset_index, padding;
} vg_get_capset_info_t;

typedef struct {
    vg_ctrl_hdr_t hdr;
    uint32_t      capset_id, capset_max_version;
    uint32_t      capset_max_size, padding;
} vg_resp_capset_info_t;

typedef struct {
    vg_ctrl_hdr_t hdr;
    uint32_t      capset_id, capset_version;
} vg_get_capset_t;

typedef struct {
    vg_ctrl_hdr_t hdr;
    uint32_t      scanout, padding;
} vg_get_edid_t;

typedef struct {
    vg_ctrl_hdr_t hdr;
    uint32_t      size, padding;
    uint8_t       edid[1024];
} vg_resp_edid_t;

_Static_assert(sizeof(vg_cursor_cmd_t) == 56,         "cursor_cmd layout");
_Static_assert(sizeof(vg_resource_create_2d_t) == 40, "create_2d layout");
_Static_assert(sizeof(vg_attach_backing_t) == 48,     "attach_backing layout");
_Static_assert(sizeof(vg_set_scanout_t) == 48,        "set_scanout layout");
_Static_assert(sizeof(vg_transfer_2d_t) == 56,        "transfer_2d layout");
_Static_assert(sizeof(vg_resource_flush_t) == 48,     "resource_flush layout");
_Static_assert(sizeof(vg_resource_unref_t) == 32,     "resource_unref layout");
_Static_assert(sizeof(vg_resource_detach_t) == 32,    "resource_detach layout");
_Static_assert(sizeof(vg_box_t) == 24,                "box layout");
_Static_assert(sizeof(vg_transfer_host_3d_t) == 72,   "transfer_3d layout");
_Static_assert(sizeof(vg_resource_create_3d_t) == 72, "create_3d layout");
_Static_assert(sizeof(vg_ctx_create_t) == 96,         "ctx_create layout");
_Static_assert(sizeof(vg_ctx_resource_t) == 32,       "ctx_resource layout");
_Static_assert(sizeof(vg_cmd_submit_t) == 32,         "cmd_submit layout");
_Static_assert(sizeof(vg_get_capset_info_t) == 32,    "get_capset_info layout");
_Static_assert(sizeof(vg_resp_capset_info_t) == 40,   "resp_capset_info layout");
_Static_assert(sizeof(vg_get_capset_t) == 32,         "get_capset layout");
_Static_assert(sizeof(vg_get_edid_t) == 32,           "get_edid layout");
_Static_assert(sizeof(vg_resp_edid_t) == 1056,        "resp_edid layout");
_Static_assert(sizeof(vq_desc_t) == 16,               "vq_desc_t layout");
_Static_assert(sizeof(vg_ctrl_hdr_t) == 24,           "vg_ctrl_hdr_t layout");
_Static_assert(sizeof(vg_display_one_t) == 24,        "vg_display_one_t layout");
_Static_assert(sizeof(vg_resp_display_info_t) == 408, "display info layout");

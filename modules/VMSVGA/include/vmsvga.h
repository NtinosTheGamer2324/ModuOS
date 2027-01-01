#pragma once
#include <stdint.h>

// VMware SVGA II (VMSVGA) minimal register + FIFO definitions
// This is enough for basic framebuffer + UpdateRect in virtual machines.

#define VMSVGA_VENDOR_VMWARE 0x15AD
#define VMSVGA_DEVICE_SVGA2  0x0405

// IO ports (index/value). VMware SVGA uses base+0 (INDEX) and base+1 (VALUE)
// even for 32-bit in/outl.
#define SVGA_INDEX_PORT_OFF    0
#define SVGA_VALUE_PORT_OFF    1

// SVGA registers (index values)
// Reference: open-vm-tools / Linux vmwgfx (high-level)
// NOTE: This is a minimal subset.
#define SVGA_REG_ID              0
#define SVGA_REG_ENABLE          1
#define SVGA_REG_WIDTH           2
#define SVGA_REG_HEIGHT          3
#define SVGA_REG_MAX_WIDTH       4
#define SVGA_REG_MAX_HEIGHT      5
#define SVGA_REG_DEPTH           6
#define SVGA_REG_BITS_PER_PIXEL  7
#define SVGA_REG_PSEUDOCOLOR     8
#define SVGA_REG_RED_MASK        9
#define SVGA_REG_GREEN_MASK      10
#define SVGA_REG_BLUE_MASK       11
#define SVGA_REG_BYTES_PER_LINE  12
#define SVGA_REG_FB_START        13
#define SVGA_REG_FB_OFFSET       14
#define SVGA_REG_VRAM_SIZE       15
#define SVGA_REG_FB_SIZE         16
#define SVGA_REG_CAPABILITIES    17
#define SVGA_REG_MEM_START       18
#define SVGA_REG_MEM_SIZE        19
#define SVGA_REG_CONFIG_DONE     20
#define SVGA_REG_MEM_REGS        30
#define SVGA_REG_SYNC            21
#define SVGA_REG_BUSY            22
#define SVGA_REG_GMR_ID           41
#define SVGA_REG_GMR_DESCRIPTOR   42
#define SVGA_REG_GMR_MAX_IDS      43

// IDs
// SVGA protocol IDs (must be 0x90000000 + version)
#define SVGA_ID_0 0x90000000
#define SVGA_ID_1 0x90000001
#define SVGA_ID_2 0x90000002
#define SVGA_ID_INVALID 0xFFFFFFFFu

// FIFO commands (2D acceleration)
#define SVGA_CMD_UPDATE     1
#define SVGA_CMD_RECT_FILL  2
#define SVGA_CMD_RECT_COPY  3
#define SVGA_CMD_FENCE      30

// 3D commands (SVGA3D command set)
#define SVGA_CMD_DEFINE_GMRFB      4
#define SVGA_CMD_BLIT_GMRFB_TO_SCREEN 5
#define SVGA_CMD_BLIT_SCREEN_TO_GMRFB 6
#define SVGA_CMD_ANNOTATION_FILL   7
#define SVGA_CMD_ANNOTATION_COPY   8

// Capabilities
#define SVGA_CAP_RECT_FILL      0x00000001u
#define SVGA_CAP_RECT_COPY      0x00000002u
#define SVGA_CAP_3D             0x00004000u
#define SVGA_CAP_EXTENDED_FIFO  0x00008000u
#define SVGA_CAP_GMR            0x00100000u
#define SVGA_CAP_GBOBJECTS      0x08000000u
#define SVGA_CAP_DX             0x10000000u

/* 1 = advertise the gpu3d pipeline even if the boot probe cannot see CLEAR. */
#ifndef VMSVGA_FORCE_3D
#define VMSVGA_FORCE_3D 0
#endif

// FIFO registers (offsets in 32-bit words)
#define SVGA_FIFO_MIN          0
#define SVGA_FIFO_MAX          1
#define SVGA_FIFO_NEXT_CMD     2
#define SVGA_FIFO_STOP         3
#define SVGA_FIFO_CAPABILITIES 4
#define SVGA_FIFO_CAP_FENCE    0x00000001u
#define SVGA_FIFO_CAP_SCREEN_OBJECT (1u << 7)
#define SVGA_FIFO_CAP_3D_HWVERSION_REVISED (1u << 8) /* shares the GMR2 bit */
#define SVGA_FIFO_FLAGS        5
#define SVGA_FIFO_FENCE        6
#define SVGA_FIFO_3D_HWVERSION 7
#define SVGA_FIFO_RESERVED     14
#define SVGA_FIFO_3D_CAPS      32
#define SVGA_FIFO_3D_HWVERSION_REVISED 17
#define SVGA_FIFO_GUEST_3D_HWVERSION 288
#define SVGA_FIFO_BUSY         290
#define SVGA_FIFO_NUM_REGS     291

#define SVGA3D_CMD_BASE        1040u
#define SVGA3D_CMD_CONTEXT_DEFINE  (SVGA3D_CMD_BASE + 5u)
#define SVGA3D_CMD_CONTEXT_DESTROY (SVGA3D_CMD_BASE + 6u)
#define SVGA3D_CMD_SURFACE_DEFINE  (SVGA3D_CMD_BASE + 0u)
#define SVGA3D_CMD_SURFACE_DESTROY (SVGA3D_CMD_BASE + 1u)
#define SVGA3D_CMD_SURFACE_DMA     (SVGA3D_CMD_BASE + 4u)
#define SVGA3D_CMD_SURFACE_COPY    (SVGA3D_CMD_BASE + 2u)
#define SVGA3D_CMD_SET_TEXTURE_STATE (SVGA3D_CMD_BASE + 11u)
#define SVGA3D_CMD_SHADER_DEFINE   (SVGA3D_CMD_BASE + 19u)
#define SVGA3D_CMD_SHADER_DESTROY  (SVGA3D_CMD_BASE + 20u)
#define SVGA3D_CMD_SET_SHADER      (SVGA3D_CMD_BASE + 21u)
#define SVGA3D_CMD_SET_SHADER_CONST (SVGA3D_CMD_BASE + 22u)
#define SVGA3D_CMD_DRAW_PRIMITIVES (SVGA3D_CMD_BASE + 23u)
#define SVGA3D_CMD_SET_RENDER_STATE (SVGA3D_CMD_BASE + 9u)
#define SVGA3D_CMD_SET_RENDER_TARGET (SVGA3D_CMD_BASE + 10u)
#define SVGA3D_CMD_SET_VIEWPORT    (SVGA3D_CMD_BASE + 15u)
#define SVGA3D_CMD_CLEAR           (SVGA3D_CMD_BASE + 17u)
#define SVGA3D_CMD_SET_SCISSOR     (SVGA3D_CMD_BASE + 24u)
#define SVGA3D_CMD_SET_ZRANGE      (SVGA3D_CMD_BASE + 8u)
#define SVGA3D_CMD_BLIT_SURFACE_TO_SCREEN (SVGA3D_CMD_BASE + 29u)
#define SVGA3D_FIFO_FENCE          6u
#define SVGA3D_SURFACE_FORMAT_BUFFER 37u
#define SVGA3D_SURFACE_FORMAT_X8R8G8B8 1u
#define SVGA3D_SURFACE_FORMAT_A8R8G8B8 2u
#define SVGA3D_SURFACE_FORMAT_R8G8B8A8 68u
#define SVGA3D_SURFACE_FORMAT_R8_UNORM 93u
#define SVGA3D_SURFACE_FORMAT_R_FLOAT 34u
#define SVGA3D_SURFACE_FORMAT_RG_FLOAT 36u
#define SVGA3D_SURFACE_FORMAT_RGB_FLOAT 50u
#define SVGA3D_SURFACE_FORMAT_RGBA_FLOAT 122u
#define SVGA3D_SURFACE_FORMAT_Z_D32 7u
#define SVGA3D_SURFACE_FORMAT_Z_D24S8 9u
#define SVGA3D_SURFACE_FORMAT_R16_UINT 89u
#define SVGA3D_SURFACE_FORMAT_R32_UINT 77u
#define SVGA3D_SURFACE_HINT_VERTEXBUFFER (1u << 4)
#define SVGA3D_SURFACE_HINT_INDEXBUFFER  (1u << 3)
#define SVGA3D_SURFACE_HINT_TEXTURE      (1u << 5)
#define SVGA3D_SURFACE_HINT_RENDERTARGET (1u << 6)
#define SVGA3D_SURFACE_HINT_DEPTHSTENCIL (1u << 7)
#define SVGA3D_CMD_HEADER(id, bytes) ((uint32_t)(id)), (uint32_t)(bytes)
#define SVGA3D_HWVERSION_WS65   0x00020000u
#define SVGA3D_MAX_SURFACE_FACES 6u
#define SVGA3D_SHADER_TYPE_VS   1u
#define SVGA3D_SHADER_TYPE_PS   2u
#define SVGA3D_RT_DEPTH        0u
#define SVGA3D_RT_COLOR0       2u

// UPDATE command payload
typedef struct {
    uint32_t cmd;   // SVGA_CMD_UPDATE
    uint32_t x;
    uint32_t y;
    uint32_t w;
    uint32_t h;
} __attribute__((packed)) svga_fifo_update_t;

// RECT_FILL payload
typedef struct {
    uint32_t cmd;   // SVGA_CMD_RECT_FILL
    uint32_t color; // native 32bpp pixel (XRGB8888)
    uint32_t x;
    uint32_t y;
    uint32_t w;
    uint32_t h;
} __attribute__((packed)) svga_fifo_rect_fill_t;

// RECT_COPY payload
typedef struct {
    uint32_t cmd;   // SVGA_CMD_RECT_COPY
    uint32_t src_x;
    uint32_t src_y;
    uint32_t dst_x;
    uint32_t dst_y;
    uint32_t w;
    uint32_t h;
} __attribute__((packed)) svga_fifo_rect_copy_t;

// Simple polygon fill (uses RECT_FILL for triangle rasterization acceleration)
// For true 3D, would need full SVGA3D context setup, but for basic triangle
// drawing we can use accelerated rect fills to approximate
typedef struct {
    uint32_t cmd;   // SVGA_CMD_RECT_FILL
    uint32_t color;
    uint32_t x;
    uint32_t y;
    uint32_t w;
    uint32_t h;
} __attribute__((packed)) svga_fifo_polygon_fill_t;
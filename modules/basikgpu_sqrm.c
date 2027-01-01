/* Basik GPU | A Basic Multiboot2 powered Graphics Driver */
/* Difference from MB2GPU? This doesn't pretend it is a fully capable GPU (PROGRAMAMBLE, HWACCELL, ETC)*/

#include "moduos/kernel/sqrm.h"
#include "moduos/kernel/multiboot2.h"
#include <stdint.h>

#define COM1_PORT 0x3F8

SQRM_DEFINE_MODULE(SQRM_TYPE_GPU, "basikgpu");

/* Globals */
static const void *g_multiboot2;
const sqrm_kernel_api_t *g_api;
static sqrm_gpu_device_t g_gpu_dev;

/* printing man */
static void sprint(const char *str) {
    g_api->com_write_string(COM1_PORT, "[BASIKGPU] ");
    g_api->com_write_string(COM1_PORT, str);
}

/* 'Borrowed' from the kernel, do not call it "itoa" cause it will collide with kernel func name and opcode fault :( */
static void *my_memcpy(void *__restrict dest, const void *__restrict src, size_t n) {
    void *d = dest;
    __asm__ volatile ("rep movsb" : "+D"(d), "+S"(src), "+c"(n) :: "memory");
    return dest;
}

static char *my_itoa(int value, char *str, int base) {
    const char *digits = "0123456789abcdef";
    char *p = str;
    unsigned int uvalue;

    if (base < 2 || base > 16) {
        base = 10;
    }

    if (value < 0 && base == 10) {
        *p++ = '-';
        uvalue = 0u - (unsigned int)value;
    } else {
        uvalue = (unsigned int)value;
    }

    char *start = p;

    if (uvalue == 0) {
        *p++ = '0';
        *p = '\0';
        return str;
    }

    while (uvalue) {
        *p++ = digits[uvalue % (unsigned int)base];
        uvalue /= (unsigned int)base;
    }
    *p = '\0';

    for (char *a = start, *b = p - 1; a < b; a++, b--) {
        char t = *a;
        *a = *b;
        *b = t;
    }

    return str;
}

/* Simple helper */
static const char *fbtype_to_string(uint8_t type) {
    switch (type) {
        case MULTIBOOT_FRAMEBUFFER_TYPE_INDEXED: return "Type Indexed";
        case MULTIBOOT_FRAMEBUFFER_TYPE_RGB: return "Type RGB";
        case MULTIBOOT_FRAMEBUFFER_TYPE_EGA_TEXT: return "Type EGA Text";
        default: return "Type Unknown";
    }
}

/* 'Borrowed' from mb2gpu */
static inline int rect_fits(uint32_t x, uint32_t y, uint32_t w, uint32_t h,
                            uint32_t max_w, uint32_t max_h)
{
    return (uint64_t)x + w <= max_w && (uint64_t)y + h <= max_h;
}

static int sw_blit_buffer(const framebuffer_t *fb, uint32_t dst_x, uint32_t dst_y,
                          const void *src_pixels, uint32_t src_pitch,
                          uint32_t w, uint32_t h)
{
    if (!src_pixels || !rect_fits(dst_x, dst_y, w, h, fb->width, fb->height))
        return -1;

    const uint8_t *src_line = (const uint8_t *)src_pixels;
    uint8_t *dst_line       = (uint8_t *)fb->addr + (uint64_t)dst_y * fb->pitch + (uint64_t)dst_x * 4;

    for (uint32_t i = 0; i < h; ++i) {
        my_memcpy(dst_line, src_line, w * 4);
        src_line += src_pitch;
        dst_line += fb->pitch;
    }
    return 0;
}

int sqrm_module_init(const sqrm_kernel_api_t *api) {
    g_api = api;

    const char *cur = api->get_gpu_driver_name ? api->get_gpu_driver_name() : 0;
    if (cur && cur[0]) { 
        sprint("Driver already exists.\n");
        return -1;
    }

    /* Set our Multiboot2 pointer to the actual one. */
    g_multiboot2 = api->multiboot2_header;

    /* Find the Multiboot2 framebuffer tag */
    struct multiboot_tag_framebuffer *fb_tag = 
        (struct multiboot_tag_framebuffer *)multiboot2_find_tag((void *)g_multiboot2, MULTIBOOT_TAG_TYPE_FRAMEBUFFER);

    /* print respective errors */
    if (!fb_tag) {
        sprint("Framebuffer tag is NULL\n");
        return -1;
    } else if (fb_tag->framebuffer_type != MULTIBOOT_FRAMEBUFFER_TYPE_RGB) {
        sprint("Framebuffer is NOT type RGB, it is: ");
        sprint(fbtype_to_string(fb_tag->framebuffer_type));
        sprint("\n");
        return -1;
    } else if (fb_tag->framebuffer_bpp != 32) {
        sprint("Framebuffer BP is NOT 32, it is: ");
        char buf[256];
        my_itoa((int)fb_tag->framebuffer_bpp, buf, 10);
        sprint(buf);
        sprint("\n");
        return -1;
    }

    uint64_t physical = fb_tag->framebuffer_addr;
    uint32_t size = fb_tag->framebuffer_pitch * fb_tag->framebuffer_height;

    void *virtual = api->ioremap_guarded(physical, size);
    if (!virtual) virtual = api->ioremap(physical, size);
    if (!virtual) { 
        sprint("Could not map physical fb address\n");
        return -1; 
    }

    g_gpu_dev.fb.addr = virtual;
    g_gpu_dev.fb.phys_addr = physical;
    g_gpu_dev.fb.size_bytes = size;
    g_gpu_dev.fb.width = fb_tag->framebuffer_width;
    g_gpu_dev.fb.height = fb_tag->framebuffer_height;
    g_gpu_dev.fb.pitch = fb_tag->framebuffer_pitch;
    g_gpu_dev.fb.bpp = 32;
    g_gpu_dev.fb.fmt = FB_FMT_XRGB8888;

    /* This is manditory for some reason. */
    g_gpu_dev.blit_buffer = sw_blit_buffer;


    return api->gfx_register_framebuffer(&g_gpu_dev);
}
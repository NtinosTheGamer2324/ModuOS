/* gpu3d_popup.h - "your driver has no GPU3D" dialog for 3D apps.
 * Include after gfx2d.h. The window itself lives in lib_gpupopup.c. */
#ifndef GPU3D_POPUP_H
#define GPU3D_POPUP_H

void gpu3d_popup_show(const char *title, const char *text);

/* compute = 1 for apps that need GPU compute rather than just 3D. */
static inline void gpu3d_popup_report(gfx2d_t *g, const char *app, const char *why, int compute) {
    gfx2d_info_t info;
    gfx2d_gpu3d_caps_t caps;
    char has[200], text[512];
    memset(&caps, 0, sizeof(caps));
    if (!g || gfx2d_get_info(g, &info) != 0) {
        snprintf(has, sizeof(has), "Supported: unknown (cannot query the display)");
    } else if (!(info.caps & (1u << 7)) || gfx2d_gpu3d_get_caps(g, &caps) != 0) {
        snprintf(has, sizeof(has), "Supported: 2D only (no 3D pipeline)");
    } else {
        snprintf(has, sizeof(has),
                 "Supported: 3D pipeline\nShaders: %s   Depth: %s\nCompute: %s   VRAM: %s\nMax texture: %u",
                 (caps.flags & GPU3D_CAPF_PROGRAMMABLE) ? "yes" : "no",
                 (caps.flags & GPU3D_CAPF_DEPTH) ? "yes" : "no",
                 (caps.flags & GPU3D_CAPF_COMPUTE) ? "yes" : "no",
                 (caps.flags & GPU3D_CAPF_VRAM) ? "yes" : "no",
                 (unsigned)caps.max_texture_dim);
    }
    snprintf(text, sizeof(text),
             "ERROR: The graphics card driver does not support what %s needs (%s).\n\nReason: %s\n\n%s",
             app, compute ? "GPU compute" : "GPU3D with shaders and depth", why, has);
    gpu3d_popup_show(app, text);
}
#endif

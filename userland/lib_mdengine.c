#include "libc/libc.h"
#include "gfx2d.h"
#include "gpu3d_popup.h"
#include "wm_protocol.h"
#include "lib_fnt.h"
#include "audiod_ipc.h"
#include "mdengine.h"
#include "mdengine_shaders.h"

#define W 640u
#define H 480u
#define MAX_CUBES 2000u
#define MAX_VERTS (MAX_CUBES * 36u)
#define VF 7u                            /* floats per vertex: xyz rgb material */
#define STRIDE (VF * sizeof(float))
#define RATE 22050u
#define VOICES 8
#define MAX_UI 12000u
#define TSTRIDE (7u * sizeof(float))
#define COLS 16u
#define MAX_WALLS 512

enum { BO_COLOR, BO_DEPTH, BO_VERTS, BO_CONSTS, BO_TEXT, BO_ATLAS, BO_COUNT };

static gfx2d_t gfx;
static uint32_t bos[BO_COUNT], shaders[4];
static uint32_t slot_ui_count, nui, buttons;
static float *tv, mouse_x, mouse_y;
static fnt_font_t *font;
static uint32_t gw, gh, aw, ah;
static uint64_t fence, fps_since;
static int fps, frames;
static uint32_t frame_ms;
static wm_mouse_ring_t *mice;
static int captured;
static struct { float x, y, z, sx, sy, sz; } walls[2][MAX_WALLS];
static int nwalls[2], cur;
static uint32_t stream[160], n, slot_count, slot_clear;
static float *verts, *consts;
static uint32_t nverts, pitch;
static void *fb;
static wm_shm_t *mb;
static wm_key_ring_t *keys;
static uint32_t *pixels;
static int win, shared, quit;
static uint8_t held[256], tapped[256], sc_key[512];
static uint32_t seed = 1;
static int material;
static audiod_shm_t *au;
static audiod_client_stream_t au_st;
static struct { uint32_t left, phase, step; int vol; } voice[VOICES];
static uint64_t last_ms, next_check, next_frame;
static float dt;

static void emit(uint32_t v) { stream[n++] = v; }
static uint32_t fbits(float f) { union { float f; uint32_t u; } x; x.f = f; return x.u; }

float me_sin(float x) {
    while (x > 3.14159265f) x -= 6.2831853f;
    while (x < -3.14159265f) x += 6.2831853f;
    float x2 = x * x;
    return x * (1 - x2 / 6 * (1 - x2 / 20 * (1 - x2 / 42 * (1 - x2 / 72))));
}
float me_cos(float x) { return me_sin(x + 1.5707963f); }

static int make_bo(uint32_t usage, uint32_t fmt, uint32_t w, uint32_t h,
                   uint32_t bytes, uint32_t *bo) {
    gfx2d_gpu3d_bo_desc_t d;
    memset(&d, 0, sizeof(d));
    d.usage = usage; d.placement = GPU3D_PLACE_SYSTEM;
    d.format = fmt; d.width = w; d.height = h; d.size_bytes = bytes;
    return gfx2d_gpu3d_bo_create(&gfx, &d, bo, NULL);
}

static void build_stream(void) {
    emit(GPU3D_CMD_HDR(GPU3D_OP_SET_RENDER_TARGETS, 7));
    emit(1); emit(BO_COLOR); emit(GPU3D_NO_BO); emit(GPU3D_NO_BO); emit(GPU3D_NO_BO);
    emit(BO_DEPTH);
    emit(GPU3D_CMD_HDR(GPU3D_OP_SET_VIEWPORT, 7));
    emit(fbits(0)); emit(fbits(0)); emit(fbits(W)); emit(fbits(H));
    emit(fbits(0)); emit(fbits(1));
    emit(GPU3D_CMD_HDR(GPU3D_OP_SET_RASTER, 5));
    emit(GPU3D_CULL_NONE); emit(0); emit(0); emit(0);
    emit(GPU3D_CMD_HDR(GPU3D_OP_SET_BLEND, 9));
    emit(0);
    emit(GPU3D_BLEND_ONE); emit(GPU3D_BLEND_ZERO); emit(GPU3D_BLEND_OP_ADD);
    emit(GPU3D_BLEND_ONE); emit(GPU3D_BLEND_ZERO); emit(GPU3D_BLEND_OP_ADD);
    emit(0xF);
    emit(GPU3D_CMD_HDR(GPU3D_OP_SET_DEPTH_STENCIL, 5));
    emit(1); emit(1); emit(GPU3D_CMP_LESS); emit(0);
    emit(GPU3D_CMD_HDR(GPU3D_OP_CLEAR, 8));
    emit(GPU3D_CLEAR_COLOR | GPU3D_CLEAR_DEPTH);
    slot_clear = n;
    emit(fbits(0.4f)); emit(fbits(0.6f)); emit(fbits(0.9f)); emit(fbits(1));
    emit(fbits(1)); emit(0);
    emit(GPU3D_CMD_HDR(GPU3D_OP_SET_VERTEX_LAYOUT, 10));
    emit(2);
    emit(0); emit(0);                 emit(GPU3D_FMT_R32G32B32_FLOAT); emit(0);
    emit(0); emit(3 * sizeof(float)); emit(GPU3D_FMT_R32G32B32A32_FLOAT); emit(1);
    emit(GPU3D_CMD_HDR(GPU3D_OP_SET_VERTEX_BUFFER, 5));
    emit(0); emit(BO_VERTS); emit(0); emit(STRIDE);
    emit(GPU3D_CMD_HDR(GPU3D_OP_SET_CONSTANT_BUFFER, 6));
    emit(GPU3D_STAGE_VERTEX); emit(0); emit(BO_CONSTS); emit(0); emit(12 * sizeof(float));
    emit(GPU3D_CMD_HDR(GPU3D_OP_BIND_SHADER, 3));
    emit(GPU3D_STAGE_VERTEX); emit(0);
    emit(GPU3D_CMD_HDR(GPU3D_OP_BIND_SHADER, 3));
    emit(GPU3D_STAGE_FRAGMENT); emit(1);
    emit(GPU3D_CMD_HDR(GPU3D_OP_DRAW, 4));
    emit(GPU3D_TOPO_TRIANGLE_LIST);
    slot_count = n;
    emit(0); emit(0);
    /* HUD: drawn on top, no depth test */
    emit(GPU3D_CMD_HDR(GPU3D_OP_SET_DEPTH_STENCIL, 5));
    emit(0); emit(0); emit(GPU3D_CMP_ALWAYS); emit(0);
    emit(GPU3D_CMD_HDR(GPU3D_OP_SET_SAMPLER, 6));
    emit(0); emit(GPU3D_FILTER_NEAREST); emit(GPU3D_FILTER_NEAREST);
    emit(GPU3D_WRAP_CLAMP); emit(GPU3D_WRAP_CLAMP);
    emit(GPU3D_CMD_HDR(GPU3D_OP_SET_VERTEX_LAYOUT, 14));
    emit(3);
    emit(0); emit(0);                 emit(GPU3D_FMT_R32G32_FLOAT);    emit(0);
    emit(0); emit(2 * sizeof(float)); emit(GPU3D_FMT_R32G32_FLOAT);    emit(1);
    emit(0); emit(4 * sizeof(float)); emit(GPU3D_FMT_R32G32B32_FLOAT); emit(2);
    emit(GPU3D_CMD_HDR(GPU3D_OP_SET_VERTEX_BUFFER, 5));
    emit(0); emit(BO_TEXT); emit(0); emit(TSTRIDE);
    emit(GPU3D_CMD_HDR(GPU3D_OP_SET_TEXTURE, 4));
    emit(GPU3D_STAGE_FRAGMENT); emit(0); emit(BO_ATLAS);
    emit(GPU3D_CMD_HDR(GPU3D_OP_BIND_SHADER, 3));
    emit(GPU3D_STAGE_VERTEX); emit(2);
    emit(GPU3D_CMD_HDR(GPU3D_OP_BIND_SHADER, 3));
    emit(GPU3D_STAGE_FRAGMENT); emit(3);
    emit(GPU3D_CMD_HDR(GPU3D_OP_DRAW, 4));
    emit(GPU3D_TOPO_TRIANGLE_LIST);
    slot_ui_count = n; emit(0); emit(0);
}

static fnt_font_t *load_font(const char *path) {
    int fd = open(path, O_RDONLY, 0);
    if (fd < 0) return NULL;
    long len = lseek(fd, 0, SEEK_END);
    lseek(fd, 0, SEEK_SET);
    fnt_font_t *out = NULL;
    uint8_t *data = len > 0 ? malloc((size_t)len) : NULL;
    if (data) {
        size_t got = 0;
        while (got < (size_t)len) {
            ssize_t r = read(fd, data + got, (size_t)len - got);
            if (r <= 0) break;
            got += (size_t)r;
        }
        if (got == (size_t)len) out = fnt_load_font(data, got);
        free(data);
    }
    close(fd);
    if (out && fnt_is_vector(out)) { fnt_free_font(out); out = NULL; }  /* bitmap only */
    return out;
}

/* bake ASCII 32..126 into one texture, so text is drawn by the GPU */
static int build_atlas(void) {
    font = load_font("/ModuOS/shared/assets/fonts/Terminus.fnt");
    if (!font) font = load_font("/ModuOS/shared/assets/fonts/Unicode.fnt");
    if (!font) { printf("mdengine: no bitmap .fnt font found\n"); return 0; }
    gw = font->header.glyph_width; gh = font->header.glyph_height;
    aw = gw * COLS; ah = gh * 6u;
    if (make_bo(GPU3D_BO_SAMPLED | GPU3D_BO_CPU_MAP | GPU3D_BO_DIRTY_TRACKED,
                GPU3D_FMT_B8G8R8A8_UNORM, aw, ah, 0, &bos[BO_ATLAS])) return 0;
    void *p; uint32_t row;
    if (gfx2d_gpu3d_bo_map(&gfx, bos[BO_ATLAS], &p, NULL, &row)) return 0;
    for (uint32_t y = 0; y < ah; y++) memset((uint8_t *)p + y * row, 0, aw * 4);
    for (int ch = 32; ch < 127; ch++) {
        fnt_glyph_t *g = fnt_get_glyph(font, (uint32_t)ch);
        uint32_t ox = (uint32_t)(ch - 32) % COLS * gw, oy = (uint32_t)(ch - 32) / COLS * gh;
        for (uint32_t y = 0; y < gh; y++) {
            uint32_t *line = (uint32_t *)((uint8_t *)p + (oy + y) * row);
            for (uint32_t x = 0; x < gw; x++)
                if (fnt_get_pixel(g, (int)x, (int)y)) line[ox + x] = 0xFFFFFFFFu;
        }
    }
    for (uint32_t y = 0; y < gh; y++)          /* cell 95: solid white */
        for (uint32_t x = 0; x < gw; x++)
            ((uint32_t *)((uint8_t *)p + (5 * gh + y) * row))[15 * gw + x] = 0xFFFFFFFFu;
    gfx2d_gpu3d_bo_dirty(&gfx, bos[BO_ATLAS], 0, 0, aw, ah);
    return 1;
}

#define TRY(x) do { if (x) { printf("mdengine: line %d failed\n", __LINE__); return 0; } } while (0)

#define SHADER_TRY(x) do { if (x) { gpu3d_popup_report(&gfx, title, "shader rejected or no 3D backend", 0); return 0; } } while (0)

static void audio_start(void);

int me_init(const char *title) {
    void *p;
    TRY(gfx2d_open(&gfx));
    {
        gfx2d_gpu3d_caps_t c;
        memset(&c, 0, sizeof(c));
        if (gfx2d_gpu3d_get_caps(&gfx, &c) || !(c.flags & GPU3D_CAPF_PROGRAMMABLE) || !(c.flags & GPU3D_CAPF_DEPTH)) {
            gpu3d_popup_report(&gfx, title, "no usable 3D backend", 0);
            return 0;
        }
    }
    SHADER_TRY(gfx2d_gpu3d_shader_create(&gfx, GPU3D_STAGE_VERTEX, vs_umcs, sizeof(vs_umcs), &shaders[0]));
    SHADER_TRY(gfx2d_gpu3d_shader_create(&gfx, GPU3D_STAGE_FRAGMENT, fs_umcs, sizeof(fs_umcs), &shaders[1]));
    SHADER_TRY(gfx2d_gpu3d_shader_create(&gfx, GPU3D_STAGE_VERTEX, ui_umcs, sizeof(ui_umcs), &shaders[2]));
    SHADER_TRY(gfx2d_gpu3d_shader_create(&gfx, GPU3D_STAGE_FRAGMENT, txt_umcs, sizeof(txt_umcs), &shaders[3]));
    TRY(make_bo(GPU3D_BO_SAMPLED | GPU3D_BO_RENDER_TARGET,
                GPU3D_FMT_B8G8R8A8_UNORM, W, H, 0, &bos[BO_COLOR]));
    TRY(make_bo(GPU3D_BO_DEPTH_STENCIL, GPU3D_FMT_D32_FLOAT, W, H, 0, &bos[BO_DEPTH]));
    TRY(make_bo(GPU3D_BO_VERTEX | GPU3D_BO_CPU_MAP | GPU3D_BO_DIRTY_TRACKED, 0, 0, 0,
                MAX_VERTS * STRIDE, &bos[BO_VERTS]));
    TRY(make_bo(GPU3D_BO_VERTEX | GPU3D_BO_CPU_MAP | GPU3D_BO_DIRTY_TRACKED, 0, 0, 0,
                MAX_UI * TSTRIDE, &bos[BO_TEXT]));
    TRY(gfx2d_gpu3d_bo_map(&gfx, bos[BO_TEXT], &p, NULL, NULL));   tv = p;
    TRY(!build_atlas());
    TRY(make_bo(GPU3D_BO_CONSTANT | GPU3D_BO_CPU_MAP, 0, 0, 0, 48, &bos[BO_CONSTS]));
    TRY(gfx2d_gpu3d_bo_map(&gfx, bos[BO_VERTS], &p, NULL, NULL));  verts = p;
    TRY(gfx2d_gpu3d_bo_map(&gfx, bos[BO_CONSTS], &p, NULL, NULL)); consts = p;

    mb = wm_ipc_connect(3000);
    if (!mb) { printf("mdengine: start mdw first\n"); return 0; }
    wm_request_t req; wm_response_t resp;
    memset(&req, 0, sizeof(req));
    req.cmd = WM_CMD_CREATE;
    req.w = W; req.h = H;
    req.flags = WM_FLAG_NO_MAXIMIZE | WM_FLAG_KEY_RELEASES;
    req.pid = (uint32_t)getpid();
    strncpy(req.title, title, sizeof(req.title) - 1);
    TRY(wm_ipc_call(mb, &req, &resp, 3000) != 0 || !resp.success);
    win = resp.win_id;
    int fd = shm_open(resp.shm_name, O_RDWR, 0, 0);
    TRY(fd < 0);
    pixels = mmap(NULL, (size_t)resp.shm_size, PROT_R | PROT_W, MAP_SHARED, fd);
    TRY(pixels == MAP_FAILED);
    int kfd = shm_open(resp.key_shm_name, O_RDWR, 0, 0);
    TRY(kfd < 0);
    p = mmap(NULL, (size_t)resp.key_shm_size, PROT_R | PROT_W, MAP_SHARED, kfd);
    TRY(p == MAP_FAILED);
    keys = p;
    int mfd = shm_open(resp.mouse_shm_name, O_RDWR, 0, 0);
    if (mfd >= 0) {
        p = mmap(NULL, (size_t)resp.mouse_shm_size, PROT_R | PROT_W, MAP_SHARED, mfd);
        if (p != MAP_FAILED) mice = p;
    }

    gfx2d_gpu3d_bo_share_t share;
    memset(&share, 0, sizeof(share));
    shared = gfx2d_gpu3d_bo_export(&gfx, bos[BO_COLOR], &share) == 0 &&
             wm_set_surface(mb, win, share.share_id, W, H, GPU3D_FMT_B8G8R8A8_UNORM) == 0;
    if (!shared) {
        gfx2d_gpu3d_bo_destroy(&gfx, bos[BO_COLOR]);
        TRY(make_bo(GPU3D_BO_RENDER_TARGET | GPU3D_BO_CPU_MAP,
                    GPU3D_FMT_B8G8R8A8_UNORM, W, H, 0, &bos[BO_COLOR]));
        TRY(gfx2d_gpu3d_bo_map(&gfx, bos[BO_COLOR], &fb, NULL, &pitch));
    }
    build_stream();
    gfx2d_gpu3d_caps_t caps;
    memset(&caps, 0, sizeof(caps));
    if (!gfx2d_gpu3d_get_caps(&gfx, &caps))
        printf("mdengine: 3D flags 0x%x, dedicated VRAM %s, shared surface %s\n",
               (unsigned)caps.flags, (caps.flags & GPU3D_CAPF_VRAM) ? "yes" : "no",
               shared ? "yes" : "no (copying on CPU)");
    me_camera(0, 2, -6, 0, 0);
    me_background(ME_RGB(102, 153, 230));
    consts[11] = 0;
    audio_start();
    last_ms = next_frame = time_ms();
    return 1;
}

static void audio_start(void) {
    au = audiod_connect(300);
    if (!au) { printf("mdengine: audiod not running, no sound\n"); return; }
    if (audiod_stream_open(au, RATE, 2, AUDIOD_CARD_DEFAULT, &au_st) != 0) {
        printf("mdengine: audiod refused a stream, no sound\n");
        munmap(au, sizeof(audiod_shm_t));
        au = NULL;
    }
}

/* keep about 60 ms of sound queued */
static void audio_pump(void) {
    static int16_t out[1400 * 2];
    int busy = 0;
    for (int i = 0; i < VOICES; i++) busy |= voice[i].left != 0;
    if (!au || !busy) return;
    uint32_t queued = __atomic_load_n(&au_st.ring->head, __ATOMIC_ACQUIRE) -
                      __atomic_load_n(&au_st.ring->tail, __ATOMIC_ACQUIRE);
    if (queued >= 1400) return;
    uint32_t count = 1400 - queued;
    for (uint32_t s = 0; s < count; s++) {
        int mix = 0;
        for (int i = 0; i < VOICES; i++)
            if (voice[i].left) {
                mix += (voice[i].phase & 0x8000u) ? -voice[i].vol : voice[i].vol;
                voice[i].phase += voice[i].step;
                voice[i].left--;
            }
        if (mix > 32767) mix = 32767;
        if (mix < -32768) mix = -32768;
        out[s * 2] = out[s * 2 + 1] = (int16_t)mix;
    }
    audiod_stream_write(&au_st, out, count);
}

static int translate(const KeyboardEventData *k) {
    switch (k->keycode) {
    case KEY_ARROW_UP: return ME_UP;
    case KEY_ARROW_DOWN: return ME_DOWN;
    case KEY_ARROW_LEFT: return ME_LEFT;
    case KEY_ARROW_RIGHT: return ME_RIGHT;
    case KEY_ESCAPE: return ME_ESC;
    case KEY_ENTER: return ME_ENTER;
    case KEY_LEFT_SHIFT: case KEY_RIGHT_SHIFT: return ME_SHIFT;
    case KEY_SPACE: return ' ';
    case KEY_TAB: return ME_TAB;
    default: break;
    }
    int a = (unsigned char)k->ascii;
    if (a >= 'A' && a <= 'Z') a += 'a' - 'A';
    return a < 128 ? a : 0;
}

int me_running(void) {
    KeyboardEventData k;
    int released;
    memset(tapped, 0, sizeof(tapped));
    while (wm_key_ring_pop_ex(keys, &k, &released)) {
        unsigned sc = (unsigned)k.scancode | (k.is_extended ? 256u : 0u);
        if (!released) { sc_key[sc] = (uint8_t)translate(&k);
            if (!held[sc_key[sc]]) tapped[sc_key[sc]] = 1;
            held[sc_key[sc]] = 1; }
        else { held[sc_key[sc]] = 0; sc_key[sc] = 0; }
    }
    wm_mouse_event_t m;
    mouse_x = mouse_y = 0;
    while (mice && wm_mouse_ring_pop(mice, &m)) {
        if (m.type == WM_MOUSE_REL) {
            mouse_x += (float)m.x; mouse_y += (float)m.y;
            buttons = m.buttons;
        } else if (m.type == WM_MOUSE_CAPTURE_LOST) {
            captured = 0; buttons = 0;
        } else if (m.type == WM_MOUSE_DOWN) {
            buttons = m.buttons;
            if (!captured && wm_set_capture(mb, win, 1) == 0) captured = 1;
        } else if (m.type == WM_MOUSE_UP) {
            buttons = m.buttons;
        }
    }
    if (captured && held[ME_TAB]) { wm_set_capture(mb, win, 0); captured = 0; }
    uint64_t now = time_ms();
    if (now >= next_check) {
        wm_win_info_t list[WM_MAX_WINDOWS];
        int count = wm_list_windows(mb, list), alive = 0;
        for (int i = 0; i < count; i++)
            if (list[i].win_id == win) {
                alive = 1;
                if (!list[i].focused) { memset(held, 0, sizeof(held)); buttons = 0; }
            }
        if (count >= 0 && !alive) quit = 1;
        next_check = now + 250;
    }
    dt = (float)(now - last_ms) * 0.001f;
    if (dt > 0.05f) dt = 0.05f;
    last_ms = now;
    /* let the last frame finish before we overwrite its vertices */
    if (fence) { gfx2d_gpu3d_fence_wait(&gfx, fence, 0); fence = 0; }
    nverts = 0;
    nui = 0;
    audio_pump();
    if (quit && au) { audiod_stream_close(au, &au_st); au = NULL; }
    return !quit;
}

float me_dt(void) { return dt; }
int   me_fps(void) { return fps; }
void  me_limit_fps(int max) {
    frame_ms = max > 0 ? 1000u / (uint32_t)max : 0;
    next_frame = time_ms();
}
int   me_key(int key) { return key > 0 && key < 256 && held[key]; }
void  me_quit(void) { quit = 1; }

void me_background(unsigned c) {
    consts[8] = (float)((c >> 16) & 255) / 255.0f;
    consts[9] = (float)((c >> 8) & 255) / 255.0f;
    consts[10] = (float)(c & 255) / 255.0f;
    stream[slot_clear]     = fbits((float)((c >> 16) & 255) / 255.0f);
    stream[slot_clear + 1] = fbits((float)((c >> 8) & 255) / 255.0f);
    stream[slot_clear + 2] = fbits((float)(c & 255) / 255.0f);
}

void me_camera(float x, float y, float z, float turn, float tilt) {
    consts[0] = x; consts[1] = y; consts[2] = z; consts[3] = (float)W / (float)H;
    consts[4] = me_cos(turn); consts[5] = me_sin(turn); consts[6] = me_cos(tilt); consts[7] = me_sin(tilt);
}

void me_cube(float x, float y, float z, float sx, float sy, float sz, unsigned color) {
    /* 6 faces, 4 corners each: bit0 = +x, bit1 = +y, bit2 = +z */
    static const uint8_t face[6][4] = {
        {2,3,7,6}, {0,1,5,4}, {0,1,3,2}, {4,5,7,6}, {1,5,7,3}, {0,4,6,2} };
    static const float light[6] = { 1.0f, 0.4f, 0.8f, 0.55f, 0.7f, 0.65f };
    static const uint8_t order[6] = { 0, 1, 2, 0, 2, 3 };
    if (nverts + 36 > MAX_VERTS) return;
    for (int f = 0; f < 6; f++)
        for (int i = 0; i < 6; i++) {
            int c = face[f][order[i]];
            float *v = verts + nverts++ * VF;
            v[0] = x + ((c & 1) ? sx : -sx) * 0.5f;
            v[1] = y + ((c & 2) ? sy : -sy) * 0.5f;
            v[2] = z + ((c & 4) ? sz : -sz) * 0.5f;
            v[3] = (float)((color >> 16) & 255) / 255.0f * light[f];
            v[4] = (float)((color >> 8) & 255) / 255.0f * light[f];
            v[5] = (float)(color & 255) / 255.0f * light[f];
            v[6] = (float)(material + ((f == 0 || f == 1) ? 10 : 0));   /* 10+ = flat face */
        }
}

static float absf_(float v) { return v < 0 ? -v : v; }

float me_mouse_x(void) { return mouse_x; }
float me_mouse_y(void) { return mouse_y; }
int   me_click(void) { return (buttons & WM_MBTN_LEFT) != 0; }

void me_wall(float x, float y, float z, float sx, float sy, float sz, unsigned color) {
    me_cube(x, y, z, sx, sy, sz, color);
    if (nwalls[cur] < MAX_WALLS) {
        int i = nwalls[cur]++;
        walls[cur][i].x = x; walls[cur][i].y = y; walls[cur][i].z = z;
        walls[cur][i].sx = sx; walls[cur][i].sy = sy; walls[cur][i].sz = sz;
    }
}

/* checks against the walls drawn in the previous frame */
static int blocked(float x, float z, float size) {
    int p = cur ^ 1;
    for (int i = 0; i < nwalls[p]; i++)
        if (absf_(x - walls[p][i].x) * 2 < size + walls[p][i].sx &&
            absf_(z - walls[p][i].z) * 2 < size + walls[p][i].sz) return 1;
    return 0;
}

void me_move(float *x, float *z, float dx, float dz, float size) {
    if (!blocked(*x + dx, *z, size)) *x += dx;
    if (!blocked(*x, *z + dz, size)) *z += dz;
}

void me_text(int x, int y, int scale, unsigned color, const char *str) {
    static const uint8_t corner[6] = { 0, 1, 3, 0, 3, 2 };
    for (; *str; str++) {
        int ch = (unsigned char)*str;
        if (ch < 32 || ch > 126) ch = '?';
        fnt_glyph_t *g = fnt_get_glyph(font, (uint32_t)ch);
        int adv = (g && g->width ? g->width : (int)gw) * scale;
        if (ch != ' ' && nui + 6 <= MAX_UI) {
            float u = (float)((uint32_t)(ch - 32) % COLS * gw);
            float v = (float)((uint32_t)(ch - 32) / COLS * gh);
            for (int i = 0; i < 6; i++) {
                int rx = corner[i] & 1, by = (corner[i] >> 1) & 1;
                float *o = tv + nui++ * 7;
                o[0] = (float)(x + rx * (int)gw * scale) * 2.0f / W - 1.0f;
                o[1] = 1.0f - (float)(y + by * (int)gh * scale) * 2.0f / H;
                o[2] = (u + (float)(rx * (int)gw)) / (float)aw;
                o[3] = (v + (float)(by * (int)gh)) / (float)ah;
                o[4] = (float)((color >> 16) & 255) / 255.0f;
                o[5] = (float)((color >> 8) & 255) / 255.0f;
                o[6] = (float)(color & 255) / 255.0f;
            }
        }
        x += adv;
    }
}

void me_number(int x, int y, int scale, unsigned color, int value) {
    char buf[13], *p = buf + 12;
    unsigned v = value < 0 ? 0u - (unsigned)value : (unsigned)value;
    *p = 0;
    do { *--p = (char)('0' + v % 10); v /= 10; } while (v);
    if (value < 0) *--p = '-';
    me_text(x, y, scale, color, p);
}
int me_hit(float ax, float ay, float az, float asx, float asy, float asz,
           float bx, float by, float bz, float bsx, float bsy, float bsz) {
    return absf_(ax - bx) * 2 < asx + bsx && absf_(ay - by) * 2 < asy + bsy &&
           absf_(az - bz) * 2 < asz + bsz;
}

void me_end_frame(void) {
    stream[slot_count] = nverts;
    stream[slot_ui_count] = nui;
    if (nverts) gfx2d_gpu3d_bo_dirty(&gfx, bos[BO_VERTS], 0, 0, nverts * STRIDE, 1);
    if (nui) gfx2d_gpu3d_bo_dirty(&gfx, bos[BO_TEXT], 0, 0, nui * TSTRIDE, 1);
    cur ^= 1;
    nwalls[cur] = 0;
    if (gfx2d_gpu3d_submit(&gfx, stream, n, bos, BO_COUNT, shaders, 4, &fence) ||
        (!shared && gfx2d_gpu3d_fence_wait(&gfx, fence, 0))) {
        printf("mdengine: render failed\n");
        quit = 1;
        return;
    }
    frames++;
    if (time_ms() - fps_since >= 1000) {
        fps = (int)((uint64_t)frames * 1000u / (time_ms() - fps_since));
        frames = 0;
        fps_since = time_ms();
    }
    if (!shared)
        for (uint32_t y = 0; y < H; y++)
            memcpy(pixels + y * W, (uint8_t *)fb + y * pitch, W * 4);
    wm_damage(mb, win, 0, 0, W, H);
    if (frame_ms) {                       /* optional cap, off by default */
        next_frame += frame_ms;
        while (time_ms() < next_frame) yield();
        if (time_ms() > next_frame + 200) next_frame = time_ms();
    } else {
        yield();
    }
}

int me_pressed(int key) { return key > 0 && key < 256 && tapped[key]; }

float me_random(float lo, float hi) {
    seed ^= seed << 13; seed ^= seed >> 17; seed ^= seed << 5;
    return lo + (hi - lo) * (float)(seed & 0xFFFF) / 65535.0f;
}

static void vertex(float x, float y, float z, unsigned color, float light) {
    float *v = verts + nverts++ * VF;
    v[6] = (float)material;
    v[0] = x; v[1] = y; v[2] = z;
    v[3] = (float)((color >> 16) & 255) / 255.0f * light;
    v[4] = (float)((color >> 8) & 255) / 255.0f * light;
    v[5] = (float)(color & 255) / 255.0f * light;
}

void me_box_turned(float x, float y, float z, float sx, float sy, float sz,
                   float turn, unsigned color) {
    uint32_t first = nverts;
    float c = me_cos(turn), s = me_sin(turn);
    me_cube(0, 0, 0, sx, sy, sz, color);
    for (uint32_t i = first; i < nverts; i++) {
        float *v = verts + i * VF, px = v[0], pz = v[2];
        v[0] = x + px * c + pz * s;
        v[1] += y;
        v[2] = z - px * s + pz * c;
    }
}

void me_sphere(float x, float y, float z, float size, unsigned color) {
    static const uint8_t corner[6][2] = { {0,0},{1,0},{1,1},{0,0},{1,1},{0,1} };
    float r = size * 0.5f;
    if (nverts + 8 * 12 * 6 > MAX_VERTS) return;
    for (int ring = 0; ring < 8; ring++)
        for (int seg = 0; seg < 12; seg++)
            for (int i = 0; i < 6; i++) {
                float a = -1.5707963f + (float)(ring + corner[i][1]) * 0.3926991f;
                float b = (float)(seg + corner[i][0]) * 0.5235988f;
                float ny = me_sin(a), nx = me_cos(a) * me_cos(b), nz = me_cos(a) * me_sin(b);
                vertex(x + nx * r, y + ny * r, z + nz * r, color,
                       0.65f + 0.3f * ny - 0.05f * nz);
            }
}

void me_rect(int x, int y, int w, int h, unsigned color) {
    static const uint8_t corner[6] = { 0, 1, 3, 0, 3, 2 };
    if (nui + 6 > MAX_UI) return;
    for (int i = 0; i < 6; i++) {
        float *o = tv + nui++ * 7;
        o[0] = (float)(x + (corner[i] & 1) * w) * 2.0f / W - 1.0f;
        o[1] = 1.0f - (float)(y + (corner[i] >> 1) * h) * 2.0f / H;
        o[2] = (15.5f * (float)gw) / (float)aw;
        o[3] = (5.5f * (float)gh) / (float)ah;
        o[4] = (float)((color >> 16) & 255) / 255.0f;
        o[5] = (float)((color >> 8) & 255) / 255.0f;
        o[6] = (float)(color & 255) / 255.0f;
    }
}

/* does a standing body overlap any wall of the previous frame? */
static int body_hits(float x, float y, float z, const me_body *b, float *top) {
    int p = cur ^ 1, hit = 0;
    for (int i = 0; i < nwalls[p]; i++) {
        float t = walls[p][i].y + walls[p][i].sy * 0.5f;
        float bot = walls[p][i].y - walls[p][i].sy * 0.5f;
        if (absf_(x - walls[p][i].x) * 2 < b->width + walls[p][i].sx &&
            absf_(z - walls[p][i].z) * 2 < b->width + walls[p][i].sz &&
            y < t && y + b->height > bot) {
            if (top && (!hit || t > *top)) *top = t;
            hit = 1;
        }
    }
    return hit;
}

void me_body_move(me_body *b, float dx, float dz) {
    if (!nwalls[cur ^ 1] || dt <= 0) return;      /* nothing drawn yet */
    if (!body_hits(b->x + dx, b->y, b->z, b, NULL)) b->x += dx;
    if (!body_hits(b->x, b->y, b->z + dz, b, NULL)) b->z += dz;
    b->speed_y -= 20.0f * dt;
    float ny = b->y + b->speed_y * dt, top = 0;
    b->on_ground = 0;
    if (!body_hits(b->x, ny, b->z, b, &top)) { b->y = ny; return; }
    if (b->speed_y < 0) { b->y = top; b->on_ground = 1; }
    b->speed_y = 0;
}

void me_beep(int hz, int ms, int volume) {
    if (hz <= 0 || ms <= 0) return;
    for (int i = 0; i < VOICES; i++)
        if (!voice[i].left) {
            voice[i].left = (uint32_t)ms * RATE / 1000u;
            voice[i].step = (uint32_t)hz * 65536u / RATE;
            voice[i].phase = 0;
            voice[i].vol = (volume < 0 ? 0 : volume > 100 ? 100 : volume) * 80;
            return;
        }
}

void me_material(int m) { material = m; }
void me_fog(float distance) { consts[11] = distance; }

/* ---- OBJ models ---- */
static const char *obj_number(const char *s, float *out) {
    float v = 0, scale = 1, sign = 1;
    while (*s == ' ' || *s == '\t') s++;
    if (*s == '-') { sign = -1; s++; }
    while (*s >= '0' && *s <= '9') v = v * 10 + (float)(*s++ - '0');
    if (*s == '.')
        for (s++; *s >= '0' && *s <= '9'; s++) { scale *= 0.1f; v += (float)(*s - '0') * scale; }
    if (*s == 'e' || *s == 'E') {
        int es = 1, e = 0;
        s++;
        if (*s == '-') { es = -1; s++; } else if (*s == '+') s++;
        while (*s >= '0' && *s <= '9') e = e * 10 + (*s++ - '0');
        while (e-- > 0) v = es > 0 ? v * 10 : v * 0.1f;
    }
    *out = v * sign;
    return s;
}

static float obj_root(float v) {
    float r = v > 1 ? v : 1;
    for (int i = 0; i < 40; i++) r = 0.5f * (r + v / r);
    return r;
}

/* text must end with a 0 byte */
static int obj_parse(const char *text, me_model *m) {
    int nv = 0, ntri = 0;
    for (const char *s = text; *s; ) {            /* count */
        if (s[0] == 'v' && s[1] == ' ') nv++;
        if (s[0] == 'f' && s[1] == ' ') {
            int k = 0;
            for (const char *p = s + 1; *p && *p != '\n'; p++)
                if ((*p == ' ' || *p == '\t') && p[1] > ' ') k++;
            if (k > 2) ntri += k - 2;
        }
        while (*s && *s++ != '\n') {}
    }
    if (!nv || !ntri) return 0;
    float *pos = malloc((size_t)nv * 3 * sizeof(float));
    m->data = malloc((size_t)ntri * 3 * 4 * sizeof(float));   /* x y z light */
    if (!pos || !m->data) { free(pos); free(m->data); m->data = NULL; return 0; }
    int got = 0, out = 0;
    for (const char *s = text; *s; ) {
        if (s[0] == 'v' && s[1] == ' ') {
            const char *p = s + 1;
            for (int i = 0; i < 3; i++) p = obj_number(p, &pos[got * 3 + i]);
            got++;
        } else if (s[0] == 'f' && s[1] == ' ') {
            int first = -1, prev = -1;
            const char *p = s + 1;
            for (;;) {
                while (*p == ' ' || *p == '\t') p++;
                if (*p != '-' && (*p < '0' || *p > '9')) break;
                float f;
                p = obj_number(p, &f);
                while (*p > ' ') p++;              /* skip /vt/vn */
                int id = f < 0 ? got + (int)f : (int)f - 1;
                if (id < 0 || id >= got) break;
                if (first < 0) first = id;
                else if (prev < 0) prev = id;
                else {
                    int t[3] = { first, prev, id };
                    float *a = pos + first * 3, *b = pos + prev * 3, *c = pos + id * 3;
                    float ux = b[0]-a[0], uy = b[1]-a[1], uz = b[2]-a[2];
                    float vx = c[0]-a[0], vy = c[1]-a[1], vz = c[2]-a[2];
                    float nx = uy*vz - uz*vy, ny = uz*vx - ux*vz, nz = ux*vy - uy*vx;
                    float len = obj_root(nx*nx + ny*ny + nz*nz);
                    float light = len > 0 ? 0.65f + 0.3f * ny / len - 0.05f * nz / len : 0.65f;
                    for (int i = 0; i < 3 && out < ntri * 3; i++, out++) {
                        memcpy(m->data + out * 4, pos + t[i] * 3, 3 * sizeof(float));
                        m->data[out * 4 + 3] = light;
                    }
                    prev = id;
                }
            }
        }
        while (*s && *s++ != '\n') {}
    }
    free(pos);
    m->count = out - out % 3;
    return m->count > 0;
}

int me_load_obj(me_model *m, const char *path) {
    m->data = NULL; m->count = 0;
    int fd = open(path, O_RDONLY, 0);
    if (fd < 0) { printf("mdengine: cannot open %s\n", path); return 0; }
    long len = lseek(fd, 0, SEEK_END);
    lseek(fd, 0, SEEK_SET);
    char *text = len > 0 ? malloc((size_t)len + 1) : NULL;
    size_t got = 0;
    while (text && got < (size_t)len) {
        ssize_t r = read(fd, text + got, (size_t)len - got);
        if (r <= 0) break;
        got += (size_t)r;
    }
    close(fd);
    if (!text) return 0;
    text[got] = 0;
    int ok = obj_parse(text, m);
    free(text);
    return ok;
}

void me_draw_model(const me_model *m, float x, float y, float z, float scale,
                   float turn, unsigned color) {
    if (!m->data || nverts + (uint32_t)m->count > MAX_VERTS) return;
    float c = me_cos(turn), s = me_sin(turn);
    for (int i = 0; i < m->count; i++) {
        const float *v = m->data + i * 4;
        vertex(x + (v[0] * c + v[2] * s) * scale, y + v[1] * scale,
               z + (v[2] * c - v[0] * s) * scale, color, v[3]);
    }
}

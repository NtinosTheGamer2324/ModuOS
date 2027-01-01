#pragma once
/*
 * mb2gpu_raster.h - software rasteriser and gpu3d command interpreter for
 * MB2GPU. Included by mb2gpu_sqrm.c after mb2gpu_umcs.h.
 *
 * Conventions (see sdk/UMCS_ABI.md): clip space z in [0, w]; NDC y up, window
 * y down; pixel centres at +0.5; top-left fill rule; perspective-correct
 * varyings; depth is interpolated linearly in window space.
 *
 * Without a bound vertex shader, location 0 is the clip-space position and
 * location 1 (default white) becomes varying 0. Without a fragment shader
 * the output colour is varying 0. That keeps plain triangles working before
 * any UMCS program exists.
 */

#define MB2GPU_CLIP_W_EPS    1.0e-6f
#define MB2GPU_POLY_MAX      8u

typedef struct {
    float pos[4];
    float vary[UMCS_MAX_VARYINGS * 4];
} mb2gpu_vtx_t;

typedef struct {
    mb2gpu_umcs_ctx_t vctx, fctx;
    mb2gpu_vtx_t      poly[2][MB2GPU_POLY_MAX];
} mb2gpu_scratch_t;

typedef struct {
    const gpu3d_bo_t *bo;
    uint32_t offset, stride;
} mb2gpu_vb_t;

typedef struct {
    const gpu3d_bo_t *bo;
    uint32_t offset, size;
} mb2gpu_cb_t;

typedef struct {
    const sqrm_kernel_api_t *api;
    const gpu3d_job_t       *job;
    const gpu3d_bo_t        *rt, *depth;
    float                    vp[6];
    int                      have_vp;
    uint32_t                 scissor[4];
    gpu3d_blend_t            blend;
    gpu3d_depth_stencil_t    ds;
    gpu3d_raster_t           rs;
    gpu3d_sampler_t          smp[GPU3D_MAX_TEXTURE_SLOTS];
    uint32_t                 nattr;
    gpu3d_vertex_attr_t      attr[GPU3D_MAX_VERTEX_ATTRS];
    mb2gpu_vb_t              vb[GPU3D_MAX_VERTEX_SLOTS];
    const gpu3d_bo_t        *ib;
    uint32_t                 ib_off, ib_bits;
    mb2gpu_cb_t              cb[GPU3D_STAGE_COUNT][GPU3D_MAX_CONST_SLOTS];
    const gpu3d_bo_t        *tex[GPU3D_STAGE_COUNT][GPU3D_MAX_TEXTURE_SLOTS];
    const mb2gpu_umcs_prog_t *sh[GPU3D_STAGE_COUNT];
    mb2gpu_scratch_t        *scratch;
} mb2gpu_3d_state_t;

/* ------------------------------ pixel I/O ------------------------------ */

static uint32_t mb2gpu_3d_unorm8(float v)
{
    return (uint32_t)(mb2gpu_umcs_sat(v) * 255.0f + 0.5f);
}

static uint32_t *mb2gpu_3d_pixel(const gpu3d_bo_t *bo, uint32_t x, uint32_t y)
{
    return (uint32_t *)((uint8_t *)bo->kva + (uint64_t)y * bo->pitch_bytes + (uint64_t)x * 4u);
}

static void mb2gpu_3d_load_color(const gpu3d_bo_t *bo, uint32_t px, float c[4])
{
    const float k = 1.0f / 255.0f;
    float b0 = (float)(px & 0xFFu) * k, g = (float)((px >> 8) & 0xFFu) * k;
    float b2 = (float)((px >> 16) & 0xFFu) * k;

    if (bo->desc.format == GPU3D_FMT_R8G8B8A8_UNORM) { c[0] = b0; c[2] = b2; }
    else                                             { c[0] = b2; c[2] = b0; }
    c[1] = g;
    c[3] = bo->desc.format == GPU3D_FMT_B8G8R8X8_UNORM ? 1.0f : (float)(px >> 24) * k;
}

static uint32_t mb2gpu_3d_store_color(const gpu3d_bo_t *bo, const float c[4])
{
    uint32_t r = mb2gpu_3d_unorm8(c[0]), g = mb2gpu_3d_unorm8(c[1]);
    uint32_t b = mb2gpu_3d_unorm8(c[2]), a = mb2gpu_3d_unorm8(c[3]);

    if (bo->desc.format == GPU3D_FMT_B8G8R8X8_UNORM) a = 255;
    return bo->desc.format == GPU3D_FMT_R8G8B8A8_UNORM
         ? (a << 24) | (b << 16) | (g << 8) | r
         : (a << 24) | (r << 16) | (g << 8) | b;
}

static float mb2gpu_3d_blend_factor(uint32_t f, const float s[4], const float d[4], uint32_t ch)
{
    switch (f) {
    case GPU3D_BLEND_ZERO:          return 0.0f;
    case GPU3D_BLEND_ONE:           return 1.0f;
    case GPU3D_BLEND_SRC_ALPHA:     return s[3];
    case GPU3D_BLEND_INV_SRC_ALPHA: return 1.0f - s[3];
    case GPU3D_BLEND_DST_ALPHA:     return d[3];
    case GPU3D_BLEND_INV_DST_ALPHA: return 1.0f - d[3];
    case GPU3D_BLEND_SRC_COLOR:     return s[ch];
    case GPU3D_BLEND_INV_SRC_COLOR: return 1.0f - s[ch];
    case GPU3D_BLEND_DST_COLOR:     return d[ch];
    case GPU3D_BLEND_INV_DST_COLOR: return 1.0f - d[ch];
    default:                        return 1.0f;
    }
}

static float mb2gpu_3d_blend_op(uint32_t op, float s, float sf, float d, float df)
{
    switch (op) {
    case GPU3D_BLEND_OP_SUB:     return s * sf - d * df;
    case GPU3D_BLEND_OP_REV_SUB: return d * df - s * sf;
    case GPU3D_BLEND_OP_MIN:     return s < d ? s : d;
    case GPU3D_BLEND_OP_MAX:     return s > d ? s : d;
    default:                     return s * sf + d * df;
    }
}

static void mb2gpu_3d_write_pixel(const mb2gpu_3d_state_t *st, uint32_t x, uint32_t y,
                                  const float src[4])
{
    uint32_t *dp = mb2gpu_3d_pixel(st->rt, x, y);
    float out[4], dst[4];

    mb2gpu_3d_load_color(st->rt, *dp, dst);
    if (st->blend.enable) {
        for (uint32_t ch = 0; ch < 4; ch++) {
            int is_a = ch == 3;
            uint32_t sfn = is_a ? st->blend.src_alpha : st->blend.src_color;
            uint32_t dfn = is_a ? st->blend.dst_alpha : st->blend.dst_color;
            uint32_t op  = is_a ? st->blend.alpha_op  : st->blend.color_op;
            out[ch] = mb2gpu_3d_blend_op(op, src[ch], mb2gpu_3d_blend_factor(sfn, src, dst, ch),
                                         dst[ch], mb2gpu_3d_blend_factor(dfn, src, dst, ch));
        }
    } else {
        for (uint32_t ch = 0; ch < 4; ch++) out[ch] = src[ch];
    }
    for (uint32_t ch = 0; ch < 4; ch++)
        if (!(st->blend.write_mask & (1u << ch))) out[ch] = dst[ch];
    *dp = mb2gpu_3d_store_color(st->rt, out);
}

/* ---------------------------- vertex fetch ----------------------------- */

static void mb2gpu_3d_fetch_attr(const mb2gpu_3d_state_t *st, const gpu3d_vertex_attr_t *a,
                                 uint32_t vindex, uint32_t out[4])
{
    const mb2gpu_vb_t *vb;
    const uint8_t *src;
    uint32_t ncomp = 0, csize = 4, normalized = 0;
    uint64_t addr;

    out[0] = out[1] = out[2] = 0;
    out[3] = mb2gpu_umcs_u(1.0f);
    if (a->slot >= GPU3D_MAX_VERTEX_SLOTS) return;
    vb = &st->vb[a->slot];
    if (!vb->bo || !vb->bo->kva) return;

    switch (a->format) {
    case GPU3D_FMT_R32_FLOAT:          ncomp = 1; break;
    case GPU3D_FMT_R32G32_FLOAT:       ncomp = 2; break;
    case GPU3D_FMT_R32G32B32_FLOAT:    ncomp = 3; break;
    case GPU3D_FMT_R32G32B32A32_FLOAT: ncomp = 4; break;
    case GPU3D_FMT_R32_UINT:           ncomp = 1; out[3] = 1; break;
    case GPU3D_FMT_R16_UINT:           ncomp = 1; csize = 2; out[3] = 1; break;
    case GPU3D_FMT_R8_UNORM:           ncomp = 1; csize = 1; normalized = 1; break;
    case GPU3D_FMT_B8G8R8A8_UNORM: case GPU3D_FMT_B8G8R8X8_UNORM:
    case GPU3D_FMT_R8G8B8A8_UNORM:     ncomp = 4; csize = 1; normalized = 1; break;
    default: return;
    }

    addr = (uint64_t)vb->offset + (uint64_t)vindex * vb->stride + a->offset;
    if (addr + (uint64_t)ncomp * csize > vb->bo->size_bytes) return;
    src = (const uint8_t *)vb->bo->kva + addr;

    for (uint32_t i = 0; i < ncomp; i++) {
        if (csize == 4) {
            uint32_t v; memcpy(&v, src + 4u * i, 4);
            out[i] = v;
        } else if (csize == 2) {
            out[i] = (uint32_t)src[0] | (uint32_t)src[1] << 8;
        } else {
            out[i] = mb2gpu_umcs_u((float)src[i] * (1.0f / 255.0f));
        }
    }
    if (normalized && ncomp == 4 && a->format != GPU3D_FMT_R8G8B8A8_UNORM) {
        uint32_t t = out[0]; out[0] = out[2]; out[2] = t;
    }
    if (normalized && a->format == GPU3D_FMT_B8G8R8X8_UNORM) out[3] = mb2gpu_umcs_u(1.0f);
}

static int mb2gpu_3d_run_vertex(mb2gpu_3d_state_t *st, uint32_t vindex, mb2gpu_vtx_t *v)
{
    uint32_t in[GPU3D_MAX_VERTEX_ATTRS][4];
    uint32_t present = 0;

    for (uint32_t i = 0; i < GPU3D_MAX_VERTEX_ATTRS; i++)
        in[i][0] = in[i][1] = in[i][2] = 0, in[i][3] = mb2gpu_umcs_u(1.0f);
    for (uint32_t i = 0; i < st->nattr; i++) {
        uint32_t loc = st->attr[i].location;
        if (loc >= GPU3D_MAX_VERTEX_ATTRS) continue;
        mb2gpu_3d_fetch_attr(st, &st->attr[i], vindex, in[loc]);
        present |= 1u << loc;
    }

    for (uint32_t i = 0; i < UMCS_MAX_VARYINGS * 4; i++) v->vary[i] = 0.0f;

    if (st->sh[GPU3D_STAGE_VERTEX]) {
        mb2gpu_umcs_ctx_t *c = &st->scratch->vctx;
        mb2gpu_umcs_reset(c);
        for (uint32_t a = 0; a < GPU3D_MAX_VERTEX_ATTRS; a++)
            for (uint32_t k = 0; k < 4; k++) c->r[UMCS_VS_IN_BASE + 4 * a + k] = in[a][k];
        if (mb2gpu_umcs_run(c) != MB2GPU_UMCS_OK) return GPU3D_ERR_INVAL;
        for (uint32_t k = 0; k < 4; k++) v->pos[k] = mb2gpu_umcs_f(c->r[UMCS_VS_OUT_POS + k]);
        for (uint32_t k = 0; k < UMCS_MAX_VARYINGS * 4; k++)
            v->vary[k] = mb2gpu_umcs_f(c->r[UMCS_VS_OUT_VARY + k]);
        return GPU3D_OK;
    }

    for (uint32_t k = 0; k < 4; k++) {
        v->pos[k]  = mb2gpu_umcs_f(in[0][k]);
        v->vary[k] = (present & 2u) ? mb2gpu_umcs_f(in[1][k]) : 1.0f;
    }
    return GPU3D_OK;
}

/* ------------------------------ clipping ------------------------------- */

static float mb2gpu_3d_plane_dist(const mb2gpu_vtx_t *v, uint32_t plane)
{
    switch (plane) {
    case 0:  return v->pos[2];
    case 1:  return v->pos[3] - v->pos[2];
    default: return v->pos[3] - MB2GPU_CLIP_W_EPS;
    }
}

/* Clips against z >= 0, z <= w and w >= eps. x/y are left to the bounding-box
 * clamp in the rasteriser: window-space coordinates stay finite once w is
 * bounded away from zero. Returns the resulting vertex count (0 = culled). */
static uint32_t mb2gpu_3d_clip(mb2gpu_scratch_t *s, const mb2gpu_vtx_t *tri[3])
{
    uint32_t n = 3, cur = 0;
    int inside = 1;

    for (uint32_t i = 0; i < 3; i++) {
        const mb2gpu_vtx_t *v = tri[i];
        if (!(v->pos[0] == v->pos[0] && v->pos[1] == v->pos[1] &&
              v->pos[2] == v->pos[2] && v->pos[3] == v->pos[3])) return 0;
        for (uint32_t p = 0; p < 3; p++)
            if (mb2gpu_3d_plane_dist(v, p) < 0.0f) inside = 0;
        s->poly[0][i] = *v;
    }
    if (inside) return 3;

    for (uint32_t plane = 0; plane < 3; plane++) {
        uint32_t m = 0, nxt = cur ^ 1u;
        for (uint32_t i = 0; i < n; i++) {
            const mb2gpu_vtx_t *a = &s->poly[cur][i], *b = &s->poly[cur][(i + 1) % n];
            float da = mb2gpu_3d_plane_dist(a, plane), db = mb2gpu_3d_plane_dist(b, plane);

            if (da >= 0.0f && m < MB2GPU_POLY_MAX) s->poly[nxt][m++] = *a;
            if ((da >= 0.0f) != (db >= 0.0f) && m < MB2GPU_POLY_MAX) {
                float t = da / (da - db);
                mb2gpu_vtx_t *o = &s->poly[nxt][m++];
                for (uint32_t k = 0; k < 4; k++) o->pos[k] = a->pos[k] + (b->pos[k] - a->pos[k]) * t;
                for (uint32_t k = 0; k < UMCS_MAX_VARYINGS * 4; k++)
                    o->vary[k] = a->vary[k] + (b->vary[k] - a->vary[k]) * t;
            }
        }
        n = m;
        cur = nxt;
        if (n < 3) return 0;
    }
    if (cur != 0) {
        for (uint32_t i = 0; i < n; i++) s->poly[0][i] = s->poly[1][i];
    }
    return n;
}

/* ---------------------------- rasterisation ---------------------------- */

static int mb2gpu_3d_depth_pass(uint32_t func, float z, float d)
{
    switch (func) {
    case GPU3D_CMP_NEVER:    return 0;
    case GPU3D_CMP_LESS:     return z < d;
    case GPU3D_CMP_EQUAL:    return z == d;
    case GPU3D_CMP_LEQUAL:   return z <= d;
    case GPU3D_CMP_GREATER:  return z > d;
    case GPU3D_CMP_NOTEQUAL: return z != d;
    case GPU3D_CMP_GEQUAL:   return z >= d;
    default:                 return 1;
    }
}

static float mb2gpu_3d_edge(const float *p, const float *q, float x, float y)
{
    return (q[0] - p[0]) * (y - p[1]) - (q[1] - p[1]) * (x - p[0]);
}

static int mb2gpu_3d_edge_owned(const float *p, const float *q)
{
    float dx = q[0] - p[0], dy = q[1] - p[1];
    return dy < 0.0f || (dy == 0.0f && dx > 0.0f);
}

static int mb2gpu_3d_raster_tri(mb2gpu_3d_state_t *st, const mb2gpu_vtx_t *t0,
                                const mb2gpu_vtx_t *t1, const mb2gpu_vtx_t *t2)
{
    const mb2gpu_vtx_t *v[3] = { t0, t1, t2 };
    float s[3][3], iw[3];
    float vp[6] = { 0, 0, (float)st->rt->desc.width, (float)st->rt->desc.height, 0.0f, 1.0f };
    int32_t cx0 = 0, cy0 = 0, cx1 = (int32_t)st->rt->desc.width, cy1 = (int32_t)st->rt->desc.height;
    uint32_t nv = st->sh[GPU3D_STAGE_FRAGMENT] ? UMCS_MAX_VARYINGS : 1u;

    if (st->have_vp) for (int i = 0; i < 6; i++) vp[i] = st->vp[i];

    for (int i = 0; i < 3; i++) {
        iw[i] = 1.0f / v[i]->pos[3];
        s[i][0] = vp[0] + (v[i]->pos[0] * iw[i] * 0.5f + 0.5f) * vp[2];
        s[i][1] = vp[1] + (0.5f - v[i]->pos[1] * iw[i] * 0.5f) * vp[3];
        s[i][2] = vp[4] + v[i]->pos[2] * iw[i] * (vp[5] - vp[4]);
    }

    float area = (s[1][0] - s[0][0]) * (s[2][1] - s[0][1]) - (s[2][0] - s[0][0]) * (s[1][1] - s[0][1]);
    if (!(area > 0.0f || area < 0.0f)) return GPU3D_OK;

    int ndc_ccw = area < 0.0f;
    int front = st->rs.front_ccw ? ndc_ccw : !ndc_ccw;
    if (st->rs.cull_mode == GPU3D_CULL_FRONT && front) return GPU3D_OK;
    if (st->rs.cull_mode == GPU3D_CULL_BACK && !front) return GPU3D_OK;

    if (area < 0.0f) {
        const mb2gpu_vtx_t *tv = v[1]; v[1] = v[2]; v[2] = tv;
        float tf[3], tw = iw[1];
        for (int k = 0; k < 3; k++) { tf[k] = s[1][k]; s[1][k] = s[2][k]; s[2][k] = tf[k]; }
        iw[1] = iw[2]; iw[2] = tw;
        area = -area;
    }

    if (st->rs.scissor_enable) {
        int32_t sx0 = (int32_t)st->scissor[0], sy0 = (int32_t)st->scissor[1];
        int32_t sx1 = sx0 + (int32_t)st->scissor[2], sy1 = sy0 + (int32_t)st->scissor[3];
        if (sx0 > cx0) cx0 = sx0;
        if (sy0 > cy0) cy0 = sy0;
        if (sx1 < cx1) cx1 = sx1;
        if (sy1 < cy1) cy1 = sy1;
    }

    float minx = s[0][0], maxx = s[0][0], miny = s[0][1], maxy = s[0][1];
    for (int i = 1; i < 3; i++) {
        if (s[i][0] < minx) minx = s[i][0];
        if (s[i][0] > maxx) maxx = s[i][0];
        if (s[i][1] < miny) miny = s[i][1];
        if (s[i][1] > maxy) maxy = s[i][1];
    }
    if (!(minx > -1.0e7f && maxx < 1.0e7f && miny > -1.0e7f && maxy < 1.0e7f)) return GPU3D_OK;

    int32_t x0 = (int32_t)mb2gpu_umcs_floorf(minx), x1 = (int32_t)mb2gpu_umcs_floorf(maxx) + 1;
    int32_t y0 = (int32_t)mb2gpu_umcs_floorf(miny), y1 = (int32_t)mb2gpu_umcs_floorf(maxy) + 1;
    if (x0 < cx0) x0 = cx0;
    if (y0 < cy0) y0 = cy0;
    if (x1 > cx1) x1 = cx1;
    if (y1 > cy1) y1 = cy1;

    int own0 = mb2gpu_3d_edge_owned(s[1], s[2]);
    int own1 = mb2gpu_3d_edge_owned(s[2], s[0]);
    int own2 = mb2gpu_3d_edge_owned(s[0], s[1]);
    float inv_area = 1.0f / area;
    mb2gpu_umcs_ctx_t *fc = &st->scratch->fctx;
    const mb2gpu_umcs_prog_t *fs = st->sh[GPU3D_STAGE_FRAGMENT];

    for (int32_t y = y0; y < y1; y++) {
        for (int32_t x = x0; x < x1; x++) {
            float px = (float)x + 0.5f, py = (float)y + 0.5f;
            float e0 = mb2gpu_3d_edge(s[1], s[2], px, py);
            float e1 = mb2gpu_3d_edge(s[2], s[0], px, py);
            float e2 = mb2gpu_3d_edge(s[0], s[1], px, py);

            if (!(e0 > 0.0f || (e0 == 0.0f && own0))) continue;
            if (!(e1 > 0.0f || (e1 == 0.0f && own1))) continue;
            if (!(e2 > 0.0f || (e2 == 0.0f && own2))) continue;

            float l0 = e0 * inv_area, l1 = e1 * inv_area, l2 = e2 * inv_area;
            float z = l0 * s[0][2] + l1 * s[1][2] + l2 * s[2][2];
            if (z < 0.0f) z = 0.0f;
            if (z > 1.0f) z = 1.0f;

            float *dz = NULL;
            if (st->depth && st->ds.depth_test) {
                dz = (float *)mb2gpu_3d_pixel(st->depth, (uint32_t)x, (uint32_t)y);
                if (!mb2gpu_3d_depth_pass(st->ds.depth_func, z, *dz)) continue;
            } else if (st->depth) {
                dz = (float *)mb2gpu_3d_pixel(st->depth, (uint32_t)x, (uint32_t)y);
            }

            float p0 = l0 * iw[0], p1 = l1 * iw[1], p2 = l2 * iw[2];
            float sum = p0 + p1 + p2, rcp = 1.0f / sum;
            float vary[UMCS_MAX_VARYINGS * 4];

            p0 *= rcp; p1 *= rcp; p2 *= rcp;
            for (uint32_t k = 0; k < nv * 4; k++)
                vary[k] = p0 * v[0]->vary[k] + p1 * v[1]->vary[k] + p2 * v[2]->vary[k];

            float color[4];
            if (fs) {
                mb2gpu_umcs_reset(fc);
                for (uint32_t k = 0; k < nv * 4; k++)
                    fc->r[UMCS_FS_IN_VARY + k] = mb2gpu_umcs_u(vary[k]);
                fc->r[UMCS_FS_IN_FRAGCOORD + 0] = mb2gpu_umcs_u(px);
                fc->r[UMCS_FS_IN_FRAGCOORD + 1] = mb2gpu_umcs_u(py);
                fc->r[UMCS_FS_IN_FRAGCOORD + 2] = mb2gpu_umcs_u(z);
                fc->r[UMCS_FS_IN_FRAGCOORD + 3] = mb2gpu_umcs_u(sum);
                int rc = mb2gpu_umcs_run(fc);
                if (rc == MB2GPU_UMCS_KILLED) continue;
                if (rc != MB2GPU_UMCS_OK) return GPU3D_ERR_INVAL;
                for (uint32_t k = 0; k < 4; k++)
                    color[k] = mb2gpu_umcs_f(fc->r[UMCS_FS_OUT_COLOR + k]);
            } else {
                for (uint32_t k = 0; k < 4; k++) color[k] = vary[k];
            }

            if (dz && st->ds.depth_write) *dz = z;
            mb2gpu_3d_write_pixel(st, (uint32_t)x, (uint32_t)y, color);
        }
    }
    return GPU3D_OK;
}

static int mb2gpu_3d_raster_clipped(mb2gpu_3d_state_t *st, const mb2gpu_vtx_t *tri[3])
{
    uint32_t n = mb2gpu_3d_clip(st->scratch, tri);

    for (uint32_t i = 1; i + 1 < n; i++) {
        int rc = mb2gpu_3d_raster_tri(st, &st->scratch->poly[0][0], &st->scratch->poly[0][i],
                                      &st->scratch->poly[0][i + 1]);
        if (rc != GPU3D_OK) return rc;
    }
    return GPU3D_OK;
}

/* ------------------------------- draw ---------------------------------- */

static void mb2gpu_3d_bind_stage(mb2gpu_3d_state_t *st, uint32_t stage, mb2gpu_umcs_ctx_t *c)
{
    memset(c, 0, sizeof(*c));
    c->prog = st->sh[stage];
    for (uint32_t i = 0; i < GPU3D_MAX_CONST_SLOTS; i++) {
        const mb2gpu_cb_t *cb = &st->cb[stage][i];
        if (cb->bo && cb->bo->kva && (uint64_t)cb->offset + cb->size <= cb->bo->size_bytes) {
            c->cb[i] = (const uint8_t *)cb->bo->kva + cb->offset;
            c->cb_size[i] = cb->size;
        }
    }
    for (uint32_t i = 0; i < GPU3D_MAX_TEXTURE_SLOTS; i++) {
        c->tex[i] = st->tex[stage][i];
        c->smp[i] = &st->smp[i];
    }
}

static int mb2gpu_3d_read_index(const mb2gpu_3d_state_t *st, uint32_t n, uint32_t *out)
{
    uint64_t bytes = st->ib_bits == 16 ? 2u : 4u;
    uint64_t addr = (uint64_t)st->ib_off + (uint64_t)n * bytes;

    if (!st->ib || !st->ib->kva || addr + bytes > st->ib->size_bytes) return GPU3D_ERR_INVAL;
    const uint8_t *p = (const uint8_t *)st->ib->kva + addr;
    *out = bytes == 2 ? (uint32_t)p[0] | (uint32_t)p[1] << 8
                      : (uint32_t)p[0] | (uint32_t)p[1] << 8 | (uint32_t)p[2] << 16 |
                        (uint32_t)p[3] << 24;
    return GPU3D_OK;
}

static int mb2gpu_3d_draw(mb2gpu_3d_state_t *st, uint32_t topo, uint32_t count, uint32_t first,
                          int indexed, int32_t base)
{
    mb2gpu_vtx_t tv[3];
    const mb2gpu_vtx_t *tri[3] = { &tv[0], &tv[1], &tv[2] };
    uint32_t ntri;
    int rc = GPU3D_OK;

    if (!st->rt || !st->rt->kva) return GPU3D_ERR_INVAL;
    if (topo != GPU3D_TOPO_TRIANGLE_LIST && topo != GPU3D_TOPO_TRIANGLE_STRIP)
        return GPU3D_ERR_NOSYS;
    if (st->depth && !st->depth->kva) return GPU3D_ERR_INVAL;
    if (st->depth && (st->depth->desc.width < st->rt->desc.width ||
                      st->depth->desc.height < st->rt->desc.height))
        return GPU3D_ERR_INVAL;

    if (topo == GPU3D_TOPO_TRIANGLE_LIST) ntri = count / 3u;
    else                                  ntri = count >= 3u ? count - 2u : 0u;
    if (!ntri) return GPU3D_OK;

    st->scratch = st->api->kmalloc(sizeof(*st->scratch));
    if (!st->scratch) return GPU3D_ERR_NOMEM;
    mb2gpu_3d_bind_stage(st, GPU3D_STAGE_VERTEX, &st->scratch->vctx);
    mb2gpu_3d_bind_stage(st, GPU3D_STAGE_FRAGMENT, &st->scratch->fctx);

    for (uint32_t t = 0; t < ntri && rc == GPU3D_OK; t++) {
        uint32_t k[3];
        if (topo == GPU3D_TOPO_TRIANGLE_LIST) {
            k[0] = 3u * t; k[1] = 3u * t + 1u; k[2] = 3u * t + 2u;
        } else {
            k[0] = t; k[1] = t + 1u + (t & 1u); k[2] = t + 2u - (t & 1u);
        }
        for (int j = 0; j < 3 && rc == GPU3D_OK; j++) {
            uint32_t vi = first + k[j];
            if (indexed) {
                rc = mb2gpu_3d_read_index(st, vi, &vi);
                vi += (uint32_t)base;
            }
            if (rc == GPU3D_OK) rc = mb2gpu_3d_run_vertex(st, vi, &tv[j]);
        }
        if (rc == GPU3D_OK) rc = mb2gpu_3d_raster_clipped(st, tri);
    }

    st->api->kfree(st->scratch);
    st->scratch = NULL;
    return rc;
}

/* ----------------------------- clear / copy ---------------------------- */

static int mb2gpu_3d_clear(const mb2gpu_3d_state_t *st, const uint32_t *p)
{
    if (p[0] & GPU3D_CLEAR_COLOR) {
        const gpu3d_bo_t *rt = st->rt;
        float c[4];

        if (!rt || !rt->kva || !rt->desc.width || !rt->desc.height) return GPU3D_ERR_INVAL;
        for (int i = 0; i < 4; i++) c[i] = mb2gpu_umcs_f(p[1 + i]);
        uint32_t pix = mb2gpu_3d_store_color(rt, c);
        for (uint32_t y = 0; y < rt->desc.height; y++) {
            uint32_t *row = mb2gpu_3d_pixel(rt, 0, y);
            for (uint32_t x = 0; x < rt->desc.width; x++) row[x] = pix;
        }
    }
    if ((p[0] & GPU3D_CLEAR_DEPTH) && st->depth && st->depth->kva) {
        for (uint32_t y = 0; y < st->depth->desc.height; y++) {
            uint32_t *row = mb2gpu_3d_pixel(st->depth, 0, y);
            for (uint32_t x = 0; x < st->depth->desc.width; x++) row[x] = p[5];
        }
    }
    return GPU3D_OK;
}

static int mb2gpu_3d_copy(const gpu3d_bo_t *dst, const gpu3d_bo_t *src, const uint32_t *p)
{
    uint32_t dx = p[2], dy = p[3], sx = p[4], sy = p[5], w = p[6], h = p[7];

    if (!dst || !src || !dst->kva || !src->kva) return GPU3D_ERR_INVAL;
    if ((uint64_t)dx + w > dst->desc.width || (uint64_t)dy + h > dst->desc.height ||
        (uint64_t)sx + w > src->desc.width || (uint64_t)sy + h > src->desc.height)
        return GPU3D_ERR_INVAL;

    int swap = (dst->desc.format == GPU3D_FMT_R8G8B8A8_UNORM) !=
               (src->desc.format == GPU3D_FMT_R8G8B8A8_UNORM);
    for (uint32_t y = 0; y < h; y++) {
        const uint32_t *s = mb2gpu_3d_pixel(src, sx, sy + y);
        uint32_t *d = mb2gpu_3d_pixel(dst, dx, dy + y);
        for (uint32_t x = 0; x < w; x++) {
            uint32_t v = s[x];
            d[x] = swap ? (v & 0xFF00FF00u) | ((v & 0xFFu) << 16) | ((v >> 16) & 0xFFu) : v;
        }
    }
    return GPU3D_OK;
}

/* ------------------------- command stream driver ----------------------- */

static int mb2gpu_3d_bo_lookup(const gpu3d_job_t *job, uint32_t idx, const gpu3d_bo_t **out)
{
    if (idx == GPU3D_NO_BO) { *out = NULL; return GPU3D_OK; }
    if (idx >= job->bo_count || !job->bos) return GPU3D_ERR_INVAL;
    *out = job->bos[idx];
    return GPU3D_OK;
}

/* MVC3 has validated the stream; checks here only keep a malformed one from
 * walking off a buffer, so they are cheap and do not duplicate its work. */
static int mb2gpu_3d_execute_stream(const sqrm_kernel_api_t *api, const gpu3d_job_t *job)
{
    mb2gpu_3d_state_t st;
    uint32_t i = 0;
    int rc = GPU3D_OK;

    if (!job || !job->stream || !api) return GPU3D_ERR_INVAL;

    memset(&st, 0, sizeof(st));
    st.api = api;
    st.job = job;
    st.blend.write_mask = 0xFu;
    st.ds.depth_write = 1;
    st.ds.depth_func = GPU3D_CMP_LESS;

    while (i < job->dword_count && rc == GPU3D_OK) {
        uint32_t hdr = job->stream[i], op = GPU3D_CMD_OP(hdr), len = GPU3D_CMD_LEN(hdr);
        const uint32_t *p = &job->stream[i + 1];
        const gpu3d_bo_t *bo = NULL;

        if (len == 0 || len > job->dword_count - i) return GPU3D_ERR_INVAL;

        switch (op) {
        case GPU3D_OP_NOP:
            break;
        case GPU3D_OP_SET_RENDER_TARGETS:
            if (len != 7 || p[0] > GPU3D_MAX_RENDER_TARGETS) return GPU3D_ERR_INVAL;
            st.rt = NULL;
            if (p[0]) rc = mb2gpu_3d_bo_lookup(job, p[1], &st.rt);
            if (rc == GPU3D_OK) rc = mb2gpu_3d_bo_lookup(job, p[5], &st.depth);
            break;
        case GPU3D_OP_SET_VIEWPORT:
            if (len != 7) return GPU3D_ERR_INVAL;
            for (int k = 0; k < 6; k++) st.vp[k] = mb2gpu_umcs_f(p[k]);
            st.have_vp = 1;
            break;
        case GPU3D_OP_SET_SCISSOR:
            if (len != 5) return GPU3D_ERR_INVAL;
            for (int k = 0; k < 4; k++) st.scissor[k] = p[k];
            break;
        case GPU3D_OP_SET_BLEND:
            if (len != 9) return GPU3D_ERR_INVAL;
            memcpy(&st.blend, p, sizeof(st.blend));
            break;
        case GPU3D_OP_SET_DEPTH_STENCIL:
            if (len != 5) return GPU3D_ERR_INVAL;
            memcpy(&st.ds, p, sizeof(st.ds));
            break;
        case GPU3D_OP_SET_RASTER:
            if (len != 5) return GPU3D_ERR_INVAL;
            memcpy(&st.rs, p, sizeof(st.rs));
            break;
        case GPU3D_OP_SET_SAMPLER:
            if (len != 6 || p[0] >= GPU3D_MAX_TEXTURE_SLOTS) return GPU3D_ERR_INVAL;
            memcpy(&st.smp[p[0]], &p[1], sizeof(st.smp[0]));
            break;
        case GPU3D_OP_SET_VERTEX_LAYOUT:
            if (len < 2 || p[0] > GPU3D_MAX_VERTEX_ATTRS || len != 2u + 4u * p[0])
                return GPU3D_ERR_INVAL;
            st.nattr = p[0];
            memcpy(st.attr, &p[1], (size_t)p[0] * sizeof(st.attr[0]));
            break;
        case GPU3D_OP_SET_VERTEX_BUFFER:
            if (len != 5 || p[0] >= GPU3D_MAX_VERTEX_SLOTS) return GPU3D_ERR_INVAL;
            rc = mb2gpu_3d_bo_lookup(job, p[1], &bo);
            st.vb[p[0]].bo = bo; st.vb[p[0]].offset = p[2]; st.vb[p[0]].stride = p[3];
            break;
        case GPU3D_OP_SET_INDEX_BUFFER:
            if (len != 4 || (p[2] != 16 && p[2] != 32)) return GPU3D_ERR_INVAL;
            rc = mb2gpu_3d_bo_lookup(job, p[0], &st.ib);
            st.ib_off = p[1]; st.ib_bits = p[2];
            break;
        case GPU3D_OP_SET_CONSTANT_BUFFER:
            if (len != 6 || p[0] >= GPU3D_STAGE_COUNT || p[1] >= GPU3D_MAX_CONST_SLOTS)
                return GPU3D_ERR_INVAL;
            rc = mb2gpu_3d_bo_lookup(job, p[2], &bo);
            st.cb[p[0]][p[1]].bo = bo; st.cb[p[0]][p[1]].offset = p[3];
            st.cb[p[0]][p[1]].size = p[4];
            break;
        case GPU3D_OP_SET_TEXTURE:
            if (len != 4 || p[0] >= GPU3D_STAGE_COUNT || p[1] >= GPU3D_MAX_TEXTURE_SLOTS)
                return GPU3D_ERR_INVAL;
            rc = mb2gpu_3d_bo_lookup(job, p[2], &bo);
            if (rc == GPU3D_OK && bo && (!bo->kva || !bo->desc.width || !bo->desc.height))
                rc = GPU3D_ERR_INVAL;
            st.tex[p[0]][p[1]] = bo;
            break;
        case GPU3D_OP_BIND_SHADER:
            if (len != 3 || p[0] >= GPU3D_STAGE_COUNT) return GPU3D_ERR_INVAL;
            if (p[1] == GPU3D_NO_BO) {
                st.sh[p[0]] = NULL;
            } else {
                if (p[1] >= job->shader_count || !job->shaders) return GPU3D_ERR_INVAL;
                st.sh[p[0]] = (const mb2gpu_umcs_prog_t *)(uintptr_t)job->shaders[p[1]];
                if (!st.sh[p[0]] || st.sh[p[0]]->stage != p[0]) return GPU3D_ERR_INVAL;
            }
            break;
        case GPU3D_OP_CLEAR:
            if (len != 8) return GPU3D_ERR_INVAL;
            rc = mb2gpu_3d_clear(&st, p);
            break;
        case GPU3D_OP_DRAW:
            if (len != 4) return GPU3D_ERR_INVAL;
            rc = mb2gpu_3d_draw(&st, p[0], p[1], p[2], 0, 0);
            break;
        case GPU3D_OP_DRAW_INDEXED:
            if (len != 5) return GPU3D_ERR_INVAL;
            rc = mb2gpu_3d_draw(&st, p[0], p[1], p[2], 1, (int32_t)p[3]);
            break;
        case GPU3D_OP_COPY_IMAGE: {
            const gpu3d_bo_t *d = NULL, *s = NULL;
            if (len != 9) return GPU3D_ERR_INVAL;
            rc = mb2gpu_3d_bo_lookup(job, p[0], &d);
            if (rc == GPU3D_OK) rc = mb2gpu_3d_bo_lookup(job, p[1], &s);
            if (rc == GPU3D_OK) rc = mb2gpu_3d_copy(d, s, p);
            break;
        }
        default:
            return GPU3D_ERR_NOSYS;
        }
        i += len;
    }
    return rc;
}

#pragma once
/*
 * mb2gpu_umcs.h - scalar UMCS v2.0 interpreter and texture sampler for the
 * MB2GPU software backend. Included by mb2gpu_sqrm.c (the generic module rule
 * builds one translation unit per *_sqrm.c, so this stays a header).
 *
 * Execution model: one invocation at a time, predication honoured per
 * instruction, no divergence stack (SSY/SYNC are no-ops). Structural
 * validation is MVC3's job; this interpreter is nevertheless safe on
 * arbitrary words: registers are masked to 10 bits, branch targets are
 * range-checked on every jump, and a step cap bounds runtime.
 *
 * Freestanding: no libm. Transcendentals are polynomial approximations, see
 * sdk/UMCS_ABI.md for the accuracy contract.
 */

#include "../sdk/umcs.h"

#define MB2GPU_UMCS_OK       0
#define MB2GPU_UMCS_KILLED   1
#define MB2GPU_UMCS_FAULT  (-1)

#define MB2GPU_UMCS_MAX_CB   4u
#define MB2GPU_UMCS_MAX_TEX  8u

typedef struct {
    uint32_t stage;
    uint32_t count;
    uint32_t clear_regs;   /* registers zeroed per invocation */
    uint64_t code[];
} mb2gpu_umcs_prog_t;

typedef struct {
    uint32_t r[UMCS_NUM_REGS];
    uint32_t local[UMCS_LOCAL_WORDS];
    uint32_t call_stack[UMCS_CALL_DEPTH];
    uint8_t  p[UMCS_NUM_PREDS];
    const mb2gpu_umcs_prog_t *prog;
    const uint8_t *cb[MB2GPU_UMCS_MAX_CB];
    uint32_t       cb_size[MB2GPU_UMCS_MAX_CB];
    const gpu3d_bo_t      *tex[MB2GPU_UMCS_MAX_TEX];
    const gpu3d_sampler_t *smp[MB2GPU_UMCS_MAX_TEX];
} mb2gpu_umcs_ctx_t;

/* ---------------------------- float helpers ---------------------------- */

static inline float mb2gpu_umcs_f(uint32_t u)
{
    union { uint32_t u; float f; } c = { .u = u };
    return c.f;
}

static inline uint32_t mb2gpu_umcs_u(float f)
{
    union { uint32_t u; float f; } c = { .f = f };
    return c.u;
}

static float mb2gpu_umcs_floorf(float x)
{
    if (!(x > -1073741824.0f && x < 1073741824.0f)) return x;
    int32_t i = (int32_t)x;
    return (float)(i - ((float)i > x));
}

static float mb2gpu_umcs_sqrtf(float x)
{
#if defined(__x86_64__)
    float r;
    __asm__("sqrtss %1, %0" : "=x"(r) : "x"(x));
    return r;
#else
    if (!(x > 0.0f)) return x == 0.0f ? x : mb2gpu_umcs_f(0x7FC00000u);
    float y = mb2gpu_umcs_f(0x1FBD3F7Du + (mb2gpu_umcs_u(x) >> 1));
    y = 0.5f * (y + x / y);
    y = 0.5f * (y + x / y);
    return 0.5f * (y + x / y);
#endif
}

static float mb2gpu_umcs_sat(float x)
{
    if (!(x > 0.0f)) return 0.0f;
    return x > 1.0f ? 1.0f : x;
}

static float mb2gpu_umcs_sinf(float x)
{
    const float inv_2pi = 0.15915494f, two_pi = 6.2831853f, pi = 3.1415927f;
    const float half_pi = 1.5707964f;
    if (!(x > -1.0e6f && x < 1.0e6f)) return 0.0f;
    x -= two_pi * mb2gpu_umcs_floorf(x * inv_2pi + 0.5f);
    if (x > half_pi)  x = pi - x;
    if (x < -half_pi) x = -pi - x;
    float x2 = x * x;
    return x * (1.0f + x2 * (-1.0f / 6.0f + x2 * (1.0f / 120.0f +
           x2 * (-1.0f / 5040.0f + x2 * (1.0f / 362880.0f +
           x2 * (-1.0f / 39916800.0f))))));
}

static float mb2gpu_umcs_log2f(float x)
{
    uint32_t b = mb2gpu_umcs_u(x);
    if ((b & 0x7FFFFFFFu) == 0) return mb2gpu_umcs_f(0xFF800000u);
    if (b >> 31) return mb2gpu_umcs_f(0x7FC00000u);
    if ((b & 0x7F800000u) == 0x7F800000u) return x;
    int32_t e = (int32_t)((b >> 23) & 0xFF) - 127;
    float m = mb2gpu_umcs_f((b & 0x007FFFFFu) | 0x3F800000u);
    float t = (m - 1.0f) / (m + 1.0f), t2 = t * t;
    float ln = 2.0f * t * (1.0f + t2 * (1.0f / 3.0f + t2 * (1.0f / 5.0f +
               t2 * (1.0f / 7.0f + t2 * (1.0f / 9.0f + t2 * (1.0f / 11.0f))))));
    return (float)e + ln * 1.4426950f;
}

static float mb2gpu_umcs_exp2f(float x)
{
    if (x != x) return x;
    if (x > 127.0f)  x = 127.0f;
    if (x < -126.0f) x = -126.0f;
    float fl = mb2gpu_umcs_floorf(x);
    float y = (x - fl) * 0.6931472f;
    float p = 1.0f + y * (1.0f + y * (1.0f / 2.0f + y * (1.0f / 6.0f +
              y * (1.0f / 24.0f + y * (1.0f / 120.0f + y * (1.0f / 720.0f +
              y * (1.0f / 5040.0f + y * (1.0f / 40320.0f))))))));
    return p * mb2gpu_umcs_f((uint32_t)((int32_t)fl + 127) << 23);
}

static uint32_t mb2gpu_umcs_f2h(float f)
{
    uint32_t b = mb2gpu_umcs_u(f);
    uint32_t sign = (b >> 16) & 0x8000u;
    int32_t  exp  = (int32_t)((b >> 23) & 0xFF) - 127 + 15;
    uint32_t man  = b & 0x007FFFFFu;

    if (((b >> 23) & 0xFF) == 0xFF)
        return sign | 0x7C00u | (man ? 0x200u : 0);
    if (exp >= 31) return sign | 0x7C00u;
    if (exp <= 0) {
        if (exp < -10) return sign;
        man |= 0x00800000u;
        uint32_t sh = (uint32_t)(14 - exp);
        return sign | ((man + (1u << (sh - 1))) >> sh);
    }
    uint32_t h = ((uint32_t)exp << 10) | (man >> 13);
    return sign | (h + ((man >> 12) & 1u));
}

static float mb2gpu_umcs_h2f(uint32_t h)
{
    uint32_t sign = (h & 0x8000u) << 16;
    uint32_t exp  = (h >> 10) & 0x1Fu;
    uint32_t man  = h & 0x3FFu;

    if (exp == 0x1F) return mb2gpu_umcs_f(sign | 0x7F800000u | (man << 13));
    if (exp == 0) {
        if (man == 0) return mb2gpu_umcs_f(sign);
        float v = (float)man * (1.0f / 16777216.0f);
        return mb2gpu_umcs_f(mb2gpu_umcs_u(v) | sign);
    }
    return mb2gpu_umcs_f(sign | ((exp + 112u) << 23) | (man << 13));
}

static uint32_t mb2gpu_umcs_f2i(float f)
{
    if (f != f) return 0;
    if (f >= 2147483648.0f)  return 0x7FFFFFFFu;
    if (f <= -2147483648.0f) return 0x80000000u;
    return (uint32_t)(int32_t)f;
}

/* ------------------------------ sampling ------------------------------- */

static int32_t mb2gpu_umcs_wrap(int32_t i, int32_t n, uint32_t mode)
{
    switch (mode) {
    case GPU3D_WRAP_CLAMP:
        return i < 0 ? 0 : (i >= n ? n - 1 : i);
    case GPU3D_WRAP_MIRROR: {
        int32_t period = 2 * n;
        int32_t m = i % period;
        if (m < 0) m += period;
        return m >= n ? period - 1 - m : m;
    }
    default: {
        int32_t m = i % n;
        return m < 0 ? m + n : m;
    }
    }
}

static void mb2gpu_umcs_texel(const gpu3d_bo_t *bo, int32_t x, int32_t y, float out[4])
{
    uint32_t px = *(const uint32_t *)((const uint8_t *)bo->kva +
                  (uint64_t)(uint32_t)y * bo->pitch_bytes + (uint64_t)(uint32_t)x * 4u);
    const float k = 1.0f / 255.0f;
    float c0 = (float)(px & 0xFFu) * k, c1 = (float)((px >> 8) & 0xFFu) * k;
    float c2 = (float)((px >> 16) & 0xFFu) * k, a = (float)(px >> 24) * k;

    if (bo->desc.format == GPU3D_FMT_R8G8B8A8_UNORM) {
        out[0] = c0; out[1] = c1; out[2] = c2;
    } else {
        out[0] = c2; out[1] = c1; out[2] = c0;
    }
    out[3] = bo->desc.format == GPU3D_FMT_B8G8R8X8_UNORM ? 1.0f : a;
}

/* No mip chain exists in the backend yet, so min and mag filters collapse to
 * mag_filter and TEXL/TEXB behave as TEX. */
static void mb2gpu_umcs_sample(const gpu3d_bo_t *bo, const gpu3d_sampler_t *s,
                               float u, float v, float out[4])
{
    int32_t w = (int32_t)bo->desc.width, h = (int32_t)bo->desc.height;
    uint32_t wu = s ? s->wrap_u : GPU3D_WRAP_REPEAT;
    uint32_t wv = s ? s->wrap_v : GPU3D_WRAP_REPEAT;

    if (!(u > -1.0e6f && u < 1.0e6f)) u = 0.0f;
    if (!(v > -1.0e6f && v < 1.0e6f)) v = 0.0f;

    if (!s || s->mag_filter != GPU3D_FILTER_LINEAR) {
        mb2gpu_umcs_texel(bo, mb2gpu_umcs_wrap((int32_t)mb2gpu_umcs_floorf(u * (float)w), w, wu),
                          mb2gpu_umcs_wrap((int32_t)mb2gpu_umcs_floorf(v * (float)h), h, wv), out);
        return;
    }

    float fx = u * (float)w - 0.5f, fy = v * (float)h - 0.5f;
    float flx = mb2gpu_umcs_floorf(fx), fly = mb2gpu_umcs_floorf(fy);
    float tx = fx - flx, ty = fy - fly;
    int32_t x0 = mb2gpu_umcs_wrap((int32_t)flx, w, wu), x1 = mb2gpu_umcs_wrap((int32_t)flx + 1, w, wu);
    int32_t y0 = mb2gpu_umcs_wrap((int32_t)fly, h, wv), y1 = mb2gpu_umcs_wrap((int32_t)fly + 1, h, wv);
    float a[4], b[4], c[4], d[4];

    mb2gpu_umcs_texel(bo, x0, y0, a); mb2gpu_umcs_texel(bo, x1, y0, b);
    mb2gpu_umcs_texel(bo, x0, y1, c); mb2gpu_umcs_texel(bo, x1, y1, d);
    for (int i = 0; i < 4; i++) {
        float top = a[i] + (b[i] - a[i]) * tx, bot = c[i] + (d[i] - c[i]) * tx;
        out[i] = top + (bot - top) * ty;
    }
}

/* ----------------------------- interpreter ----------------------------- */

static inline void mb2gpu_umcs_wr(mb2gpu_umcs_ctx_t *c, uint32_t reg, uint32_t v)
{
    reg &= UMCS_NUM_REGS - 1u;
    if (reg != UMCS_REG_RZ) c->r[reg] = v;
}

static inline float mb2gpu_umcs_fop(const mb2gpu_umcs_ctx_t *c, uint32_t reg, uint32_t mod,
                                    uint32_t abs_bit, uint32_t neg_bit)
{
    uint32_t v = c->r[reg & (UMCS_NUM_REGS - 1u)];
    if (mod & abs_bit) v &= 0x7FFFFFFFu;
    if (mod & neg_bit) v ^= 0x80000000u;
    return mb2gpu_umcs_f(v);
}

static int mb2gpu_umcs_cmp_i(uint32_t cond, uint32_t a, uint32_t b)
{
    switch (cond & 7u) {
    case UMCS_CMP_EQ:  return a == b;
    case UMCS_CMP_NE:  return a != b;
    case UMCS_CMP_LT:  return (int32_t)a < (int32_t)b;
    case UMCS_CMP_LE:  return (int32_t)a <= (int32_t)b;
    case UMCS_CMP_GT:  return (int32_t)a > (int32_t)b;
    case UMCS_CMP_GE:  return (int32_t)a >= (int32_t)b;
    case UMCS_CMP_LTU: return a < b;
    default:           return a >= b;
    }
}

/* Unordered compares are false except NE. */
static int mb2gpu_umcs_cmp_f(uint32_t cond, float a, float b)
{
    switch (cond & 7u) {
    case UMCS_CMP_EQ: return a == b;
    case UMCS_CMP_NE: return a != b;
    case UMCS_CMP_LT: return a < b;
    case UMCS_CMP_LE: return a <= b;
    case UMCS_CMP_GT: return a > b;
    case UMCS_CMP_GE: return a >= b;
    default:          return 0;
    }
}

/* Registers handed to a program are zeroed up to the highest one it names, so
 * per-pixel cost scales with the shader rather than with the 1024-entry file. */
static void mb2gpu_umcs_reset(mb2gpu_umcs_ctx_t *c)
{
    uint32_t n = c->prog->clear_regs;
    for (uint32_t i = 0; i < n; i++) c->r[i] = 0;
    for (uint32_t i = 1; i < UMCS_NUM_PREDS; i++) c->p[i] = 0;
    c->p[0] = 1;
}

static int mb2gpu_umcs_run(mb2gpu_umcs_ctx_t *c)
{
    const mb2gpu_umcs_prog_t *prog = c->prog;
    uint32_t pc = 0, sp = 0, steps = 0;

    c->r[UMCS_REG_RZ] = 0;

    for (;;) {
        if (pc >= prog->count || ++steps > UMCS_MAX_STEPS) return MB2GPU_UMCS_FAULT;

        uint64_t w = prog->code[pc];
        uint32_t op = umcs_op(w), pred = umcs_pred(w);
        uint32_t next = pc + 1;

        if (op == UMCS_OP_BRAPN) {
            if (!c->p[pred]) {
                int64_t t = (int64_t)pc + umcs_decode_b(w).offset;
                if (t < 0 || t >= (int64_t)prog->count) return MB2GPU_UMCS_FAULT;
                next = (uint32_t)t;
            }
            pc = next;
            continue;
        }
        if (!c->p[pred]) { pc = next; continue; }

        switch (op) {
        case UMCS_OP_MOVI: case UMCS_OP_MOVHI: case UMCS_OP_IADDI: {
            UMCS_DecodedI d = umcs_decode_i(w);
            uint32_t cur = c->r[d.rd];
            if (op == UMCS_OP_MOVI)        mb2gpu_umcs_wr(c, d.rd, d.imm32);
            else if (op == UMCS_OP_MOVHI)  mb2gpu_umcs_wr(c, d.rd, (cur & 0xFFFFu) | (d.imm32 << 16));
            else                           mb2gpu_umcs_wr(c, d.rd, cur + d.imm32);
            break;
        }

        case UMCS_OP_BRA: case UMCS_OP_BRAP: case UMCS_OP_CALL: {
            int64_t t = (int64_t)pc + umcs_decode_b(w).offset;
            if (t < 0 || t >= (int64_t)prog->count) return MB2GPU_UMCS_FAULT;
            if (op == UMCS_OP_CALL) {
                if (sp >= UMCS_CALL_DEPTH) return MB2GPU_UMCS_FAULT;
                c->call_stack[sp++] = next;
            }
            next = (uint32_t)t;
            break;
        }
        case UMCS_OP_RET:
            if (sp == 0) return MB2GPU_UMCS_OK;
            next = c->call_stack[--sp];
            break;
        case UMCS_OP_SSY: case UMCS_OP_SYNC:
            break;
        case UMCS_OP_KILL:
            return MB2GPU_UMCS_KILLED;
        case UMCS_OP_EXIT:
            return MB2GPU_UMCS_OK;
        case UMCS_OP_EMIT: case UMCS_OP_ENDPRIM:
            return MB2GPU_UMCS_FAULT;

        case UMCS_OP_LDL: case UMCS_OP_STL: case UMCS_OP_LDU:
        case UMCS_OP_TEX: case UMCS_OP_TEXB: case UMCS_OP_TEXL:
        case UMCS_OP_TEXF: case UMCS_OP_TEXG:
        case UMCS_OP_LDS: case UMCS_OP_STS: case UMCS_OP_LDG: case UMCS_OP_STG:
        case UMCS_OP_ATOMIC: case UMCS_OP_MEMBAR: case UMCS_OP_PREFETCH: {
            UMCS_DecodedM d = umcs_decode_m(w);
            uint32_t addr = c->r[d.rs] + (uint32_t)d.offset;

            if (op == UMCS_OP_MEMBAR || op == UMCS_OP_PREFETCH) break;

            if (op == UMCS_OP_LDL || op == UMCS_OP_STL) {
                uint32_t idx = addr >> 2;
                if (d.sz != UMCS_SZ_32) return MB2GPU_UMCS_FAULT;
                if (op == UMCS_OP_LDL)
                    mb2gpu_umcs_wr(c, d.rd, idx < UMCS_LOCAL_WORDS ? c->local[idx] : 0);
                else if (idx < UMCS_LOCAL_WORDS)
                    c->local[idx] = c->r[d.rd];
            } else if (op == UMCS_OP_LDU) {
                uint32_t v = 0;
                if (d.sz != UMCS_SZ_32 || d.tex >= MB2GPU_UMCS_MAX_CB) return MB2GPU_UMCS_FAULT;
                if (c->cb[d.tex] && (uint64_t)addr + 4u <= c->cb_size[d.tex]) {
                    const uint8_t *s = c->cb[d.tex] + addr;
                    v = (uint32_t)s[0] | (uint32_t)s[1] << 8 | (uint32_t)s[2] << 16 |
                        (uint32_t)s[3] << 24;
                }
                mb2gpu_umcs_wr(c, d.rd, v);
            } else if (op == UMCS_OP_TEX || op == UMCS_OP_TEXB || op == UMCS_OP_TEXL ||
                       op == UMCS_OP_TEXF) {
                float t[4] = { 0.0f, 0.0f, 0.0f, 1.0f };
                const gpu3d_bo_t *bo = d.tex < MB2GPU_UMCS_MAX_TEX ? c->tex[d.tex] : NULL;

                if (bo && bo->kva) {
                    if (op == UMCS_OP_TEXF) {
                        int32_t x = (int32_t)c->r[d.rs], y = (int32_t)c->r[(d.rs + 1u) & 1023u];
                        if (x >= 0 && y >= 0 && x < (int32_t)bo->desc.width &&
                            y < (int32_t)bo->desc.height)
                            mb2gpu_umcs_texel(bo, x, y, t);
                        else
                            t[3] = 0.0f;
                    } else {
                        mb2gpu_umcs_sample(bo, c->smp[d.tex],
                                           mb2gpu_umcs_f(c->r[d.rs]),
                                           mb2gpu_umcs_f(c->r[(d.rs + 1u) & 1023u]), t);
                    }
                }
                for (uint32_t i = 0; i < 4; i++) mb2gpu_umcs_wr(c, d.rd + i, mb2gpu_umcs_u(t[i]));
            } else {
                return MB2GPU_UMCS_FAULT;
            }
            break;
        }

        default: {
            UMCS_DecodedR d = umcs_decode_r(w);
            uint32_t m = d.mod, sv = c->r[d.rs], tv = c->r[d.rt], av = c->r[d.ra];
            float fs = mb2gpu_umcs_fop(c, d.rs, m, UMCS_MOD_ABS_S, UMCS_MOD_NEG_S);
            float ft = mb2gpu_umcs_fop(c, d.rt, m, UMCS_MOD_ABS_T, UMCS_MOD_NEG_T);
            float fa = mb2gpu_umcs_fop(c, d.ra, m, UMCS_MOD_ABS_A, UMCS_MOD_NEG_A);
            float fr = 0.0f;
            int is_float = 1;

            switch (op) {
            case UMCS_OP_FADD:  fr = fs + ft; break;
            case UMCS_OP_FSUB:  fr = fs - ft; break;
            case UMCS_OP_FMUL:  fr = fs * ft; break;
            case UMCS_OP_FFMA:  fr = fs * ft + fa; break;
            case UMCS_OP_FDIV:  fr = fs / ft; break;
            case UMCS_OP_FRCP:  fr = 1.0f / fs; break;
            case UMCS_OP_FRSQ:  fr = 1.0f / mb2gpu_umcs_sqrtf(fs); break;
            case UMCS_OP_FSQRT: fr = mb2gpu_umcs_sqrtf(fs); break;
            case UMCS_OP_FMIN:  fr = (fs != fs) ? ft : ((ft != ft || fs < ft) ? fs : ft); break;
            case UMCS_OP_FMAX:  fr = (fs != fs) ? ft : ((ft != ft || fs > ft) ? fs : ft); break;
            case UMCS_OP_FSIN:  fr = mb2gpu_umcs_sinf(fs); break;
            case UMCS_OP_FCOS:  fr = mb2gpu_umcs_sinf(fs + 1.5707964f); break;
            case UMCS_OP_FLOG2: fr = mb2gpu_umcs_log2f(fs); break;
            case UMCS_OP_FEXP2: fr = mb2gpu_umcs_exp2f(fs); break;
            case UMCS_OP_FSAT:  fr = mb2gpu_umcs_sat(fs); m = 0; break;
            case UMCS_OP_I2F:   fr = (float)(int32_t)sv; break;
            case UMCS_OP_H2F:   fr = mb2gpu_umcs_h2f(sv); break;
            default:            is_float = 0; break;
            }
            if (is_float) {
                if (m & UMCS_MOD_SAT) fr = mb2gpu_umcs_sat(fr);
                mb2gpu_umcs_wr(c, d.rd, mb2gpu_umcs_u(fr));
                break;
            }

            switch (op) {
            case UMCS_OP_MOV: {
                uint32_t v = sv;
                if (m & UMCS_MOD_ABS_S) v &= 0x7FFFFFFFu;
                if (m & UMCS_MOD_NEG_S) v ^= 0x80000000u;
                mb2gpu_umcs_wr(c, d.rd, v);
                break;
            }
            case UMCS_OP_MOVP:
                /* mod bit0 clear: rd = p[rs]; set: p[rd] = (rs != 0). */
                if (m & 1u) { if (d.rd & 15u) c->p[d.rd & 15u] = sv != 0; }
                else        mb2gpu_umcs_wr(c, d.rd, c->p[d.rs & 15u] ? 0xFFFFFFFFu : 0);
                break;
            case UMCS_OP_SWZL: {
                uint32_t v[4];
                for (uint32_t i = 0; i < 4; i++)
                    v[i] = c->r[(d.rs + ((m >> (2 * i)) & 3u)) & 1023u];
                for (uint32_t i = 0; i < 4; i++) mb2gpu_umcs_wr(c, d.rd + i, v[i]);
                break;
            }
            case UMCS_OP_PACK: {
                uint32_t v = 0;
                for (uint32_t i = 0; i < 4; i++) {
                    float f = mb2gpu_umcs_sat(mb2gpu_umcs_f(c->r[(d.rs + i) & 1023u]));
                    v |= (uint32_t)(f * 255.0f + 0.5f) << (8 * i);
                }
                mb2gpu_umcs_wr(c, d.rd, v);
                break;
            }
            case UMCS_OP_UNPACK:
                for (uint32_t i = 0; i < 4; i++)
                    mb2gpu_umcs_wr(c, d.rd + i,
                                   mb2gpu_umcs_u((float)((sv >> (8 * i)) & 0xFFu) * (1.0f / 255.0f)));
                break;

            case UMCS_OP_IADD:   mb2gpu_umcs_wr(c, d.rd, sv + tv); break;
            case UMCS_OP_ISUB:   mb2gpu_umcs_wr(c, d.rd, sv - tv); break;
            case UMCS_OP_IMUL:   mb2gpu_umcs_wr(c, d.rd, sv * tv); break;
            case UMCS_OP_IMULHI:
                mb2gpu_umcs_wr(c, d.rd, (uint32_t)(((int64_t)(int32_t)sv * (int32_t)tv) >> 32));
                break;
            case UMCS_OP_IDIV: case UMCS_OP_IMOD: {
                int32_t a = (int32_t)sv, b = (int32_t)tv, r;
                if (b == 0)                       r = 0;
                else if (a == INT32_MIN && b == -1) r = (op == UMCS_OP_IDIV) ? INT32_MIN : 0;
                else                              r = (op == UMCS_OP_IDIV) ? a / b : a % b;
                mb2gpu_umcs_wr(c, d.rd, (uint32_t)r);
                break;
            }
            case UMCS_OP_AND:    mb2gpu_umcs_wr(c, d.rd, sv & tv); break;
            case UMCS_OP_OR:     mb2gpu_umcs_wr(c, d.rd, sv | tv); break;
            case UMCS_OP_XOR:    mb2gpu_umcs_wr(c, d.rd, sv ^ tv); break;
            case UMCS_OP_NOT:    mb2gpu_umcs_wr(c, d.rd, ~sv); break;
            case UMCS_OP_SHL:    mb2gpu_umcs_wr(c, d.rd, sv << (tv & 31u)); break;
            case UMCS_OP_SHR:    mb2gpu_umcs_wr(c, d.rd, sv >> (tv & 31u)); break;
            case UMCS_OP_SAR:    mb2gpu_umcs_wr(c, d.rd, (uint32_t)((int32_t)sv >> (tv & 31u))); break;
            case UMCS_OP_ICMP:
                if (d.rd & 15u) c->p[d.rd & 15u] = (uint8_t)mb2gpu_umcs_cmp_i(m, sv, tv);
                break;
            case UMCS_OP_FCMP:
                /* mod[2:0] is the condition here, not the negate bits */
                if (d.rd & 15u)
                    c->p[d.rd & 15u] = (uint8_t)mb2gpu_umcs_cmp_f(m,
                        mb2gpu_umcs_fop(c, d.rs, m, UMCS_MOD_ABS_S, 0),
                        mb2gpu_umcs_fop(c, d.rt, m, UMCS_MOD_ABS_T, 0));
                break;
            case UMCS_OP_ISEL: case UMCS_OP_FSEL:
                mb2gpu_umcs_wr(c, d.rd, c->p[d.ra & 15u] ? sv : tv);
                (void)av;
                break;
            case UMCS_OP_CLZ: {
                uint32_t n = 0;
                while (n < 32 && !(sv & (0x80000000u >> n))) n++;
                mb2gpu_umcs_wr(c, d.rd, n);
                break;
            }
            case UMCS_OP_POPCNT: {
                uint32_t n = 0, v = sv;
                while (v) { n += v & 1u; v >>= 1; }
                mb2gpu_umcs_wr(c, d.rd, n);
                break;
            }
            case UMCS_OP_BREV: {
                uint32_t v = 0;
                for (uint32_t i = 0; i < 32; i++) v |= ((sv >> i) & 1u) << (31 - i);
                mb2gpu_umcs_wr(c, d.rd, v);
                break;
            }
            case UMCS_OP_F2I:    mb2gpu_umcs_wr(c, d.rd, mb2gpu_umcs_f2i(fs)); break;
            case UMCS_OP_F2H:    mb2gpu_umcs_wr(c, d.rd, mb2gpu_umcs_f2h(fs)); break;
            default:
                return MB2GPU_UMCS_FAULT;
            }
            break;
        }
        }
        pc = next;
    }
}

/* ----------------------------- program load ---------------------------- */

/* Copies the module so the caller's buffer need not outlive shader_create.
 * Returns NULL for a malformed container or a feature this backend lacks. */
static mb2gpu_umcs_prog_t *mb2gpu_umcs_prog_create(const sqrm_kernel_api_t *api, uint32_t stage,
                                                   const uint8_t *bin, size_t size)
{
    UMCS_ModuleHeader h;

    if (!api || !bin || size < sizeof(h)) return NULL;
    memcpy(&h, bin, sizeof(h));
    if (h.magic != UMCS_MAGIC || h.version_major != UMCS_VERSION_MAJOR) return NULL;
    if (h.capability_bits != 0) return NULL;
    if (h.instr_count == 0 || h.instr_count > UMCS_MAX_INSTRS) return NULL;
    if (size != sizeof(h) + (size_t)h.instr_count * 8u) return NULL;

    mb2gpu_umcs_prog_t *p = api->kmalloc(sizeof(*p) + (size_t)h.instr_count * 8u);
    if (!p) return NULL;
    p->stage = stage;
    p->count = h.instr_count;
    memcpy(p->code, bin + sizeof(h), (size_t)h.instr_count * 8u);

    /* Highest register named, plus slack for vec4 results and the stage
     * I/O window, bounds what mb2gpu_umcs_reset has to clear. */
    uint32_t hi = 0;
    for (uint32_t i = 0; i < p->count; i++) {
        uint64_t w = p->code[i];
        uint32_t op = umcs_op(w), regs[4], n = 0;
        if (op == UMCS_OP_MOVI || op == UMCS_OP_MOVHI || op == UMCS_OP_IADDI) {
            regs[n++] = umcs_decode_i(w).rd;
        } else if (op >= UMCS_OP_LDL && op <= UMCS_OP_PREFETCH) {
            UMCS_DecodedM d = umcs_decode_m(w);
            regs[n++] = d.rd; regs[n++] = d.rs;
        } else if (op < UMCS_OP_BRA || op > UMCS_OP_KILL) {
            UMCS_DecodedR d = umcs_decode_r(w);
            regs[n++] = d.rd; regs[n++] = d.rs; regs[n++] = d.rt; regs[n++] = d.ra;
        }
        for (uint32_t k = 0; k < n; k++)
            if (regs[k] != UMCS_REG_RZ && regs[k] > hi) hi = regs[k];
    }
    hi += 5;
    if (hi < 72) hi = 72;
    p->clear_regs = hi > UMCS_REG_RZ ? UMCS_REG_RZ : hi;
    return p;
}

/* Runs a fixed FFMA/branch loop and checks the result against the same loop
 * evaluated in C. Returns 0 on success. Meant for the module's init path or
 * gputest; it allocates its own context. */
static int mb2gpu_umcs_selftest(const sqrm_kernel_api_t *api)
{
    const uint32_t rz = UMCS_REG_RZ;
    uint64_t code[9];
    int rc = -1;

    code[0] = umcs_encode_i(UMCS_OP_MOVI, 0, 1, mb2gpu_umcs_u(0.0f), 0);
    code[1] = umcs_encode_i(UMCS_OP_MOVI, 0, 2, 10, 0);
    code[2] = umcs_encode_i(UMCS_OP_MOVI, 0, 3, mb2gpu_umcs_u(1.5f), 0);
    code[3] = umcs_encode_i(UMCS_OP_MOVI, 0, 4, mb2gpu_umcs_u(0.5f), 0);
    code[4] = umcs_encode_r(UMCS_OP_FFMA, 0, 1, 1, 3, 4, 0);
    code[5] = umcs_encode_i(UMCS_OP_IADDI, 0, 2, (uint32_t)-1, 0);
    code[6] = umcs_encode_r(UMCS_OP_ICMP, 0, 1, 2, rz, rz, UMCS_CMP_NE);
    code[7] = umcs_encode_b(UMCS_OP_BRAP, 1, -3);
    code[8] = umcs_encode_r(UMCS_OP_EXIT, 0, 0, 0, 0, 0, 0);

    UMCS_ModuleHeader hdr = { UMCS_MAGIC, UMCS_VERSION_MAJOR, UMCS_VERSION_MINOR, 9, 0, 0 };
    uint8_t *bin = api->kmalloc(sizeof(hdr) + sizeof(code));
    mb2gpu_umcs_ctx_t *ctx = api->kmalloc(sizeof(*ctx));
    mb2gpu_umcs_prog_t *prog = NULL;

    if (!bin || !ctx) goto out;
    memcpy(bin, &hdr, sizeof(hdr));
    memcpy(bin + sizeof(hdr), code, sizeof(code));
    prog = mb2gpu_umcs_prog_create(api, GPU3D_STAGE_FRAGMENT, bin, sizeof(hdr) + sizeof(code));
    if (!prog) goto out;

    memset(ctx, 0, sizeof(*ctx));
    ctx->prog = prog;
    mb2gpu_umcs_reset(ctx);
    if (mb2gpu_umcs_run(ctx) != MB2GPU_UMCS_OK) goto out;

    float acc = 0.0f;
    for (int i = 0; i < 10; i++) acc = acc * 1.5f + 0.5f;
    rc = (ctx->r[1] == mb2gpu_umcs_u(acc) && ctx->r[2] == 0) ? 0 : -1;
out:
    if (prog) api->kfree(prog);
    if (ctx) api->kfree(ctx);
    if (bin) api->kfree(bin);
    return rc;
}

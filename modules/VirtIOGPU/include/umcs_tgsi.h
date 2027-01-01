#pragma once
/* ============================================================
 *  HEADER-ONLY: every function here is `static` (SQRM modules must
 *  not export / relocate globals).  Just  #include "umcs_tgsi.h"
 *  in ONE translation unit of the driver.  No object file, no .c.
 *  Public API: umcs_to_tgsi(), umcs_tgsi_status_str().
 *  Build tip: -ffreestanding -fno-jump-tables
 *             -fno-tree-loop-distribute-patterns   (no memset/memcpy calls)
 * ============================================================ */
#define UTG_API static __attribute__((unused))
/* ============================================================
 *  umcs_tgsi.h — UMCS v2.0 -> TGSI (text) translator
 *  ModuOS VirtIO-GPU driver.  Freestanding: needs only
 *  <stddef.h> and <stdint.h>.  No libc, no malloc, no globals.
 *
 *  Usage:
 *      static UMCS_TgsiWork work;          // ~33 KiB, caller-owned
 *      char tgsi[16384];
 *      UMCS_TgsiResult r;
 *      if (umcs_to_tgsi(blob, blob_size, UMCS_TGSI_FRAGMENT,
 *                       &work, tgsi, sizeof tgsi, &r) != UMCS_TGSI_OK) {
 *          // r.status, r.instr_index tell you what and where
 *      }
 *      // tgsi is NUL-terminated; r.length excludes the NUL.
 *      // virgl wants the text INCLUDING the NUL (r.length + 1).
 *
 *  The UMCS module header carries no shader stage, so the caller
 *  passes it (the VirtIO driver knows it from the create-shader call).
 * ============================================================ */
#include <stddef.h>
#include <stdint.h>
#include "../../../sdk/umcs.h"

#define UMCS_TGSI_MAX_IMM_VALUES 4096u   /* distinct 32-bit constants */
#define UMCS_TGSI_HASH_SIZE      8192u   /* power of two, > MAX_IMM   */
#define UMCS_TGSI_MAX_CBUFS      4u      /* LDU slot = M.tex field    */
#define UMCS_TGSI_MAX_SAMPLERS   8u

/* ---- Semantics follow sdk/UMCS_ABI.md ---------------------------------
 * Deviations (things TGSI cannot express exactly):
 *  - falling off the end of the program is a fault in the ABI; here it is
 *    treated as EXIT
 *  - FMIN/FMAX NaN rule, F2I saturation, FRSQ(x<0), FSIN/FCOS/FLOG2/FEXP2
 *    accuracy and LDU out-of-range reads are whatever the host GPU does
 *    (static out-of-range LDU/LDL/STL addresses ARE handled: 0 / dropped)
 *  - FCMP uses only the abs bits (3,4): mod[2:0] is the condition
 *  - unsupported (the ABI faults on them too, or no TGSI form): TEXG EMIT
 *    ENDPRIM, and LDL/STL with a non-RZ base register. LDS STS LDG STG ATOMIC
 *    and BAR exist only in the compute stage (UMCS 2.1, see below)
 *  - compute: out-of-range storage-buffer access is whatever the host does
 *
 * Driver must program the host pipeline for the ABI conventions:
 *  - rasterizer clip_halfz = 1 (clip volume is 0 <= z <= w)
 *  - NDC y up / window y down (viewport flip), front_ccw, depth range
 *  - unbound texture slot: bind a dummy view returning (0,0,0,1)
 *  - LDU slot n -> TGSI CONST[n+1] (uniform block n+1; block 0 is VirGL's
 *    inline constants); samplers 0..7
 * ------------------------------------------------------------------- */

typedef enum UMCS_TgsiStage {
    UMCS_TGSI_VERTEX   = 0,
    UMCS_TGSI_FRAGMENT = 1,
    UMCS_TGSI_COMPUTE  = 2,
} UMCS_TgsiStage;

typedef enum UMCS_TgsiStatus {
    UMCS_TGSI_OK = 0,
    UMCS_TGSI_ERR_ARG,          /* NULL / zero-size argument            */
    UMCS_TGSI_ERR_TRUNCATED,    /* size != 20 + 8*count, or count == 0  */
    UMCS_TGSI_ERR_MAGIC,
    UMCS_TGSI_ERR_VERSION,
    UMCS_TGSI_ERR_TOO_BIG,      /* instr_count > UMCS_MAX_INSTRS        */
    UMCS_TGSI_ERR_CAPS,         /* ABI: capability_bits must be 0       */
    UMCS_TGSI_ERR_BAD_OPCODE,
    UMCS_TGSI_ERR_BAD_FORMAT,   /* format tag does not match the opcode */
    UMCS_TGSI_ERR_BAD_TARGET,   /* branch/call outside [0, count]       */
    UMCS_TGSI_ERR_UNSUPPORTED,  /* valid UMCS, no TGSI mapping (yet)    */
    UMCS_TGSI_ERR_UNALIGNED,    /* vec4 operand / byte offset misaligned*/
    UMCS_TGSI_ERR_RANGE,        /* address out of range                 */
    UMCS_TGSI_ERR_RESOURCE,     /* sampler/cbuf/immediate limit         */
    UMCS_TGSI_ERR_OVERFLOW,     /* output buffer too small              */
} UMCS_TgsiStatus;

typedef struct UMCS_TgsiResult {
    UMCS_TgsiStatus status;
    uint32_t        instr_index;  /* offending instruction (if any)     */
    size_t          length;       /* bytes written, excluding the NUL   */
    uint32_t        samp_used;    /* bit i: sampler slot i is sampled   */
    uint32_t        cb_used;      /* bit i: constant buffer slot i read */
    /* compute only */
    uint32_t        ssbo_used;    /* bit i: storage slot i is accessed  */
    uint32_t        shared_bytes; /* what the host must reserve (0: none)*/
    uint32_t        local_size[3];/* work-group shape from the header   */
} UMCS_TgsiResult;

/* Scratch memory for one translation. Contents are irrelevant on
 * entry (it is cleared) and meaningless on return. */
typedef struct UMCS_TgsiWork {
    uint32_t imm[UMCS_TGSI_MAX_IMM_VALUES];
    uint16_t hash[UMCS_TGSI_HASH_SIZE];
    uint32_t imm_count;
    uint8_t  leader[(UMCS_MAX_INSTRS + 7) / 8];
} UMCS_TgsiWork;


/* ---------------- implementation ---------------- */
/* ============================================================
 *  umcs_tgsi.c — UMCS v2.0 -> TGSI text translator (freestanding)
 *
 *  Design
 *  ------
 *  UMCS has a scalar 32-bit register file; TGSI has vec4 temps.
 *  Register r maps to TEMP[r/4].(xyzw)[r%4], which lines up with the
 *  UMCS stage I/O map (every attribute / varying / position / color
 *  is 4 consecutive regs starting on a multiple of 4).  Inputs are
 *  copied into their temps in a utg_prologue and outputs copied out in an
 *  utg_epilogue, so I/O needs no special-casing inside the body.
 *
 *  Every scalar op becomes a single-channel TGSI op.
 *
 *  Predicates become mask temps (0 / ~0).  A run of instructions
 *  under the same predicate is wrapped in one  UIF .. ENDIF.
 *
 *  Control flow: straight-line shaders are emitted linearly.
 *  Anything with branches / calls is emitted as a program-counter
 *  state machine:
 *        BGNLOOP
 *          UIF pc == <leader> ... pc = <next> ; ENDIF     (per block)
 *          UIF pc >= count ; BRK ; ENDIF
 *        ENDLOOP
 *  Not SWITCH / CASE / CONT: virglrenderer drops them without an error,
 *  which runs every block exactly once, straight through.
 *  CALL/RET use an 8-deep return stack kept in 8 temp channels.
 *  SSY/SYNC are no-ops: the GPU reconverges SIMT lanes itself.
 *
 *  Compute (UMCS 2.1): same machinery, plus
 *    - r0..r19 are filled from the SV registers in the prologue;
 *    - LDG/STG/ATOMIC are LOAD/STORE/ATOM* on BUFFER[tex], LDS/STS likewise on
 *      MEMORY[0] (shared), all addressed in bytes;
 *    - BAR in straight-line code is MEMBAR + BARRIER;
 *    - BAR inside the pc state machine would be a barrier in divergent control
 *      flow, which is undefined (AMD/Intel barriers count per wave, so a wave
 *      that runs the BAR block twice for two lane subsets deadlocks). Such
 *      modules get a lock-step machine instead: every iteration the group
 *      agrees on the minimum pc (ATOMUMIN on two spare shared words, between
 *      two BARRIERs), and only lanes at that pc run. That reconverges
 *      divergent lanes by construction, makes every BARRIER uniform, and so
 *      makes BAR mean what the ABI says. It costs two barriers per executed
 *      basic block, so barrier kernels should keep their loops tight.
 *
 *  Two passes: pass 1 (dry, no output) discovers immediates, temp
 *  count, I/O and resource usage; pass 2 writes the declarations
 *  followed by the identical body.
 * ============================================================ */

#define UTG_NO_COMP 4u

/* helper temp layout, relative to hb (first temp after the reg file) */
#define UTG_HS0      0u   /* scratch vec4 #0                          */
#define UTG_HS1      1u   /* scratch vec4 #1   (.w = RZ write sink)   */
#define UTG_H_PRED   2u   /* 4 vec4 = 16 predicate masks              */
#define UTG_H_CTL    6u   /* .x = pc, .y = call-stack pointer,
                           * lock-step machine: .z = parity, .w = min pc */
#define UTG_H_STK    7u   /* 2 vec4 = 8 return addresses              */
#define UTG_H_LOCAL  9u   /* LDL/STL words, 4 per vec4                */
#define UTG_N_HELPER 9u
/* lock-step machine only (.x lane-0 mask, .y addr, .z test): a temp after the
 * local-memory ones, so graphics output is unchanged. `c` must be in scope. */
#define UTG_H_SYNC   (UTG_N_HELPER + c->local_vecs)
#define UTG_MEMBAR_ALL 0x19u  /* TGSI_MEMBAR_SHADER_BUFFER|SHARED|THREAD_GROUP */
/* UMCS constant slot n is TGSI CONST[n + UTG_CB_BASE]. VirGL keeps block 0
 * for its own inline constants, and the driver (vg3d_emit_constants) binds
 * slot n to uniform block n + 1, so the two must agree on this offset. */
#define UTG_CB_BASE  1u
#define UTG_PLACEHOLDER_HB 0x400u   /* pass 1 only: real base unknown yet */


typedef struct UTG_Ctx {
    const uint8_t *code;
    uint32_t       n;
    uint32_t       caps;
    UMCS_TgsiStage stage;
    UMCS_TgsiWork *w;

    char  *buf;
    size_t cap, len;
    int    dry, overflow;

    UMCS_TgsiStatus err;
    uint32_t        err_pc, cur_pc;

    int      machine;
    uint32_t hb;            /* helper base                             */
    uint32_t grp;           /* open predicate group (0 = none)         */

    /* discovered in pass 1 */
    uint32_t nregt;         /* number of register temps                */
    uint32_t in_used;       /* bit i: IN[i]; bit 8: fragcoord          */
    uint32_t out_used;      /* bit i: varying i (VS)                   */
    uint32_t samp_used;
    uint32_t cb_used;
    uint32_t cb_max[UMCS_TGSI_MAX_CBUFS];  /* highest vec4 + 1         */
    uint32_t cb_dyn;
    uint32_t local_vecs;
    int      uses_pred, uses_addr;

    /* compute */
    uint32_t cs_size[3];    /* local size                               */
    uint32_t shared_decl;   /* bytes the module declares                */
    uint32_t shared_total;  /* + the lock-step machine's two words      */
    uint32_t ssbo_used;
    int      cs_in_used;    /* some r0..r19 is read                     */
    int      uses_shared;
    int      has_bar;
    int      sync;          /* lock-step machine (BAR + branches)       */
} UTG_Ctx;

enum { UTG_K_TEMP, UTG_K_IMM, UTG_K_SAMP, UTG_K_STR, UTG_K_CONST };

typedef struct UTG_Opd {
    uint8_t     kind, comp, neg, abs, dyn;
    uint32_t    v, v2;
    const char *s;
} UTG_Opd;

/* ---------------------------------------------------------------- */
/*  output                                                          */
/* ---------------------------------------------------------------- */
static void utg_put_ch(UTG_Ctx *c, char ch)
{
    if (c->dry) return;
    if (c->len + 1 < c->cap) c->buf[c->len] = ch; else c->overflow = 1;
    c->len++;
}
static void utg_put_s(UTG_Ctx *c, const char *s) { while (*s) utg_put_ch(c, *s++); }
static void utg_put_u(UTG_Ctx *c, uint32_t v)
{
    char t[11]; int n = 0;
    do { t[n++] = (char)('0' + v % 10u); v /= 10u; } while (v);
    while (n) utg_put_ch(c, t[--n]);
}

static void utg_fail(UTG_Ctx *c, UMCS_TgsiStatus s)
{
    if (c->err == UMCS_TGSI_OK) { c->err = s; c->err_pc = c->cur_pc; }
}

static uint64_t utg_ld64(const uint8_t *p)
{
    uint64_t v = 0;
    for (int i = 7; i >= 0; i--) v = (v << 8) | p[i];
    return v;
}
static uint32_t utg_ld32(const uint8_t *p)
{
    return (uint32_t)p[0] | ((uint32_t)p[1] << 8) |
           ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
}
static uint16_t utg_ld16(const uint8_t *p) { return (uint16_t)(p[0] | (p[1] << 8)); }

/* ---------------------------------------------------------------- */
/*  immediates                                                      */
/* ---------------------------------------------------------------- */
static uint32_t utg_imm_idx(UTG_Ctx *c, uint32_t val)
{
    UMCS_TgsiWork *w = c->w;
    uint32_t h = (val * 2654435761u) >> 19;     /* 13 bits */
    for (;;) {
        uint16_t e = w->hash[h];
        if (!e) break;
        if (w->imm[e - 1u] == val) return (uint32_t)(e - 1u);
        h = (h + 1u) & (UMCS_TGSI_HASH_SIZE - 1u);
    }
    if (w->imm_count >= UMCS_TGSI_MAX_IMM_VALUES) {
        utg_fail(c, UMCS_TGSI_ERR_RESOURCE);
        return 0;
    }
    w->imm[w->imm_count] = val;
    w->hash[h] = (uint16_t)(w->imm_count + 1u);
    return w->imm_count++;
}

/* ---------------------------------------------------------------- */
/*  operands                                                        */
/* ---------------------------------------------------------------- */
static UTG_Opd utg_o_temp(uint32_t t, uint32_t comp)
{
    UTG_Opd o = {0}; o.kind = UTG_K_TEMP; o.v = t; o.comp = (uint8_t)comp; return o;
}
static UTG_Opd utg_o_imm(UTG_Ctx *c, uint32_t val)
{
    UTG_Opd o = {0}; o.kind = UTG_K_IMM; o.v = utg_imm_idx(c, val); return o;
}
static UTG_Opd utg_o_h(UTG_Ctx *c, uint32_t rel, uint32_t comp)
{
    return utg_o_temp(c->hb + rel, comp);
}
static UTG_Opd utg_o_pred(UTG_Ctx *c, uint32_t p)
{
    c->uses_pred = 1;
    return utg_o_h(c, UTG_H_PRED + (p >> 2), p & 3u);
}
static void utg_use_temp(UTG_Ctx *c, uint32_t t) { if (t + 1u > c->nregt) c->nregt = t + 1u; }

static void utg_note_reg(UTG_Ctx *c, uint32_t r, int is_dst)
{
    utg_use_temp(c, r >> 2);
    if (is_dst) {
        if (c->stage == UMCS_TGSI_VERTEX && r >= UMCS_VS_OUT_VARY &&
            r < UMCS_VS_OUT_VARY + 4u * UMCS_MAX_VARYINGS)
            c->out_used |= 1u << ((r - UMCS_VS_OUT_VARY) >> 2);
    } else {
        if (c->stage == UMCS_TGSI_COMPUTE) {
            if (r < UMCS_CS_IN_REGS) c->cs_in_used = 1;
        } else if (r < 32u) c->in_used |= 1u << (r >> 2);
        else if (c->stage == UMCS_TGSI_FRAGMENT &&
                 r >= UMCS_FS_IN_FRAGCOORD && r < UMCS_FS_IN_FRAGCOORD + 4u)
            c->in_used |= 1u << 8;
    }
}

/* scalar register operand; RZ reads as 0, RZ writes go to a sink */
static UTG_Opd utg_o_reg(UTG_Ctx *c, uint32_t r, int is_dst)
{
    if (r >= UMCS_REG_RZ)
        return is_dst ? utg_o_h(c, UTG_HS1, 3) : utg_o_imm(c, 0);
    utg_note_reg(c, r, is_dst);
    return utg_o_temp(r >> 2, r & 3u);
}
static UTG_Opd utg_o_srcf(UTG_Ctx *c, uint32_t r, uint32_t mod, uint32_t i)
{
    UTG_Opd o = utg_o_reg(c, r, 0);
    o.neg = (uint8_t)((mod >> i) & 1u);
    o.abs = (uint8_t)((mod >> (3u + i)) & 1u);
    return o;
}
static UTG_Opd utg_o_str(const char *s) { UTG_Opd o = {0}; o.kind = UTG_K_STR; o.s = s; return o; }
static UTG_Opd utg_o_samp(uint32_t i)   { UTG_Opd o = {0}; o.kind = UTG_K_SAMP; o.v = i; return o; }

/* TGSI text: a destination takes a writemask (".x"), but the host's text
 * parser wants a source swizzle as exactly four letters (".xxxx"); a bare
 * ".x" on a source is rejected ("Error assigning TGSI", EINVAL). */
static void utg_put_comp(UTG_Ctx *c, uint32_t comp, int dst)
{
    char ch = (comp == 3) ? 'w' : (char)('x' + comp);
    utg_put_ch(c, '.');
    utg_put_ch(c, ch);
    if (!dst) { utg_put_ch(c, ch); utg_put_ch(c, ch); utg_put_ch(c, ch); }
}

static void utg_put_opd(UTG_Ctx *c, const UTG_Opd *o, int dst)
{
    if (o->neg) utg_put_ch(c, '-');
    if (o->abs) utg_put_ch(c, '|');
    switch (o->kind) {
    case UTG_K_TEMP:
        utg_put_s(c, "TEMP["); utg_put_u(c, o->v); utg_put_ch(c, ']');
        if (o->comp < 4) utg_put_comp(c, o->comp, dst);
        break;
    case UTG_K_IMM:
        utg_put_s(c, "IMM["); utg_put_u(c, o->v >> 2); utg_put_ch(c, ']');
        utg_put_comp(c, o->v & 3u, 0);
        break;
    case UTG_K_SAMP:  utg_put_s(c, "SAMP["); utg_put_u(c, o->v); utg_put_ch(c, ']'); break;
    case UTG_K_STR:   utg_put_s(c, o->s); break;
    case UTG_K_CONST:
        utg_put_s(c, "CONST["); utg_put_u(c, o->v + UTG_CB_BASE); utg_put_s(c, "][");
        if (o->dyn) utg_put_s(c, "ADDR[0].x+");
        utg_put_u(c, o->v2); utg_put_ch(c, ']');
        if (o->comp < 4) utg_put_comp(c, o->comp, dst);
        break;
    }
    if (o->abs) utg_put_ch(c, '|');
}

static void utg_emit(UTG_Ctx *c, const char *op, int sat, const UTG_Opd *d, const UTG_Opd *s, int ns)
{
    int first = 1;
    utg_put_s(c, "  "); utg_put_s(c, op);
    if (sat) utg_put_s(c, "_SAT");
    if (d) { utg_put_ch(c, ' '); utg_put_opd(c, d, 1); first = 0; }
    for (int i = 0; i < ns; i++) {
        utg_put_s(c, first ? " " : ", ");
        utg_put_opd(c, &s[i], 0);
        first = 0;
    }
    utg_put_ch(c, '\n');
}

#define UTG_E1(c,op,sat,d,a)       do { UTG_Opd _d=(d); UTG_Opd _s[1]={(a)}; utg_emit(c,op,sat,&_d,_s,1); } while (0)
#define UTG_E2(c,op,sat,d,a,b)     do { UTG_Opd _d=(d); UTG_Opd _s[2]={(a),(b)}; utg_emit(c,op,sat,&_d,_s,2); } while (0)
#define UTG_E3(c,op,sat,d,a,b,e)   do { UTG_Opd _d=(d); UTG_Opd _s[3]={(a),(b),(e)}; utg_emit(c,op,sat,&_d,_s,3); } while (0)
#define UTG_X1(c,op,a)             do { UTG_Opd _s[1]={(a)}; utg_emit(c,op,0,NULL,_s,1); } while (0)
#define UTG_X0(c,op)               utg_emit(c,op,0,NULL,NULL,0)

#define UTG_T(rel,comp) utg_o_h(c,(rel),(comp))
#define UTG_IM(v)       utg_o_imm(c,(uint32_t)(v))
#define UTG_RS(r)       utg_o_reg(c,(r),0)
#define UTG_RD(r)       utg_o_reg(c,(r),1)
#define UTG_SF(r,i)     utg_o_srcf(c,(r),mod,(i))

/* predicate groups: one UIF/ENDIF per run of same-predicate ops */
static void utg_grp_close(UTG_Ctx *c)
{
    if (c->grp) { UTG_X0(c, "ENDIF"); c->grp = 0; }
}
static void utg_grp_set(UTG_Ctx *c, uint32_t p)
{
    if (c->grp == p) return;
    utg_grp_close(c);
    if (p) { UTG_X1(c, "UIF", utg_o_pred(c, p)); c->grp = p; }
}

/* ---------------------------------------------------------------- */
/*  opcode classification                                           */
/* ---------------------------------------------------------------- */
static int utg_expected_fmt(uint8_t op)
{
    switch (op) {
    case UMCS_OP_MOVI: case UMCS_OP_MOVHI: case UMCS_OP_IADDI:
        return UMCS_FMT_I;
    case UMCS_OP_MOV: case UMCS_OP_MOVP: case UMCS_OP_SWZL:
    case UMCS_OP_PACK: case UMCS_OP_UNPACK:
        return UMCS_FMT_R;
    case UMCS_OP_BRA: case UMCS_OP_BRAP: case UMCS_OP_BRAPN: case UMCS_OP_CALL:
    case UMCS_OP_RET: case UMCS_OP_SYNC: case UMCS_OP_SSY: case UMCS_OP_EMIT:
    case UMCS_OP_ENDPRIM: case UMCS_OP_KILL: case UMCS_OP_EXIT:
        return UMCS_FMT_B;
    default: break;
    }
    if (op >= UMCS_OP_IADD && op <= UMCS_OP_BREV)  return UMCS_FMT_R;
    if (op >= UMCS_OP_FADD && op <= UMCS_OP_FEXP2) return UMCS_FMT_R;
    if (op >= UMCS_OP_LDL  && op <= UMCS_OP_BAR) return UMCS_FMT_M;
    return -1;
}

static int utg_is_branch(uint8_t op)
{
    return op == UMCS_OP_BRA || op == UMCS_OP_BRAP || op == UMCS_OP_BRAPN ||
           op == UMCS_OP_CALL;
}
static int utg_is_uncond_term(uint8_t op, uint8_t pred)
{
    switch (op) {
    case UMCS_OP_BRA: case UMCS_OP_BRAP: case UMCS_OP_CALL:
    case UMCS_OP_RET: case UMCS_OP_EXIT:
        return pred == 0;
    default: return 0;
    }
}

static void utg_set_leader(UMCS_TgsiWork *w, uint32_t i) { w->leader[i >> 3] |= (uint8_t)(1u << (i & 7u)); }
static int  utg_is_leader(const UMCS_TgsiWork *w, uint32_t i) { return (w->leader[i >> 3] >> (i & 7u)) & 1; }

/* find basic-block leaders, validate targets, decide linear vs machine */
static void utg_scan(UTG_Ctx *c)
{
    utg_set_leader(c->w, 0);
    for (uint32_t pc = 0; pc < c->n; pc++) {
        uint64_t w = utg_ld64(c->code + (size_t)pc * 8u);
        uint8_t op = umcs_op(w);
        c->cur_pc = pc;
        if (utg_is_branch(op)) {
            UMCS_DecodedB b = umcs_decode_b(w);
            int64_t t = (int64_t)pc + b.offset;
            if (t < 0 || t >= (int64_t)c->n) { utg_fail(c, UMCS_TGSI_ERR_BAD_TARGET); return; }
            utg_set_leader(c->w, (uint32_t)t);
            c->machine = 1;
            if (pc + 1u < c->n) utg_set_leader(c->w, pc + 1u);
        } else if (op == UMCS_OP_BAR) {
            c->has_bar = 1;                       /* a BAR ends its block */
            if (pc + 1u < c->n) utg_set_leader(c->w, pc + 1u);
        } else if (op == UMCS_OP_RET) {
            c->machine = 1;
            if (pc + 1u < c->n) utg_set_leader(c->w, pc + 1u);
        } else if (op == UMCS_OP_EXIT) {
            if (!(pc + 1u == c->n && umcs_pred(w) == 0)) c->machine = 1;
            if (pc + 1u < c->n) utg_set_leader(c->w, pc + 1u);
        }
    }
    if (c->stage == UMCS_TGSI_COMPUTE && c->has_bar && c->machine) {
        c->sync = 1;
        c->cs_in_used = 1;       /* the machine needs the flat local index */
    }
}

/* ---------------------------------------------------------------- */
/*  control-flow helpers (machine mode)                             */
/* ---------------------------------------------------------------- */
/* Only sets pc: a jump must be the last thing its block does. */
static void utg_goto_blk(UTG_Ctx *c, uint32_t t)
{
    UTG_E1(c, "MOV", 0, UTG_T(UTG_H_CTL, 0), UTG_IM(t < c->n ? t : c->n));
}
static void utg_do_call(UTG_Ctx *c, uint32_t pc, uint32_t target)
{
    for (uint32_t k = 0; k < UMCS_CALL_DEPTH; k++) {
        UTG_E2(c, "USEQ", 0, UTG_T(UTG_HS1, 0), UTG_T(UTG_H_CTL, 1), UTG_IM(k));
        UTG_E3(c, "UCMP", 0, UTG_T(UTG_H_STK + (k >> 2), k & 3u), UTG_T(UTG_HS1, 0), UTG_IM(pc + 1u), UTG_T(UTG_H_STK + (k >> 2), k & 3u));
    }
    UTG_E2(c, "UADD", 0, UTG_T(UTG_H_CTL, 1), UTG_T(UTG_H_CTL, 1), UTG_IM(1));
    utg_goto_blk(c, target);
}
static void utg_do_ret(UTG_Ctx *c)
{
    UTG_E2(c, "UADD", 0, UTG_T(UTG_H_CTL, 1), UTG_T(UTG_H_CTL, 1), UTG_IM(0xFFFFFFFFu));
    UTG_E1(c, "MOV", 0, UTG_T(UTG_HS1, 1), UTG_IM(c->n));           /* underflow -> exit */
    for (uint32_t k = 0; k < UMCS_CALL_DEPTH; k++) {
        UTG_E2(c, "USEQ", 0, UTG_T(UTG_HS1, 0), UTG_T(UTG_H_CTL, 1), UTG_IM(k));
        UTG_E3(c, "UCMP", 0, UTG_T(UTG_HS1, 1), UTG_T(UTG_HS1, 0), UTG_T(UTG_H_STK + (k >> 2), k & 3u), UTG_T(UTG_HS1, 1));
    }
    UTG_E1(c, "MOV", 0, UTG_T(UTG_H_CTL, 0), UTG_T(UTG_HS1, 1));
}

static void utg_emit_b(UTG_Ctx *c, uint32_t pc, uint8_t op, uint8_t pred, UMCS_DecodedB d)
{
    uint32_t target = (uint32_t)((int64_t)pc + d.offset);
    utg_grp_close(c);
    switch (op) {
    case UMCS_OP_BRA: case UMCS_OP_BRAP:
        if (!pred) { utg_goto_blk(c, target); }
        else { UTG_X1(c, "UIF", utg_o_pred(c, pred)); utg_goto_blk(c, target); UTG_X0(c, "ENDIF"); }
        break;
    case UMCS_OP_BRAPN:
        if (pred) {
            UTG_X1(c, "UIF", utg_o_pred(c, pred)); UTG_X0(c, "ELSE");
            utg_goto_blk(c, target); UTG_X0(c, "ENDIF");
        }
        break;
    case UMCS_OP_CALL:
        if (!pred) utg_do_call(c, pc, target);
        else { UTG_X1(c, "UIF", utg_o_pred(c, pred)); utg_do_call(c, pc, target); UTG_X0(c, "ENDIF"); }
        break;
    case UMCS_OP_RET:
        if (!pred) utg_do_ret(c);
        else { UTG_X1(c, "UIF", utg_o_pred(c, pred)); utg_do_ret(c); UTG_X0(c, "ENDIF"); }
        break;
    case UMCS_OP_EXIT:
        if (!c->machine) break;          /* trailing EXIT: falls to utg_epilogue */
        if (!pred) utg_goto_blk(c, c->n);
        else { UTG_X1(c, "UIF", utg_o_pred(c, pred)); utg_goto_blk(c, c->n); UTG_X0(c, "ENDIF"); }
        break;
    default: break;
    }
}

/* ---------------------------------------------------------------- */
/*  Format R                                                        */
/* ---------------------------------------------------------------- */
/* ABI: ICMP/FCMP write ONLY predicate p[rd&15] (p0 unchanged).
 * FCMP: unordered compares false except NE.  mod[2:0] = condition, so
 * only the abs bits (3,4) of the float modifiers are usable. */
static void utg_emit_cmp(UTG_Ctx *c, int is_float, uint32_t rd, uint32_t rs, uint32_t rt, uint32_t mod)
{
    uint32_t cond = mod & 7u, p = rd & 15u;
    if (!p) return;
    UTG_Opd res = UTG_T(UTG_HS0, 0), a = UTG_RS(rs), b = UTG_RS(rt);
    if (is_float) {
        a.abs = (uint8_t)((mod >> 3) & 1u);
        b.abs = (uint8_t)((mod >> 4) & 1u);
        switch (cond) {
        case UMCS_CMP_EQ:  UTG_E2(c, "FSEQ", 0, res, a, b); break;
        case UMCS_CMP_NE:  UTG_E2(c, "FSNE", 0, res, a, b); break;
        case UMCS_CMP_LT:
        case UMCS_CMP_LTU: UTG_E2(c, "FSLT", 0, res, a, b); break;
        case UMCS_CMP_GE:
        case UMCS_CMP_GEU: UTG_E2(c, "FSGE", 0, res, a, b); break;
        case UMCS_CMP_LE:  UTG_E2(c, "FSGE", 0, res, b, a); break;
        default:           UTG_E2(c, "FSLT", 0, res, b, a); break;   /* GT */
        }
    } else {
        switch (cond) {
        case UMCS_CMP_EQ:  UTG_E2(c, "USEQ", 0, res, a, b); break;
        case UMCS_CMP_NE:  UTG_E2(c, "USNE", 0, res, a, b); break;
        case UMCS_CMP_LT:  UTG_E2(c, "ISLT", 0, res, a, b); break;
        case UMCS_CMP_GE:  UTG_E2(c, "ISGE", 0, res, a, b); break;
        case UMCS_CMP_LE:  UTG_E2(c, "ISGE", 0, res, b, a); break;
        case UMCS_CMP_GT:  UTG_E2(c, "ISLT", 0, res, b, a); break;
        case UMCS_CMP_LTU: UTG_E2(c, "USLT", 0, res, a, b); break;
        default:           UTG_E2(c, "USGE", 0, res, a, b); break;
        }
    }
    UTG_E1(c, "MOV", 0, utg_o_pred(c, p), res);
    utg_grp_close(c);                     /* predicate changed under the group */
}

/* divisor fix-up shared by IDIV/IMOD: UTG_HS0.x = safe divisor, UTG_HS0.z = (rt == -1) */
static void utg_div_prep(UTG_Ctx *c, uint32_t rt)
{
    UTG_E2(c, "USEQ", 0, UTG_T(UTG_HS0, 2), UTG_RS(rt), UTG_IM(0xFFFFFFFFu));
    UTG_E3(c, "UCMP", 0, UTG_T(UTG_HS0, 0), UTG_RS(rt), UTG_RS(rt), UTG_IM(1));      /* 0  -> 1 */
    UTG_E3(c, "UCMP", 0, UTG_T(UTG_HS0, 0), UTG_T(UTG_HS0, 2), UTG_IM(1), UTG_T(UTG_HS0, 0)); /* -1 -> 1 */
}

static void utg_emit_r(UTG_Ctx *c, uint8_t op, UMCS_DecodedR d)
{
    uint32_t rd = d.rd, rs = d.rs, rt = d.rt, ra = d.ra, mod = d.mod;
    int sat = (int)((mod >> 6) & 1u);

    switch (op) {
    case UMCS_OP_MOV:    UTG_E1(c, "MOV", 0, UTG_RD(rd), UTG_SF(rs, 0)); break;   /* honours abs/neg of rs */
    case UMCS_OP_MOVP:
        if (mod & 1u) {                       /* p[rd&15] = (rs != 0) */
            uint32_t p = rd & 15u;
            if (p) {
                UTG_E2(c, "USNE", 0, UTG_T(UTG_HS0, 0), UTG_RS(rs), UTG_IM(0));
                UTG_E1(c, "MOV", 0, utg_o_pred(c, p), UTG_T(UTG_HS0, 0));
                utg_grp_close(c);
            }
        } else {                              /* rd = p[rs&15] ? ~0 : 0 */
            uint32_t p = rs & 15u;
            if (!p) UTG_E1(c, "MOV", 0, UTG_RD(rd), UTG_IM(0xFFFFFFFFu));
            else    UTG_E3(c, "UCMP", 0, UTG_RD(rd), utg_o_pred(c, p), UTG_IM(0xFFFFFFFFu), UTG_IM(0));
        }
        break;
    case UMCS_OP_SWZL:                        /* rd+i = rs + sel(i); read all first */
        for (uint32_t i = 0; i < 4u; i++)
            UTG_E1(c, "MOV", 0, UTG_T(UTG_HS0, i), UTG_RS(rs + ((mod >> (2u * i)) & 3u)));
        for (uint32_t i = 0; i < 4u; i++)
            if (rd + i < UMCS_REG_RZ) UTG_E1(c, "MOV", 0, UTG_RD(rd + i), UTG_T(UTG_HS0, i));
        break;
    case UMCS_OP_PACK:                        /* 4 x unorm8, comp 0 in the low byte */
        UTG_E1(c, "MOV", 0, UTG_T(UTG_HS0, 0), UTG_IM(0));
        for (uint32_t i = 0; i < 4u; i++) {
            UTG_E1(c, "MOV", 1, UTG_T(UTG_HS0, 1), UTG_RS(rs + i));
            UTG_E3(c, "MAD", 0, UTG_T(UTG_HS0, 1), UTG_T(UTG_HS0, 1), UTG_IM(0x437F0000u), UTG_IM(0x3F000000u));
            UTG_E1(c, "FLR", 0, UTG_T(UTG_HS0, 1), UTG_T(UTG_HS0, 1));
            UTG_E1(c, "F2I", 0, UTG_T(UTG_HS0, 1), UTG_T(UTG_HS0, 1));
            if (i) UTG_E2(c, "SHL", 0, UTG_T(UTG_HS0, 1), UTG_T(UTG_HS0, 1), UTG_IM(8u * i));
            UTG_E2(c, "OR", 0, UTG_T(UTG_HS0, 0), UTG_T(UTG_HS0, 0), UTG_T(UTG_HS0, 1));
        }
        UTG_E1(c, "MOV", 0, UTG_RD(rd), UTG_T(UTG_HS0, 0));
        break;
    case UMCS_OP_UNPACK:
        UTG_E1(c, "MOV", 0, UTG_T(UTG_HS0, 0), UTG_RS(rs));
        for (uint32_t i = 0; i < 4u; i++) {
            if (rd + i >= UMCS_REG_RZ) break;
            UTG_E2(c, "USHR", 0, UTG_T(UTG_HS0, 1), UTG_T(UTG_HS0, 0), UTG_IM(8u * i));
            UTG_E2(c, "AND",  0, UTG_T(UTG_HS0, 1), UTG_T(UTG_HS0, 1), UTG_IM(255));
            UTG_E1(c, "I2F",  0, UTG_T(UTG_HS0, 1), UTG_T(UTG_HS0, 1));
            UTG_E2(c, "MUL",  0, UTG_RD(rd + i), UTG_T(UTG_HS0, 1), UTG_IM(0x3B808081u));
        }
        break;

    /* ---- integer ---- */
    case UMCS_OP_IADD:   UTG_E2(c, "UADD", 0, UTG_RD(rd), UTG_RS(rs), UTG_RS(rt)); break;
    case UMCS_OP_ISUB:
        UTG_E1(c, "INEG", 0, UTG_T(UTG_HS0, 0), UTG_RS(rt));
        UTG_E2(c, "UADD", 0, UTG_RD(rd), UTG_RS(rs), UTG_T(UTG_HS0, 0));
        break;
    case UMCS_OP_IMUL:   UTG_E2(c, "UMUL", 0, UTG_RD(rd), UTG_RS(rs), UTG_RS(rt)); break;
    case UMCS_OP_IMULHI: UTG_E2(c, "IMUL_HI", 0, UTG_RD(rd), UTG_RS(rs), UTG_RS(rt)); break;
    case UMCS_OP_IDIV:   /* /0 -> 0, INT_MIN / -1 -> INT_MIN */
        utg_div_prep(c, rt);
        UTG_E2(c, "IDIV", 0, UTG_T(UTG_HS0, 1), UTG_RS(rs), UTG_T(UTG_HS0, 0));
        UTG_E1(c, "INEG", 0, UTG_T(UTG_HS0, 3), UTG_RS(rs));
        UTG_E3(c, "UCMP", 0, UTG_T(UTG_HS0, 1), UTG_T(UTG_HS0, 2), UTG_T(UTG_HS0, 3), UTG_T(UTG_HS0, 1));
        UTG_E3(c, "UCMP", 0, UTG_RD(rd), UTG_RS(rt), UTG_T(UTG_HS0, 1), UTG_IM(0));
        break;
    case UMCS_OP_IMOD:   /* /0 -> 0, x % -1 -> 0 */
        utg_div_prep(c, rt);
        UTG_E2(c, "MOD", 0, UTG_T(UTG_HS0, 1), UTG_RS(rs), UTG_T(UTG_HS0, 0));
        UTG_E3(c, "UCMP", 0, UTG_T(UTG_HS0, 1), UTG_T(UTG_HS0, 2), UTG_IM(0), UTG_T(UTG_HS0, 1));
        UTG_E3(c, "UCMP", 0, UTG_RD(rd), UTG_RS(rt), UTG_T(UTG_HS0, 1), UTG_IM(0));
        break;
    case UMCS_OP_AND:    UTG_E2(c, "AND", 0, UTG_RD(rd), UTG_RS(rs), UTG_RS(rt)); break;
    case UMCS_OP_OR:     UTG_E2(c, "OR",  0, UTG_RD(rd), UTG_RS(rs), UTG_RS(rt)); break;
    case UMCS_OP_XOR:    UTG_E2(c, "XOR", 0, UTG_RD(rd), UTG_RS(rs), UTG_RS(rt)); break;
    case UMCS_OP_NOT:    UTG_E1(c, "NOT", 0, UTG_RD(rd), UTG_RS(rs)); break;
    case UMCS_OP_SHL:  case UMCS_OP_SHR: case UMCS_OP_SAR:   /* shift by rt & 31 */
        UTG_E2(c, "AND", 0, UTG_T(UTG_HS0, 0), UTG_RS(rt), UTG_IM(31));
        UTG_E2(c, op == UMCS_OP_SHL ? "SHL" : op == UMCS_OP_SHR ? "USHR" : "ISHR",
           0, UTG_RD(rd), UTG_RS(rs), UTG_T(UTG_HS0, 0));
        break;
    case UMCS_OP_ICMP:   utg_emit_cmp(c, 0, rd, rs, rt, mod); break;
    case UMCS_OP_ISEL:
    case UMCS_OP_FSEL:   /* rd = p[ra&15] ? rs : rt */
        if (!(ra & 15u)) UTG_E1(c, "MOV", 0, UTG_RD(rd), UTG_RS(rs));
        else UTG_E3(c, "UCMP", 0, UTG_RD(rd), utg_o_pred(c, ra & 15u), UTG_RS(rs), UTG_RS(rt));
        break;
    case UMCS_OP_CLZ:    /* 31 - msb; msb(0) = -1 -> 32 */
        UTG_E1(c, "UMSB", 0, UTG_T(UTG_HS0, 0), UTG_RS(rs));
        UTG_E1(c, "INEG", 0, UTG_T(UTG_HS0, 1), UTG_T(UTG_HS0, 0));
        UTG_E2(c, "UADD", 0, UTG_RD(rd), UTG_T(UTG_HS0, 1), UTG_IM(31));
        break;
    case UMCS_OP_POPCNT: UTG_E1(c, "POPC",  0, UTG_RD(rd), UTG_RS(rs)); break;
    case UMCS_OP_BREV:   UTG_E1(c, "BFREV", 0, UTG_RD(rd), UTG_RS(rs)); break;

    /* ---- float ---- */
    case UMCS_OP_FADD:   UTG_E2(c, "ADD", sat, UTG_RD(rd), UTG_SF(rs, 0), UTG_SF(rt, 1)); break;
    case UMCS_OP_FSUB: {
        UTG_Opd b = UTG_SF(rt, 1); b.neg ^= 1u;
        UTG_E2(c, "ADD", sat, UTG_RD(rd), UTG_SF(rs, 0), b);
        break; }
    case UMCS_OP_FMUL:   UTG_E2(c, "MUL", sat, UTG_RD(rd), UTG_SF(rs, 0), UTG_SF(rt, 1)); break;
    case UMCS_OP_FFMA:   UTG_E3(c, "MAD", sat, UTG_RD(rd), UTG_SF(rs, 0), UTG_SF(rt, 1), UTG_SF(ra, 2)); break;
    case UMCS_OP_FDIV:   UTG_E2(c, "DIV", sat, UTG_RD(rd), UTG_SF(rs, 0), UTG_SF(rt, 1)); break;
    case UMCS_OP_FRCP:   UTG_E1(c, "RCP",  sat, UTG_RD(rd), UTG_SF(rs, 0)); break;
    case UMCS_OP_FRSQ:   UTG_E1(c, "RSQ",  sat, UTG_RD(rd), UTG_SF(rs, 0)); break;   /* TGSI RSQ uses |x| */
    case UMCS_OP_FSQRT:  UTG_E1(c, "SQRT", sat, UTG_RD(rd), UTG_SF(rs, 0)); break;
    case UMCS_OP_FMIN:   UTG_E2(c, "MIN", sat, UTG_RD(rd), UTG_SF(rs, 0), UTG_SF(rt, 1)); break;
    case UMCS_OP_FMAX:   UTG_E2(c, "MAX", sat, UTG_RD(rd), UTG_SF(rs, 0), UTG_SF(rt, 1)); break;
    case UMCS_OP_FSAT:   UTG_E1(c, "MOV", 1, UTG_RD(rd), UTG_SF(rs, 0)); break;
    case UMCS_OP_FCMP:   utg_emit_cmp(c, 1, rd, rs, rt, mod); break;
    case UMCS_OP_F2I:    UTG_E1(c, "F2I", 0, UTG_RD(rd), UTG_SF(rs, 0)); break;
    case UMCS_OP_I2F:    UTG_E1(c, "I2F", sat, UTG_RD(rd), UTG_RS(rs)); break;
    case UMCS_OP_F2H:
        UTG_E1(c, "MOV", 0, UTG_T(UTG_HS0, 0), UTG_SF(rs, 0));
        UTG_E1(c, "MOV", 0, UTG_T(UTG_HS0, 1), UTG_IM(0));
        UTG_E1(c, "PK2H", 0, UTG_T(UTG_HS1, 0), utg_o_h(c, UTG_HS0, UTG_NO_COMP));
        UTG_E1(c, "MOV", 0, UTG_RD(rd), UTG_T(UTG_HS1, 0));
        break;
    case UMCS_OP_H2F:
        UTG_E1(c, "UP2H", 0, utg_o_h(c, UTG_HS1, UTG_NO_COMP), UTG_RS(rs));
        UTG_E1(c, "MOV", sat, UTG_RD(rd), UTG_T(UTG_HS1, 0));
        break;
    case UMCS_OP_FSIN:   UTG_E1(c, "SIN", sat, UTG_RD(rd), UTG_SF(rs, 0)); break;
    case UMCS_OP_FCOS:   UTG_E1(c, "COS", sat, UTG_RD(rd), UTG_SF(rs, 0)); break;
    case UMCS_OP_FLOG2:  UTG_E1(c, "LG2", sat, UTG_RD(rd), UTG_SF(rs, 0)); break;
    case UMCS_OP_FEXP2:  UTG_E1(c, "EX2", sat, UTG_RD(rd), UTG_SF(rs, 0)); break;
    default: utg_fail(c, UMCS_TGSI_ERR_BAD_OPCODE); break;
    }
}

/* ---------------------------------------------------------------- */
/*  Format I                                                        */
/* ---------------------------------------------------------------- */
static void utg_emit_i(UTG_Ctx *c, uint8_t op, UMCS_DecodedI d)
{
    switch (op) {
    case UMCS_OP_MOVI:
        UTG_E1(c, "MOV", 0, UTG_RD(d.rd), UTG_IM(d.imm32));
        break;
    case UMCS_OP_MOVHI:
        UTG_E2(c, "AND", 0, UTG_T(UTG_HS0, 0), UTG_RS(d.rd), UTG_IM(0xFFFFu));
        UTG_E2(c, "OR",  0, UTG_RD(d.rd), UTG_T(UTG_HS0, 0), UTG_IM(d.imm32 << 16));
        break;
    case UMCS_OP_IADDI:
        UTG_E2(c, "UADD", 0, UTG_RD(d.rd), UTG_RS(d.rd), UTG_IM(d.imm32));
        break;
    default: utg_fail(c, UMCS_TGSI_ERR_BAD_OPCODE); break;
    }
}

/* ---------------------------------------------------------------- */
/*  Format M                                                        */
/* ---------------------------------------------------------------- */
static void utg_emit_ldu(UTG_Ctx *c, UMCS_DecodedM d)
{
    if (d.sz != UMCS_SZ_32) { utg_fail(c, UMCS_TGSI_ERR_UNSUPPORTED); return; }
    if (d.tex >= UMCS_TGSI_MAX_CBUFS) { utg_fail(c, UMCS_TGSI_ERR_RESOURCE); return; }

    if (d.rs == UMCS_REG_RZ) {                         /* static address */
        if (d.offset < 0) { UTG_E1(c, "MOV", 0, UTG_RD(d.rd), UTG_IM(0)); return; }  /* OOR reads 0 */
        c->cb_used |= 1u << d.tex;
        if (d.offset & 3) { utg_fail(c, UMCS_TGSI_ERR_UNALIGNED); return; }
        uint32_t word = (uint32_t)d.offset >> 2, vec = word >> 2;
        if (vec + 1u > c->cb_max[d.tex]) c->cb_max[d.tex] = vec + 1u;
        UTG_Opd k = {0}; k.kind = UTG_K_CONST; k.v = d.tex; k.v2 = vec; k.comp = (uint8_t)(word & 3u);
        UTG_E1(c, "MOV", 0, UTG_RD(d.rd), k);
        return;
    }
    /* dynamic: byte addr = rs + offset */
    c->uses_addr = 1;
    c->cb_used |= 1u << d.tex;
    c->cb_dyn |= 1u << d.tex;
    UTG_E2(c, "UADD", 0, UTG_T(UTG_HS0, 0), UTG_RS(d.rs), UTG_IM((uint32_t)d.offset));
    UTG_E2(c, "USHR", 0, UTG_T(UTG_HS0, 1), UTG_T(UTG_HS0, 0), UTG_IM(4));
    UTG_E1(c, "UARL", 0, utg_o_str("ADDR[0].x"), UTG_T(UTG_HS0, 1));
    UTG_Opd k = {0}; k.kind = UTG_K_CONST; k.v = d.tex; k.v2 = 0; k.dyn = 1; k.comp = UTG_NO_COMP;
    UTG_E1(c, "MOV", 0, utg_o_h(c, UTG_HS1, UTG_NO_COMP), k);
    UTG_E2(c, "USHR", 0, UTG_T(UTG_HS0, 2), UTG_T(UTG_HS0, 0), UTG_IM(2));
    UTG_E2(c, "AND",  0, UTG_T(UTG_HS0, 2), UTG_T(UTG_HS0, 2), UTG_IM(3));
    UTG_E1(c, "MOV",  0, UTG_RD(d.rd), UTG_T(UTG_HS1, 0));
    for (uint32_t k2 = 1; k2 < 4u; k2++) {
        UTG_E2(c, "USEQ", 0, UTG_T(UTG_HS0, 3), UTG_T(UTG_HS0, 2), UTG_IM(k2));
        UTG_E3(c, "UCMP", 0, UTG_RD(d.rd), UTG_T(UTG_HS0, 3), UTG_T(UTG_HS1, k2), UTG_RS(d.rd));
    }
}

/* local memory: static addresses only (rs must be RZ) */
/* 1 = ok, 0 = error, -1 = statically out of range */
static int utg_local_slot(UTG_Ctx *c, UMCS_DecodedM d, uint32_t *vec, uint32_t *comp)
{
    if (d.sz != UMCS_SZ_32) { utg_fail(c, UMCS_TGSI_ERR_UNSUPPORTED); return 0; }
    if (d.rs != UMCS_REG_RZ) { utg_fail(c, UMCS_TGSI_ERR_UNSUPPORTED); return 0; }
    if (d.offset < 0 || (uint32_t)d.offset >= UMCS_LOCAL_WORDS * 4u) return -1;   /* OOR */
    if (d.offset & 3) { utg_fail(c, UMCS_TGSI_ERR_UNALIGNED); return 0; }
    uint32_t word = (uint32_t)d.offset >> 2;
    *vec = word >> 2; *comp = word & 3u;
    if (*vec + 1u > c->local_vecs) c->local_vecs = *vec + 1u;
    return 1;
}

/* ABI: samples at (r[rs], r[rs+1]); result lands in rd..rd+3.  Neither
 * need be vec4-aligned, so go through scratch.  No mip chain: TEXB/TEXL
 * behave as TEX.  TEXF = integer texel fetch. */
static void utg_emit_tex(UTG_Ctx *c, uint8_t op, UMCS_DecodedM d)
{
    if (op == UMCS_OP_TEXG || c->stage == UMCS_TGSI_COMPUTE) {   /* no samplers in compute */
        utg_fail(c, UMCS_TGSI_ERR_UNSUPPORTED);
        return;
    }
    if (d.tex >= UMCS_TGSI_MAX_SAMPLERS) { utg_fail(c, UMCS_TGSI_ERR_RESOURCE); return; }
    c->samp_used |= 1u << d.tex;

    UTG_E1(c, "MOV", 0, UTG_T(UTG_HS0, 0), UTG_RS(d.rs));
    UTG_E1(c, "MOV", 0, UTG_T(UTG_HS0, 1), UTG_RS(d.rs + 1u));
    UTG_E1(c, "MOV", 0, UTG_T(UTG_HS0, 2), UTG_IM(0));
    UTG_E1(c, "MOV", 0, UTG_T(UTG_HS0, 3), UTG_IM(0));      /* lod 0 for TXL / TXF */
    {
        const char *name = (op == UMCS_OP_TEXF) ? "TXF"
                         : (c->stage == UMCS_TGSI_VERTEX) ? "TXL" : "TEX";
        UTG_Opd rv = utg_o_h(c, UTG_HS1, UTG_NO_COMP);
        UTG_Opd s[3] = { utg_o_h(c, UTG_HS0, UTG_NO_COMP), utg_o_samp(d.tex), utg_o_str("2D") };
        utg_emit(c, name, 0, &rv, s, 3);
    }
    for (uint32_t i = 0; i < 4u; i++)
        if (d.rd + i < UMCS_REG_RZ) UTG_E1(c, "MOV", 0, UTG_RD(d.rd + i), UTG_T(UTG_HS1, i));
}

/* ---- compute memory: storage buffers and shared memory (byte addressed) ---- */
static const char *const utg_buf_res[UMCS_CS_MAX_STORAGE] =
    { "BUFFER[0]", "BUFFER[1]", "BUFFER[2]", "BUFFER[3]" };
static const char *const utg_buf_dst[UMCS_CS_MAX_STORAGE] =
    { "BUFFER[0].x", "BUFFER[1].x", "BUFFER[2].x", "BUFFER[3].x" };
static const char *const utg_atom_name[8] = {
    "ATOMUADD", "ATOMIMIN", "ATOMIMAX", "ATOMUMIN",
    "ATOMUMAX", "ATOMAND",  "ATOMOR",   "ATOMXOR"
};

static void utg_emit_cs_mem(UTG_Ctx *c, uint8_t op, UMCS_DecodedM d)
{
    int shared = (op == UMCS_OP_LDS || op == UMCS_OP_STS) ||
                 (op == UMCS_OP_ATOMIC && d.tex == UMCS_CS_ATOMIC_SHARED);
    UTG_Opd res, rdst;

    if (op != UMCS_OP_ATOMIC && d.sz != UMCS_SZ_32) { utg_fail(c, UMCS_TGSI_ERR_UNSUPPORTED); return; }
    if (d.offset & 3) { utg_fail(c, UMCS_TGSI_ERR_UNALIGNED); return; }
    if (shared) {
        c->uses_shared = 1;
        if (!c->shared_decl ||                       /* never declared any */
            (d.rs == UMCS_REG_RZ && ((uint32_t)d.offset + 4u > c->shared_decl))) {
            utg_fail(c, UMCS_TGSI_ERR_RANGE);
            return;
        }
        res = utg_o_str("MEMORY[0]");
        rdst = utg_o_str("MEMORY[0].x");
    } else {
        if (d.tex >= UMCS_CS_MAX_STORAGE) { utg_fail(c, UMCS_TGSI_ERR_RESOURCE); return; }
        c->ssbo_used |= 1u << d.tex;
        res = utg_o_str(utg_buf_res[d.tex]);
        rdst = utg_o_str(utg_buf_dst[d.tex]);
    }
    /* byte address = r[rs] + offset */
    UTG_E2(c, "UADD", 0, UTG_T(UTG_HS0, 0), UTG_RS(d.rs), UTG_IM((uint32_t)d.offset));
    switch (op) {
    case UMCS_OP_LDG: case UMCS_OP_LDS:
        /* virglrenderer adds the destination's component number to the word
         * address (dst.y reads word+1, dst.z word+2...), so always load into
         * .x of a scratch temp and move the value to the register. */
        UTG_E2(c, "LOAD", 0, UTG_T(UTG_HS1, 0), res, UTG_T(UTG_HS0, 0));
        UTG_E1(c, "MOV", 0, UTG_RD(d.rd), UTG_T(UTG_HS1, 0));
        break;
    case UMCS_OP_STG: case UMCS_OP_STS: {
        UTG_Opd s[2] = { UTG_T(UTG_HS0, 0), UTG_RS(d.rd) };
        utg_emit(c, "STORE", 0, &rdst, s, 2);
        break; }
    default: {                                   /* ATOMIC: rd = old, mem = op(old, rd) */
        UTG_Opd dd = UTG_RD(d.rd);
        UTG_Opd s[3] = { res, UTG_T(UTG_HS0, 0), UTG_RS(d.rd) };
        utg_emit(c, utg_atom_name[d.sz & 7u], 0, &dd, s, 3);
        break; }
    }
}

static void utg_emit_m(UTG_Ctx *c, uint8_t op, UMCS_DecodedM d)
{
    uint32_t vec, comp;
    switch (op) {
    case UMCS_OP_LDU: utg_emit_ldu(c, d); break;
    case UMCS_OP_LDG: case UMCS_OP_STG: case UMCS_OP_LDS: case UMCS_OP_STS:
    case UMCS_OP_ATOMIC:
        utg_emit_cs_mem(c, op, d);                   /* compute only: see emit_insn */
        break;
    case UMCS_OP_LDL:
    {   int k = utg_local_slot(c, d, &vec, &comp);
        if (k > 0)  UTG_E1(c, "MOV", 0, UTG_RD(d.rd), UTG_T(UTG_H_LOCAL + vec, comp));
        if (k < 0)  UTG_E1(c, "MOV", 0, UTG_RD(d.rd), UTG_IM(0));          /* OOR load = 0 */
        break; }
    case UMCS_OP_STL:
    {   int k = utg_local_slot(c, d, &vec, &comp);
        if (k > 0)  UTG_E1(c, "MOV", 0, UTG_T(UTG_H_LOCAL + vec, comp), UTG_RS(d.rd));
        break; }                                               /* OOR store dropped */
    case UMCS_OP_TEX: case UMCS_OP_TEXB: case UMCS_OP_TEXL:
    case UMCS_OP_TEXG: case UMCS_OP_TEXF:
        utg_emit_tex(c, op, d);
        break;
    default: utg_fail(c, UMCS_TGSI_ERR_BAD_OPCODE); break;
    }
}

/* ---------------------------------------------------------------- */
/*  one instruction                                                 */
/* ---------------------------------------------------------------- */
static void utg_emit_insn(UTG_Ctx *c, uint32_t pc)
{
    uint64_t w = utg_ld64(c->code + (size_t)pc * 8u);
    uint8_t  op = umcs_op(w), pred = umcs_pred(w);
    int      f  = (int)umcs_fmt(w);
    int      ef;
    c->cur_pc = pc;

    ef = utg_expected_fmt(op);
    if (ef < 0)  { utg_fail(c, UMCS_TGSI_ERR_BAD_OPCODE); return; }
    if (f != ef && op != UMCS_OP_EXIT) { utg_fail(c, UMCS_TGSI_ERR_BAD_FORMAT); return; }

    switch (op) {
    /* the ABI makes these faults in the graphics stages */
    case UMCS_OP_EMIT: case UMCS_OP_ENDPRIM:           /* geometry stage    */
        utg_fail(c, UMCS_TGSI_ERR_UNSUPPORTED);
        return;
    case UMCS_OP_ATOMIC: case UMCS_OP_LDG: case UMCS_OP_STG:
    case UMCS_OP_LDS: case UMCS_OP_STS:                /* buffers / shared  */
        if (c->stage != UMCS_TGSI_COMPUTE) { utg_fail(c, UMCS_TGSI_ERR_UNSUPPORTED); return; }
        break;
    case UMCS_OP_BAR:
        if (c->stage != UMCS_TGSI_COMPUTE || pred) { utg_fail(c, UMCS_TGSI_ERR_UNSUPPORTED); return; }
        utg_grp_close(c);
        if (c->sync) return;       /* the lock-step machine barriers every iteration */
        UTG_X1(c, "MEMBAR", UTG_IM(UTG_MEMBAR_ALL));
        UTG_X0(c, "BARRIER");
        return;
    case UMCS_OP_MEMBAR:
        if (c->stage == UMCS_TGSI_COMPUTE) {
            utg_grp_set(c, pred);
            UTG_X1(c, "MEMBAR", UTG_IM(UTG_MEMBAR_ALL));
        }
        return;
    case UMCS_OP_SYNC: case UMCS_OP_SSY: case UMCS_OP_PREFETCH:
        return;                                        /* hints / no-ops    */
    default: break;
    }

    if (op == UMCS_OP_EXIT) {            /* ABI: "format R, no operands" */
        UMCS_DecodedB none = {0};
        utg_emit_b(c, pc, op, pred, none);
        return;
    }
    switch ((UMCS_Format)f) {
    case UMCS_FMT_R: {
        UMCS_DecodedR d = umcs_decode_r(w);
        /* rd is a predicate index for these, or a multi-reg dest */
        if (d.rd == UMCS_REG_RZ && op != UMCS_OP_ICMP && op != UMCS_OP_FCMP &&
            op != UMCS_OP_MOVP && op != UMCS_OP_SWZL && op != UMCS_OP_UNPACK) return;
        utg_grp_set(c, pred);
        utg_emit_r(c, op, d);
        break; }
    case UMCS_FMT_I: {
        UMCS_DecodedI d = umcs_decode_i(w);
        if (d.rd == UMCS_REG_RZ) return;
        utg_grp_set(c, pred);
        utg_emit_i(c, op, d);
        break; }
    case UMCS_FMT_M: {
        UMCS_DecodedM d = umcs_decode_m(w);
        int is_store = (op == UMCS_OP_STL || op == UMCS_OP_STG || op == UMCS_OP_STS ||
                        op == UMCS_OP_ATOMIC);     /* rd is a source: never skipped */
        if (!is_store && d.rd == UMCS_REG_RZ) return;
        utg_grp_set(c, pred);
        utg_emit_m(c, op, d);
        break; }
    case UMCS_FMT_B:
        if (op == UMCS_OP_KILL) {
            if (c->stage != UMCS_TGSI_FRAGMENT) { utg_fail(c, UMCS_TGSI_ERR_UNSUPPORTED); return; }
            utg_grp_set(c, pred);
            UTG_X0(c, "KILL");
        } else {
            utg_emit_b(c, pc, op, pred, umcs_decode_b(w));
        }
        break;
    }
}

/* ---------------------------------------------------------------- */
/*  program body, utg_prologue, utg_epilogue                                */
/* ---------------------------------------------------------------- */
static const char *const utg_sv_s[3][3] = {
    { "SV[0].xxxx", "SV[0].yyyy", "SV[0].zzzz" },   /* THREAD_ID  */
    { "SV[1].xxxx", "SV[1].yyyy", "SV[1].zzzz" },   /* BLOCK_ID   */
    { "SV[2].xxxx", "SV[2].yyyy", "SV[2].zzzz" },   /* GRID_SIZE  */
};

/* r0..r19 of a compute invocation (UMCS_CS_IN_*). The dry pass always emits
 * this so every immediate it needs exists before the header is written. */
static void utg_prologue_cs(UTG_Ctx *c)
{
    for (uint32_t k = 0; k < 3u; k++) {
        UTG_E2(c, "UADD", 0, utg_o_temp(0, k), utg_o_str(utg_sv_s[0][k]), UTG_IM(0));
        UTG_E2(c, "UADD", 0, utg_o_temp(1, k), utg_o_str(utg_sv_s[1][k]), UTG_IM(0));
        UTG_E3(c, "UMAD", 0, utg_o_temp(2, k), utg_o_temp(1, k), UTG_IM(c->cs_size[k]), utg_o_temp(0, k));
        UTG_E2(c, "UADD", 0, utg_o_temp(3, k), utg_o_str(utg_sv_s[2][k]), UTG_IM(0));
        UTG_E1(c, "MOV",  0, utg_o_temp(4, k), UTG_IM(c->cs_size[k]));
    }
    /* flat local index = (z * sy + y) * sx + x */
    UTG_E3(c, "UMAD", 0, UTG_T(UTG_HS0, 0), utg_o_temp(0, 1), UTG_IM(c->cs_size[0]), utg_o_temp(0, 0));
    UTG_E3(c, "UMAD", 0, utg_o_temp(0, 3), utg_o_temp(0, 2), UTG_IM(c->cs_size[0] * c->cs_size[1]), UTG_T(UTG_HS0, 0));
}

static void utg_prologue(UTG_Ctx *c)
{
    /* ABI: every register starts at 0, predicates false, local memory 0 */
    for (uint32_t t = 0; t < c->nregt; t++) {
        if (t < 9u && (c->in_used & (1u << t))) {
            utg_put_s(c, "  MOV TEMP["); utg_put_u(c, t); utg_put_s(c, "], IN["); utg_put_u(c, t); utg_put_s(c, "]\n");
        } else {
            UTG_E1(c, "MOV", 0, utg_o_temp(t, UTG_NO_COMP), UTG_IM(0));
        }
    }
    for (uint32_t v = 0; v < c->local_vecs; v++)
        UTG_E1(c, "MOV", 0, utg_o_h(c, UTG_H_LOCAL + v, UTG_NO_COMP), UTG_IM(0));
    if (c->uses_pred)
        for (uint32_t i = 0; i < 4u; i++)
            UTG_E1(c, "MOV", 0, utg_o_h(c, UTG_H_PRED + i, UTG_NO_COMP), UTG_IM(0));
    if (c->machine) {
        UTG_E1(c, "MOV", 0, UTG_T(UTG_H_CTL, 0), UTG_IM(0));
        UTG_E1(c, "MOV", 0, UTG_T(UTG_H_CTL, 1), UTG_IM(0));
    }
    if (c->stage == UMCS_TGSI_COMPUTE && (c->dry || c->cs_in_used))
        utg_prologue_cs(c);
}

static void utg_epilogue(UTG_Ctx *c)
{
    if (c->stage == UMCS_TGSI_COMPUTE) return;
    if (c->stage == UMCS_TGSI_VERTEX) {
        utg_use_temp(c, UMCS_VS_OUT_POS >> 2);
        utg_put_s(c, "  MOV OUT[0], TEMP["); utg_put_u(c, UMCS_VS_OUT_POS >> 2); utg_put_s(c, "]\n");
        for (uint32_t i = 0; i < UMCS_MAX_VARYINGS; i++) {
            if (!(c->out_used & (1u << i))) continue;
            utg_use_temp(c, (UMCS_VS_OUT_VARY >> 2) + i);
            utg_put_s(c, "  MOV OUT["); utg_put_u(c, 1u + i);
            utg_put_s(c, "], TEMP["); utg_put_u(c, (UMCS_VS_OUT_VARY >> 2) + i); utg_put_s(c, "]\n");
        }
    } else {
        utg_use_temp(c, UMCS_FS_OUT_COLOR >> 2);
        utg_put_s(c, "  MOV OUT[0], TEMP["); utg_put_u(c, UMCS_FS_OUT_COLOR >> 2); utg_put_s(c, "]\n");
    }
}

/* One guarded UIF per basic block, in program order; `sel` holds the pc. */
static void utg_emit_blocks(UTG_Ctx *c, UTG_Opd sel)
{
    uint32_t b = 0;
    while (b < c->n && !c->err) {
        uint32_t e = b + 1u;
        while (e < c->n && !utg_is_leader(c->w, e)) e++;
        uint64_t last = utg_ld64(c->code + (size_t)(e - 1u) * 8u);
        int falls = !utg_is_uncond_term(umcs_op(last), umcs_pred(last));

        UTG_E2(c, "USEQ", 0, UTG_T(UTG_HS0, 0), sel, UTG_IM(b));
        UTG_X1(c, "UIF", UTG_T(UTG_HS0, 0));
        for (uint32_t pc = b; pc < e && !c->err; pc++) {
            /* fallthrough pc goes first so a taken branch overrides it */
            if (pc == e - 1u && falls) {
                utg_grp_close(c);
                utg_goto_blk(c, e);
            }
            utg_emit_insn(c, pc);
        }
        utg_grp_close(c);
        UTG_X0(c, "ENDIF");
        b = e;
    }
}

/* Shared words used by the lock-step machine: [shared_decl], [shared_decl + 4]. */
static void utg_sync_store(UTG_Ctx *c, UTG_Opd addr)
{
    UTG_Opd d = utg_o_str("MEMORY[0].x");
    UTG_Opd s[2] = { addr, UTG_IM(0xFFFFFFFFu) };
    utg_emit(c, "STORE", 0, &d, s, 2);
}

static void utg_emit_sync_body(UTG_Ctx *c)
{
    const uint32_t base = c->shared_decl;
    UTG_Opd mem = utg_o_str("MEMORY[0]");

    /* lane 0 arms word 0, everyone waits */
    UTG_E2(c, "USEQ", 0, UTG_T(UTG_H_SYNC, 0), utg_o_temp(0, 3), UTG_IM(0));
    UTG_E1(c, "MOV", 0, UTG_T(UTG_H_CTL, 2), UTG_IM(0));
    UTG_X1(c, "UIF", UTG_T(UTG_H_SYNC, 0));
    utg_sync_store(c, UTG_IM(base));
    UTG_X0(c, "ENDIF");
    UTG_X1(c, "MEMBAR", UTG_IM(UTG_MEMBAR_ALL));
    UTG_X0(c, "BARRIER");

    UTG_X0(c, "BGNLOOP");
    /* contribute this lane's pc to this iteration's word */
    UTG_E3(c, "UMAD", 0, UTG_T(UTG_H_SYNC, 1), UTG_T(UTG_H_CTL, 2), UTG_IM(4), UTG_IM(base));
    UTG_X1(c, "MEMBAR", UTG_IM(UTG_MEMBAR_ALL));
    {
        UTG_Opd d = UTG_T(UTG_H_SYNC, 2);
        UTG_Opd s[3] = { mem, UTG_T(UTG_H_SYNC, 1), UTG_T(UTG_H_CTL, 0) };
        utg_emit(c, "ATOMUMIN", 0, &d, s, 3);
    }
    UTG_X0(c, "BARRIER");
    UTG_E2(c, "LOAD", 0, UTG_T(UTG_HS1, 0), mem, UTG_T(UTG_H_SYNC, 1));     /* min pc (.x: see LDG) */
    UTG_E1(c, "MOV", 0, UTG_T(UTG_H_CTL, 3), UTG_T(UTG_HS1, 0));
    /* flip, then lane 0 re-arms the word the NEXT iteration will use */
    UTG_E2(c, "XOR", 0, UTG_T(UTG_H_CTL, 2), UTG_T(UTG_H_CTL, 2), UTG_IM(1));
    UTG_E3(c, "UMAD", 0, UTG_T(UTG_H_SYNC, 1), UTG_T(UTG_H_CTL, 2), UTG_IM(4), UTG_IM(base));
    UTG_X1(c, "UIF", UTG_T(UTG_H_SYNC, 0));
    utg_sync_store(c, UTG_T(UTG_H_SYNC, 1));
    UTG_X0(c, "ENDIF");
    UTG_X1(c, "MEMBAR", UTG_IM(UTG_MEMBAR_ALL));
    UTG_X0(c, "BARRIER");
    /* the group agrees on the minimum, so this exit is uniform */
    UTG_E2(c, "USEQ", 0, UTG_T(UTG_H_SYNC, 2), UTG_T(UTG_H_CTL, 3), UTG_IM(c->n));
    UTG_X1(c, "UIF", UTG_T(UTG_H_SYNC, 2));
    UTG_X0(c, "BRK");
    UTG_X0(c, "ENDIF");
    /* only the lanes sitting on the minimum pc run a block */
    UTG_E2(c, "USEQ", 0, UTG_T(UTG_H_SYNC, 2), UTG_T(UTG_H_CTL, 0), UTG_T(UTG_H_CTL, 3));
    UTG_X1(c, "UIF", UTG_T(UTG_H_SYNC, 2));
    /* guard on the agreed minimum, not the lane's own pc: a lane must not
     * run on into a later block within the same iteration */
    utg_emit_blocks(c, UTG_T(UTG_H_CTL, 3));
    UTG_X0(c, "ENDIF");
    UTG_X0(c, "ENDLOOP");
}

static void utg_emit_body(UTG_Ctx *c)
{
    utg_prologue(c);
    c->grp = 0;
    if (c->sync) {
        utg_emit_sync_body(c);
    } else if (!c->machine) {
        for (uint32_t pc = 0; pc < c->n && !c->err; pc++) utg_emit_insn(c, pc);
        utg_grp_close(c);
    } else {
        UTG_X0(c, "BGNLOOP");
        utg_emit_blocks(c, UTG_T(UTG_H_CTL, 0));
        UTG_E2(c, "USGE", 0, UTG_T(UTG_HS0, 0), UTG_T(UTG_H_CTL, 0), UTG_IM(c->n));
        UTG_X1(c, "UIF", UTG_T(UTG_HS0, 0));
        UTG_X0(c, "BRK");
        UTG_X0(c, "ENDIF");
        UTG_X0(c, "ENDLOOP");
    }
    utg_epilogue(c);
}

/* ---------------------------------------------------------------- */
/*  declarations                                                    */
/* ---------------------------------------------------------------- */
static void utg_emit_header(UTG_Ctx *c)
{
    const int vs = (c->stage == UMCS_TGSI_VERTEX);
    const int cs = (c->stage == UMCS_TGSI_COMPUTE);
    utg_put_s(c, cs ? "COMP\n" : vs ? "VERT\n" : "FRAG\n");
    if (cs) {
        utg_put_s(c, "PROPERTY CS_FIXED_BLOCK_WIDTH ");  utg_put_u(c, c->cs_size[0]);
        utg_put_s(c, "\nPROPERTY CS_FIXED_BLOCK_HEIGHT "); utg_put_u(c, c->cs_size[1]);
        utg_put_s(c, "\nPROPERTY CS_FIXED_BLOCK_DEPTH ");  utg_put_u(c, c->cs_size[2]);
        utg_put_ch(c, '\n');
        if (c->cs_in_used)
            utg_put_s(c, "DCL SV[0], THREAD_ID\nDCL SV[1], BLOCK_ID\nDCL SV[2], GRID_SIZE\n");
        for (uint32_t i = 0; i < UMCS_CS_MAX_STORAGE; i++)
            if (c->ssbo_used & (1u << i)) {
                utg_put_s(c, "DCL BUFFER["); utg_put_u(c, i); utg_put_s(c, "]\n");
            }
        if (c->shared_total) utg_put_s(c, "DCL MEMORY[0], SHARED\n");
    }
    if (!vs && !cs && (c->in_used & (1u << 8)))   /* ABI: window y down, centres at +0.5 */
        utg_put_s(c, "PROPERTY FS_COORD_ORIGIN UPPER_LEFT\nPROPERTY FS_COORD_PIXEL_CENTER HALF_INTEGER\n");

    for (uint32_t i = 0; i < 8u; i++) {
        if (!(c->in_used & (1u << i))) continue;
        utg_put_s(c, "DCL IN["); utg_put_u(c, i); utg_put_ch(c, ']');
        if (!vs) { utg_put_s(c, ", GENERIC["); utg_put_u(c, i); utg_put_s(c, "], PERSPECTIVE"); }
        utg_put_ch(c, '\n');
    }
    if (!vs && (c->in_used & (1u << 8)))
        utg_put_s(c, "DCL IN[8], POSITION\n");

    if (cs) {
        /* no stage inputs or outputs */
    } else if (vs) {
        utg_put_s(c, "DCL OUT[0], POSITION\n");
        for (uint32_t i = 0; i < UMCS_MAX_VARYINGS; i++)
            if (c->out_used & (1u << i)) {
                utg_put_s(c, "DCL OUT["); utg_put_u(c, 1u + i);
                utg_put_s(c, "], GENERIC["); utg_put_u(c, i); utg_put_s(c, "]\n");
            }
    } else {
        utg_put_s(c, "DCL OUT[0], COLOR\n");
    }

    for (uint32_t i = 0; i < UMCS_TGSI_MAX_SAMPLERS; i++)
        if (c->samp_used & (1u << i)) {
            utg_put_s(c, "DCL SAMP["); utg_put_u(c, i); utg_put_s(c, "]\n");
            utg_put_s(c, "DCL SVIEW["); utg_put_u(c, i);
            utg_put_s(c, "], 2D, FLOAT\n");
        }
    for (uint32_t i = 0; i < UMCS_TGSI_MAX_CBUFS; i++)
        if (c->cb_used & (1u << i)) {
            utg_put_s(c, "DCL CONST["); utg_put_u(c, i + UTG_CB_BASE); utg_put_s(c, "][0..");
            utg_put_u(c, (c->cb_dyn & (1u << i)) ? 4095u : c->cb_max[i] - 1u);
            utg_put_s(c, "]\n");
        }
    if (c->uses_addr) utg_put_s(c, "DCL ADDR[0]\n");

    {
        uint32_t total = c->hb + UTG_N_HELPER + c->local_vecs + (c->sync ? 1u : 0u);
        utg_put_s(c, "DCL TEMP[0.."); utg_put_u(c, total - 1u); utg_put_s(c, "]\n");
    }

    for (uint32_t i = 0; i < (c->w->imm_count + 3u) / 4u; i++) {
        utg_put_s(c, "IMM["); utg_put_u(c, i); utg_put_s(c, "] UINT32 {");
        for (uint32_t k = 0; k < 4u; k++) {
            uint32_t idx = i * 4u + k;
            if (k) utg_put_s(c, ", ");
            utg_put_u(c, idx < c->w->imm_count ? c->w->imm[idx] : 0u);
        }
        utg_put_s(c, "}\n");
    }
}

/* ---------------------------------------------------------------- */
/*  entry point                                                     */
/* ---------------------------------------------------------------- */
static UMCS_TgsiStatus utg_finish(UMCS_TgsiResult *r, UMCS_TgsiStatus s, uint32_t pc, size_t len)
{
    if (r) {
        r->status = s; r->instr_index = pc; r->length = len; r->samp_used = 0; r->cb_used = 0;
        r->ssbo_used = 0; r->shared_bytes = 0;
        r->local_size[0] = r->local_size[1] = r->local_size[2] = 0;
    }
    return s;
}

UTG_API UMCS_TgsiStatus umcs_to_tgsi(const void *module, size_t module_size,
                             UMCS_TgsiStage stage, UMCS_TgsiWork *work,
                             char *out, size_t out_cap, UMCS_TgsiResult *res)
{
    const uint8_t *m = (const uint8_t *)module;
    UTG_Ctx c;
    uint32_t i;

    if (!m || !work || !out || out_cap == 0 ||
        (stage != UMCS_TGSI_VERTEX && stage != UMCS_TGSI_FRAGMENT &&
         stage != UMCS_TGSI_COMPUTE))
        return utg_finish(res, UMCS_TGSI_ERR_ARG, 0, 0);
    out[0] = 0;
    if (module_size < sizeof(UMCS_ModuleHeader))
        return utg_finish(res, UMCS_TGSI_ERR_TRUNCATED, 0, 0);

    /* header, byte-wise (packed, possibly unaligned, little-endian) */
    if (utg_ld32(m + 0) != UMCS_MAGIC)
        return utg_finish(res, UMCS_TGSI_ERR_MAGIC, 0, 0);
    if (utg_ld16(m + 4) != UMCS_VERSION_MAJOR)
        return utg_finish(res, UMCS_TGSI_ERR_VERSION, 0, 0);
    {
        uint32_t count = utg_ld32(m + 8), caps = utg_ld32(m + 12);
        if (count > UMCS_MAX_INSTRS)
            return utg_finish(res, UMCS_TGSI_ERR_TOO_BIG, 0, 0);
        if (count == 0 ||
            module_size != sizeof(UMCS_ModuleHeader) + (size_t)count * 8u)
            return utg_finish(res, UMCS_TGSI_ERR_TRUNCATED, 0, 0);   /* ABI: exact size */
        if (caps)                                               /* ABI: capability_bits == 0 */
            return utg_finish(res, UMCS_TGSI_ERR_CAPS, 0, 0);

        c.code = m + sizeof(UMCS_ModuleHeader);
        c.n = count; c.caps = caps;
    }
    c.cs_size[0] = c.cs_size[1] = c.cs_size[2] = 1;
    c.shared_decl = c.shared_total = c.ssbo_used = 0;
    c.cs_in_used = c.uses_shared = c.has_bar = c.sync = 0;
    if (stage == UMCS_TGSI_COMPUTE) {                  /* UMCS 2.1 header */
        uint32_t rsv = utg_ld32(m + 16);
        c.cs_size[0] = UMCS_CS_LOCAL_X(rsv);
        c.cs_size[1] = UMCS_CS_LOCAL_Y(rsv);
        c.cs_size[2] = UMCS_CS_LOCAL_Z(rsv);
        c.shared_decl = UMCS_CS_SHARED(rsv);
        if (utg_ld16(m + 6) < UMCS_VERSION_MINOR_COMPUTE)
            return utg_finish(res, UMCS_TGSI_ERR_VERSION, 0, 0);
        if (!c.cs_size[0] || !c.cs_size[1] || !c.cs_size[2] ||
            c.cs_size[0] > 128u || c.cs_size[1] > 128u || c.cs_size[2] > 64u ||
            c.cs_size[0] * c.cs_size[1] * c.cs_size[2] > UMCS_CS_MAX_INVOCATIONS ||
            c.shared_decl > UMCS_CS_MAX_SHARED)
            return utg_finish(res, UMCS_TGSI_ERR_RESOURCE, 0, 0);
    }
    c.stage = stage; c.w = work;
    c.buf = out; c.cap = out_cap; c.len = 0; c.dry = 1; c.overflow = 0;
    c.err = UMCS_TGSI_OK; c.err_pc = 0; c.cur_pc = 0;
    c.machine = 0; c.hb = UTG_PLACEHOLDER_HB; c.grp = 0;
    c.nregt = 1; c.in_used = 0; c.out_used = 0; c.samp_used = 0;
    c.cb_used = 0; c.cb_dyn = 0; c.local_vecs = 0;
    c.uses_pred = 0; c.uses_addr = 0;
    for (i = 0; i < UMCS_TGSI_MAX_CBUFS; i++) c.cb_max[i] = 0;

    for (i = 0; i < UMCS_TGSI_MAX_IMM_VALUES; i++) work->imm[i] = 0;
    for (i = 0; i < UMCS_TGSI_HASH_SIZE; i++)      work->hash[i] = 0;
    for (i = 0; i < (uint32_t)sizeof work->leader; i++) work->leader[i] = 0;
    work->imm_count = 0;

    if (c.n == 0) return utg_finish(res, UMCS_TGSI_ERR_TRUNCATED, 0, 0);

    utg_scan(&c);
    if (c.err) return utg_finish(res, c.err, c.err_pc, 0);
    if (c.sync) {                       /* two spare shared words */
        if (c.shared_decl + 8u > UMCS_CS_MAX_SHARED)
            return utg_finish(res, UMCS_TGSI_ERR_RESOURCE, 0, 0);
    }

    (void)utg_imm_idx(&c, 0);               /* IMM value 0 always at index 0 */

    /* pass 1: discover immediates, temps, I/O, resources */
    utg_emit_body(&c);
    if (c.err) return utg_finish(res, c.err, c.err_pc, 0);

    if (stage == UMCS_TGSI_COMPUTE) {
        if (c.cs_in_used) utg_use_temp(&c, 4u);       /* r0..r19 live in TEMP[0..4] */
        c.shared_total = (c.uses_shared || c.sync) ? c.shared_decl + (c.sync ? 8u : 0u) : 0u;
    }

    /* pass 2: real output */
    c.hb = c.nregt;
    c.dry = 0; c.len = 0; c.grp = 0;
    utg_emit_header(&c);
    utg_emit_body(&c);
    utg_put_s(&c, "  END\n");
    if (c.err) { out[0] = 0; return utg_finish(res, c.err, c.err_pc, 0); }
    if (c.overflow) { out[0] = 0; return utg_finish(res, UMCS_TGSI_ERR_OVERFLOW, 0, 0); }
    out[c.len] = 0;
    {
        UMCS_TgsiStatus ok = utg_finish(res, UMCS_TGSI_OK, 0, c.len);
        if (res) {
            res->samp_used = c.samp_used; res->cb_used = c.cb_used;
            res->ssbo_used = c.ssbo_used; res->shared_bytes = c.shared_total;
            res->local_size[0] = c.cs_size[0]; res->local_size[1] = c.cs_size[1];
            res->local_size[2] = c.cs_size[2];
        }
        return ok;
    }
}

UTG_API const char *umcs_tgsi_status_str(UMCS_TgsiStatus s)
{
    switch (s) {
    case UMCS_TGSI_OK:              return "ok";
    case UMCS_TGSI_ERR_ARG:         return "bad argument";
    case UMCS_TGSI_ERR_TRUNCATED:   return "module truncated";
    case UMCS_TGSI_ERR_MAGIC:       return "bad magic";
    case UMCS_TGSI_ERR_VERSION:     return "unsupported UMCS version";
    case UMCS_TGSI_ERR_TOO_BIG:     return "too many instructions";
    case UMCS_TGSI_ERR_CAPS:        return "module needs unsupported capability";
    case UMCS_TGSI_ERR_BAD_OPCODE:  return "unknown opcode";
    case UMCS_TGSI_ERR_BAD_FORMAT:  return "format tag does not match opcode";
    case UMCS_TGSI_ERR_BAD_TARGET:  return "branch target out of range";
    case UMCS_TGSI_ERR_UNSUPPORTED: return "no TGSI mapping for this instruction";
    case UMCS_TGSI_ERR_UNALIGNED:   return "misaligned operand";
    case UMCS_TGSI_ERR_RANGE:       return "address out of range";
    case UMCS_TGSI_ERR_RESOURCE:    return "resource limit exceeded";
    case UMCS_TGSI_ERR_OVERFLOW:    return "output buffer too small";
    }
    return "?";
}

/* keep the includer's namespace clean */
#undef UTG_E1
#undef UTG_E2
#undef UTG_E3
#undef UTG_X0
#undef UTG_X1
#undef UTG_T
#undef UTG_IM
#undef UTG_RS
#undef UTG_RD
#undef UTG_SF
#undef UTG_NO_COMP
#undef UTG_HS0
#undef UTG_HS1
#undef UTG_H_PRED
#undef UTG_H_CTL
#undef UTG_H_STK
#undef UTG_H_SYNC
#undef UTG_H_LOCAL
#undef UTG_N_HELPER
#undef UTG_MEMBAR_ALL
#undef UTG_CB_BASE
#undef UTG_PLACEHOLDER_HB
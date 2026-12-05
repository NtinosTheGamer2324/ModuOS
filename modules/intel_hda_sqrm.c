/*
 * Intel High Definition Audio (HDA) PCM output driver.
 *
 * Registers one card with the sound core (audio_register_pcm). Fixed format:
 * 48 kHz, stereo, S16_LE (same as the AC'97 driver, so the same userland
 * works against either).
 *
 * Structure mirrors ac97.c:
 *   - 32-entry BDL used as a circular ring, 2 KiB per segment.
 *   - The stream free-runs while open. HDA wraps from the last BDL entry
 *     back to entry 0 by itself (no LVI games needed, unlike AC'97).
 *   - Every retired segment is zeroed, so an underrun plays silence.
 *   - Retirement runs from the IRQ and from the write path.
 *
 * What HDA adds over AC'97:
 *   - Registers are MMIO (BAR0), not port I/O.
 *   - The codec is reached through CORB/RIRB command/response rings.
 *   - The codec is a graph of widgets. We walk it, find output pins, find a
 *     path pin -> (mixers/selectors) -> DAC, then unmute/power/route it.
 *   - Current position comes from the stream's LPIB register (bytes)
 *     instead of CIV.
 */

#include "moduos/kernel/sqrm.h"

#ifndef COM1_PORT
#define COM1_PORT 0x3F8
#endif

SQRM_DEFINE_MODULE(SQRM_TYPE_AUDIO, "hda");

/* ------------------------------------------------------------------ */
/* Controller registers                                                */
/* ------------------------------------------------------------------ */
#define R_GCAP        0x00   /* 16 */
#define R_GCTL        0x08   /* 32 */
#define R_STATESTS    0x0E   /* 16 */
#define R_INTCTL      0x20   /* 32 */
#define R_INTSTS      0x24   /* 32 */
#define R_CORBLBASE   0x40
#define R_CORBUBASE   0x44
#define R_CORBWP      0x48   /* 16 */
#define R_CORBRP      0x4A   /* 16 */
#define R_CORBCTL     0x4C   /* 8  */
#define R_CORBSIZE    0x4E   /* 8  */
#define R_RIRBLBASE   0x50
#define R_RIRBUBASE   0x54
#define R_RIRBWP      0x58   /* 16 */
#define R_RINTCNT     0x5A   /* 16 */
#define R_RIRBCTL     0x5C   /* 8  */
#define R_RIRBSTS     0x5D   /* 8, write-1-to-clear */
#define R_RIRBSIZE    0x5E   /* 8  */

#define GCTL_CRST     (1u << 0)
#define INTCTL_GIE    (1u << 31)

#define CORBCTL_RUN   (1u << 1)
#define RIRBCTL_RINTCTL (1u << 0)
#define RIRBCTL_DMAEN (1u << 1)
#define RIRBSTS_CLEAR 0x05u  /* response interrupt + overrun */
#define RP_RESET      (1u << 15)

/* Stream descriptor registers (offsets from the descriptor base) */
#define SD_CTL        0x00   /* byte 0: control, byte 2: stream tag << 4 */
#define SD_TAG        0x02
#define SD_STS        0x03   /* 8, write-1-to-clear */
#define SD_LPIB       0x04   /* 32 */
#define SD_CBL        0x08   /* 32 */
#define SD_LVI        0x0C   /* 16 */
#define SD_FMT        0x12   /* 16 */
#define SD_BDPL       0x18
#define SD_BDPU       0x1C

#define SDCTL_SRST    (1u << 0)
#define SDCTL_RUN     (1u << 1)
#define SDCTL_IOCE    (1u << 2)
#define SDCTL_FEIE    (1u << 3)
#define SDCTL_DEIE    (1u << 4)

#define SDSTS_BCIS    (1u << 2)
#define SDSTS_FIFOE   (1u << 3)
#define SDSTS_DESE    (1u << 4)
#define SDSTS_IRQ     (SDSTS_BCIS | SDSTS_FIFOE | SDSTS_DESE)

#define BD_IOC        1u

/* 48 kHz base, x1 mult, /1 div, 16-bit, 2 channels */
#define HDA_FMT_48K_S16_STEREO 0x0011u
#define HDA_STREAM_TAG         1u

/* ------------------------------------------------------------------ */
/* Codec verbs                                                         */
/* ------------------------------------------------------------------ */
#define V12(v, p)  ((((uint32_t)(v)) << 8) | ((uint32_t)(p) & 0xFFu))
#define V4(v, p)   ((((uint32_t)(v)) << 16) | ((uint32_t)(p) & 0xFFFFu))

#define VERB_GET_PARAM      0xF00
#define VERB_GET_CONN_LIST  0xF02
#define VERB_SET_CONN_SEL   0x701
#define VERB_SET_POWER      0x705
#define VERB_SET_STREAM_ID  0x706
#define VERB_SET_PIN_CTL    0x707
#define VERB_SET_EAPD       0x70C
#define VERB_GET_PIN_CFG    0xF1C
#define VERB_SET_FORMAT     0x2     /* 4-bit verb, 16-bit payload */
#define VERB_SET_AMP        0x3     /* 4-bit verb, 16-bit payload */

#define PAR_VENDOR      0x00
#define PAR_SUBNODES    0x04
#define PAR_FG_TYPE     0x05
#define PAR_WIDGET_CAPS 0x09
#define PAR_PCM_RATES   0x0A
#define PAR_PIN_CAPS    0x0C
#define PAR_AMP_IN_CAPS 0x0D
#define PAR_CONN_LEN    0x0E
#define PAR_AMP_OUT_CAPS 0x12

#define WID_OUTPUT  0
#define WID_MIXER   2
#define WID_SELECT  3
#define WID_PIN     4

#define HDA_MAX_CONN 32
#define HDA_MAX_PATH 8
#define HDA_MAX_PINS 8
#define HDA_MAX_DACS 8

/* ------------------------------------------------------------------ */
/* Ring geometry                                                       */
/* ------------------------------------------------------------------ */
#define HDA_BDL_ENTRIES  32u
#define HDA_SEG_BYTES    2048u
#define HDA_RING_BYTES   (HDA_BDL_ENTRIES * HDA_SEG_BYTES)
#define HDA_RESYNC_AHEAD 2u

#define HDA_RIRB_OFF     1024u   /* CORB: 256*4 bytes, RIRB follows */
#define HDA_CMD_BYTES    (1024u + 2048u)

typedef struct __attribute__((packed)) {
    uint64_t addr;
    uint32_t length;    /* bytes */
    uint32_t flags;     /* bit0 = IOC */
} hda_bd_t;

typedef struct {
    uint8_t nid;
    uint8_t conn;       /* index into this widget's connection list */
} hda_hop_t;

typedef struct {
    const sqrm_kernel_api_t *api;
    volatile uint8_t *mmio;
    uint8_t  irq;
    uint8_t  iss, oss;
    int      ok64;
    uint32_t sd;                    /* output stream descriptor offset */

    /* codec */
    uint8_t  cad;
    uint8_t  afg;
    int      wstart, wcount;
    uint32_t wcap[256];
    uint8_t  dac;
    uint32_t cmd_err;

    /* command rings */
    dma_buffer_t cmd_dma;
    volatile uint32_t *corb;
    volatile uint32_t *rirb;
    uint16_t corb_n, rirb_n;
    uint16_t corb_wp, rirb_rp;

    /* stream */
    dma_buffer_t bdl_dma;
    dma_buffer_t pcm_dma;
    hda_bd_t *bdl;
    uint8_t *pcm;

    volatile uint8_t seg_full[HDA_BDL_ENTRIES];
    volatile uint32_t queued;
    volatile uint32_t lock;
    volatile int running;
    uint8_t done_idx;
    uint8_t fill_idx;
    uint32_t fill_off;
} hda_state_t;

static hda_state_t g;

/* ------------------------------------------------------------------ */
/* Helpers                                                             */
/* ------------------------------------------------------------------ */
static void hda_log(const char *s) {
    g.api->com_write_string(COM1_PORT, s);
}

static void hda_log_hex(const char *label, uint32_t v) {
    char buf[64];
    size_t n = 0;
    while (label[n] && n < 40) { buf[n] = label[n]; n++; }
    buf[n++] = '0'; buf[n++] = 'x';
    for (int i = 7; i >= 0; i--) buf[n++] = "0123456789abcdef"[(v >> (i * 4)) & 0xF];
    buf[n++] = '\n';
    buf[n] = 0;
    hda_log(buf);
}

static void hda_zero(void *dst, size_t n) {
    volatile uint8_t *d = (volatile uint8_t *)dst;
    for (size_t i = 0; i < n; i++) d[i] = 0;
}

static void hda_copy(void *dst, const void *src, size_t n) {
    uint8_t *d = (uint8_t *)dst;
    const uint8_t *s = (const uint8_t *)src;
    for (size_t i = 0; i < n; i++) d[i] = s[i];
}

static inline uint8_t  rd8 (uint32_t o) { return *(volatile uint8_t  *)(g.mmio + o); }
static inline uint16_t rd16(uint32_t o) { return *(volatile uint16_t *)(g.mmio + o); }
static inline uint32_t rd32(uint32_t o) { return *(volatile uint32_t *)(g.mmio + o); }
static inline void wr8 (uint32_t o, uint8_t  v) { *(volatile uint8_t  *)(g.mmio + o) = v; }
static inline void wr16(uint32_t o, uint16_t v) { *(volatile uint16_t *)(g.mmio + o) = v; }
static inline void wr32(uint32_t o, uint32_t v) { *(volatile uint32_t *)(g.mmio + o) = v; }

/* Spin until (reg & mask) == want. width is 1, 2 or 4 bytes. */
static int hda_wait(uint32_t off, int width, uint32_t mask, uint32_t want) {
    for (int i = 0; i < 200000; i++) {
        uint32_t v = (width == 1) ? rd8(off) : (width == 2) ? rd16(off) : rd32(off);
        if ((v & mask) == want) return 1;
    }
    return 0;
}

static uint8_t *hda_seg(uint32_t idx) {
    return g.pcm + (size_t)idx * HDA_SEG_BYTES;
}

static void hda_lock(void) {
    while (__sync_lock_test_and_set(&g.lock, 1)) { }
}

static void hda_unlock(void) {
    __sync_lock_release(&g.lock);
}

static int hda_phys_ok(uint64_t phys, size_t n) {
    return g.ok64 || (phys + n <= 0x100000000ull);
}

static void hda_state_reset(void) {
    const sqrm_kernel_api_t *api = g.api;
    hda_zero(&g, sizeof(g));
    g.api = api;
}

/* ------------------------------------------------------------------ */
/* CORB / RIRB                                                         */
/* ------------------------------------------------------------------ */
static uint16_t hda_pick_ring_size(uint32_t size_reg) {
    uint8_t cap = (uint8_t)((rd8(size_reg) >> 4) & 0xF);
    if (cap & 4) { wr8(size_reg, 2); return 256; }
    if (cap & 2) { wr8(size_reg, 1); return 16; }
    wr8(size_reg, 0);
    return 2;
}

static int hda_cmd_rings_init(void) {
    const sqrm_kernel_api_t *api = g.api;

    wr8(R_CORBCTL, 0);
    wr8(R_RIRBCTL, 0);
    hda_wait(R_CORBCTL, 1, CORBCTL_RUN, 0);

    g.corb_n = hda_pick_ring_size(R_CORBSIZE);
    g.rirb_n = hda_pick_ring_size(R_RIRBSIZE);

    if (api->dma_alloc(&g.cmd_dma, HDA_CMD_BYTES, 128) != 0) return -1;
    if (!hda_phys_ok(g.cmd_dma.phys, HDA_CMD_BYTES)) {
        hda_log("[hda] command rings above 4 GiB on a 32-bit controller\n");
        api->dma_free(&g.cmd_dma);
        return -1;
    }
    hda_zero(g.cmd_dma.virt, HDA_CMD_BYTES);
    g.corb = (volatile uint32_t *)g.cmd_dma.virt;
    g.rirb = (volatile uint32_t *)((uint8_t *)g.cmd_dma.virt + HDA_RIRB_OFF);

    uint64_t corb_phys = g.cmd_dma.phys;
    uint64_t rirb_phys = g.cmd_dma.phys + HDA_RIRB_OFF;
    wr32(R_CORBLBASE, (uint32_t)corb_phys);
    wr32(R_CORBUBASE, (uint32_t)(corb_phys >> 32));
    wr32(R_RIRBLBASE, (uint32_t)rirb_phys);
    wr32(R_RIRBUBASE, (uint32_t)(rirb_phys >> 32));

    /* CORB read pointer reset handshake (best effort: some emulators do not
     * reflect the bit, so timeouts here are not fatal). */
    wr16(R_CORBRP, RP_RESET);
    hda_wait(R_CORBRP, 2, RP_RESET, RP_RESET);
    wr16(R_CORBRP, 0);
    hda_wait(R_CORBRP, 2, RP_RESET, 0);
    wr16(R_CORBWP, 0);
    g.corb_wp = 0;

    wr16(R_RIRBWP, RP_RESET);
    g.rirb_rp = 0;
    wr16(R_RINTCNT, 1);
    wr8(R_RIRBSTS, RIRBSTS_CLEAR);

    /* Responses are polled. RINTCTL must still be set so the controller
     * raises RIRBSTS: QEMU stops fetching verbs after RINTCNT responses
     * until that status bit is acked. No CPU interrupt results, because
     * INTCTL.CIE stays clear. */
    wr8(R_RIRBCTL, RIRBCTL_DMAEN | RIRBCTL_RINTCTL);
    wr8(R_CORBCTL, CORBCTL_RUN);
    return 0;
}

/* Sends one verb to the current codec and returns its response (0 on timeout). */
static uint32_t hda_cmd(uint8_t nid, uint32_t verb20) {
    const sqrm_kernel_api_t *api = g.api;
    uint32_t cmd = ((uint32_t)g.cad << 28) | ((uint32_t)nid << 20) | (verb20 & 0xFFFFFu);

    g.corb_wp = (uint16_t)((g.corb_wp + 1u) % g.corb_n);
    g.corb[g.corb_wp] = cmd;
    __sync_synchronize();
    wr16(R_CORBWP, g.corb_wp);

    for (int i = 0; i < 300; i++) {
        while ((uint16_t)(rd16(R_RIRBWP) & 0xFFu) != g.rirb_rp) {
            g.rirb_rp = (uint16_t)((g.rirb_rp + 1u) % g.rirb_n);
            __sync_synchronize();
            uint32_t resp = g.rirb[g.rirb_rp * 2u];
            uint32_t ex   = g.rirb[g.rirb_rp * 2u + 1u];
            wr8(R_RIRBSTS, RIRBSTS_CLEAR);
            if (ex & (1u << 4)) continue;   /* unsolicited response, skip */
            return resp;
        }
        if (i > 50) api->sleep_ms(1);
    }
    g.rirb_rp = (uint16_t)(rd16(R_RIRBWP) & 0xFFu);   /* resync after a lost reply */
    wr8(R_RIRBSTS, RIRBSTS_CLEAR);
    g.cmd_err++;
    hda_log_hex("[hda] verb timeout, cmd=", cmd);
    return 0;
}

static uint32_t hda_param(uint8_t nid, uint32_t id) {
    return hda_cmd(nid, V12(VERB_GET_PARAM, id));
}

/* ------------------------------------------------------------------ */
/* Widget graph                                                        */
/* ------------------------------------------------------------------ */
static int hda_in_afg(uint32_t nid) {
    return nid < 256 && (int)nid >= g.wstart && (int)nid < g.wstart + g.wcount;
}

static int hda_wtype(uint32_t nid) {
    return (int)((g.wcap[nid] >> 20) & 0xF);
}

/* Reads a widget's connection list, expanding ranges. Indices into the
 * returned array are the values used for connection select / input amp. */
static int hda_conns(uint8_t nid, uint16_t *out, int max) {
    uint32_t lenp = hda_param(nid, PAR_CONN_LEN);
    int n = (int)(lenp & 0x7F);
    int longf = (int)((lenp >> 7) & 1);
    int per = longf ? 2 : 4;
    int cnt = 0;
    uint16_t prev = 0;

    for (int i = 0; i < n; i += per) {
        uint32_t r = hda_cmd(nid, V12(VERB_GET_CONN_LIST, i));
        for (int j = 0; j < per && i + j < n; j++) {
            uint16_t e = longf ? (uint16_t)((r >> (16 * j)) & 0xFFFF)
                               : (uint16_t)((r >> (8 * j)) & 0xFF);
            int range = longf ? (e & 0x8000) : (e & 0x80);
            uint16_t id = longf ? (uint16_t)(e & 0x7FFF) : (uint16_t)(e & 0x7F);
            if (range && cnt > 0) {
                for (uint16_t k = (uint16_t)(prev + 1); k <= id && cnt < max; k++)
                    out[cnt++] = k;
            } else if (cnt < max) {
                out[cnt++] = id;
            }
            prev = id;
        }
    }
    return cnt;
}

/* Depth-limited search from an output pin down to a DAC. Fills path[0..n]
 * (pin first, DAC last) and returns the path length, or -1. */
static int hda_find(uint8_t nid, int target, int depth, hda_hop_t *path, int n) {
    uint32_t caps = g.wcap[nid];
    int type = hda_wtype(nid);

    path[n].nid = nid;
    path[n].conn = 0;

    if (type == WID_OUTPUT) {
        if (caps & (1u << 9)) return -1;                   /* digital converter */
        if (target >= 0 && nid != (uint8_t)target) return -1;
        return n + 1;
    }
    if (depth <= 0 || n + 1 >= HDA_MAX_PATH) return -1;
    if (type != WID_MIXER && type != WID_SELECT && type != WID_PIN) return -1;
    if (!(caps & (1u << 8))) return -1;                    /* no connection list */

    uint16_t c[HDA_MAX_CONN];
    int cnt = hda_conns(nid, c, HDA_MAX_CONN);
    for (int i = 0; i < cnt; i++) {
        if (!hda_in_afg(c[i])) continue;
        if (hda_wtype(c[i]) == WID_PIN) continue;
        path[n].conn = (uint8_t)i;
        int r = hda_find((uint8_t)c[i], target, depth - 1, path, n + 1);
        if (r > 0) return r;
    }
    return -1;
}

/* 0 dB step from the amp caps (widget's own if it overrides, else the AFG's). */
static uint32_t hda_amp_gain(uint8_t nid, int out) {
    uint32_t id = out ? PAR_AMP_OUT_CAPS : PAR_AMP_IN_CAPS;
    uint32_t ac = (g.wcap[nid] & (1u << 3)) ? hda_param(nid, id) : hda_param(g.afg, id);
    return ac & 0x7Fu;
}

static void hda_amp_out_on(uint8_t nid) {
    hda_cmd(nid, V4(VERB_SET_AMP, 0xB000u | hda_amp_gain(nid, 1)));
}

static void hda_amp_in_on(uint8_t nid, uint32_t idx) {
    hda_cmd(nid, V4(VERB_SET_AMP, 0x7000u | ((idx & 0xFu) << 8) | hda_amp_gain(nid, 0)));
}

static void hda_apply_path(const hda_hop_t *p, int len, int pin_dev) {
    for (int i = 0; i < len; i++) {
        uint8_t nid = p[i].nid;
        uint32_t caps = g.wcap[nid];
        int type = hda_wtype(nid);

        if (caps & (1u << 10)) hda_cmd(nid, V12(VERB_SET_POWER, 0));   /* D0 */
        if (caps & (1u << 2))  hda_amp_out_on(nid);

        if (i < len - 1) {
            if (type != WID_PIN && (caps & (1u << 1))) hda_amp_in_on(nid, p[i].conn);
            if (type == WID_SELECT || type == WID_PIN)
                hda_cmd(nid, V12(VERB_SET_CONN_SEL, p[i].conn));
        }

        if (type == WID_PIN) {
            uint32_t ctl = 0x40u;                  /* OUT_EN */
            if (pin_dev == 2) ctl |= 0x80u;        /* HP_EN for headphone jacks */
            hda_cmd(nid, V12(VERB_SET_PIN_CTL, ctl));
            if (hda_param(nid, PAR_PIN_CAPS) & (1u << 16))
                hda_cmd(nid, V12(VERB_SET_EAPD, 0x02));
        }
    }
}

/* ------------------------------------------------------------------ */
/* Codec bring-up                                                      */
/* ------------------------------------------------------------------ */
static int hda_codec_setup(void) {
    const sqrm_kernel_api_t *api = g.api;

    if (hda_param(0, PAR_VENDOR) == 0) return -1;

    /* Find the audio function group. */
    uint32_t r = hda_param(0, PAR_SUBNODES);
    int fg_start = (int)((r >> 16) & 0xFF), fg_n = (int)(r & 0xFF);
    int afg = -1;
    for (int i = 0; i < fg_n; i++) {
        if ((hda_param((uint8_t)(fg_start + i), PAR_FG_TYPE) & 0xFF) == 1) {
            afg = fg_start + i;
            break;
        }
    }
    if (afg < 0) { hda_log("[hda] no audio function group\n"); return -1; }
    g.afg = (uint8_t)afg;

    hda_cmd(g.afg, V12(VERB_SET_POWER, 0));
    api->sleep_ms(10);

    r = hda_param(g.afg, PAR_SUBNODES);
    g.wstart = (int)((r >> 16) & 0xFF);
    g.wcount = (int)(r & 0xFF);
    if (g.wstart + g.wcount > 256) g.wcount = 256 - g.wstart;
    if (g.wcount <= 0) return -1;

    for (int i = 0; i < g.wcount; i++) {
        uint8_t nid = (uint8_t)(g.wstart + i);
        g.wcap[nid] = hda_param(nid, PAR_WIDGET_CAPS);
        if (g.wcap[nid] & (1u << 10)) hda_cmd(nid, V12(VERB_SET_POWER, 0));
    }

    /* Collect usable output pins (line out / speaker / headphone). */
    uint8_t pins[HDA_MAX_PINS];
    uint8_t pin_dev[HDA_MAX_PINS];
    int npins = 0;
    uint8_t dacs[HDA_MAX_DACS];
    int ndacs = 0;

    for (int i = 0; i < g.wcount; i++) {
        uint8_t nid = (uint8_t)(g.wstart + i);
        int type = hda_wtype(nid);

        if (type == WID_OUTPUT && !(g.wcap[nid] & (1u << 9)) && ndacs < HDA_MAX_DACS)
            dacs[ndacs++] = nid;

        if (type == WID_PIN && npins < HDA_MAX_PINS) {
            if (!(hda_param(nid, PAR_PIN_CAPS) & (1u << 4))) continue;   /* not output capable */
            uint32_t cfg = hda_cmd(nid, V12(VERB_GET_PIN_CFG, 0));
            if (((cfg >> 30) & 3u) == 1u) continue;                      /* no physical connection */
            int dev = (int)((cfg >> 20) & 0xF);
            if (dev > 2) continue;                                       /* 0=line out 1=speaker 2=HP */
            pins[npins] = nid;
            pin_dev[npins] = (uint8_t)dev;
            npins++;
        }
    }
    if (npins == 0 || ndacs == 0) {
        hda_log("[hda] no usable output pins/DACs\n");
        return -1;
    }

    /* Pick the DAC that can serve the most pins, so speaker + headphone
     * jacks share one stream when the codec allows it. */
    hda_hop_t path[HDA_MAX_PATH];
    int best = -1, best_cnt = 0;
    for (int d = 0; d < ndacs; d++) {
        int cnt = 0;
        for (int p = 0; p < npins; p++)
            if (hda_find(pins[p], dacs[d], 6, path, 0) > 0) cnt++;
        if (cnt > best_cnt) { best_cnt = cnt; best = d; }
    }
    if (best < 0) { hda_log("[hda] no pin->DAC path\n"); return -1; }
    g.dac = dacs[best];

    for (int p = 0; p < npins; p++) {
        int len = hda_find(pins[p], g.dac, 6, path, 0);
        if (len > 0) hda_apply_path(path, len, pin_dev[p]);
    }

    /* Check the DAC can do 48 kHz / 16-bit; warn only, hardware often lies. */
    uint32_t rates = (g.wcap[g.dac] & (1u << 4)) ? hda_param(g.dac, PAR_PCM_RATES)
                                                 : hda_param(g.afg, PAR_PCM_RATES);
    if (!(rates & (1u << 6)) || !(rates & (1u << 17)))
        hda_log_hex("[hda] DAC may not support 48k/S16, caps=", rates);

    /* Bind the converter to our stream tag and format. */
    hda_cmd(g.dac, V12(VERB_SET_STREAM_ID, (HDA_STREAM_TAG << 4) | 0u));
    hda_cmd(g.dac, V4(VERB_SET_FORMAT, HDA_FMT_48K_S16_STEREO));
    return 0;
}

static int hda_codec_probe(void) {
    uint16_t sts = rd16(R_STATESTS);
    for (uint8_t cad = 0; cad < 15; cad++) {
        if (!(sts & (1u << cad))) continue;
        g.cad = cad;
        if (hda_codec_setup() == 0) return 0;
    }
    return -1;
}

/* ------------------------------------------------------------------ */
/* Controller bring-up                                                 */
/* ------------------------------------------------------------------ */
static int hda_ctrl_reset(void) {
    const sqrm_kernel_api_t *api = g.api;

    wr32(R_GCTL, rd32(R_GCTL) & ~GCTL_CRST);
    if (!hda_wait(R_GCTL, 4, GCTL_CRST, 0)) return -1;
    api->sleep_ms(2);

    wr32(R_GCTL, rd32(R_GCTL) | GCTL_CRST);
    if (!hda_wait(R_GCTL, 4, GCTL_CRST, GCTL_CRST)) return -1;

    /* Codecs need >= 521 us after CRST to announce themselves. */
    for (int i = 0; i < 50; i++) {
        api->sleep_ms(2);
        if (rd16(R_STATESTS) & 0x7FFF) return 0;
    }
    return -1;
}

static int hda_bring_up(pci_device_t *dev) {
    const sqrm_kernel_api_t *api = g.api;

    api->pci_enable_memory_space(dev);
    api->pci_enable_bus_mastering(dev);

    if (dev->bar_type[0] == PCI_BAR_IO) {
        hda_log("[hda] BAR0 is not a memory BAR\n");
        return -1;
    }
    uint64_t phys = (uint64_t)(dev->bar[0] & ~0xFu);
    if ((dev->bar[0] & 0x6u) == 0x4u) phys |= (uint64_t)dev->bar[1] << 32;   /* 64-bit BAR */
    if (!phys) return -1;

    g.irq = dev->interrupt_line;
    if (g.irq == 0 || g.irq == 0xFF) {
        hda_log("[hda] no IRQ routed to the controller\n");
        return -1;
    }

    g.mmio = (volatile uint8_t *)api->ioremap(phys, 0x4000);
    if (!g.mmio) { hda_log("[hda] ioremap failed\n"); return -1; }

    uint16_t gcap = rd16(R_GCAP);
    g.iss = (uint8_t)((gcap >> 8) & 0xF);
    g.oss = (uint8_t)((gcap >> 12) & 0xF);
    g.ok64 = gcap & 1;
    if (g.oss == 0) { hda_log("[hda] controller has no output streams\n"); return -1; }
    g.sd = 0x80u + 0x20u * g.iss;          /* first output stream descriptor */

    if (hda_ctrl_reset() != 0) { hda_log("[hda] controller reset / no codec\n"); return -1; }
    if (hda_cmd_rings_init() != 0) return -1;

    if (hda_codec_probe() != 0) {
        hda_log("[hda] codec setup failed\n");
        api->dma_free(&g.cmd_dma);
        return -1;
    }
    return 0;
}

static int hda_pci_probe(void) {
    const sqrm_kernel_api_t *api = g.api;
    int found = 0;

    for (int i = 0; i < api->pci_get_device_count(); i++) {
        pci_device_t *d = api->pci_get_device(i);
        if (!d || d->class_code != 0x04 || d->subclass != 0x03) continue;
        found = 1;
        hda_state_reset();
        if (hda_bring_up(d) == 0) return 0;
    }
    if (!found) hda_log("[hda] no HD audio controller found\n");
    return -1;
}

/* ------------------------------------------------------------------ */
/* Output stream                                                       */
/* ------------------------------------------------------------------ */
static uint8_t hda_cur_seg(void) {
    uint32_t lpib = rd32(g.sd + SD_LPIB);
    return (uint8_t)((lpib / HDA_SEG_BYTES) & (HDA_BDL_ENTRIES - 1u));
}

static void hda_stream_reset(void) {
    wr8(g.sd + SD_CTL, 0);
    hda_wait(g.sd + SD_CTL, 1, SDCTL_RUN, 0);
    wr8(g.sd + SD_CTL, SDCTL_SRST);
    hda_wait(g.sd + SD_CTL, 1, SDCTL_SRST, SDCTL_SRST);
    wr8(g.sd + SD_CTL, 0);
    hda_wait(g.sd + SD_CTL, 1, SDCTL_SRST, 0);
    wr8(g.sd + SD_STS, SDSTS_IRQ);
}

/* Caller holds the lock and the stream is running. */
static void hda_reap(void) {
    uint8_t cur = hda_cur_seg();

    while (g.done_idx != cur) {
        /* The hardware has played past a segment the writer only part-filled
         * (underrun or end of stream). It is never committed, so it would not
         * be zeroed and would replay every ring turn. Retire it now. */
        if (g.done_idx == g.fill_idx && g.fill_off > 0 && !g.seg_full[g.done_idx]) {
            hda_zero(hda_seg(g.done_idx), HDA_SEG_BYTES);
            g.fill_off = 0;
        }
        if (g.seg_full[g.done_idx]) {
            hda_zero(hda_seg(g.done_idx), HDA_SEG_BYTES);
            g.seg_full[g.done_idx] = 0;
            g.queued--;
        }
        g.done_idx = (uint8_t)((g.done_idx + 1u) & (HDA_BDL_ENTRIES - 1u));
    }
}

static void hda_reap_locked(void) {
    hda_lock();
    if (g.running) hda_reap();
    hda_unlock();
}

static int hda_irq_shared(void) {
    uint32_t is = rd32(R_INTSTS);
    if (!(is & (1u << g.iss))) return -1;          /* not our stream */

    /* Ack unconditionally: the line is level-triggered, so skipping the ack
     * while the writer holds the lock would re-enter this handler forever. */
    uint8_t sts = rd8(g.sd + SD_STS);
    wr8(g.sd + SD_STS, (uint8_t)(sts & SDSTS_IRQ));

    if (__sync_lock_test_and_set(&g.lock, 1)) return 0;
    if (g.running) hda_reap();
    hda_unlock();
    return 0;
}

static void hda_irq_handler(void) {
    (void)hda_irq_shared();
}

/* Called with segment 0 committed and the ring otherwise silent. */
static void hda_stream_start(void) {
    g.done_idx = 0;
    hda_stream_reset();

    wr8(g.sd + SD_TAG, (uint8_t)(HDA_STREAM_TAG << 4));
    wr32(g.sd + SD_BDPL, (uint32_t)g.bdl_dma.phys);
    wr32(g.sd + SD_BDPU, (uint32_t)(g.bdl_dma.phys >> 32));
    wr32(g.sd + SD_CBL, HDA_RING_BYTES);
    wr16(g.sd + SD_LVI, (uint16_t)(HDA_BDL_ENTRIES - 1u));
    wr16(g.sd + SD_FMT, HDA_FMT_48K_S16_STEREO);
    __sync_synchronize();

    g.running = 1;
    wr8(g.sd + SD_CTL, SDCTL_RUN | SDCTL_IOCE | SDCTL_FEIE | SDCTL_DEIE);
    (void)rd8(g.sd + SD_CTL);
}

static void hda_stream_stop(void) {
    hda_stream_reset();
    g.running = 0;
    g.done_idx = 0;
    g.fill_idx = 0;
    g.fill_off = 0;
    g.queued = 0;
    for (uint32_t i = 0; i < HDA_BDL_ENTRIES; i++) g.seg_full[i] = 0;
    hda_zero(g.pcm, HDA_RING_BYTES);
}

/* Caller holds the lock. */
static void hda_commit_segment_locked(void) {
    g.queued++;
    g.seg_full[g.fill_idx] = 1;
    g.fill_idx = (uint8_t)((g.fill_idx + 1u) & (HDA_BDL_ENTRIES - 1u));
    g.fill_off = 0;

    if (!g.running) hda_stream_start();
}

/* ------------------------------------------------------------------ */
/* PCM ops                                                             */
/* ------------------------------------------------------------------ */
static int hda_pcm_set_config(void *ctx, const audio_pcm_config_t *cfg) {
    (void)ctx;
    if (!cfg) return -1;
    if (cfg->sample_rate != 48000u || cfg->channels != 2 ||
        cfg->format != AUDIO_FMT_S16_LE) return -2;
    return 0;
}

static ssize_t hda_pcm_write(void *ctx, const void *buf, size_t bytes) {
    (void)ctx;
    const uint8_t *src = (const uint8_t *)buf;
    size_t taken = 0;

    /* The whole copy runs under the lock: the IRQ handler's reap also touches
     * fill_off, seg_full and queued. It only try-locks, so it just skips. */
    hda_lock();
    if (g.running) hda_reap();

    while (taken < bytes) {
        if (g.seg_full[g.fill_idx]) break;

        /* Underrun: every committed segment has been played, so the hardware
         * is at or past the segment being filled. Restart just ahead of it
         * instead of waiting a full ring turn, carrying over any bytes already
         * in the part-filled segment (otherwise they play late, or twice). */
        if (g.running && g.queued == 0) {
            uint8_t target = (uint8_t)((hda_cur_seg() + HDA_RESYNC_AHEAD) & (HDA_BDL_ENTRIES - 1u));
            if (target != g.fill_idx) {
                if (g.fill_off > 0) {
                    hda_copy(hda_seg(target), hda_seg(g.fill_idx), g.fill_off);
                    hda_zero(hda_seg(g.fill_idx), HDA_SEG_BYTES);
                }
                g.fill_idx = target;
            }
        }

        size_t chunk = HDA_SEG_BYTES - g.fill_off;
        if (chunk > bytes - taken) chunk = bytes - taken;

        hda_copy(hda_seg(g.fill_idx) + g.fill_off, src + taken, chunk);
        g.fill_off += (uint32_t)chunk;
        taken += chunk;

        if (g.fill_off == HDA_SEG_BYTES) hda_commit_segment_locked();
    }
    hda_unlock();
    return (ssize_t)taken;
}

static int hda_pcm_close(void *ctx) {
    (void)ctx;
    const sqrm_kernel_api_t *api = g.api;

    /* The tail of a partial segment is already silent. */
    hda_lock();
    if (g.fill_off > 0) hda_commit_segment_locked();
    int running = g.running;
    hda_unlock();
    if (!running) return 0;

    uint64_t deadline = api->get_system_ticks() + api->ms_to_ticks(1500);
    while (g.queued > 0 && api->get_system_ticks() < deadline) {
        hda_reap_locked();
        api->sleep_ms(1);
    }
    api->sleep_ms(10);

    hda_lock();
    hda_stream_stop();
    hda_unlock();
    return 0;
}

static int hda_pcm_get_info(void *ctx, audio_device_info_t *out) {
    (void)ctx;
    if (!out) return -1;
    hda_zero(out, sizeof(*out));
    const char *nm = "HD Audio";
    for (size_t i = 0; nm[i] && i + 1 < sizeof(out->name); i++) out->name[i] = nm[i];
    out->preferred.sample_rate = 48000u;
    out->preferred.channels = 2;
    out->preferred.format = AUDIO_FMT_S16_LE;
    out->rate_min = 48000u;
    out->rate_max = 48000u;
    out->max_channels = 2;
    return 0;
}

static const audio_pcm_ops_t g_ops = {
    .set_config = hda_pcm_set_config,
    .write = hda_pcm_write,
    .close = hda_pcm_close,
    .get_info = hda_pcm_get_info,
};

/* ------------------------------------------------------------------ */
/* Stream DMA + init                                                   */
/* ------------------------------------------------------------------ */
static int hda_dma_init(void) {
    const sqrm_kernel_api_t *api = g.api;

    if (api->dma_alloc(&g.pcm_dma, HDA_RING_BYTES, 128) != 0) return -1;
    if (api->dma_alloc(&g.bdl_dma, HDA_BDL_ENTRIES * sizeof(hda_bd_t), 128) != 0) {
        api->dma_free(&g.pcm_dma);
        return -1;
    }
    if (!hda_phys_ok(g.pcm_dma.phys, HDA_RING_BYTES) ||
        !hda_phys_ok(g.bdl_dma.phys, HDA_BDL_ENTRIES * sizeof(hda_bd_t))) {
        hda_log("[hda] DMA buffers above 4 GiB on a 32-bit controller\n");
        api->dma_free(&g.bdl_dma);
        api->dma_free(&g.pcm_dma);
        return -1;
    }

    g.pcm = (uint8_t *)g.pcm_dma.virt;
    g.bdl = (hda_bd_t *)g.bdl_dma.virt;
    hda_zero(g.pcm, HDA_RING_BYTES);

    for (uint32_t i = 0; i < HDA_BDL_ENTRIES; i++) {
        g.bdl[i].addr = g.pcm_dma.phys + (uint64_t)i * HDA_SEG_BYTES;
        g.bdl[i].length = HDA_SEG_BYTES;
        g.bdl[i].flags = BD_IOC;
    }
    return 0;
}

int sqrm_module_init(const sqrm_kernel_api_t *api) {
    if (!api || !api->audio_register_pcm || !api->dma_alloc || !api->ioremap ||
        !api->pci_get_device_count || !api->pci_get_device ||
        !api->pci_enable_memory_space || !api->pci_enable_bus_mastering ||
        !api->irq_install_handler || !api->sleep_ms) return -1;
    g.api = api;

    if (hda_pci_probe() != 0) return -2;
    if (hda_dma_init() != 0) return -4;

    /* Stream quiet, stream interrupts still masked before the handler goes in. */
    hda_stream_reset();

    int irq_ok = -1;
    if (api->register_shared_irq)
        irq_ok = api->register_shared_irq(g.irq, hda_irq_shared, 0x3u /* level, active low */);
    if (irq_ok != 0 && api->irq_install_handler_flags)
        irq_ok = api->irq_install_handler_flags(g.irq, hda_irq_handler, 0x3u);
    if (irq_ok != 0)
        irq_ok = api->irq_install_handler(g.irq, hda_irq_handler);
    if (irq_ok != 0) {
        hda_log("[hda] could not claim IRQ (continuing; write path still reaps)\n");
    }

    wr8(g.sd + SD_STS, SDSTS_IRQ);
    wr32(R_INTCTL, INTCTL_GIE | (1u << g.iss));

    if (api->audio_register_pcm("hda", &g_ops, &g) != 0) {
        hda_log("[hda] audio_register_pcm failed\n");
        return -5;
    }
    hda_log("[hda] ready\n");
    return 0;
}
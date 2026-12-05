/*
 * AC'97 (Intel ICH family) PCM output driver.
 *
 * Registers one card with the sound core (audio_register_pcm), which exposes
 * it as $/dev/sound/cardN. Fixed format: 48 kHz, stereo, S16_LE.
 *
 * Playback model: the 32-entry BDL is a circular ring and the controller
 * free-runs while a stream is open. LVI is kept one entry behind CIV so the
 * controller never halts on its own, and every retired segment is zeroed so
 * an underrun plays silence instead of stale audio. Retirement runs from the
 * IRQ and from the write path, so playback does not depend on the IRQ alone.
 */

#include "moduos/kernel/sqrm.h"

#ifndef COM1_PORT
#define COM1_PORT 0x3F8
#endif

SQRM_DEFINE_MODULE(SQRM_TYPE_AUDIO, "ac97");

#define NAM_RESET        0x00
#define NAM_MASTER_VOL   0x02
#define NAM_PCM_OUT_VOL  0x18
#define NAM_POWERDOWN    0x26

#define NABM_PO_BDBAR    0x10
#define NABM_PO_CIV      0x14
#define NABM_PO_LVI      0x15
#define NABM_PO_SR       0x16
#define NABM_PO_CR       0x1B
#define NABM_GLOB_CNT    0x2C
#define NABM_GLOB_STA    0x30

#define SR_LVBCI         (1u << 2)
#define SR_BCIS          (1u << 3)
#define SR_FIFOE         (1u << 4)
#define SR_IRQ_BITS      (SR_LVBCI | SR_BCIS | SR_FIFOE)

#define CR_RPBM          (1u << 0)
#define CR_RR            (1u << 1)
#define CR_IOCE          (1u << 4)

#define GLOB_CNT_COLD_N  (1u << 1)
#define GLOB_STA_PCRDY   (1u << 8)

#define BD_IOC           (1u << 15)

#define AC97_RATE        48000u
#define AC97_BDL_ENTRIES 32u
#define AC97_SEG_BYTES   2048u
#define AC97_RING_BYTES  (AC97_BDL_ENTRIES * AC97_SEG_BYTES)
#define AC97_RESYNC_AHEAD 2u

typedef struct __attribute__((packed)) {
    uint32_t buf_phys;
    uint16_t length;    /* 16-bit samples, not frames */
    uint16_t control;
} ac97_bd_t;

typedef struct {
    const sqrm_kernel_api_t *api;
    uint16_t nam;
    uint16_t nabm;
    uint8_t irq;

    dma_buffer_t bdl_dma;
    dma_buffer_t pcm_dma;
    ac97_bd_t *bdl;
    uint8_t *pcm;

    volatile uint8_t seg_full[AC97_BDL_ENTRIES];
    volatile uint32_t queued;
    volatile uint32_t lock;
    volatile int running;
    uint8_t done_idx;
    uint8_t fill_idx;
    uint32_t fill_off;
} ac97_state_t;

static ac97_state_t g;

static void ac97_log(const char *s) {
    g.api->com_write_string(COM1_PORT, s);
}

static void ac97_zero(void *dst, size_t n) {
    volatile uint8_t *d = (volatile uint8_t *)dst;
    for (size_t i = 0; i < n; i++) d[i] = 0;
}

static void ac97_copy(void *dst, const void *src, size_t n) {
    uint8_t *d = (uint8_t *)dst;
    const uint8_t *s = (const uint8_t *)src;
    for (size_t i = 0; i < n; i++) d[i] = s[i];
}

static uint8_t *ac97_seg(uint32_t idx) {
    return g.pcm + (size_t)idx * AC97_SEG_BYTES;
}

static void ac97_lock(void) {
    while (__sync_lock_test_and_set(&g.lock, 1)) { }
}

static void ac97_unlock(void) {
    __sync_lock_release(&g.lock);
}

/* Caller holds the lock and the stream is running. */
static void ac97_reap(void) {
    const sqrm_kernel_api_t *api = g.api;
    uint8_t civ = (uint8_t)(api->inb(g.nabm + NABM_PO_CIV) & (AC97_BDL_ENTRIES - 1u));

    while (g.done_idx != civ) {
        /* The hardware has played past a segment the writer only part-filled
         * (underrun or end of stream). It is never committed, so it would not
         * be zeroed and would replay every ring turn. Retire it now. */
        if (g.done_idx == g.fill_idx && g.fill_off > 0 && !g.seg_full[g.done_idx]) {
            ac97_zero(ac97_seg(g.done_idx), AC97_SEG_BYTES);
            g.fill_off = 0;
        }
        if (g.seg_full[g.done_idx]) {
            ac97_zero(ac97_seg(g.done_idx), AC97_SEG_BYTES);
            g.seg_full[g.done_idx] = 0;
            g.queued--;
        }
        g.done_idx = (uint8_t)((g.done_idx + 1u) & (AC97_BDL_ENTRIES - 1u));
    }

    /* One behind CIV: the controller can never reach LVI and halt. */
    api->outb(g.nabm + NABM_PO_LVI,
              (uint8_t)((civ + AC97_BDL_ENTRIES - 1u) & (AC97_BDL_ENTRIES - 1u)));
}

static void ac97_reap_locked(void) {
    ac97_lock();
    if (g.running) ac97_reap();
    ac97_unlock();
}

static void ac97_irq_handler(void) {
    const sqrm_kernel_api_t *api = g.api;
    uint16_t sr = api->inw(g.nabm + NABM_PO_SR);
    if (!(sr & SR_IRQ_BITS)) return;

    /* Ack unconditionally: the line is level-triggered, so skipping the ack
     * while the writer holds the lock would re-enter this handler forever. */
    api->outw(g.nabm + NABM_PO_SR, (uint16_t)(sr & SR_IRQ_BITS));

    if (__sync_lock_test_and_set(&g.lock, 1)) return;
    if (g.running) ac97_reap();
    ac97_unlock();
}

static void ac97_engine_reset(void) {
    const sqrm_kernel_api_t *api = g.api;

    api->outb(g.nabm + NABM_PO_CR, 0);
    api->outb(g.nabm + NABM_PO_CR, CR_RR);
    for (int i = 0; i < 100000; i++) {
        if (!(api->inb(g.nabm + NABM_PO_CR) & CR_RR)) break;
    }
    api->outw(g.nabm + NABM_PO_SR, SR_IRQ_BITS);
    (void)api->inw(g.nabm + NABM_PO_SR);
}

/* Called with segment 0 committed and the ring otherwise silent. */
static void ac97_stream_start(void) {
    const sqrm_kernel_api_t *api = g.api;

    g.done_idx = 0;
    ac97_engine_reset();

    api->outl(g.nabm + NABM_PO_BDBAR, (uint32_t)g.bdl_dma.phys);
    (void)api->inl(g.nabm + NABM_PO_BDBAR);
    api->outb(g.nabm + NABM_PO_LVI, (uint8_t)(AC97_BDL_ENTRIES - 1u));

    g.running = 1;
    api->outb(g.nabm + NABM_PO_CR, CR_RPBM | CR_IOCE);
    (void)api->inb(g.nabm + NABM_PO_CR);
}

static void ac97_stream_stop(void) {
    ac97_engine_reset();
    g.running = 0;
    g.done_idx = 0;
    g.fill_idx = 0;
    g.fill_off = 0;
    g.queued = 0;
    for (uint32_t i = 0; i < AC97_BDL_ENTRIES; i++) g.seg_full[i] = 0;
    ac97_zero(g.pcm, AC97_RING_BYTES);
}

/* Caller holds the lock. */
static void ac97_commit_segment_locked(void) {
    g.queued++;
    g.seg_full[g.fill_idx] = 1;
    g.fill_idx = (uint8_t)((g.fill_idx + 1u) & (AC97_BDL_ENTRIES - 1u));
    g.fill_off = 0;

    if (!g.running) ac97_stream_start();
}

static int ac97_pcm_set_config(void *ctx, const audio_pcm_config_t *cfg) {
    (void)ctx;
    if (!cfg) return -1;
    if (cfg->sample_rate != AC97_RATE || cfg->channels != 2 ||
        cfg->format != AUDIO_FMT_S16_LE) return -2;
    return 0;
}

static ssize_t ac97_pcm_write(void *ctx, const void *buf, size_t bytes) {
    (void)ctx;
    const uint8_t *src = (const uint8_t *)buf;
    size_t taken = 0;

    /* The whole copy runs under the lock: the IRQ handler's reap also touches
     * fill_off, seg_full and queued. It only try-locks, so it just skips. */
    ac97_lock();
    if (g.running) ac97_reap();

    while (taken < bytes) {
        if (g.seg_full[g.fill_idx]) break;

        /* Underrun: every committed segment has been played, so the hardware
         * is at or past the segment being filled. Restart just ahead of it
         * instead of waiting a full ring turn, carrying over any bytes already
         * in the part-filled segment (otherwise they play late, or twice). */
        if (g.running && g.queued == 0) {
            uint8_t target = (uint8_t)(((uint8_t)(g.api->inb(g.nabm + NABM_PO_CIV) & (AC97_BDL_ENTRIES - 1u)) + AC97_RESYNC_AHEAD) & (AC97_BDL_ENTRIES - 1u));
            if (target != g.fill_idx) {
                if (g.fill_off > 0) {
                    ac97_copy(ac97_seg(target), ac97_seg(g.fill_idx), g.fill_off);
                    ac97_zero(ac97_seg(g.fill_idx), AC97_SEG_BYTES);
                }
                g.fill_idx = target;
            }
        }

        size_t chunk = AC97_SEG_BYTES - g.fill_off;
        if (chunk > bytes - taken) chunk = bytes - taken;

        ac97_copy(ac97_seg(g.fill_idx) + g.fill_off, src + taken, chunk);
        g.fill_off += (uint32_t)chunk;
        taken += chunk;

        if (g.fill_off == AC97_SEG_BYTES) ac97_commit_segment_locked();
    }
    ac97_unlock();
    return (ssize_t)taken;
}

static int ac97_pcm_close(void *ctx) {
    (void)ctx;
    const sqrm_kernel_api_t *api = g.api;

    /* The tail of a partial segment is already silent. */
    ac97_lock();
    if (g.fill_off > 0) ac97_commit_segment_locked();
    int running = g.running;
    ac97_unlock();
    if (!running) return 0;

    uint64_t deadline = api->get_system_ticks() + api->ms_to_ticks(1500);
    while (g.queued > 0 && api->get_system_ticks() < deadline) {
        ac97_reap_locked();
        api->sleep_ms(1);
    }
    api->sleep_ms(10);

    ac97_lock();
    ac97_stream_stop();
    ac97_unlock();
    return 0;
}

static int ac97_pcm_get_info(void *ctx, audio_device_info_t *out) {
    (void)ctx;
    if (!out) return -1;
    ac97_zero(out, sizeof(*out));
    const char *nm = "AC'97";
    for (size_t i = 0; nm[i] && i + 1 < sizeof(out->name); i++) out->name[i] = nm[i];
    out->preferred.sample_rate = AC97_RATE;
    out->preferred.channels = 2;
    out->preferred.format = AUDIO_FMT_S16_LE;
    out->rate_min = AC97_RATE;
    out->rate_max = AC97_RATE;
    out->max_channels = 2;
    return 0;
}

static const audio_pcm_ops_t g_ops = {
    .set_config = ac97_pcm_set_config,
    .write = ac97_pcm_write,
    .close = ac97_pcm_close,
    .get_info = ac97_pcm_get_info,
};

static int ac97_pci_probe(void) {
    const sqrm_kernel_api_t *api = g.api;
    pci_device_t *dev = NULL;

    for (int i = 0; i < api->pci_get_device_count(); i++) {
        pci_device_t *d = api->pci_get_device(i);
        if (d && d->class_code == 0x04 && d->subclass == 0x01) {
            dev = d;
            break;
        }
    }
    if (!dev) {
        ac97_log("[ac97] no multimedia audio controller found\n");
        return -1;
    }

    api->pci_enable_io_space(dev);
    api->pci_enable_bus_mastering(dev);

    if (dev->bar_type[0] != PCI_BAR_IO || dev->bar_type[1] != PCI_BAR_IO) {
        ac97_log("[ac97] BAR0/BAR1 are not I/O BARs\n");
        return -1;
    }
    g.nam = (uint16_t)(dev->bar[0] & 0xFFFC);
    g.nabm = (uint16_t)(dev->bar[1] & 0xFFFC);
    g.irq = dev->interrupt_line;
    if (g.irq == 0 || g.irq == 0xFF) {
        ac97_log("[ac97] no IRQ routed to the controller\n");
        return -1;
    }
    return 0;
}

static int ac97_codec_init(void) {
    const sqrm_kernel_api_t *api = g.api;

    api->outl(g.nabm + NABM_GLOB_CNT, GLOB_CNT_COLD_N);
    (void)api->inl(g.nabm + NABM_GLOB_CNT);

    int ready = 0;
    for (int i = 0; i < 100 && !ready; i++) {
        ready = (api->inl(g.nabm + NABM_GLOB_STA) & GLOB_STA_PCRDY) != 0;
        if (!ready) api->sleep_ms(10);
    }
    if (!ready) {
        ac97_log("[ac97] codec not ready\n");
        return -1;
    }

    api->outw(g.nam + NAM_RESET, 0);
    for (int i = 0; i < 50; i++) {
        if ((api->inw(g.nam + NAM_POWERDOWN) & 0xF) == 0xF) break;
        api->sleep_ms(10);
    }

    api->outw(g.nam + NAM_MASTER_VOL, 0x0000);
    api->outw(g.nam + NAM_PCM_OUT_VOL, 0x0808);
    return 0;
}

static int ac97_dma_init(void) {
    const sqrm_kernel_api_t *api = g.api;

    if (api->dma_alloc(&g.pcm_dma, AC97_RING_BYTES, 16) != 0) return -1;
    if (api->dma_alloc(&g.bdl_dma, AC97_BDL_ENTRIES * sizeof(ac97_bd_t), 16) != 0) {
        api->dma_free(&g.pcm_dma);
        return -1;
    }
    /* BDL and buffer pointers are 32-bit. */
    if (g.pcm_dma.phys + AC97_RING_BYTES > 0xFFFFFFFFull ||
        g.bdl_dma.phys + AC97_BDL_ENTRIES * sizeof(ac97_bd_t) > 0xFFFFFFFFull) {
        ac97_log("[ac97] DMA buffers above 4 GiB\n");
        api->dma_free(&g.bdl_dma);
        api->dma_free(&g.pcm_dma);
        return -1;
    }

    g.pcm = (uint8_t *)g.pcm_dma.virt;
    g.bdl = (ac97_bd_t *)g.bdl_dma.virt;
    ac97_zero(g.pcm, AC97_RING_BYTES);

    for (uint32_t i = 0; i < AC97_BDL_ENTRIES; i++) {
        g.bdl[i].buf_phys = (uint32_t)(g.pcm_dma.phys + (uint64_t)i * AC97_SEG_BYTES);
        g.bdl[i].length = (uint16_t)(AC97_SEG_BYTES / 2u);
        g.bdl[i].control = BD_IOC;
    }
    return 0;
}

int sqrm_module_init(const sqrm_kernel_api_t *api) {
    if (!api || !api->audio_register_pcm || !api->dma_alloc || !api->inb ||
        !api->outb || !api->irq_install_handler) return -1;
    g.api = api;

    if (ac97_pci_probe() != 0) return -2;
    if (ac97_codec_init() != 0) return -3;
    if (ac97_dma_init() != 0) return -4;

    /* Engine quiet and interrupts disabled before the handler goes in. */
    ac97_engine_reset();

    if (api->irq_install_handler_flags)
        api->irq_install_handler_flags(g.irq, ac97_irq_handler, 0x3u /* level, active low */);
    else
        api->irq_install_handler(g.irq, ac97_irq_handler);

    api->outw(g.nabm + NABM_PO_SR, SR_IRQ_BITS);
    (void)api->inw(g.nabm + NABM_PO_SR);

    if (api->audio_register_pcm("ac97", &g_ops, &g) != 0) {
        ac97_log("[ac97] audio_register_pcm failed\n");
        return -5;
    }
    return 0;
}
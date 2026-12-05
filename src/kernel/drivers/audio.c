#include "moduos/kernel/audio.h"
#include "moduos/drivers/sound/sound.h"
#include "moduos/fs/devfs.h"
#include "moduos/kernel/COM/com.h"
#include "moduos/kernel/errno.h"
#include "moduos/kernel/memory/memory.h"
#include "moduos/kernel/memory/string.h"
#include "moduos/kernel/memory/usercopy.h"
#include "moduos/kernel/process/process_new.h"
#include "moduos/arch/AMD64/interrupts/timer.h"

/*
 * Sound core: a PCM router. Drivers register through audio_register_pcm();
 * each registration becomes $/dev/sound/cardN. Userland only ever sees
 * GET_INFO and WRITE_SOUND (moduos/drivers/sound/sound.h); mixing and format
 * conversion stay in userland.
 */

#define SOUND_MAX_CARDS    8
#define SOUND_STALL_MS     2000

typedef struct sound_handle sound_handle_t;

typedef struct {
    const audio_pcm_ops_t *ops;
    void *ctx;
    sound_handle_t *volatile writer;
    int in_use;
    uint32_t index;
    char driver[SOUND_DRIVER_NAME_LEN];
    char node_name[16];
    devfs_device_ops_t devfs_ops;
    audio_pcm_config_t cur;
    int cfg_valid;
} sound_card_t;

static sound_card_t g_cards[SOUND_MAX_CARDS];

/* One per open(): only the handle that owns the stream may flush/stop it. */
struct sound_handle {
    sound_card_t *card;
};

static void sound_copy_name(char *dst, size_t cap, const char *src) {
    size_t i = 0;
    for (; i + 1 < cap && src[i]; i++) dst[i] = src[i];
    dst[i] = 0;
}

static void sound_hdr_reply(sound_hdr_t *h, uint32_t cmd, uint32_t size,
                            int32_t status) {
    h->magic = SOUND_ABI_MAGIC;
    h->abi_version = SOUND_ABI_VERSION;
    h->cmd = cmd;
    h->size_bytes = size;
    h->status = status;
}

static int sound_card_info(sound_card_t *c, audio_device_info_t *info) {
    memset(info, 0, sizeof(*info));
    if (!c->ops->get_info || c->ops->get_info(c->ctx, info) != 0) return -1;
    if (!info->rate_min) info->rate_min = info->preferred.sample_rate;
    if (!info->rate_max) info->rate_max = info->preferred.sample_rate;
    if (!info->max_channels) info->max_channels = info->preferred.channels;
    return 0;
}

static ssize_t sound_reply_status(void *out_buf, size_t out_size, uint32_t cmd,
                                  int32_t status) {
    sound_hdr_t h;
    if (!out_buf || out_size < sizeof(h)) return -EINVAL;
    sound_hdr_reply(&h, cmd, sizeof(h), status);
    if (usercopy_to_user(out_buf, &h, sizeof(h)) != 0) return -EFAULT;
    return (ssize_t)sizeof(h);
}

static ssize_t sound_do_get_info(sound_card_t *c, void *out_buf, size_t out_size) {
    if (!out_buf || out_size < sizeof(sound_info_resp_t)) return -EINVAL;

    sound_info_resp_t r;
    memset(&r, 0, sizeof(r));

    audio_device_info_t info;
    if (sound_card_info(c, &info) != 0) {
        sound_hdr_reply(&r.hdr, SOUND_CMD_GET_INFO, sizeof(r), SOUND_ERR_IO);
    } else {
        sound_hdr_reply(&r.hdr, SOUND_CMD_GET_INFO, sizeof(r), SOUND_OK);
        r.card = c->index;
        r.format_mask = SOUND_FMT_MASK(SOUND_FMT_S16_LE);
        r.rate_min = info.rate_min;
        r.rate_max = info.rate_max;
        r.cur_rate = c->cfg_valid ? c->cur.sample_rate : info.preferred.sample_rate;
        r.cur_channels = c->cfg_valid ? c->cur.channels : info.preferred.channels;
        r.max_channels = info.max_channels;
        sound_copy_name(r.driver, sizeof(r.driver), c->driver);
        sound_copy_name(r.name, sizeof(r.name), info.name);
    }

    if (usercopy_to_user(out_buf, &r, sizeof(r)) != 0) return -EFAULT;
    return (ssize_t)sizeof(r);
}

/* Push bytes to the driver; its write() never blocks, so wait here. */
static int sound_push_pcm(sound_card_t *c, const uint8_t *src, size_t bytes) {
    size_t done = 0;
    uint64_t last_progress = get_system_ticks();
    const uint64_t stall = ms_to_ticks(SOUND_STALL_MS);

    while (done < bytes) {
        ssize_t n = c->ops->write(c->ctx, src + done, bytes - done);
        if (n < 0) return -1;
        if (n > 0) {
            done += (size_t)n;
            last_progress = get_system_ticks();
            continue;
        }
        if (get_system_ticks() - last_progress > stall) return -1;
        process_sleep(1);
    }
    return 0;
}

static ssize_t sound_do_write(sound_handle_t *h, const void *in_buf, size_t in_size,
                              void *out_buf, size_t out_size) {
    sound_card_t *c = h->card;
    if (!out_buf || out_size < sizeof(sound_write_resp_t)) return -EINVAL;

    sound_write_req_t req;
    if (in_size < sizeof(req)) return sound_reply_status(out_buf, out_size,
                                    SOUND_CMD_WRITE_SOUND, SOUND_ERR_BAD_SIZE);
    if (usercopy_from_user(&req, in_buf, sizeof(req)) != 0) return -EFAULT;

    int32_t status = SOUND_OK;
    uint32_t accepted = 0;
    uint8_t *pcm = NULL;

    if (c->writer != h && !__sync_bool_compare_and_swap(&c->writer, NULL, h))
        return sound_reply_status(out_buf, out_size, SOUND_CMD_WRITE_SOUND,
                                  SOUND_ERR_BUSY);

    audio_device_info_t info;
    size_t frame_bytes = (size_t)req.channels * sizeof(int16_t);
    size_t bytes = (size_t)req.frame_count * frame_bytes;

    if (req.format != SOUND_FMT_S16_LE || req.channels == 0) {
        status = SOUND_ERR_BAD_FORMAT;
    } else if (bytes == 0 || bytes > SOUND_WRITE_MAX_BYTES ||
               in_size < sizeof(req) + bytes) {
        status = SOUND_ERR_BAD_SIZE;
    } else if (sound_card_info(c, &info) != 0) {
        status = SOUND_ERR_IO;
    } else if (req.channels > info.max_channels || req.rate < info.rate_min ||
               req.rate > info.rate_max) {
        status = SOUND_ERR_BAD_FORMAT;
    }

    if (status == SOUND_OK &&
        (!c->cfg_valid || c->cur.sample_rate != req.rate ||
         c->cur.channels != req.channels)) {
        audio_pcm_config_t cfg = { req.rate, req.channels, AUDIO_FMT_S16_LE };
        if (c->ops->set_config && c->ops->set_config(c->ctx, &cfg) != 0) {
            status = SOUND_ERR_BAD_FORMAT;
        } else {
            c->cur = cfg;
            c->cfg_valid = 1;
        }
    }

    if (status == SOUND_OK) {
        pcm = (uint8_t *)kmalloc(bytes);
        if (!pcm) status = SOUND_ERR_IO;
    }
    if (status == SOUND_OK &&
        usercopy_from_user(pcm, (const uint8_t *)in_buf + sizeof(req), bytes) != 0) {
        kfree(pcm);
        return -EFAULT;
    }

    if (status == SOUND_OK) {
        if (sound_push_pcm(c, pcm, bytes) == 0) accepted = req.frame_count;
        else status = SOUND_ERR_IO;
    }
    if (pcm) kfree(pcm);

    sound_write_resp_t resp;
    memset(&resp, 0, sizeof(resp));
    sound_hdr_reply(&resp.hdr, SOUND_CMD_WRITE_SOUND, sizeof(resp), status);
    resp.frames_accepted = accepted;
    if (usercopy_to_user(out_buf, &resp, sizeof(resp)) != 0) return -EFAULT;
    return (ssize_t)sizeof(resp);
}

static ssize_t sound_dev_invoke(void *ctx, const void *in_buf, size_t in_size,
                                void *out_buf, size_t out_size) {
    sound_handle_t *h = (sound_handle_t *)ctx;
    sound_card_t *c = h ? h->card : NULL;
    if (!c || !c->in_use || !c->ops) return -ENODEV;
    if (!in_buf || in_size < sizeof(sound_hdr_t)) return -EINVAL;

    sound_hdr_t hdr;
    if (usercopy_from_user(&hdr, in_buf, sizeof(hdr)) != 0) return -EFAULT;

    if (hdr.magic != SOUND_ABI_MAGIC)
        return sound_reply_status(out_buf, out_size, hdr.cmd, SOUND_ERR_BAD_MAGIC);
    if (hdr.abi_version != SOUND_ABI_VERSION)
        return sound_reply_status(out_buf, out_size, hdr.cmd, SOUND_ERR_BAD_VERSION);

    switch (hdr.cmd) {
    case SOUND_CMD_GET_INFO:
        return sound_do_get_info(c, out_buf, out_size);
    case SOUND_CMD_WRITE_SOUND:
        return sound_do_write(h, in_buf, in_size, out_buf, out_size);
    default:
        return sound_reply_status(out_buf, out_size, hdr.cmd, SOUND_ERR_BAD_CMD);
    }
}

static ssize_t sound_dev_read(void *ctx, void *buf, size_t count) {
    (void)ctx; (void)buf; (void)count;
    return 0;
}

static ssize_t sound_dev_write(void *ctx, const void *buf, size_t count) {
    (void)ctx; (void)buf; (void)count;
    return -EINVAL;
}

static void *sound_dev_open(void *ctx, int flags) {
    (void)flags;
    sound_handle_t *h = (sound_handle_t *)kmalloc(sizeof(*h));
    if (!h) return NULL;
    h->card = (sound_card_t *)ctx;
    return h;
}

static int sound_dev_close(void *ctx) {
    sound_handle_t *h = (sound_handle_t *)ctx;
    if (!h) return 0;

    sound_card_t *c = h->card;
    int rc = 0;
    if (c && c->writer == h) {
        if (c->in_use && c->ops && c->ops->close) rc = c->ops->close(c->ctx);
        c->writer = NULL;
    }
    kfree(h);
    return rc;
}

int audio_register_pcm(const char *dev_name, const audio_pcm_ops_t *ops, void *ctx) {
    if (!dev_name || !*dev_name || !ops || !ops->write) return -1;

    sound_card_t *c = NULL;
    for (uint32_t i = 0; i < SOUND_MAX_CARDS; i++) {
        if (!g_cards[i].in_use) {
            c = &g_cards[i];
            c->index = i;
            break;
        }
    }
    if (!c) return -2;

    c->ops = ops;
    c->ctx = ctx;
    c->cfg_valid = 0;
    c->writer = NULL;
    sound_copy_name(c->driver, sizeof(c->driver), dev_name);

    strcpy(c->node_name, "card");
    char digit[2] = { (char)('0' + c->index), 0 };
    strcat(c->node_name, digit);

    c->devfs_ops = (devfs_device_ops_t){
        .name = c->node_name,
        .open = sound_dev_open,
        .read = sound_dev_read,
        .write = sound_dev_write,
        .close = sound_dev_close,
        .invoke = sound_dev_invoke,
    };

    devfs_owner_t owner = { .kind = DEVFS_OWNER_KERNEL, .id = "kernel" };
    devfs_mkdir_p("sound", owner);

    char path[32];
    strcpy(path, "sound/");
    strcat(path, c->node_name);

    if (devfs_register_path(path, &c->devfs_ops, c, owner) != 0) return -3;
    c->in_use = 1;

    com_write_string(COM1_PORT, "[SOUND] $/dev/");
    com_write_string(COM1_PORT, path);
    com_write_string(COM1_PORT, " <- ");
    com_write_string(COM1_PORT, c->driver);
    com_write_string(COM1_PORT, "\n");
    return 0;
}

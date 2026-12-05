#ifndef MODUOS_DRIVERS_SOUND_SOUND_H
#define MODUOS_DRIVERS_SOUND_SOUND_H

/*
 * Kernel <-> userland sound bridge, exposed as $/dev/sound/cardN (one node
 * per controller). The kernel only routes PCM to the owning driver; mixing,
 * resampling and format conversion are userland's job.
 *
 * Transport is invoke(fd, req, req_size, resp, resp_size). Every request and
 * response starts with sound_hdr_t. Requests leave status at 0; responses
 * carry a sound_status_t.
 */

#include <stdint.h>

#define SOUND_ABI_MAGIC   0x31444E53u /* "SND1" */
#define SOUND_ABI_VERSION 1u

/* Upper bound on PCM bytes in a single SOUND_CMD_WRITE_SOUND. */
#define SOUND_WRITE_MAX_BYTES 16384u

#define SOUND_DRIVER_NAME_LEN 32u
#define SOUND_CARD_NAME_LEN   32u

typedef enum {
    SOUND_CMD_GET_INFO    = 1,
    SOUND_CMD_WRITE_SOUND = 2,
} sound_cmd_t;

typedef enum {
    SOUND_OK = 0,
    SOUND_ERR_BAD_MAGIC = -1,
    SOUND_ERR_BAD_VERSION = -2,
    SOUND_ERR_BAD_CMD = -3,
    SOUND_ERR_BAD_SIZE = -4,
    SOUND_ERR_BAD_FORMAT = -5,
    SOUND_ERR_NO_DEVICE = -6,
    SOUND_ERR_IO = -7,
    SOUND_ERR_BUSY = -8,    /* another handle is already playing on this card */
} sound_status_t;

typedef enum {
    SOUND_FMT_S16_LE = 1,
} sound_format_t;

#define SOUND_FMT_MASK(fmt) (1u << (fmt))

typedef struct __attribute__((packed)) {
    uint32_t magic;
    uint32_t abi_version;
    uint32_t cmd;
    uint32_t size_bytes; /* whole message, header included */
    int32_t status;
} sound_hdr_t;

/* GET_INFO request is a bare sound_hdr_t. */
typedef struct __attribute__((packed)) {
    sound_hdr_t hdr;
    uint32_t card;
    uint32_t format_mask;   /* SOUND_FMT_MASK() bits the card accepts */
    uint32_t rate_min;
    uint32_t rate_max;
    uint32_t cur_rate;      /* rate the card is currently programmed for */
    uint16_t cur_channels;
    uint16_t max_channels;
    char driver[SOUND_DRIVER_NAME_LEN];
    char name[SOUND_CARD_NAME_LEN];
} sound_info_resp_t;

/*
 * WRITE_SOUND: header, then frame_count frames of interleaved PCM.
 * The first handle to write owns the card's stream until it closes; others
 * get SOUND_ERR_BUSY. The call blocks until the driver has taken every frame,
 * so callers need no pacing; frames_accepted may still be short, in which case
 * the caller resubmits the remainder.
 */
typedef struct __attribute__((packed)) {
    sound_hdr_t hdr;
    uint32_t rate;
    uint16_t channels;
    uint16_t format;        /* sound_format_t */
    uint32_t frame_count;
    uint8_t data[];
} sound_write_req_t;

typedef struct __attribute__((packed)) {
    sound_hdr_t hdr;
    uint32_t frames_accepted;
} sound_write_resp_t;

#endif /* MODUOS_DRIVERS_SOUND_SOUND_H */

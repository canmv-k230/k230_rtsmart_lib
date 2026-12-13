/* PDM microphone array (Tang Nano 9K FPGA on QSPI).
 *
 * The board configuration chooses the bus and pins; this API only captures.
 * Functions return 0, or a count, on success and a negative errno on failure.
 */
#ifndef DRV_PDM_ARRAY_H
#define DRV_PDM_ARRAY_H

#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/* Sample formats, little-endian, with their ALSA equivalents. The FPGA
 * filters produce 24-bit samples with DC full scale at +-4,000,000. */
typedef enum {
    DRV_PDM_ARRAY_FMT_S16 = 0, /* S16_LE: int16, rounded from 24 bits */
    DRV_PDM_ARRAY_FMT_S24 = 1, /* S24_LE: int32 holding the 24-bit sample, sign-extended */
    DRV_PDM_ARRAY_FMT_S32 = 2, /* S32_LE: int32 holding the 24-bit sample << 8 */
} drv_pdm_array_format_t;

#define DRV_PDM_ARRAY_MAX_RATES 8

typedef struct {
    uint32_t mics;       /* microphone slots: 16 or 32 */
    uint32_t fifo_depth; /* FPGA FIFO capacity in frames */
    uint32_t rate_count;
    uint32_t rates[DRV_PDM_ARRAY_MAX_RATES]; /* supported sample rates, Hz */
    uint32_t sck_hz;     /* QSPI clock the link runs at */
} drv_pdm_array_info_t;

typedef struct {
    uint32_t rate;                 /* Hz, one of drv_pdm_array_info_t.rates */
    drv_pdm_array_format_t format;
    uint32_t channel_mask;         /* bit n enables mic n; 0 enables all */
    /* Frames the FPGA FIFO collects before the driver drains it, like an
     * ALSA period, up to drv_pdm_array_info_t.fifo_depth; 0 = half the
     * FIFO. Lower means less latency and more room for a late drain,
     * but more interrupts; at the depth the FIFO is full when it
     * interrupts. */
    uint32_t watermark;
} drv_pdm_array_cfg_t;

/* Layout of the frames drv_pdm_array_read() returns. Like ALSA's
 * interleaved access and ESP-IDF I2S reads, a frame holds one sample per
 * enabled mic in ascending mic order; sample n of mic channel c is at
 * pcm + n * frame_bytes + c * sample_bytes. Splitting channels is left to
 * the application (see examples/peripheral/pdm_array). */
typedef struct {
    uint32_t channel_mask;         /* enabled mics */
    uint32_t channels;             /* samples per frame */
    uint32_t frame_bytes;          /* channels * sample_bytes */
    uint32_t sample_bytes;         /* 2 for S16, 4 for S24 and S32 */
    uint32_t rate;                 /* Hz */
    drv_pdm_array_format_t format;
    uint32_t watermark;            /* effective; 0 if the driver polls (no FIFO_IRQ pin) */
} drv_pdm_array_stream_t;

/* Counters since the last start. Lost frames are missing from the stream;
 * the channels within each frame stay aligned. */
typedef struct {
    uint64_t frames;         /* frames captured */
    uint64_t fpga_dropped;   /* lost to FPGA FIFO overrun */
    uint64_t bad_frames;     /* discarded for a bad sync byte or CRC */
    uint64_t buffer_dropped; /* discarded because reads fell behind */
    uint32_t max_fifo_level; /* highest FPGA FIFO level seen, in frames */
} drv_pdm_array_stats_t;

typedef struct drv_pdm_array_inst *drv_pdm_array_inst_t;

/* Open array `id` (/dev/pdm_array<id>) and identify the FPGA. One instance
 * per array: -EBUSY if it is open elsewhere, -ENODEV if no array answers. */
int drv_pdm_array_inst_create(int id, drv_pdm_array_inst_t *inst);
/* Stop capture, close, and set *inst to NULL. */
void drv_pdm_array_inst_destroy(drv_pdm_array_inst_t *inst);

int drv_pdm_array_get_info(drv_pdm_array_inst_t inst, drv_pdm_array_info_t *info);

/* Start capture. The first frame follows a 100 ms filter warmup. stream may
 * be NULL. -EINVAL for an unsupported rate, format or mask, or a watermark
 * above the FIFO depth. */
int drv_pdm_array_start(drv_pdm_array_inst_t inst, const drv_pdm_array_cfg_t *cfg,
                        drv_pdm_array_stream_t *stream);
/* Stop capture and discard unread frames. */
int drv_pdm_array_stop(drv_pdm_array_inst_t inst);

/* Read up to `frames` frames into pcm. Waits up to timeout_ms for the first
 * frame (-1: forever, 0: not at all). Returns the frames read, 0 on timeout,
 * -EPIPE once stopped, or -EIO / -EPROTO if the link to the FPGA failed.
 *
 * Every frame has an index, counting from 0 at start. The frames of one
 * read are consecutive: a read ends early where frames were lost, so the
 * next one starts after the gap. If first_index is not NULL it receives the
 * index of the first frame read. */
int drv_pdm_array_read(drv_pdm_array_inst_t inst, void *pcm, uint32_t frames, int timeout_ms,
                       uint32_t *first_index);

int drv_pdm_array_get_stats(drv_pdm_array_inst_t inst, drv_pdm_array_stats_t *stats);

/* Per-mic gain, unsigned Q4.12, like a codec's digital volume:
 * DRV_PDM_ARRAY_GAIN_UNITY is 0 dB, 0 mutes, 0xffff is x15.9998 (+24.08 dB);
 * dB = 20 * log10(gain / 4096). The FPGA scales each 24-bit sample by it,
 * rounding half up, before clipping and 16-bit rounding. Every mic starts at
 * 0 dB when the instance is created, and a gain holds for every capture
 * until changed. */
#define DRV_PDM_ARRAY_GAIN_UNITY 0x1000u

/* Set mics first..first + count - 1 to gain[0..count - 1]. Only while
 * stopped: -EBUSY while capturing. -EINVAL for mics the FPGA lacks. */
int drv_pdm_array_set_gain(drv_pdm_array_inst_t inst, uint32_t first, uint32_t count, const uint16_t *gain);
/* Read mics first..first + count - 1 back from the FPGA into gain[]. Allowed
 * at any time, also while capturing. */
int drv_pdm_array_get_gain(drv_pdm_array_inst_t inst, uint32_t first, uint32_t count, uint16_t *gain);

#ifdef __cplusplus
}
#endif

#endif

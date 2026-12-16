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

/* MAP_VERSION 4. DC full scale is +/-31250, 8000000 or 2048000000. */
typedef enum {
    DRV_PDM_ARRAY_FMT_S16 = 0, /* S16_LE: int16 */
    DRV_PDM_ARRAY_FMT_S24 = 1, /* S24_LE: int32 holding the 24-bit sample, sign-extended */
    DRV_PDM_ARRAY_FMT_S32 = 2, /* S32_LE: int32, low byte zero on compact builds */
} drv_pdm_array_format_t;

#define DRV_PDM_ARRAY_MAX_RATES 8
#define DRV_PDM_ARRAY_FIFO_32BIT 0x100u

typedef struct {
    uint32_t mics;       /* microphone slots: 16 or 32 */
    uint32_t fifo_depth; /* FPGA FIFO capacity in frames */
    uint32_t rate_count;
    uint32_t rates[DRV_PDM_ARRAY_MAX_RATES]; /* supported sample rates, Hz */
    uint32_t sck_hz;     /* QSPI clock the link runs at */
    uint32_t diag_caps, build_id;
    uint32_t device_id, map_version;
    uint32_t format_mask; /* bit (1 << format) plus DRV_PDM_ARRAY_FIFO_32BIT */
    uint32_t link_config;
    uint32_t audio_caps, page_mask, git_hash, build_flags;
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
    uint32_t order_errors;    /* rejected duplicate or backward frame indices */
} drv_pdm_array_stats_t;

typedef struct drv_pdm_array_inst *drv_pdm_array_inst_t;

/* Open array `id` (/dev/pdm_array<id>) and identify the FPGA. One instance
 * per array: -EBUSY if it is open elsewhere, -ENODEV if no array answers. */
int drv_pdm_array_inst_create(int id, drv_pdm_array_inst_t *inst);
/* Stop capture, close, and set *inst to NULL. */
void drv_pdm_array_inst_destroy(drv_pdm_array_inst_t *inst);

int drv_pdm_array_get_info(drv_pdm_array_inst_t inst, drv_pdm_array_info_t *info);

typedef struct {
    uint32_t test;       /* 0 live, 1..5 diagnostic mode; bits 12:8 SINGLE source */
    uint32_t dc_mode;    /* 0 bypass, 1/2/3 approx. 10/20/80 Hz */
    uint32_t map_count;  /* map[0..count-1] permutes this prefix, rest identity */
    uint8_t map[32];
    uint8_t delay[32];   /* 0..63 PDM ticks per physical mic, before map */
    uint32_t fir_profile; /* 0 compensated, 1 plain, 2 narrow, 3 wide speech */
    uint32_t spike_set, spike_threshold; /* override default 1024; 0 disables */
    uint32_t mute_mask;   /* physical mics; does not change the frame size */
    uint32_t limit_level; /* S16 units, 0 bypasses, 1..32767 */
    uint32_t rx_phase;    /* odd/even nibbles 5..9, zero selects 0x88 */
} drv_pdm_array_options_t;

/* Start capture. NULL options and all-zero options both select the defaults
 * used by drv_pdm_array_start(). The first frame follows a 100 ms filter
 * warmup. stream may be NULL. Invalid parameters return -EINVAL; features
 * absent from the FPGA image return -ENOSYS. */
int drv_pdm_array_start_ext(drv_pdm_array_inst_t inst, const drv_pdm_array_cfg_t *cfg,
                            const drv_pdm_array_options_t *options, drv_pdm_array_stream_t *stream);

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

/* Scan while stopped. Set bits identify suspect physical inputs, not slots. */
int drv_pdm_array_detect(drv_pdm_array_inst_t inst, uint32_t *disconnected);

/* Exclusive stopped device. User Flash slot 0/1, 512 words each.
 * Read or program at word index 0..1023. Erase takes a slot number,
 * not a word index: the HAL sends slot * 512 (0 or 512) to the driver. */
int drv_pdm_array_flash_read(drv_pdm_array_inst_t inst, unsigned index, uint32_t *value);
int drv_pdm_array_flash_program(drv_pdm_array_inst_t inst, unsigned index, uint32_t value);
int drv_pdm_array_flash_erase(drv_pdm_array_inst_t inst, unsigned slot);

typedef struct {
    uint32_t audio_caps, diag_caps;
    uint32_t clipped;       /* Sticky output slot mask. */
    uint32_t drops, fifo_peak;
    uint16_t peak[32];      /* Maximum absolute output in 16-bit units. */
    uint16_t spikes[32];    /* Saturating counts per output slot, before host AGC. */
    uint32_t snapshot;      /* Frozen after STOP; cleared by the next START. */
    uint32_t metric_caps, pdm_epoch, pdm_length, pcm_epoch;
    uint16_t pdm_ones[32];  /* Physical inputs; all remaining arrays are output slots. */
    uint16_t window_spikes[32];
    uint32_t first_spike[32], rms_q8[32];
    int32_t dc_q10[32];     /* Signed sum of 1024 S16 samples. */
} drv_pdm_array_meters_t;

int drv_pdm_array_set_polarity(drv_pdm_array_inst_t inst, uint32_t physical_mask);
int drv_pdm_array_get_meters(drv_pdm_array_inst_t inst, drv_pdm_array_meters_t *meters);

typedef struct {
    uint64_t epoch;        /* 48 MHz ticks at frame 0; low 48 bits */
    uint32_t valid;        /* bit 0 epoch, bit 1 apply_frame */
    uint32_t apply_frame;  /* first frame of latest live gain or mute */
} drv_pdm_array_timing_t;

int drv_pdm_array_get_timing(drv_pdm_array_inst_t inst, drv_pdm_array_timing_t *timing);
/* Live only. One physical 16-mic bank may change per 256-frame ramp. */
int drv_pdm_array_set_mute(drv_pdm_array_inst_t inst, uint32_t physical_mask);

/* Per-mic gain, unsigned Q4.12, like a codec's digital volume:
 * DRV_PDM_ARRAY_GAIN_UNITY is 0 dB, 0 mutes, 0xffff is x15.9998 (+24.08 dB);
 * dB = 20 * log10(gain / 4096). The FPGA scales each sample by it,
 * rounding half up before output saturation. Every mic starts at
 * 0 dB when the instance is created, and a gain holds for every capture
 * until changed. */
#define DRV_PDM_ARRAY_GAIN_UNITY 0x1000u

/* Set physical mics first..first + count - 1. Direct while stopped; while
 * capturing, commit together with a 256-frame ramp if supported, else a
 * step. -EBUSY without live gain support or while another ramp is active. */
int drv_pdm_array_set_gain(drv_pdm_array_inst_t inst, uint32_t first, uint32_t count, const uint16_t *gain);
/* Explicit frames: 0 (step), or 64/256/1024 during capture with ramp support.
 * Returns on commit, without waiting for the ramp to finish. */
int drv_pdm_array_set_gain_ramp(drv_pdm_array_inst_t inst, uint32_t first, uint32_t count,
                                const uint16_t *gain, uint32_t frames);
/* Read targets back from the FPGA, not intermediate ramp values. */
int drv_pdm_array_get_gain(drv_pdm_array_inst_t inst, uint32_t first, uint32_t count, uint16_t *gain);

#ifdef __cplusplus
}
#endif

#endif

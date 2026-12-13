#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <unistd.h>

#include "drv_pdm_array.h"

/* Kernel ABI, from drivers/extdrv/pdm_array/inc/pdm_array_ioctl.h in the
 * RT-Smart BSP. Change both together. */
struct pdm_array_info {
    uint32_t mics;
    uint32_t fifo_depth;
    uint32_t rate_count;
    uint32_t rates[8];
    uint32_t sck_hz;
};

struct pdm_array_params {
    uint32_t rate;
    uint32_t format;
    uint32_t channel_mask;
    uint32_t channels;
    uint32_t frame_bytes;
    uint32_t watermark;
};

struct pdm_array_stats {
    uint64_t frames;
    uint64_t fpga_dropped;
    uint64_t bad_frames;
    uint64_t buffer_dropped;
    uint32_t max_fifo_level;
    uint32_t reserved;
};

struct pdm_array_read {
    void *buf;
    uint32_t frames;
    int32_t timeout_ms;
    uint32_t first_index;
    uint32_t reserved;
};

struct pdm_array_gain {
    uint32_t first;
    uint32_t count;
    uint16_t gain[32];
};

#define PDM_ARRAY_IOC_INFO  _IOR('m', 1, struct pdm_array_info)
#define PDM_ARRAY_IOC_START _IOWR('m', 2, struct pdm_array_params)
#define PDM_ARRAY_IOC_STOP  _IO('m', 3)
#define PDM_ARRAY_IOC_STATS _IOR('m', 4, struct pdm_array_stats)
#define PDM_ARRAY_IOC_READ  _IOWR('m', 5, struct pdm_array_read)
#define PDM_ARRAY_IOC_SET_GAIN _IOW('m', 6, struct pdm_array_gain)
#define PDM_ARRAY_IOC_GET_GAIN _IOWR('m', 7, struct pdm_array_gain)

struct drv_pdm_array_inst {
    int fd;
    uint32_t frame_bytes; /* 0 while stopped */
};

static int errno_result(void)
{
    return errno ? -errno : -EIO;
}

int drv_pdm_array_inst_create(int id, drv_pdm_array_inst_t *inst)
{
    struct drv_pdm_array_inst *p;
    char path[32];
    int ret;

    if (!inst || id < 0)
        return -EINVAL;
    *inst = NULL;
    p = calloc(1, sizeof(*p));
    if (!p)
        return -ENOMEM;
    snprintf(path, sizeof(path), "/dev/pdm_array%d", id);
    p->fd = open(path, O_RDONLY);
    if (p->fd < 0) {
        ret = errno_result();
        free(p);
        return ret;
    }
    *inst = p;
    return 0;
}

void drv_pdm_array_inst_destroy(drv_pdm_array_inst_t *inst)
{
    if (!inst || !*inst)
        return;
    close((*inst)->fd); /* closing stops capture */
    free(*inst);
    *inst = NULL;
}

int drv_pdm_array_get_info(drv_pdm_array_inst_t inst, drv_pdm_array_info_t *info)
{
    struct pdm_array_info k;

    if (!inst || !info)
        return -EINVAL;
    if (ioctl(inst->fd, PDM_ARRAY_IOC_INFO, &k))
        return errno_result();
    info->mics = k.mics;
    info->fifo_depth = k.fifo_depth;
    info->rate_count = k.rate_count < DRV_PDM_ARRAY_MAX_RATES ? k.rate_count : DRV_PDM_ARRAY_MAX_RATES;
    memcpy(info->rates, k.rates, sizeof(info->rates));
    info->sck_hz = k.sck_hz;
    return 0;
}

int drv_pdm_array_start(drv_pdm_array_inst_t inst, const drv_pdm_array_cfg_t *cfg,
                        drv_pdm_array_stream_t *stream)
{
    struct pdm_array_params p;

    if (!inst || !cfg)
        return -EINVAL;
    memset(&p, 0, sizeof(p));
    p.rate = cfg->rate;
    p.format = (uint32_t)cfg->format;
    p.channel_mask = cfg->channel_mask;
    p.watermark = cfg->watermark;
    if (ioctl(inst->fd, PDM_ARRAY_IOC_START, &p))
        return errno_result();
    inst->frame_bytes = p.frame_bytes;
    if (stream) {
        stream->channel_mask = p.channel_mask;
        stream->channels = p.channels;
        stream->frame_bytes = p.frame_bytes;
        stream->sample_bytes = p.channels ? p.frame_bytes / p.channels : 0;
        stream->rate = cfg->rate;
        stream->format = cfg->format;
        stream->watermark = p.watermark;
    }
    return 0;
}

int drv_pdm_array_stop(drv_pdm_array_inst_t inst)
{
    if (!inst)
        return -EINVAL;
    inst->frame_bytes = 0;
    return ioctl(inst->fd, PDM_ARRAY_IOC_STOP, 0) ? errno_result() : 0;
}

int drv_pdm_array_read(drv_pdm_array_inst_t inst, void *pcm, uint32_t frames, int timeout_ms,
                       uint32_t *first_index)
{
    struct pdm_array_read r = {.buf = pcm, .frames = frames, .timeout_ms = timeout_ms < 0 ? -1 : timeout_ms};

    if (!inst || !pcm || !frames || frames > INT32_MAX)
        return -EINVAL;
    if (!inst->frame_bytes)
        return -EPIPE;
    if (ioctl(inst->fd, PDM_ARRAY_IOC_READ, &r))
        return errno_result();
    if (first_index && r.frames)
        *first_index = r.first_index;
    return (int)r.frames;
}

int drv_pdm_array_get_stats(drv_pdm_array_inst_t inst, drv_pdm_array_stats_t *stats)
{
    struct pdm_array_stats k;

    if (!inst || !stats)
        return -EINVAL;
    if (ioctl(inst->fd, PDM_ARRAY_IOC_STATS, &k))
        return errno_result();
    stats->frames = k.frames;
    stats->fpga_dropped = k.fpga_dropped;
    stats->bad_frames = k.bad_frames;
    stats->buffer_dropped = k.buffer_dropped;
    stats->max_fifo_level = k.max_fifo_level;
    return 0;
}

int drv_pdm_array_set_gain(drv_pdm_array_inst_t inst, uint32_t first, uint32_t count, const uint16_t *gain)
{
    struct pdm_array_gain k = {.first = first, .count = count};

    if (!inst || !gain || !count || count > 32)
        return -EINVAL;
    memcpy(k.gain, gain, count * sizeof(*gain));
    return ioctl(inst->fd, PDM_ARRAY_IOC_SET_GAIN, &k) ? errno_result() : 0;
}

int drv_pdm_array_get_gain(drv_pdm_array_inst_t inst, uint32_t first, uint32_t count, uint16_t *gain)
{
    struct pdm_array_gain k = {.first = first, .count = count};

    if (!inst || !gain || !count || count > 32)
        return -EINVAL;
    if (ioctl(inst->fd, PDM_ARRAY_IOC_GET_GAIN, &k))
        return errno_result();
    memcpy(gain, k.gain, count * sizeof(*gain));
    return 0;
}

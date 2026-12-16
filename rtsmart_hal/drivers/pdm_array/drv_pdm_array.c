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
    uint32_t order_errors;
};

struct pdm_array_read {
    void *buf;
    uint32_t frames;
    int32_t timeout_ms;
    uint32_t first_index;
    uint32_t reserved;
};

struct pdm_array_start_ext {
    struct pdm_array_params params;
    drv_pdm_array_options_t options;
};


struct pdm_array_gain {
    uint32_t first;
    uint32_t count;
    uint16_t gain[32];
    uint32_t ramp_frames;
};

#define PDM_ARRAY_IOC_INFO  _IOR('m', 1, drv_pdm_array_info_t)
#define PDM_ARRAY_IOC_START _IOWR('m', 2, struct pdm_array_params)
#define PDM_ARRAY_IOC_STOP  _IO('m', 3)
#define PDM_ARRAY_IOC_STATS _IOR('m', 4, struct pdm_array_stats)
#define PDM_ARRAY_IOC_READ  _IOWR('m', 5, struct pdm_array_read)
#define PDM_ARRAY_IOC_SET_GAIN _IOW('m', 6, struct pdm_array_gain)
#define PDM_ARRAY_IOC_GET_GAIN _IOWR('m', 7, struct pdm_array_gain)
#define PDM_ARRAY_IOC_START_EXT _IOWR('m', 8, struct pdm_array_start_ext)
#define PDM_ARRAY_IOC_DETECT _IOR('m', 9, uint32_t)
#define PDM_ARRAY_IOC_POLARITY _IOW('m', 10, uint32_t)
#define PDM_ARRAY_IOC_METERS _IOR('m', 11, drv_pdm_array_meters_t)
struct pdm_array_flash {
    uint32_t op, index, value;
};
#define PDM_ARRAY_IOC_FLASH _IOWR('m', 12, struct pdm_array_flash)
#define PDM_ARRAY_IOC_TIMING _IOR('m', 13, drv_pdm_array_timing_t)
#define PDM_ARRAY_IOC_MUTE _IOW('m', 14, uint32_t)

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
    drv_pdm_array_info_t k = {0};

    if (!inst || !info)
        return -EINVAL;
    if (ioctl(inst->fd, PDM_ARRAY_IOC_INFO, &k))
        return errno_result();
    if (k.device_id != 0xd1 || k.map_version != 4 || !(k.format_mask & 7))
        return -EPROTO;
    if (k.rate_count > DRV_PDM_ARRAY_MAX_RATES)
        k.rate_count = DRV_PDM_ARRAY_MAX_RATES;
    for (uint32_t i = k.rate_count; i < DRV_PDM_ARRAY_MAX_RATES; i++)
        k.rates[i] = 0;
    *info = k;
    return 0;
}

int drv_pdm_array_start(drv_pdm_array_inst_t inst, const drv_pdm_array_cfg_t *cfg,
                        drv_pdm_array_stream_t *stream)
{
    return drv_pdm_array_start_ext(inst, cfg, NULL, stream);
}

int drv_pdm_array_start_ext(drv_pdm_array_inst_t inst, const drv_pdm_array_cfg_t *cfg,
                            const drv_pdm_array_options_t *options, drv_pdm_array_stream_t *stream)
{
    struct pdm_array_start_ext req = {0};
    struct pdm_array_params *p = &req.params;

    if (!inst || !cfg || (options && options->limit_level > 32767))
        return -EINVAL;
    p->rate = cfg->rate;
    p->format = (uint32_t)cfg->format;
    p->channel_mask = cfg->channel_mask;
    p->watermark = cfg->watermark;
    if (options)
        req.options = *options;
    if (ioctl(inst->fd, options ? PDM_ARRAY_IOC_START_EXT : PDM_ARRAY_IOC_START, &req))
        return errno_result();
    inst->frame_bytes = p->frame_bytes;
    if (stream) {
        stream->channel_mask = p->channel_mask;
        stream->channels = p->channels;
        stream->frame_bytes = p->frame_bytes;
        stream->sample_bytes = p->channels ? p->frame_bytes / p->channels : 0;
        stream->rate = cfg->rate;
        stream->format = cfg->format;
        stream->watermark = p->watermark;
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

int drv_pdm_array_set_polarity(drv_pdm_array_inst_t inst, uint32_t physical_mask)
{
    if (!inst)
        return -EINVAL;
    return ioctl(inst->fd, PDM_ARRAY_IOC_POLARITY, &physical_mask) ? errno_result() : 0;
}

int drv_pdm_array_get_timing(drv_pdm_array_inst_t inst, drv_pdm_array_timing_t *timing)
{
    if (!inst || !timing)
        return -EINVAL;
    return ioctl(inst->fd, PDM_ARRAY_IOC_TIMING, timing) ? errno_result() : 0;
}

int drv_pdm_array_set_mute(drv_pdm_array_inst_t inst, uint32_t physical_mask)
{
    if (!inst)
        return -EINVAL;
    return ioctl(inst->fd, PDM_ARRAY_IOC_MUTE, &physical_mask) ? errno_result() : 0;
}

int drv_pdm_array_get_meters(drv_pdm_array_inst_t inst, drv_pdm_array_meters_t *meters)
{
    if (!inst || !meters)
        return -EINVAL;
    return ioctl(inst->fd, PDM_ARRAY_IOC_METERS, meters) ? errno_result() : 0;
}

static int flash_op(drv_pdm_array_inst_t inst, unsigned op, unsigned index, uint32_t *value)
{
    if (!inst || !value || index >= 1024)
        return -EINVAL;
    struct pdm_array_flash req = {op, index, op == 2 ? *value : 0};
    if (ioctl(inst->fd, PDM_ARRAY_IOC_FLASH, &req))
        return errno_result();
    if (op == 1)
        *value = req.value;
    return 0;
}

int drv_pdm_array_flash_read(drv_pdm_array_inst_t inst, unsigned index, uint32_t *value)
{
    return flash_op(inst, 1, index, value);
}

int drv_pdm_array_flash_program(drv_pdm_array_inst_t inst, unsigned index, uint32_t value)
{
    return flash_op(inst, 2, index, &value);
}

int drv_pdm_array_flash_erase(drv_pdm_array_inst_t inst, unsigned slot)
{
    uint32_t unused = 0;
    return slot < 2 ? flash_op(inst, 3, slot * 512, &unused) : -EINVAL;
}

int drv_pdm_array_detect(drv_pdm_array_inst_t inst, uint32_t *disconnected)
{
    if (!inst || !disconnected)
        return -EINVAL;
    return ioctl(inst->fd, PDM_ARRAY_IOC_DETECT, disconnected) ? errno_result() : 0;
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
    stats->order_errors = k.order_errors;
    return 0;
}

int drv_pdm_array_set_gain(drv_pdm_array_inst_t inst, uint32_t first, uint32_t count, const uint16_t *gain)
{
    return drv_pdm_array_set_gain_ramp(inst, first, count, gain, UINT32_MAX);
}

int drv_pdm_array_set_gain_ramp(drv_pdm_array_inst_t inst, uint32_t first, uint32_t count,
                                const uint16_t *gain, uint32_t frames)
{
    struct pdm_array_gain k = {.first = first, .count = count, .ramp_frames = frames};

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

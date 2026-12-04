/* Copyright (c) 2025-2026, Canaan Bright Sight Co., Ltd
 *
 * SPDX-License-Identifier: BSD-2-Clause
 */
#include "k230_ota.h"
#include "k230_ota_ioctl_abi.h"

#include <errno.h>
#include <fcntl.h>
#include <stddef.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/stat.h>
#include <unistd.h>

#define OTA_DEV_PATH "/dev/ota"

#define OTA_IOC_GET_INFO        K230_OTA_IOC_GET_INFO
#define OTA_IOC_BEGIN           K230_OTA_IOC_BEGIN
#define OTA_IOC_ABORT           K230_OTA_IOC_ABORT
#define OTA_IOC_VERIFY_COMMIT   K230_OTA_IOC_VERIFY_COMMIT
#define OTA_IOC_CONFIRM_BOOT    K230_OTA_IOC_CONFIRM_BOOT
#define OTA_IOC_ROLLBACK        K230_OTA_IOC_ROLLBACK
#define OTA_IOC_GET_PROGRESS    K230_OTA_IOC_GET_PROGRESS
#define OTA_IOC_SET_PUBKEY      K230_OTA_IOC_SET_PUBKEY
#define OTA_IOC_REBOOT          K230_OTA_IOC_REBOOT
#define OTA_IOC_FS_LOCK         K230_OTA_IOC_FS_LOCK
#define OTA_IOC_FS_UNLOCK       K230_OTA_IOC_FS_UNLOCK
#define OTA_IOC_FS_REVERT_DONE  K230_OTA_IOC_FS_REVERT_DONE

#define KOTA_PUBKEY_MAX_LEN     264u

struct ota_ioc_pubkey_u {
    uint32_t sig_algo;
    uint32_t key_len;
    uint8_t  key_data[KOTA_PUBKEY_MAX_LEN];
};

/*
 * The public structs are passed straight to ioctl(): keep them byte-identical
 * to ota_uapi.h. Expected sizes/offsets computed from the kernel definitions
 * (natural alignment, not packed):
 *   ota_ioc_slot_info  76 B  (fw_ver_str @12, manifest_sha256 @44)
 *   ota_ioc_info      176 B  (legacy_spl @7, wdt_timeout_sec @8, min_rollback_index @12,
 *                             meta_seq @16, slots @24)
 *   ota_ioc_begin      48 B  (total_size @8, fw_ver_str @16)
 *   ota_ioc_progress   64 B  (target_slot @56)
 *   ota_ioc_result     12 B  (target_slot @8, flags @9)
 *   ota_ioc_pubkey    272 B
 */
_Static_assert(sizeof(k230_ota_slot_info_t) == 76, "ota_ioc_slot_info size");
_Static_assert(offsetof(k230_ota_slot_info_t, fw_ver_str) == 12, "slot_info.fw_ver_str");
_Static_assert(offsetof(k230_ota_slot_info_t, manifest_sha256) == 44, "slot_info.manifest_sha256");
_Static_assert(sizeof(k230_ota_info_t) == 176, "ota_ioc_info size");
_Static_assert(offsetof(k230_ota_info_t, legacy_spl) == 7, "info.legacy_spl");
_Static_assert(offsetof(k230_ota_info_t, wdt_timeout_sec) == 8, "info.wdt_timeout_sec");
_Static_assert(offsetof(k230_ota_info_t, min_rollback_index) == 12, "info.min_rollback_index");
_Static_assert(offsetof(k230_ota_info_t, meta_seq) == 16, "info.meta_seq");
_Static_assert(offsetof(k230_ota_info_t, slots) == 24, "info.slots");
_Static_assert(sizeof(k230_ota_opts_t) == 48, "ota_ioc_begin size");
_Static_assert(offsetof(k230_ota_opts_t, total_size) == 8, "begin.total_size");
_Static_assert(offsetof(k230_ota_opts_t, fw_ver_str) == 16, "begin.fw_ver_str");
_Static_assert(sizeof(k230_ota_progress_t) == 64, "ota_ioc_progress size");
_Static_assert(offsetof(k230_ota_progress_t, target_slot) == 56, "progress.target_slot");
_Static_assert(sizeof(k230_ota_commit_result_t) == 12, "ota_ioc_result size");
_Static_assert(offsetof(k230_ota_commit_result_t, target_slot) == 8, "result.target_slot");
_Static_assert(offsetof(k230_ota_commit_result_t, flags) == 9, "result.flags");
_Static_assert(sizeof(struct ota_ioc_pubkey_u) == 272, "ota_ioc_pubkey size");

/* ota_fs_overlay.c */
struct ota_fs_stager;
typedef k230_ota_err_t (*ota_fs_verify_fn)(void *arg, k230_ota_commit_result_t *res);
struct ota_fs_stager *ota_fs_stager_new(void);
void           ota_fs_stager_set_low_space(struct ota_fs_stager *st, int enable);
void           ota_fs_stager_discard(struct ota_fs_stager *st);
void           ota_fs_stager_free(struct ota_fs_stager *st);
int            ota_fs_stager_needed(const struct ota_fs_stager *st);
k230_ota_err_t ota_fs_stager_feed(struct ota_fs_stager *st, const uint8_t *buf, size_t len);
k230_ota_err_t ota_fs_stager_commit(struct ota_fs_stager *st, ota_fs_verify_fn verify, void *arg,
                                    k230_ota_commit_result_t *kres, int *kernel_committed);
k230_ota_err_t ota_fs_confirm(k230_ota_err_t (*kconfirm)(void));
k230_ota_err_t ota_fs_rollback(k230_ota_err_t (*krollback)(void));

extern int utils_reboot(void);

struct k230_ota_ctx {
    int            fd;
    uint64_t       total_written;
    int            committed;   /* VERIFY_COMMIT succeeded */
    k230_ota_err_t write_err;   /* sticky: first failed write */
    struct ota_fs_stager *stager;
};

/* Kernel convention: ioctl()/write() return -1 with a POSIX errno. EPERM is
 * call-specific and handled at the call sites. EAGAIN: BEGIN / VERIFY_COMMIT
 * while an FS overlay revert (FS_REVERT) is still pending. */
static k230_ota_err_t ota_errno_to_err(int err_no)
{
    switch (err_no) {
    case EAGAIN:
    case EBUSY:      return K230_OTA_ERR_BUSY;
    case EINVAL:     return K230_OTA_ERR_INVALID_ARG;
    case ENOSYS:
    case ENOTTY:
    case EOPNOTSUPP: return K230_OTA_ERR_UNSUPPORTED;
    case ENOMEM:
    case ENOSPC:     return K230_OTA_ERR_NO_SPACE;
    default:         return K230_OTA_ERR_IO;
    }
}

static int ota_open_dev(int flags, k230_ota_err_t *err)
{
    int fd = open(OTA_DEV_PATH, flags, 0);
    if (fd < 0)
        *err = (errno == ENOENT || errno == ENODEV || errno == ENXIO)
             ? K230_OTA_ERR_UNSUPPORTED : ota_errno_to_err(errno);
    return fd;
}

k230_ota_err_t k230_ota_get_info(k230_ota_info_t *info)
{
    k230_ota_err_t err = K230_OTA_OK;
    int fd, ret, e;

    if (!info)
        return K230_OTA_ERR_INVALID_ARG;

    fd = ota_open_dev(O_RDONLY, &err);
    if (fd < 0)
        return err;

    memset(info, 0, sizeof(*info));
    ret = ioctl(fd, OTA_IOC_GET_INFO, info);
    e = errno;
    close(fd);

    return (ret == 0) ? K230_OTA_OK : ota_errno_to_err(e);
}

/* OTA_IOC_CONFIRM_BOOT alone (metadata only) */
static k230_ota_err_t ota_kernel_confirm(void)
{
    k230_ota_err_t err = K230_OTA_OK;
    int fd, ret, e;

    fd = ota_open_dev(O_RDWR, &err);
    if (fd < 0)
        return err;
    ret = ioctl(fd, OTA_IOC_CONFIRM_BOOT, NULL);
    e = errno;
    close(fd);
    if (ret == 0)
        return K230_OTA_OK;
    if (e == EPERM) {
        fprintf(stderr, "[k230_ota] confirm: refused, the booted slot was rolled back (reboot first)\n");
        return K230_OTA_ERR_NOT_CONFIRMED;
    }
    return (e == EIO) ? K230_OTA_ERR_META_COMMIT : ota_errno_to_err(e);
}

/* Recovery attempt, overlay check, kernel confirm and FS finalize run under
 * the overlay lock (ota_fs_overlay.c: ota_fs_confirm). */
k230_ota_err_t k230_ota_confirm_boot(void)
{
    return ota_fs_confirm(ota_kernel_confirm);
}

/*
 * Cross-process lock for ota_fs_overlay.c (OTA_FS_XLOCK). The kernel owns it
 * per pid and hands a dead owner's lock to the next caller, so a crashed
 * process cannot wedge recovery. ota_fs_overlay.c calls these with its own
 * mutex held, so one lock fd per process is enough.
 */
#define OTA_FS_XLOCK_WAIT_MS    120000u  /* the RT-Smart boot hook waits as long */
#define OTA_FS_XLOCK_POLL_MS    20u

static int g_fs_xlock_fd = -1;

k230_ota_err_t ota_fs_xlock(void)
{
    k230_ota_err_t err = K230_OTA_OK;
    unsigned waited = 0;
    int fd, e;

    fd = ota_open_dev(O_RDONLY, &err);
    if (fd < 0)
        return (err == K230_OTA_ERR_UNSUPPORTED) ? K230_OTA_OK : err; /* no /dev/ota */
    for (;;) {
        if (ioctl(fd, OTA_IOC_FS_LOCK, NULL) == 0) {
            g_fs_xlock_fd = fd;
            if (waited)
                fprintf(stderr, "[k230_ota] fs: overlay lock acquired after %u ms\n", waited);
            return K230_OTA_OK;
        }
        e = errno;
        if (e == ENOSYS || e == ENOTTY || e == EINVAL) {
            close(fd); /* kernel predates OTA_IOC_FS_LOCK: in-process locking only */
            return K230_OTA_OK;
        }
        if (e != EBUSY) {
            close(fd);
            return ota_errno_to_err(e);
        }
        if (waited >= OTA_FS_XLOCK_WAIT_MS) {
            close(fd);
            fprintf(stderr, "[k230_ota] fs: another process held the overlay lock for %u s; giving up\n",
                    OTA_FS_XLOCK_WAIT_MS / 1000u);
            return K230_OTA_ERR_BUSY;
        }
        if (waited == 0)
            fprintf(stderr, "[k230_ota] fs: waiting for another process's overlay operation\n");
        usleep(OTA_FS_XLOCK_POLL_MS * 1000u);
        waited += OTA_FS_XLOCK_POLL_MS;
    }
}

void ota_fs_xunlock(void)
{
    if (g_fs_xlock_fd < 0)
        return;
    (void)ioctl(g_fs_xlock_fd, OTA_IOC_FS_UNLOCK, NULL);
    close(g_fs_xlock_fd);
    g_fs_xlock_fd = -1;
}

/*
 * Called by ota_fs_overlay.c (overlay lock held) once every root was reverted:
 * clear OTA_GFLAG_FS_REVERT, which blocks BEGIN/VERIFY_COMMIT (EAGAIN) until
 * then. OTA_IOC_FS_REVERT_DONE clears only that request, in any boot state;
 * CONFIRM_BOOT cannot be used for it because it refuses (EPERM) on a BAD
 * fallback slot, which would leave no way to start an update until a reboot.
 * A kernel without the ioctl has no BEGIN gate either: there CONFIRM_BOOT
 * clears the flag on a GOOD slot (CONFIRM on a TRIAL slot would accept the
 * firmware trial), and on any other slot the flag is left, as it always was.
 */
k230_ota_err_t ota_fs_clear_revert_flag(void)
{
    k230_ota_err_t err = K230_OTA_OK;
    k230_ota_info_t info;
    int fd, ret, e;

    fd = ota_open_dev(O_RDWR, &err);
    if (fd < 0)
        return err;
    ret = ioctl(fd, OTA_IOC_FS_REVERT_DONE, NULL);
    e = errno;
    close(fd);
    if (ret == 0)
        return K230_OTA_OK;
    if (e != ENOTTY && e != EINVAL && e != ENOSYS)
        return (e == EIO) ? K230_OTA_ERR_META_COMMIT : ota_errno_to_err(e);

    err = k230_ota_get_info(&info);
    if (err != K230_OTA_OK)
        return err;
    if (!(info.fs_flags & K230_OTA_INFO_FLAG_FS_REVERT))
        return K230_OTA_OK;
    if (!info.legacy_spl && info.slots[info.booted_slot & 1].state != K230_OTA_SLOT_GOOD)
        return K230_OTA_OK;
    return ota_kernel_confirm();
}

/*
 * Called by ota_fs_overlay.c (overlay lock held) on a v2 GOOD slot after an
 * FS-only package that installed nothing: disarm its OTA_GFLAG_FS_TRIAL.
 * CONFIRM_BOOT clears it on a GOOD slot whose fs_slot is the booted one.
 */
k230_ota_err_t ota_fs_disarm_trial(void)
{
    return ota_kernel_confirm();
}

/* OTA_IOC_ROLLBACK alone (metadata only) */
static k230_ota_err_t ota_kernel_rollback(void)
{
    k230_ota_err_t err = K230_OTA_OK;
    int fd, ret, e;

    fd = ota_open_dev(O_RDWR, &err);
    if (fd < 0)
        return err;

    ret = ioctl(fd, OTA_IOC_ROLLBACK, NULL);
    e = errno;
    close(fd);

    if (ret != 0) {
        switch (e) {
        case EINVAL: return K230_OTA_ERR_NO_GOOD_PEER;   /* peer slot is not GOOD */
        case EIO:    return K230_OTA_ERR_META_COMMIT;    /* metadata write failed */
        default:     return ota_errno_to_err(e);
        }
    }
    return K230_OTA_OK;
}

/* Called by ota_fs_overlay.c (overlay lock held) only on a v2 GOOD slot whose
 * FS-only trial is armed: the kernel turns it into OTA_GFLAG_FS_REVERT. */
k230_ota_err_t ota_fs_request_revert(void)
{
    return ota_kernel_rollback();
}

/* Kernel rollback, then the revert of the abandoned slot's overlays, under
 * the overlay lock (ota_fs_overlay.c: ota_fs_rollback). */
k230_ota_err_t k230_ota_rollback(void)
{
    return ota_fs_rollback(ota_kernel_rollback);
}

k230_ota_err_t k230_ota_set_pubkey(k230_ota_sig_algo_t algo, const void *key_data, size_t key_len)
{
    struct ota_ioc_pubkey_u pk;
    k230_ota_err_t err = K230_OTA_OK;
    int fd, ret, e;

    /* Keys cannot be cleared (the kernel latches the first key per boot). */
    if (algo == K230_OTA_SIG_NONE || key_len == 0 || !key_data || key_len > KOTA_PUBKEY_MAX_LEN)
        return K230_OTA_ERR_INVALID_ARG;

    memset(&pk, 0, sizeof(pk));
    pk.sig_algo = (uint32_t)algo;
    pk.key_len = (uint32_t)key_len;
    memcpy(pk.key_data, key_data, key_len);

    fd = ota_open_dev(O_RDWR, &err);
    if (fd < 0)
        return err;

    ret = ioctl(fd, OTA_IOC_SET_PUBKEY, &pk);
    e = errno;
    close(fd);
    if (ret == 0)
        return K230_OTA_OK;
    if (e == EPERM) {
        fprintf(stderr, "[k230_ota] set_pubkey: refused, a key is compiled in or was already "
                "installed this boot\n");
        return K230_OTA_ERR_BUSY;
    }
    return ota_errno_to_err(e);
}

k230_ota_err_t k230_ota_set_pubkey_file(k230_ota_sig_algo_t algo, const char *pubkey_path)
{
    uint8_t buf[KOTA_PUBKEY_MAX_LEN + 1];
    size_t total = 0;
    int fd;

    if (algo == K230_OTA_SIG_NONE || !pubkey_path)
        return K230_OTA_ERR_INVALID_ARG;

    fd = open(pubkey_path, O_RDONLY, 0);
    if (fd < 0)
        return K230_OTA_ERR_IO;
    while (total < sizeof(buf)) {
        ssize_t n = read(fd, buf + total, sizeof(buf) - total);
        if (n < 0 && errno == EINTR)
            continue;
        if (n < 0) {
            close(fd);
            return K230_OTA_ERR_IO;
        }
        if (n == 0)
            break;
        total += (size_t)n;
    }
    close(fd);
    if (total == 0 || total > KOTA_PUBKEY_MAX_LEN)
        return K230_OTA_ERR_INVALID_ARG;

    return k230_ota_set_pubkey(algo, buf, total);
}

k230_ota_err_t k230_ota_reboot(void)
{
    k230_ota_err_t err = K230_OTA_OK;
    int fd = ota_open_dev(O_RDWR, &err);

    if (fd >= 0) {
        int ret = ioctl(fd, OTA_IOC_REBOOT, NULL);
        int e = errno;
        close(fd);
        if (ret == 0) {
            /* The kernel flushed OTA storage and is resetting the SoC. */
            sleep(2);
            fprintf(stderr, "[k230_ota] reboot: SoC reset did not happen, forcing it\n");
        } else if (e != ENOSYS && e != ENOTTY && e != EINVAL) {
            fprintf(stderr, "[k230_ota] reboot: kernel flush/reset failed (errno=%d), not rebooting\n", e);
            return ota_errno_to_err(e);
        } else {
            fprintf(stderr, "[k230_ota] reboot: OTA_IOC_REBOOT unsupported, using direct reset\n");
        }
    }

    /* Legacy path: musl sync() is a no-op here, so this relies on the
     * kernel having written OTA metadata synchronously. */
    sync();
    usleep(100 * 1000);
    if (utils_reboot() != 0)
        return K230_OTA_ERR_IO;
    return K230_OTA_OK;
}

k230_ota_t *k230_ota_begin(const k230_ota_opts_t *opts, k230_ota_err_t *err)
{
    k230_ota_t *ctx;
    k230_ota_opts_t local_opts;
    k230_ota_err_t e = K230_OTA_OK;

    if (err)
        *err = K230_OTA_OK;

    /*
     * The kernel refuses sessions (EAGAIN) while an FS overlay revert is
     * pending, and no longer clears the request at commit: perform it first.
     * k230_ota_fs_recover() resolves every root, not only those this package
     * targets, and clears the request only once all of them are reverted.
     */
    {
        k230_ota_info_t info;

        if (k230_ota_get_info(&info) == K230_OTA_OK && (info.fs_flags & K230_OTA_INFO_FLAG_FS_REVERT)) {
            e = k230_ota_fs_recover();
            if (e != K230_OTA_OK) {
                fprintf(stderr, "[k230_ota] begin: the pending FS overlay revert failed (%s); "
                        "fix it with k230_ota_fs_recover() before updating\n", k230_ota_err_str(e));
                if (err)
                    *err = e;
                return NULL;
            }
        }
    }

    ctx = (k230_ota_t *)calloc(1, sizeof(*ctx));
    if (ctx)
        ctx->stager = ota_fs_stager_new();
    if (!ctx || !ctx->stager) {
        free(ctx);
        if (err)
            *err = K230_OTA_ERR_NO_SPACE;
        return NULL;
    }

    ctx->fd = ota_open_dev(O_RDWR, &e);
    if (ctx->fd < 0)
        goto fail;

    if (lseek(ctx->fd, 0, SEEK_SET) < 0) {
        e = ota_errno_to_err(errno);
        goto fail;
    }

    memset(&local_opts, 0, sizeof(local_opts));
    if (opts)
        local_opts = *opts;
    if (local_opts.flags & K230_OTA_FLAG_FS_LOW_SPACE) {
        /* Also forwarded to kernel as OTA_BEGIN_FLAG_FS_NO_TRIAL (same bit) so
         * low-space FS-only updates without backups do not arm FS-only trial. */
        ota_fs_stager_set_low_space(ctx->stager, 1);
    }

    if (ioctl(ctx->fd, OTA_IOC_BEGIN, &local_opts) != 0) {
        int en = errno;
        if (en == EPERM) {
            fprintf(stderr, "[k230_ota] begin: refused: the booted slot is an unconfirmed trial (confirm or roll back first) or was rolled back (reboot first)\n");
            e = K230_OTA_ERR_NOT_CONFIRMED;
        } else if (en == EAGAIN) {
            fprintf(stderr, "[k230_ota] begin: refused: an FS overlay revert is still pending "
                    "(run k230_ota_fs_recover() / 'ota fs-recover', or reboot)\n");
            e = K230_OTA_ERR_BUSY;
        } else {
            e = ota_errno_to_err(en);
        }
        goto fail;
    }
    return ctx;

fail:
    if (ctx->fd >= 0)
        close(ctx->fd);
    ota_fs_stager_free(ctx->stager);
    free(ctx);
    if (err)
        *err = e;
    return NULL;
}

k230_ota_err_t k230_ota_get_progress(k230_ota_t *ctx, k230_ota_progress_t *prog)
{
    k230_ota_err_t err = K230_OTA_OK;
    int fd;
    int close_fd = 0;
    int ret, e;

    if (!prog)
        return K230_OTA_ERR_INVALID_ARG;

    if (ctx && ctx->fd >= 0) {
        fd = ctx->fd;
    } else {
        fd = ota_open_dev(O_RDONLY, &err);
        if (fd < 0)
            return err;
        close_fd = 1;
    }

    memset(prog, 0, sizeof(*prog));
    ret = ioctl(fd, OTA_IOC_GET_PROGRESS, prog);
    e = errno;
    if (close_fd)
        close(fd);

    return (ret == 0) ? K230_OTA_OK : ota_errno_to_err(e);
}

k230_ota_err_t k230_ota_write(k230_ota_t *ctx, const void *buf, size_t size)
{
    const uint8_t *p = (const uint8_t *)buf;
    size_t remaining = size;
    k230_ota_err_t err;

    if (!ctx || ctx->fd < 0 || !buf || size == 0)
        return K230_OTA_ERR_INVALID_ARG;
    if (ctx->committed)
        return K230_OTA_ERR_INVALID_ARG;
    if (ctx->write_err != K230_OTA_OK)
        return ctx->write_err;

    while (remaining > 0) {
        ssize_t n = write(ctx->fd, p, remaining);
        if (n < 0 && errno == EINTR)
            continue;
        if (n <= 0) {
            int e = (n < 0) ? errno : EIO;
            k230_ota_progress_t prog;
            if (k230_ota_get_progress(ctx, &prog) == K230_OTA_OK && prog.last_error != 0)
                err = (k230_ota_err_t)prog.last_error;
            else
                err = ota_errno_to_err(e);
            ctx->write_err = err;
            return err;
        }
        /* Same bytes the kernel accepted: extract FS bundles from them. */
        err = ota_fs_stager_feed(ctx->stager, p, (size_t)n);
        if (err != K230_OTA_OK) {
            ctx->write_err = err;
            return err;
        }
        p += (size_t)n;
        remaining -= (size_t)n;
        ctx->total_written += (uint64_t)n;
    }
    return K230_OTA_OK;
}

static k230_ota_err_t ota_verify_commit(void *arg, k230_ota_commit_result_t *res)
{
    k230_ota_t *ctx = (k230_ota_t *)arg;
    k230_ota_commit_result_t r;
    int ret, e;

    memset(&r, 0, sizeof(r));
    ret = ioctl(ctx->fd, OTA_IOC_VERIFY_COMMIT, &r);
    e = errno;
    *res = r;
    if (ret == 0)
        return K230_OTA_OK;
    if (e == EAGAIN) {
        /* FS staging is discarded on this failure; only a fresh session may commit. */
        ctx->write_err = K230_OTA_ERR_BUSY;
        return ctx->write_err;
    }
    if (r.error != 0)
        return (k230_ota_err_t)r.error;
    return ota_errno_to_err(e);
}

static void ota_report_result(const k230_ota_commit_result_t *r)
{
    if (r->flags & K230_OTA_RESULT_FLAG_SPL_SKIPPED)
        fprintf(stderr, "[k230_ota] warning: the package SPL differs from the installed one and was "
                "NOT written (set K230_OTA_FLAG_ALLOW_SPL to update it)\n");
    if (r->flags & K230_OTA_RESULT_FLAG_LEGACY_META)
        fprintf(stderr, "[k230_ota] warning: running SPL predates OTA v2; slot %c will boot without "
                "trial boot or automatic rollback\n", (r->target_slot & 1) ? 'B' : 'A');
}

k230_ota_err_t k230_ota_commit(k230_ota_t *ctx, k230_ota_commit_result_t *res)
{
    k230_ota_commit_result_t kres;
    k230_ota_err_t err;
    int kcommitted = 0;

    memset(&kres, 0, sizeof(kres));
    if (res)
        memset(res, 0, sizeof(*res));
    if (!ctx || ctx->fd < 0 || ctx->committed)
        return K230_OTA_ERR_INVALID_ARG;

    if (ctx->write_err != K230_OTA_OK) {
        err = ctx->write_err;
    } else if (ota_fs_stager_needed(ctx->stager)) {
        /* STAGED journal -> VERIFY_COMMIT -> journaled FS swap */
        err = ota_fs_stager_commit(ctx->stager, ota_verify_commit, ctx, &kres, &kcommitted);
    } else {
        err = ota_verify_commit(ctx, &kres);
        kcommitted = (err == K230_OTA_OK);
    }

    if (kcommitted) {
        ctx->committed = 1;
        ota_report_result(&kres);
    }
    if (err != K230_OTA_OK && kres.error == 0)
        kres.error = err;
    if (res)
        *res = kres;
    return err;
}

void k230_ota_abort(k230_ota_t *ctx)
{
    if (!ctx)
        return;
    /* Drop the staging (unless handed to a journal) while the kernel session
     * still keeps other processes from starting one: after ABORT another
     * session may claim <root>/.ota, and its tree is not ours to delete. */
    ota_fs_stager_discard(ctx->stager);
    if (ctx->fd >= 0) {
        if (!ctx->committed)
            (void)ioctl(ctx->fd, OTA_IOC_ABORT, NULL);
        close(ctx->fd);
    }
    ota_fs_stager_free(ctx->stager);
    free(ctx);
}

k230_ota_err_t k230_ota_apply_file(const char *image_path,
                                   size_t chunk_size,
                                   const k230_ota_opts_t *opts,
                                   k230_ota_progress_cb_t cb,
                                   void *user_data,
                                   k230_ota_commit_result_t *res)
{
    struct stat st;
    k230_ota_opts_t local_opts;
    k230_ota_t *ctx = NULL;
    uint8_t *buf = NULL;
    int fd_img = -1;
    ssize_t rd;
    k230_ota_err_t err = K230_OTA_OK;
    k230_ota_progress_t prog;

    if (res)
        memset(res, 0, sizeof(*res));
    if (!image_path || chunk_size == 0)
        return K230_OTA_ERR_INVALID_ARG;

    fd_img = open(image_path, O_RDONLY, 0);
    if (fd_img < 0)
        return K230_OTA_ERR_IO;

    memset(&local_opts, 0, sizeof(local_opts));
    if (opts)
        local_opts = *opts;
    if (local_opts.total_size == 0 && fstat(fd_img, &st) == 0 && st.st_size > 0)
        local_opts.total_size = (uint64_t)st.st_size;

    buf = (uint8_t *)malloc(chunk_size);
    if (!buf) {
        err = K230_OTA_ERR_NO_SPACE;
        goto exit;
    }

    ctx = k230_ota_begin(&local_opts, &err);
    if (!ctx)
        goto exit;

    for (;;) {
        rd = read(fd_img, buf, chunk_size);
        if (rd < 0 && errno == EINTR)
            continue;
        if (rd <= 0)
            break;
        err = k230_ota_write(ctx, buf, (size_t)rd);
        if (err != K230_OTA_OK)
            goto exit;
        if (cb && k230_ota_get_progress(ctx, &prog) == K230_OTA_OK && cb(&prog, user_data) != 0) {
            err = K230_OTA_ERR_CANCELLED;
            goto exit;
        }
    }
    if (rd < 0) {
        err = K230_OTA_ERR_IO;
        goto exit;
    }

    err = k230_ota_commit(ctx, res);
    if (err == K230_OTA_OK &&
        cb && k230_ota_get_progress(ctx, &prog) == K230_OTA_OK)
        (void)cb(&prog, user_data); /* final report; too late to cancel */

exit:
    if (ctx)
        k230_ota_abort(ctx); /* aborts the kernel session unless committed */
    if (fd_img >= 0)
        close(fd_img);
    free(buf);
    return err;
}

const char *k230_ota_err_str(k230_ota_err_t err)
{
    switch (err) {
    case K230_OTA_OK:                 return "OK";
    case K230_OTA_ERR_INVALID_ARG:    return "INVALID_ARG";
    case K230_OTA_ERR_BUSY:           return "BUSY";
    case K230_OTA_ERR_IO:             return "IO_ERROR";
    case K230_OTA_ERR_BAD_MAGIC:      return "BAD_MAGIC";
    case K230_OTA_ERR_BAD_CRC:        return "BAD_CRC";
    case K230_OTA_ERR_BAD_SIGNATURE:  return "BAD_SIGNATURE";
    case K230_OTA_ERR_BOARD_MISMATCH: return "BOARD_MISMATCH";
    case K230_OTA_ERR_ROLLBACK_DENY:  return "ROLLBACK_DENIED";
    case K230_OTA_ERR_NO_SPACE:       return "NO_SPACE";
    case K230_OTA_ERR_TRUNCATED:      return "TRUNCATED_IMAGE";
    case K230_OTA_ERR_SHA256:         return "SHA256_MISMATCH";
    case K230_OTA_ERR_META_COMMIT:    return "META_COMMIT_FAILED";
    case K230_OTA_ERR_NO_GOOD_PEER:   return "NO_GOOD_PEER_SLOT";
    case K230_OTA_ERR_NOT_STARTED:    return "SESSION_NOT_STARTED";
    case K230_OTA_ERR_UNSUPPORTED:    return "UNSUPPORTED_MEDIUM";
    case K230_OTA_ERR_NOT_CONFIRMED:  return "NOT_CONFIRMED";
    case K230_OTA_ERR_CANCELLED:      return "CANCELLED";
    case K230_OTA_ERR_FS_DEFERRED:    return "FS_OVERLAY_DEFERRED";
    default:                          return "UNKNOWN";
    }
}

const char *k230_ota_slot_state_str(uint8_t state)
{
    switch (state) {
    case K230_OTA_SLOT_EMPTY: return "EMPTY";
    case K230_OTA_SLOT_TRIAL: return "TRIAL";
    case K230_OTA_SLOT_GOOD:  return "GOOD";
    case K230_OTA_SLOT_BAD:   return "BAD";
    default:                  return "UNKNOWN";
    }
}

/* ==================== Legacy v1 Compatibility Wrappers ==================== */

k230_ota_t *k230_ota_create(void)
{
    k230_ota_err_t err;
    k230_ota_t *ctx = k230_ota_begin(NULL, &err);
    if (!ctx)
        fprintf(stderr, "[k230_ota] begin failed: %s (%d)\n", k230_ota_err_str(err), err);
    return ctx;
}

int k230_ota_update(k230_ota_t *ctx, const void *buf, size_t size)
{
    k230_ota_err_t err = k230_ota_write(ctx, buf, size);
    if (err != K230_OTA_OK) {
        fprintf(stderr, "[k230_ota] write failed: %s (%d)\n", k230_ota_err_str(err), err);
        return (int)err;
    }
    return 0;
}

/* v1 callers finalized the update by closing the device: commit here. The
 * kernel validates completeness, so a truncated stream still fails safely. */
void k230_ota_destroy(k230_ota_t *ctx)
{
    if (!ctx)
        return;
    if (!ctx->committed && ctx->total_written > 0) {
        if (ctx->write_err != K230_OTA_OK) {
            fprintf(stderr, "[k230_ota] destroy: not committing, a write failed (%s)\n",
                    k230_ota_err_str(ctx->write_err));
        } else {
            k230_ota_commit_result_t res;
            k230_ota_err_t err = k230_ota_commit(ctx, &res);
            if (err == K230_OTA_OK)
                printf("[k230_ota] OTA committed to slot %c (fw_version=%u); reboot to activate\n",
                       (res.target_slot & 1) ? 'B' : 'A', res.new_fw_version);
            else
                fprintf(stderr, "[k230_ota] OTA commit failed: %s (%d)\n", k230_ota_err_str(err), err);
        }
    }
    k230_ota_abort(ctx);
}

int k230_ota_write_file(const char *image_path, size_t chunk_size)
{
    k230_ota_err_t err = k230_ota_apply_file(image_path, chunk_size, NULL, NULL, NULL, NULL);
    return (err == K230_OTA_OK) ? 0 : (int)err;
}

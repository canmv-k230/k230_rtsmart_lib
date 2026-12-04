/* Copyright (c) 2025-2026, Canaan Bright Sight Co., Ltd
 *
 * SPDX-License-Identifier: BSD-2-Clause
 */
#pragma once

#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

typedef struct k230_ota_ctx k230_ota_t;

typedef enum {
    K230_OTA_OK                 = 0,
    K230_OTA_ERR_INVALID_ARG    = -1,
    K230_OTA_ERR_BUSY           = -2,
    K230_OTA_ERR_IO             = -3,
    K230_OTA_ERR_BAD_MAGIC      = -4,
    K230_OTA_ERR_BAD_CRC        = -5,
    K230_OTA_ERR_BAD_SIGNATURE  = -6,
    K230_OTA_ERR_BOARD_MISMATCH = -7,
    K230_OTA_ERR_ROLLBACK_DENY  = -8,
    K230_OTA_ERR_NO_SPACE       = -9,
    K230_OTA_ERR_TRUNCATED      = -10,
    K230_OTA_ERR_SHA256         = -11,
    K230_OTA_ERR_META_COMMIT    = -12,
    K230_OTA_ERR_NO_GOOD_PEER   = -13,
    K230_OTA_ERR_NOT_STARTED    = -14,
    K230_OTA_ERR_UNSUPPORTED    = -15,
    K230_OTA_ERR_NOT_CONFIRMED  = -16, /* Booted slot is TRIAL: confirm or roll back first */
    /* HAL-only codes (never returned by the kernel) */
    K230_OTA_ERR_CANCELLED      = -17, /* Progress callback returned nonzero; session aborted */
    K230_OTA_ERR_FS_DEFERRED    = -18, /* Confirm refused: the booted slot's FS overlay
                                        * is still not fully installed. */
} k230_ota_err_t;

typedef enum {
    K230_OTA_SLOT_EMPTY = 0,
    K230_OTA_SLOT_TRIAL = 1,
    K230_OTA_SLOT_GOOD  = 2,
    K230_OTA_SLOT_BAD   = 3,
} k230_ota_slot_state_t;

typedef enum {
    K230_OTA_BOOT_NORMAL            = 0,
    K230_OTA_BOOT_TRIAL             = 1,
    K230_OTA_BOOT_FALLBACK_LOAD_ERR = 2,
    K230_OTA_BOOT_FALLBACK_TRIES    = 3,
    K230_OTA_BOOT_FACTORY_DEFAULT   = 4,
} k230_ota_boot_reason_t;

typedef enum {
    K230_OTA_STAGE_IDLE       = 0,
    K230_OTA_STAGE_HEADER     = 1,
    K230_OTA_STAGE_WRITING    = 2,
    K230_OTA_STAGE_VERIFYING  = 3,
    K230_OTA_STAGE_COMMITTING = 4,
    K230_OTA_STAGE_DONE       = 5,
    K230_OTA_STAGE_FAILED     = 6,
} k230_ota_stage_t;

/* Option flags for k230_ota_begin / k230_ota_apply_file */
#define K230_OTA_FLAG_DISABLE_WDT   (1u << 0)
#define K230_OTA_FLAG_ALLOW_SPL     (1u << 1)
#define K230_OTA_FLAG_ALLOW_PARTIAL (1u << 2)
#define K230_OTA_FLAG_REQUIRE_SIG   (1u << 3)
/* HAL-only: stage KFS1 overlays in RAM and apply in-place without .ota/backup
 * (for nearly-full filesystems; trades FS rollback for minimal free-space need) */
#define K230_OTA_FLAG_FS_LOW_SPACE  (1u << 4)

/* k230_ota_info_t.fs_flags (FS-only trial-boot / auto-revert state) */
#define K230_OTA_INFO_FLAG_FS_TRIAL      (1u << 0) /* FS-only trial armed in metadata (pending or running) */
#define K230_OTA_INFO_FLAG_FS_REVERT     (1u << 1) /* FS-only trial exhausted/rolled back: revert files */
#define K230_OTA_INFO_FLAG_FS_TRIAL_BOOT (1u << 2) /* THIS boot is an unconfirmed FS-only trial */

/* k230_ota_commit_result_t.flags (kernel flags plus userspace overlay status) */
#define K230_OTA_RESULT_FLAG_SPL_WRITTEN (1u << 0) /* SPL component was installed */
#define K230_OTA_RESULT_FLAG_SPL_SKIPPED (1u << 1) /* SPL differed, ALLOW_SPL not set: skipped (warning) */
#define K230_OTA_RESULT_FLAG_LEGACY_META (1u << 2) /* Pre-v2 SPL: v1 metadata, no trial/rollback */
#define K230_OTA_RESULT_FLAG_FS_STAGED   (1u << 3) /* HAL: overlay staged for the target slot's first boot */

typedef enum {
    K230_OTA_SIG_NONE        = 0,
    K230_OTA_SIG_ECDSA_P256  = 1,
    K230_OTA_SIG_RSA2048_PSS = 2,
    K230_OTA_SIG_SM2         = 3,
} k230_ota_sig_algo_t;

/* The structs below mirror the kernel ota_uapi.h ioctl payloads byte-for-byte. */

typedef struct {
    uint8_t  state;             /* k230_ota_slot_state_t */
    uint8_t  tries_left;
    uint16_t flags;
    uint32_t fw_version;
    uint32_t rollback_index;
    char     fw_ver_str[32];
    uint8_t  manifest_sha256[32]; /* SHA-256 of the 4096 B KOTA header installed in this slot */
} k230_ota_slot_info_t;         /* 76 bytes */

typedef struct {
    uint8_t  booted_slot;       /* 0 = A, 1 = B */
    uint8_t  target_slot;       /* 1 - booted_slot */
    uint8_t  preferred_slot;
    uint8_t  boot_reason;       /* k230_ota_boot_reason_t */
    uint8_t  wdt0_armed;
    uint8_t  atag_valid;
    uint8_t  boot_medium;
    uint8_t  legacy_spl;        /* 1: running SPL predates OTA v2 (no trial/rollback) */
    uint16_t wdt_timeout_sec;
    uint16_t fs_flags;          /* K230_OTA_INFO_FLAG_FS_* */
    uint32_t min_rollback_index;
    uint64_t meta_seq;
    k230_ota_slot_info_t slots[2];
} k230_ota_info_t;              /* 176 bytes */

typedef struct {
    uint32_t flags;             /* K230_OTA_FLAG_* */
    uint8_t  max_tries;         /* 0 => default (3) */
    uint8_t  reserved0;
    uint16_t wdt_timeout_sec;   /* 0 => default (30s); otherwise at least 10s */
    uint64_t total_size;        /* Optional total image size */
    char     fw_ver_str[32];    /* Optional version string */
} k230_ota_opts_t;              /* 48 bytes */

typedef struct {
    uint32_t stage;             /* k230_ota_stage_t */
    int32_t  last_error;        /* k230_ota_err_t */
    uint64_t bytes_received;
    uint64_t total_size;
    uint64_t rtt_written;
    uint64_t rtt_total;
    uint64_t rtapp_written;
    uint64_t rtapp_total;
    uint8_t  target_slot;
    uint8_t  reserved[7];
} k230_ota_progress_t;          /* 64 bytes */

typedef struct {
    int32_t  error;             /* k230_ota_err_t */
    uint32_t new_fw_version;
    uint8_t  target_slot;
    uint8_t  flags;             /* K230_OTA_RESULT_FLAG_* */
    uint8_t  reserved[2];
} k230_ota_commit_result_t;     /* 12 bytes */

/*
 * Progress callback. Return 0 to continue; any nonzero value cancels the
 * update: the HAL aborts the session and returns K230_OTA_ERR_CANCELLED.
 */
typedef int (*k230_ota_progress_cb_t)(const k230_ota_progress_t *prog, void *user_data);

/* OTA v2 Query & Boot Confirmation API */
k230_ota_err_t k230_ota_get_info(k230_ota_info_t *info);
/* Confirms a TRIAL booted slot (no-op if already GOOD; never cancels a pending
 * update), then finalizes FS overlay journals of the booted slot.
 * RT-Smart-only builds have no automatic confirmation: call this once the
 * application is healthy, within CONFIG_OTA_CONFIRM_TIMEOUT_SEC, or SPL rolls
 * the update back after three unconfirmed trial boots.
 * Runs one FS overlay recovery first (performing a pending FS revert), then
 * refuses without confirming:
 *   K230_OTA_ERR_FS_DEFERRED    the booted slot's FS overlay (its A/B overlay,
 *                               or an FS-only update on trial) is still not
 *                               fully installed; the trial then runs out and
 *                               rolls back
 *   K230_OTA_ERR_NOT_CONFIRMED  the booted slot was rolled back (BAD); reboot */
k230_ota_err_t k230_ota_confirm_boot(void);
/* Switches to the GOOD peer slot (NO_GOOD_PEER if it is not GOOD), then reverts
 * the FS overlays installed for the slot being abandoned. During an FS-only
 * trial on a GOOD slot it reverts that update's files instead. */
k230_ota_err_t k230_ota_rollback(void);
/* Flushes OTA storage and resets the SoC (OTA_IOC_REBOOT). Returns only on failure. */
k230_ota_err_t k230_ota_reboot(void);
/* Installs the package verification key. One-shot per boot; a compiled-in key
 * or an earlier install makes it fail with K230_OTA_ERR_BUSY. Keys cannot be
 * cleared: algo NONE / empty key is K230_OTA_ERR_INVALID_ARG. */
k230_ota_err_t k230_ota_set_pubkey(k230_ota_sig_algo_t algo, const void *key_data, size_t key_len);
k230_ota_err_t k230_ota_set_pubkey_file(k230_ota_sig_algo_t algo, const char *pubkey_path);

/*
 * FS overlay activation & crash recovery. Applies staged A/B overlays on first
 * boot of the target slot and finishes or reverts interrupted FS overlay
 * transactions (journals under <root>/.ota/ for /sdcard, /data, /bin) based on
 * the current slot metadata. Idempotent, and cheap when there is no journal.
 * Call once at startup before the application uses files on those mounts
 * (the CanMV runtime does this before boot.py).
 */
k230_ota_err_t k230_ota_fs_recover(void);
/* Deprecated: reverts FS overlay journals of the booted slot (what
 * k230_ota_rollback() does after switching slots). */
k230_ota_err_t k230_ota_restore_fs_backups(void);

/* OTA v2 Streaming Session API.
 * KOTA FS_BUNDLE components are extracted and verified while streaming.
 * On k230_ota_commit(): A/B packages leave rollback overlays STAGED for first
 * boot of the target slot (applied by k230_ota_fs_recover() or confirm); FS-only
 * and K230_OTA_FLAG_FS_LOW_SPACE overlays are applied immediately.
 * k230_ota_begin performs a pending FS overlay revert first (k230_ota_fs_recover)
 * and fails with its error if that does not complete; the kernel refuses
 * sessions and commits (K230_OTA_ERR_BUSY) while such a revert is pending.
 * A previous FS-only update still on trial must be confirmed (or settled by its
 * trial boot) before a package with an overlay for the same root is accepted
 * (K230_OTA_ERR_BUSY): its backups are not dropped for an unverified package. */
k230_ota_t    *k230_ota_begin(const k230_ota_opts_t *opts, k230_ota_err_t *err);
k230_ota_err_t k230_ota_write(k230_ota_t *ctx, const void *buf, size_t size);
k230_ota_err_t k230_ota_get_progress(k230_ota_t *ctx, k230_ota_progress_t *prog);
/* A mid-session FS revert returns BUSY: abort, recover, and stream the
 * package into a new session. The old staging cannot be reused. */
k230_ota_err_t k230_ota_commit(k230_ota_t *ctx, k230_ota_commit_result_t *res);
/* Aborts an uncommitted session (if any) and frees ctx. Always call it, also
 * after a successful commit. */
void           k230_ota_abort(k230_ota_t *ctx);

/* High-Level Staged File Installer */
k230_ota_err_t k230_ota_apply_file(const char *image_path,
                                   size_t chunk_size,
                                   const k230_ota_opts_t *opts,
                                   k230_ota_progress_cb_t cb,
                                   void *user_data,
                                   k230_ota_commit_result_t *res);

const char *k230_ota_err_str(k230_ota_err_t err);
const char *k230_ota_slot_state_str(uint8_t state);

/* Legacy v1 compatibility wrappers */
k230_ota_t *k230_ota_create(void);
int         k230_ota_update(k230_ota_t *ctx, const void *buf, size_t size);
/* Commits (and reports the result) if data was written and the session was not
 * committed yet, then frees ctx. */
void        k230_ota_destroy(k230_ota_t *ctx);
int         k230_ota_write_file(const char *image_path, size_t chunk_size);

#ifdef __cplusplus
}
#endif

/* Copyright (c) 2026, Canaan Bright Sight Co., Ltd
 *
 * SPDX-License-Identifier: BSD-2-Clause
 *
 * Software SHA-256 (FIPS 180-4) for libk230_ota. Same API as the kernel's
 * components/ota/sha256_ota.h. Kept in software on purpose: the FS overlay
 * engine runs two contexts at once (whole bundle + current file), and the PUFS
 * hash ioctl would serialise every update through the shared PUFS lock.
 */
#ifndef K230_OTA_SHA256_H__
#define K230_OTA_SHA256_H__

#include <stddef.h>
#include <stdint.h>

#define OTA_SHA256_DIGEST_LENGTH 32u

typedef struct {
    uint32_t state[8];
    uint64_t bitlen;
    uint8_t  data[64];
    size_t   datalen;
} ota_sha256_ctx;

void ota_sha256_init(ota_sha256_ctx *ctx);
void ota_sha256_update(ota_sha256_ctx *ctx, const uint8_t *data, size_t len);
void ota_sha256_final(ota_sha256_ctx *ctx, uint8_t out[OTA_SHA256_DIGEST_LENGTH]);

#endif /* K230_OTA_SHA256_H__ */

/* Copyright (c) 2026, Canaan Bright Sight Co., Ltd
 *
 * SPDX-License-Identifier: BSD-2-Clause
 *
 * KOTA FS_BUNDLE (KFS1) overlay installer.
 *
 * The bundles are extracted from the same byte stream that k230_ota_write()
 * forwards to /dev/ota (no re-read of the package file), verified per file and
 * per bundle against the signature-verified KOTA header, staged under
 * <root>/.ota/stage and swapped in by a journaled transaction:
 *
 *   <root>/.ota/stage/<rel>    extracted new files
 *   <root>/.ota/backup/<rel>   files replaced by the overlay
 *   <root>/.ota/journal        transaction state (journal.tmp while rewriting)
 *
 * <root> is one of /sdcard, /data, /bin, so every rename() stays inside one
 * filesystem. Journal text format (one item per line):
 *
 *   KOTA-FS-JOURNAL 1
 *   slot=<0|1>          slot whose firmware this overlay belongs to
 *   ab=<0|1>            1: package carried A/B components (slot = A/B target)
 *   legacy=<0|1>        1: v1 metadata (pre-v2 SPL, no trial/rollback)
 *   manifest=<64 hex>   SHA-256 of the 4096 B KOTA header
 *   state=STAGED|APPLYING|APPLIED
 *   files=<n>
 *   f <new|repl|del> <path relative to root>
 *   end
 *
 * Per-file swap and revert are idempotent: a file that still exists under
 * .ota/stage has NOT been swapped in (revert moves the new file back there),
 * so recovery can be re-run after a power cut at any point.
 *
 * files=0 marks a transaction that is already resolved (finalized, reverted
 * or discarded) and whose .ota tree is being removed; recovery only finishes
 * the removal. A staged transaction always lists at least one file.
 *
 * Activation: FS-only packages swap in at commit. A/B packages stay STAGED
 * and are swapped in by the first k230_ota_fs_recover() of the new slot
 * (CanMV before boot.py; RT-Smart images via CONFIG_OTA_FS_RECOVER_CMD).
 *
 * Unchanged files (same size and SHA-256 as the destination) are judged when
 * the package is staged and are neither staged nor journaled. For a deferred
 * A/B overlay, a file the old slot modifies between staging and the first
 * boot of the new slot therefore keeps its modified content: the package's
 * copy was never stored, and storing it would cost the space the skip saves.
 */
#include "k230_ota.h"
#include "ota_sha256.h"

#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/stat.h>
#include <sys/statfs.h>
#include <unistd.h>

#define KOTA_HDR_MAGIC      0x41544F4Bu
#define KOTA_HDR_SIZE       4096u
#define KOTA_MAX_COMPS      16u
#define KOTA_COMP_AB_RAW    1u
#define KOTA_COMP_FS_BUNDLE 2u

#define KFS1_MAGIC          0x3153464Bu
#define KFS1_VERSION        1u
#define KFS1_HDR_SIZE       32u
#define KFS1_ENTRY_SIZE     192u
#define KFS1_FLAG_DELETE    (1u << 0)
#define KFS1_FLAG_GZIP      (1u << 1)

/* ota_gunzip.c */
struct ota_gunzip;
typedef int (*ota_gunzip_out_fn)(void *ctx, const uint8_t *data, size_t len);
struct ota_gunzip *ota_gunzip_new(ota_gunzip_out_fn out_cb, void *out_ctx, uint64_t max_out);
void               ota_gunzip_free(struct ota_gunzip *g);
int                ota_gunzip_feed(struct ota_gunzip *g, const uint8_t *data, size_t len);
int                ota_gunzip_finish(struct ota_gunzip *g, uint64_t *total_out);

#ifndef OTA_FS_RAM_STAGE_MAX
#define OTA_FS_RAM_STAGE_MAX (32u * 1024u * 1024u)
#endif

#define OTA_FS_NROOTS       3
#define OTA_FS_MAX_FILES    4096u     /* per package, all bundles */
#define OTA_FS_REL_MAX      256u      /* root-relative path buffer (incl. NUL) */
#define OTA_FS_SUB_MAX      128u      /* mount / entry rel path limit (incl. NUL) */
#define OTA_FS_PATH_MAX     384u
#define OTA_FS_MAX_DEPTH    64
#define OTA_FS_JOURNAL_MAX  (4u * 1024u * 1024u)
#define OTA_FS_JOURNAL_MAGIC "KOTA-FS-JOURNAL 1"
/* Incompressible reserve file created lazily under <root>/.ota/.reserve so
 * journal rewrites (STAGED -> APPLYING -> APPLIED, or revert) never hit
 * ENOSPC even if staging uses almost all remaining space on the mount. It
 * starts at RESERVE_MAX/MIN with the first staged file; before the kernel
 * commit it grows to cover a rewrite of the final journal plus the
 * directories the swap creates (journal_reserve_need()). */
#define OTA_FS_RESERVE_MAX  (16u * 1024u)
#define OTA_FS_RESERVE_MIN  (4u * 1024u)
#define OTA_FS_MIN_MARGIN   (4u * 1024u)
/* Smallest allocation assumed for a file or directory in the reserve
 * estimate: FAT statfs() reports 512 B sectors, but every file and directory
 * takes a whole cluster (up to 32 KiB on SD cards). */
#define OTA_FS_ALLOC_UNIT_MIN (32u * 1024u)
/* DEFLATE emits at most 258 bytes per 2-bit code pair, i.e. < 1032x expansion */
#define OTA_FS_GZIP_MAX_RATIO 1032u
#define OTA_FS_GZIP_SLACK     1024u

struct kota_comp_entry_u {
    char     name[32];
    uint8_t  comp_type;
    uint8_t  flags;
    uint16_t reserved0;
    uint32_t reserved1;
    uint64_t payload_offset;
    uint64_t payload_size;
    uint64_t uncompressed_size;
    uint8_t  sha256[32];
    uint8_t  reserved2[32];
} __attribute__((packed));

struct kota_hdr_u {
    uint32_t magic;
    uint16_t format_version;
    uint16_t header_size;
    char     chip_info[32];
    char     board_info[64];
    uint32_t hw_rev_min;
    uint32_t hw_rev_max;
    uint32_t fw_version;
    uint32_t rollback_index;
    char     fw_ver_str[32];
    uint32_t flags;
    uint32_t comp_count;
    uint64_t total_pkg_size;
    uint8_t  header_pad[88];
    struct kota_comp_entry_u comps[KOTA_MAX_COMPS];
    uint32_t sig_algo;
    uint32_t sig_len;
    uint8_t  signature[256];
    uint8_t  reserved[1524];
    uint32_t header_crc32;
} __attribute__((packed));

struct kfs1_hdr_u {
    uint32_t magic;
    uint32_t version;
    uint32_t file_count;
    uint32_t reserved[5];
} __attribute__((packed));

struct kfs1_entry_u {
    char     rel_path[128];
    uint32_t mode;
    uint32_t flags;
    uint64_t file_size;
    uint8_t  sha256[32];
    uint64_t uncompressed_size;
    uint8_t  reserved[8];
} __attribute__((packed));

_Static_assert(sizeof(struct kota_comp_entry_u) == 128, "kota_comp_entry size");
_Static_assert(sizeof(struct kota_hdr_u) == KOTA_HDR_SIZE, "kota_hdr size");
_Static_assert(sizeof(struct kfs1_hdr_u) == KFS1_HDR_SIZE, "kfs1_hdr size");
_Static_assert(sizeof(struct kfs1_entry_u) == KFS1_ENTRY_SIZE, "kfs1_entry size");

/* ==================== Path & File Helpers ==================== */

/* Overlay roots as named in packages ("fs:<root>[/sub]"), and the directories
 * they live in (identical on the device; OTA_FS_ROOT_DIRS exists only so
 * host-side tests can relocate them). */
static const char *const g_root_names[OTA_FS_NROOTS] = { "/sdcard", "/data", "/bin" };
#ifndef OTA_FS_ROOT_DIRS
#define OTA_FS_ROOT_DIRS { "/sdcard", "/data", "/bin" }
#endif
static const char *const g_roots[OTA_FS_NROOTS] = OTA_FS_ROOT_DIRS;

/*
 * Two levels: g_fs_lock serialises threads of this process; OTA_FS_XLOCK
 * serialises processes (k230_ota.c: a pid-owned /dev/ota lock). Without the
 * second, CanMV's startup recovery, the RT-Smart boot hook and an
 * msh-launched ota.elf could rewrite the same <root>/.ota/journal at once
 * (shared journal.tmp; EBUSY/ENOENT from unlink+rename, interleaved swaps).
 */
#ifndef OTA_FS_XLOCK
k230_ota_err_t ota_fs_xlock(void);
void           ota_fs_xunlock(void);
#define OTA_FS_XLOCK()   ota_fs_xlock()
#define OTA_FS_XUNLOCK() ota_fs_xunlock()
#endif

static pthread_mutex_t g_fs_lock = PTHREAD_MUTEX_INITIALIZER;

static k230_ota_err_t fs_lock(void)
{
    k230_ota_err_t err;

    (void)pthread_mutex_lock(&g_fs_lock);
    err = OTA_FS_XLOCK();
    if (err != K230_OTA_OK)
        (void)pthread_mutex_unlock(&g_fs_lock);
    return err;
}

static void fs_unlock(void)
{
    OTA_FS_XUNLOCK();
    (void)pthread_mutex_unlock(&g_fs_lock);
}

static int path_fmt(char *out, size_t sz, const char *a, const char *b, const char *c)
{
    int n = snprintf(out, sz, "%s%s%s", a, b, c ? c : "");
    return (n < 0 || (size_t)n >= sz) ? -1 : 0;
}

/* Both keep errno: callers test a path between a failed call and the
 * mapping of that call's errno. */
static int path_exists(const char *p)
{
    struct stat st;
    int saved = errno, rc = stat(p, &st) == 0;

    errno = saved;
    return rc;
}

static int path_is_dir(const char *p)
{
    struct stat st;
    int saved = errno, rc = stat(p, &st) == 0 && S_ISDIR(st.st_mode);

    errno = saved;
    return rc;
}

/* Remove what is left at a path being restored: a file, or the empty
 * directory a reverted write under it left behind (a file -> directory
 * migration). DFS unlink() removes empty directories; POSIX needs rmdir(). */
static int fsync_parent(const char *path);

static int remove_stray(const char *p)
{
    if (unlink(p) == 0)
        return fsync_parent(p);
    if (path_is_dir(p) && rmdir(p) == 0)
        return fsync_parent(p);
    return -1;
}

static int mkdir_one(const char *p)
{
    if (mkdir(p, 0755) == 0)
        return fsync_parent(p);
    int saved = errno;
    if (path_is_dir(p))
        return 0;
    errno = saved;
    return -1;
}

/* Create every directory component of `path` after the first `skip` bytes
 * (the existing mount root); the last component is created too if `incl_last`. */
static int mkdir_components(const char *path, size_t skip, int incl_last)
{
    char tmp[OTA_FS_PATH_MAX];
    size_t len = strlen(path);

    if (len >= sizeof(tmp) || skip > len)
        return -1;
    memcpy(tmp, path, len + 1);
    for (size_t i = skip + 1; i < len; i++) {
        if (tmp[i] != '/')
            continue;
        tmp[i] = '\0';
        if (mkdir_one(tmp) != 0)
            return -1;
        tmp[i] = '/';
    }
    return incl_last ? mkdir_one(tmp) : 0;
}

static int rm_rf_depth(const char *path, int depth)
{
    struct stat st;
    enum { BATCH = 16 };
    char (*names)[256] = NULL;
    char *child = NULL;
    int rc = 0;

    if (stat(path, &st) != 0)
        return 0;
    if (!S_ISDIR(st.st_mode))
        return unlink(path);
    if (depth > OTA_FS_MAX_DEPTH + 4)
        return -1;

    names = malloc(sizeof(*names) * (BATCH + 1));
    child = malloc(OTA_FS_PATH_MAX);
    if (!names || !child) {
        rc = -1;
        goto out;
    }

    /* Collect a batch, close the directory, then delete: never mutate a
     * directory while iterating it. names[BATCH] remembers the previous
     * batch's first entry to detect an entry that cannot be removed. */
    names[BATCH][0] = '\0';
    for (;;) {
        DIR *d = opendir(path);
        struct dirent *de;
        int cnt = 0;

        if (!d) {
            rc = -1;
            goto out;
        }
        while (cnt < BATCH && (de = readdir(d)) != NULL) {
            if (strcmp(de->d_name, ".") == 0 || strcmp(de->d_name, "..") == 0)
                continue;
            snprintf(names[cnt], sizeof(names[cnt]), "%s", de->d_name);
            cnt++;
        }
        closedir(d);
        if (cnt == 0)
            break;
        if (strcmp(names[0], names[BATCH]) == 0) {
            rc = -1; /* no progress */
            goto out;
        }
        memcpy(names[BATCH], names[0], sizeof(names[0]));
        for (int i = 0; i < cnt; i++) {
            if (path_fmt(child, OTA_FS_PATH_MAX, path, "/", names[i]) != 0 ||
                rm_rf_depth(child, depth + 1) != 0) {
                rc = -1;
                goto out;
            }
        }
    }
    rc = rmdir(path);

out:
    free(names);
    free(child);
    return rc;
}

static int rm_rf(const char *path)
{
    return rm_rf_depth(path, 0);
}

static k230_ota_err_t errno_to_fs_err(int e)
{
    if (e == ENOSPC
#ifdef EDQUOT
        || e == EDQUOT
#endif
    )
        return K230_OTA_ERR_NO_SPACE;
    return K230_OTA_ERR_IO;
}

/* A regular file that accepts no more bytes is out of space: FAT (elm f_write)
 * and UFFS (below its reserved free blocks) report a full disk as a short
 * write that ends at 0 bytes, never as ENOSPC. */
static int write_all(int fd, const void *buf, size_t len)
{
    const uint8_t *p = (const uint8_t *)buf;
    while (len > 0) {
        ssize_t n = write(fd, p, len);
        if (n < 0 && errno == EINTR)
            continue;
        if (n <= 0) {
            if (n == 0)
                errno = ENOSPC;
            return -1;
        }
        p += (size_t)n;
        len -= (size_t)n;
    }
    return 0;
}

static int read_all(int fd, void *buf, size_t len)
{
    uint8_t *p = (uint8_t *)buf;
    while (len > 0) {
        ssize_t n = read(fd, p, len);
        if (n < 0 && errno == EINTR)
            continue;
        if (n <= 0)
            return -1;
        p += (size_t)n;
        len -= (size_t)n;
    }
    return 0;
}

static int fsync_checked(int fd)
{
    if (fsync(fd) == 0)
        return 0;
    /* Filesystems without fsync support report EINVAL/ENOSYS: data is
     * written through on close for those. */
    return (errno == EINVAL || errno == ENOSYS || errno == ENOTSUP) ? 0 : -1;
}

static int fsync_parent(const char *path)
{
    char dir[OTA_FS_PATH_MAX];
    char *slash;
    int fd, ret, saved;
    size_t len = strlen(path);

    if (len >= sizeof(dir)) {
        errno = ENAMETOOLONG;
        return -1;
    }
    memcpy(dir, path, len + 1);
    slash = strrchr(dir, '/');
    if (!slash) {
        errno = EINVAL;
        return -1;
    }
    if (slash == dir)
        slash[1] = '\0';
    else
        *slash = '\0';
    fd = open(dir, O_RDONLY);
    if (fd < 0) {
        /* UFFS open() without O_DIRECTORY (and DFS ref_count > 1 on a dir)
         * returns ENOENT for an existing directory; UFFS already flushes
         * directory ops synchronously, and dfs_uffs_flush() is a no-op on
         * directories. Keep genuine missing-directory ENOENT as an error. */
        if (errno == EISDIR || errno == ENOTSUP || errno == EINVAL || errno == ENOSYS)
            return 0;
        if (errno == ENOENT && path_is_dir(dir))
            return 0;
        return -1;
    }
    ret = fsync_checked(fd);
    saved = errno;
    if (close(fd) != 0 && ret == 0)
        return -1;
    errno = saved;
    return ret;
}

static int rename_synced(const char *src, const char *dst)
{
    if (rename(src, dst) != 0)
        return -1;
    if (fsync_parent(src) != 0)
        return -1;
    return fsync_parent(dst);
}

static int unlink_synced(const char *path)
{
    if (unlink(path) != 0)
        return -1;
    return fsync_parent(path);
}

#ifndef OTA_FS_STATFS
#define OTA_FS_STATFS(path, st) statfs((path), (st))
#endif

static int fs_get_free_bytes(const char *path, uint64_t *avail_out, uint64_t *bsize_out)
{
    struct statfs sfs;
    uint64_t bsize, avail;

    if (OTA_FS_STATFS(path, &sfs) != 0)
        return -1;
    bsize = sfs.f_frsize ? (uint64_t)sfs.f_frsize : (uint64_t)sfs.f_bsize;
    if (bsize == 0)
        return -1;
    avail = (uint64_t)sfs.f_bavail;
    *avail_out = (avail > UINT64_MAX / bsize) ? UINT64_MAX : (avail * bsize);
    if (bsize_out)
        *bsize_out = bsize;
    return 0;
}

static uint64_t sat_add_u64(uint64_t a, uint64_t b)
{
    return (a > UINT64_MAX - b) ? UINT64_MAX : a + b;
}

static uint64_t fs_round_up(uint64_t sz, uint64_t bsize)
{
    if (bsize <= 1 || sz == 0)
        return sz;
    if (sz > UINT64_MAX - (bsize - 1))
        return UINT64_MAX;
    return ((sz + bsize - 1) / bsize) * bsize;
}

/* Disk space a staged file of `size` bytes takes: whole blocks after adding
 * 1/32 for per-file overhead the byte count does not show (JFFS2 node
 * headers, ~1.7%; the UFFS file-header page, which pushes a file filling
 * whole blocks into one more block). */
static uint64_t fs_file_disk(uint64_t size, uint64_t bsize)
{
    return fs_round_up(sat_add_u64(size, size / 32u), bsize);
}

/* Returns 1 if `path` is a regular file with exact size and SHA-256. */
static int file_sha256_matches(const char *path, uint64_t expected_size,
                               const uint8_t expected_sha[32])
{
    struct stat st;
    ota_sha256_ctx sha;
    uint8_t buf[1024];
    uint8_t digest[32];
    uint64_t total = 0;
    int fd;

    if (stat(path, &st) != 0 || !S_ISREG(st.st_mode) ||
        st.st_size < 0 || (uint64_t)st.st_size != expected_size)
        return 0;

    fd = open(path, O_RDONLY, 0);
    if (fd < 0)
        return 0;

    ota_sha256_init(&sha);
    for (;;) {
        ssize_t n = read(fd, buf, sizeof(buf));
        if (n < 0 && errno == EINTR)
            continue;
        if (n < 0) {
            close(fd);
            return 0;
        }
        if (n == 0)
            break;
        ota_sha256_update(&sha, buf, (size_t)n);
        total += (uint64_t)n;
        if (total > expected_size) {
            close(fd);
            return 0;
        }
    }
    close(fd);
    if (total != expected_size)
        return 0;
    ota_sha256_final(&sha, digest);
    return memcmp(digest, expected_sha, 32) == 0;
}

/* Make the incompressible reserve file <root>/.ota/.reserve at least `bytes`
 * long (creating it if needed): later journal rewrites release it instead of
 * deadlocking with ENOSPC. A file this call created is removed on failure;
 * one it only extended stays longer than before (the caller then discards
 * the staging, .reserve included). */
static int fs_grow_reserve(int r, uint64_t bytes)
{
    char path[OTA_FS_PATH_MAX];
    struct stat sb;
    uint8_t blk[512];
    uint32_t x = 0x9e3779b9u;
    uint64_t have = 0, left;
    int fd, saved, created;

    if (path_fmt(path, sizeof(path), g_roots[r], "/.ota/.reserve", NULL) != 0)
        return -1;
    created = stat(path, &sb) != 0;
    if (!created) {
        if (!S_ISREG(sb.st_mode)) {
            errno = EEXIST;
            return -1;
        }
        have = sb.st_size > 0 ? (uint64_t)sb.st_size : 0;
    }
    if (have >= bytes)
        return 0;

    fd = open(path, O_WRONLY | O_CREAT, 0644);
    if (fd < 0)
        return -1;
    if (lseek(fd, (off_t)have, SEEK_SET) < 0)
        goto fail;
    for (left = bytes - have; left > 0;) {
        size_t chunk = left < sizeof(blk) ? (size_t)left : sizeof(blk);
        for (size_t i = 0; i < chunk; i++) {
            x ^= x << 13;
            x ^= x >> 17;
            x ^= x << 5;
            blk[i] = (uint8_t)x;
        }
        if (write_all(fd, blk, chunk) != 0)
            goto fail;
        left -= chunk;
    }
    if (fsync_checked(fd) != 0) {
        saved = errno;
        close(fd);
        goto fail_closed;
    }
    if (close(fd) != 0) {
        saved = errno;
        goto fail_closed;
    }
    if (created && fsync_parent(path) != 0) {
        saved = errno;
        goto fail_closed;
    }
    return 0;

fail:
    saved = errno;
    close(fd);
fail_closed:
    if (created)
        (void)unlink(path);
    errno = saved;
    return -1;
}

static int fs_create_reserve(int r, size_t bytes)
{
    char path[OTA_FS_PATH_MAX];

    if (path_fmt(path, sizeof(path), g_roots[r], "/.ota/.reserve", NULL) != 0)
        return -1;
    if (path_exists(path))
        return 0;
    return fs_grow_reserve(r, bytes);
}

static void hex_encode(const uint8_t *in, size_t n, char *out)
{
    static const char hx[] = "0123456789abcdef";
    for (size_t i = 0; i < n; i++) {
        out[i * 2] = hx[in[i] >> 4];
        out[i * 2 + 1] = hx[in[i] & 0xf];
    }
    out[n * 2] = '\0';
}

static int hex_nibble(char c)
{
    if (c >= '0' && c <= '9') return c - '0';
    if (c >= 'a' && c <= 'f') return c - 'a' + 10;
    if (c >= 'A' && c <= 'F') return c - 'A' + 10;
    return -1;
}

static int hex_decode(const char *in, uint8_t *out, size_t n)
{
    for (size_t i = 0; i < n; i++) {
        int hi = hex_nibble(in[i * 2]), lo = hex_nibble(in[i * 2 + 1]);
        if (hi < 0 || lo < 0)
            return -1;
        out[i] = (uint8_t)((hi << 4) | lo);
    }
    return in[n * 2] == '\0' ? 0 : -1;
}

/*
 * Relative path check: no leading/trailing '/', no empty ("//"), "." or ".."
 * components, no control characters or backslashes, < max_len bytes, bounded
 * depth. Mount sub paths and KFS1 entry paths use max_len 128; the combined
 * root-relative path (journal) uses 256.
 */
static int relpath_ok(const char *p, int allow_empty, size_t max_len)
{
    size_t len = strlen(p);
    int depth = 0;

    if (len == 0)
        return allow_empty;
    if (len >= max_len || p[0] == '/' || p[len - 1] == '/')
        return 0;
    for (size_t i = 0; i < len; i++) {
        unsigned char ch = (unsigned char)p[i];
        if (ch < 0x20 || ch == 0x7f || ch == '\\')
            return 0;
    }
    for (const char *c = p; *c;) {
        const char *e = strchr(c, '/');
        size_t n = e ? (size_t)(e - c) : strlen(c);
        if (n == 0)
            return 0;
        if ((n == 1 && c[0] == '.') || (n == 2 && c[0] == '.' && c[1] == '.'))
            return 0;
        /* FAT drops trailing dots and spaces ("a." and "a " name "a"), so such
         * a component could alias another entry or the reserved .ota dir. */
        if (c[n - 1] == '.' || c[n - 1] == ' ')
            return 0;
        if (++depth > OTA_FS_MAX_DEPTH)
            return 0;
        c += n;
        if (*c == '/')
            c++;
    }
    return 1;
}

/* Case-insensitive: /sdcard, /data and eMMC/SD /bin are FAT, where ".OTA"
 * names the same directory as ".ota". */
static int first_component_is(const char *p, const char *name)
{
    size_t n = strlen(name);
    return strncasecmp(p, name, n) == 0 && (p[n] == '\0' || p[n] == '/');
}

/* "fs:<path>" -> root index + sub path relative to the root ("" = the root). */
static int parse_overlay_target(const char *name, int *root, char sub[OTA_FS_SUB_MAX])
{
    const char *path;
    size_t len;

    if (strncmp(name, "fs:", 3) != 0)
        return -1;
    path = name + 3;
    len = strlen(path);
    if (len == 0 || len >= OTA_FS_SUB_MAX || path[0] != '/')
        return -1;

    for (int r = 0; r < OTA_FS_NROOTS; r++) {
        size_t rl = strlen(g_root_names[r]);
        if (strncmp(path, g_root_names[r], rl) != 0 || (path[rl] != '\0' && path[rl] != '/'))
            continue;
        const char *s = path + rl;
        if (*s == '/')
            s++;
        snprintf(sub, OTA_FS_SUB_MAX, "%s", s);
        len = strlen(sub);
        if (len > 0 && sub[len - 1] == '/')
            sub[len - 1] = '\0';
        if (!relpath_ok(sub, 1, OTA_FS_SUB_MAX) || first_component_is(sub, ".ota"))
            return -1;
        *root = r;
        return 0;
    }
    return -1;
}

/* ==================== Journal ==================== */

enum { J_STAGED = 1, J_APPLYING = 2, J_APPLIED = 3 };

struct fs_file {
    char  kind;   /* 'n' new, 'r' replaces an existing file */
    char *rel;    /* path relative to the root */
};

struct fs_journal {
    uint8_t  slot;
    uint8_t  ab;
    uint8_t  legacy;
    uint8_t  state;
    uint8_t  manifest[32];
    struct fs_file *files;
    uint32_t n;
    uint32_t cap;
};

static const char *jstate_str(int s)
{
    switch (s) {
    case J_STAGED:   return "STAGED";
    case J_APPLYING: return "APPLYING";
    case J_APPLIED:  return "APPLIED";
    default:         return "?";
    }
}

static void journal_free(struct fs_journal *j)
{
    for (uint32_t i = 0; i < j->n; i++)
        free(j->files[i].rel);
    free(j->files);
    memset(j, 0, sizeof(*j));
}

static int journal_add(struct fs_journal *j, char kind, const char *rel)
{
    if (j->n == j->cap) {
        uint32_t ncap = j->cap ? j->cap * 2 : 16;
        struct fs_file *nf = realloc(j->files, sizeof(*nf) * ncap);
        if (!nf)
            return -1;
        j->files = nf;
        j->cap = ncap;
    }
    j->files[j->n].rel = strdup(rel);
    if (!j->files[j->n].rel)
        return -1;
    j->files[j->n].kind = kind;
    j->n++;
    return 0;
}

static int root_path(char *out, size_t sz, int r, const char *suffix)
{
    return path_fmt(out, sz, g_roots[r], suffix, NULL);
}

/* "0" or "1" -> 0/1; anything else -> -1 */
static int journal_bit(const char *s)
{
    if (strcmp(s, "0") == 0)
        return 0;
    if (strcmp(s, "1") == 0)
        return 1;
    return -1;
}

/*
 * Every header key exactly once (legacy= may be absent and then reads 0, as
 * before), files= a decimal count that matches the f lines. journal_write()
 * emits exactly this; anything else is a damaged or foreign file.
 */
static int journal_parse(char *buf, struct fs_journal *j)
{
    int have_slot = 0, have_ab = 0, have_legacy = 0, have_manifest = 0, have_state = 0;
    int have_files = 0, have_end = 0;
    uint32_t files_expected = 0;
    char *save = NULL;
    char *line = strtok_r(buf, "\n", &save);

    memset(j, 0, sizeof(*j));
    if (!line || strcmp(line, OTA_FS_JOURNAL_MAGIC) != 0)
        return -1;

    while ((line = strtok_r(NULL, "\n", &save)) != NULL) {
        if (have_end)
            goto bad;
        if (strncmp(line, "slot=", 5) == 0) {
            int v = journal_bit(line + 5);
            if (have_slot || v < 0)
                goto bad;
            j->slot = (uint8_t)v;
            have_slot = 1;
        } else if (strncmp(line, "ab=", 3) == 0) {
            int v = journal_bit(line + 3);
            if (have_ab || v < 0)
                goto bad;
            j->ab = (uint8_t)v;
            have_ab = 1;
        } else if (strncmp(line, "legacy=", 7) == 0) {
            int v = journal_bit(line + 7);
            if (have_legacy || v < 0)
                goto bad;
            j->legacy = (uint8_t)v;
            have_legacy = 1;
        } else if (strncmp(line, "manifest=", 9) == 0) {
            if (have_manifest || strlen(line + 9) != 64 || hex_decode(line + 9, j->manifest, 32) != 0)
                goto bad;
            have_manifest = 1;
        } else if (strncmp(line, "state=", 6) == 0) {
            const char *s = line + 6;
            if (have_state)
                goto bad;
            if (strcmp(s, "STAGED") == 0)        j->state = J_STAGED;
            else if (strcmp(s, "APPLYING") == 0) j->state = J_APPLYING;
            else if (strcmp(s, "APPLIED") == 0)  j->state = J_APPLIED;
            else goto bad;
            have_state = 1;
        } else if (strncmp(line, "files=", 6) == 0) {
            const char *s = line + 6;
            size_t len = strlen(s);
            if (have_files || len == 0 || len > 5)
                goto bad;
            for (size_t i = 0; i < len; i++) {
                if (s[i] < '0' || s[i] > '9')
                    goto bad;
                files_expected = files_expected * 10u + (uint32_t)(s[i] - '0');
            }
            if (files_expected > OTA_FS_MAX_FILES)
                goto bad;
            have_files = 1;
        } else if (strncmp(line, "f new ", 6) == 0 ||
                   strncmp(line, "f repl ", 7) == 0 ||
                   strncmp(line, "f del ", 6) == 0) {
            char kind = line[2]; /* 'n', 'r', or 'd' */
            const char *rel = line + (kind == 'r' ? 7 : 6);
            if (!relpath_ok(rel, 0, OTA_FS_REL_MAX) || first_component_is(rel, ".ota"))
                goto bad;
            if (j->n >= OTA_FS_MAX_FILES || journal_add(j, kind, rel) != 0)
                goto bad;
        } else if (strcmp(line, "end") == 0) {
            have_end = 1;
        } else {
            goto bad;
        }
    }

    if (!have_slot || !have_ab || !have_manifest || !have_state || !have_files || !have_end)
        goto bad;
    if (files_expected != j->n)
        goto bad;
    return 0;

bad:
    journal_free(j);
    return -1;
}

static int journal_read_file(const char *path, struct fs_journal *j)
{
    struct stat st;
    char *buf;
    int fd, rc;

    if (stat(path, &st) != 0)
        return 0;
    if (st.st_size <= 0 || (uint64_t)st.st_size > OTA_FS_JOURNAL_MAX)
        return -1;
    buf = malloc((size_t)st.st_size + 1);
    if (!buf)
        return -1;
    fd = open(path, O_RDONLY, 0);
    if (fd < 0) {
        free(buf);
        return -1;
    }
    rc = read_all(fd, buf, (size_t)st.st_size);
    close(fd);
    if (rc != 0) {
        free(buf);
        return -1;
    }
    buf[st.st_size] = '\0';
    rc = journal_parse(buf, j);
    free(buf);
    return rc == 0 ? 1 : -1;
}

/*
 * Returns 1 and fills *j if a journal exists, 0 if none, -1 if it is corrupt
 * or unreadable. A complete journal.tmp left by a power cut between
 * "unlink journal" and "rename tmp" is promoted to journal.
 */
static int journal_load(int r, struct fs_journal *j)
{
    char path[OTA_FS_PATH_MAX], tmp[OTA_FS_PATH_MAX];
    int rc;

    memset(j, 0, sizeof(*j));
    if (root_path(path, sizeof(path), r, "/.ota/journal") != 0 ||
        root_path(tmp, sizeof(tmp), r, "/.ota/journal.tmp") != 0)
        return -1;

    if (path_exists(path)) {
        rc = journal_read_file(path, j);
        if (rc < 0)
            fprintf(stderr, "[k230_ota] fs: corrupt journal %s (remove %s/.ota manually)\n",
                    path, g_roots[r]);
        return rc;
    }
    rc = journal_read_file(tmp, j);
    if (rc == 1) {
        if (rename_synced(tmp, path) != 0)
            fprintf(stderr, "[k230_ota] fs: cannot promote %s (errno=%d)\n", tmp, errno);
        return 1;
    }
    return 0; /* none, or an incomplete first write: staging garbage */
}

/* Upper bound of journal_write()'s output for `j` in any state: a header of
 * at most 144 B ("state=APPLYING", 4-digit files=, "end") and "f repl <rel>\n"
 * per file. */
static uint64_t journal_text_max(const struct fs_journal *j)
{
    uint64_t len = 160;

    for (uint32_t i = 0; i < j->n; i++)
        len += 8u + strlen(j->files[i].rel);
    return len;
}

static int journal_write(int r, const struct fs_journal *j, int may_use_reserve)
{
    char path[OTA_FS_PATH_MAX], tmp[OTA_FS_PATH_MAX], reserve[OTA_FS_PATH_MAX];
    char hex[65];
    size_t cap = 256 + (size_t)j->n * (OTA_FS_REL_MAX + 8);
    size_t len = 0;
    char *buf;
    int fd, rc = -1, saved = EIO;

    if (root_path(path, sizeof(path), r, "/.ota/journal") != 0 ||
        root_path(tmp, sizeof(tmp), r, "/.ota/journal.tmp") != 0 ||
        root_path(reserve, sizeof(reserve), r, "/.ota/.reserve") != 0)
        return -1;
    buf = malloc(cap);
    if (!buf) {
        errno = ENOMEM;
        return -1;
    }

    hex_encode(j->manifest, 32, hex);
    len += (size_t)snprintf(buf + len, cap - len,
                            OTA_FS_JOURNAL_MAGIC "\nslot=%u\nab=%u\nlegacy=%u\nmanifest=%s\nstate=%s\nfiles=%u\n",
                            j->slot & 1u, j->ab ? 1u : 0u, j->legacy ? 1u : 0u, hex,
                            jstate_str(j->state), j->n);
    for (uint32_t i = 0; i < j->n && len < cap; i++) {
        const char *kstr = (j->files[i].kind == 'n') ? "new"
                         : (j->files[i].kind == 'd') ? "del" : "repl";
        len += (size_t)snprintf(buf + len, cap - len, "f %s %s\n",
                                kstr, j->files[i].rel);
    }
    if (len < cap)
        len += (size_t)snprintf(buf + len, cap - len, "end\n");
    if (len >= cap)
        goto out;

    for (int attempt = 0; attempt < 2; attempt++) {
        fd = open(tmp, O_WRONLY | O_CREAT | O_TRUNC, 0644);
        if (fd < 0) {
            saved = errno;
        } else if (write_all(fd, buf, len) != 0 || fsync_checked(fd) != 0) {
            saved = errno;
            close(fd);
            (void)unlink(tmp);
        } else if (close(fd) != 0) {
            saved = errno;
            (void)unlink(tmp);
        } else {
            saved = 0;
            break;
        }
        if (may_use_reserve && attempt == 0 && errno_to_fs_err(saved) == K230_OTA_ERR_NO_SPACE &&
            unlink(reserve) == 0)
            continue;
        goto out;
    }

    if (fsync_parent(tmp) != 0) {
        saved = errno;
        goto out;
    }
    if (path_exists(path) && unlink_synced(path) != 0) {
        saved = errno;
        goto out;
    }
    if (rename_synced(tmp, path) != 0) {
        saved = errno;
        goto out;
    }
    rc = 0;

out:
    if (rc != 0)
        fprintf(stderr, "[k230_ota] fs: writing journal %s failed (errno=%d)\n", path, saved);
    free(buf);
    if (rc != 0)
        errno = saved;
    return rc;
}

/*
 * Remove the .ota tree of a resolved or abandoned transaction `j` (NULL: use
 * the journal on disk, if any). The journal goes last, so a power cut at any
 * point leaves one that recovery resolves again: it is first rewritten with
 * no files, then stage/, backup/ and .reserve are deleted, then the journal
 * (tmp first, so it cannot be promoted later), then .ota. Real transactions
 * always list files, so a file-less journal only means "cleanup pending"
 * (do_cleanup()). The rewrite must come first: a journal that still lists
 * files with stage/ half deleted would make revert_one() take an original
 * that was never swapped out for an installed file. Deleting the journal
 * first, as this used to, orphaned stage/ and backup/ after a cut instead:
 * recovery ignores a .ota without a journal.
 *
 * If that rewrite fails nothing is deleted and -1 is returned: the journal
 * still lists files, so stage/ and backup/ must stay consistent with it (the
 * next recovery resolves the transaction again).
 */
static int journal_remove_all(int r, const struct fs_journal *j)
{
    static const char *const parts[] = { "/.ota/stage", "/.ota/backup", "/.ota/.reserve" };
    char path[OTA_FS_PATH_MAX];
    struct fs_journal disk;
    int loaded = 0;

    if (!j && journal_load(r, &disk) == 1) {
        j = &disk;
        loaded = 1;
    }
    if (j && j->n > 0) {
        struct fs_journal done = *j;
        int wrc;

        done.files = NULL;
        done.n = 0;
        done.cap = 0;
        wrc = journal_write(r, &done, 1);
        if (wrc != 0) {
            fprintf(stderr, "[k230_ota] fs: %s: cannot mark the transaction done; "
                    "leaving it for the next recovery\n", g_roots[r]);
            if (loaded)
                journal_free(&disk);
            return -1;
        }
    }
    if (loaded)
        journal_free(&disk);
    for (size_t i = 0; i < sizeof(parts) / sizeof(parts[0]); i++) {
        if (root_path(path, sizeof(path), r, parts[i]) != 0)
            return -1;
        if (rm_rf(path) != 0 && path_exists(path)) {
            /* Keep the file-less journal: the next recovery retries this */
            fprintf(stderr, "[k230_ota] fs: could not remove %s (retried by the next recovery)\n", path);
            return 0;
        }
    }

    if (root_path(path, sizeof(path), r, "/.ota/journal.tmp") != 0)
        return -1;
    if (path_exists(path) && unlink_synced(path) != 0)
        return -1;
    if (root_path(path, sizeof(path), r, "/.ota/journal") != 0)
        return -1;
    if (path_exists(path) && unlink_synced(path) != 0)
        return -1;
    if (root_path(path, sizeof(path), r, "/.ota") != 0)
        return -1;
    if (rm_rf(path) != 0)
        fprintf(stderr, "[k230_ota] fs: could not remove %s (left as garbage)\n", path);
    return 0;
}

/* ==================== Per-File Swap / Revert ==================== */

struct fs_paths {
    char stage[OTA_FS_PATH_MAX];
    char dst[OTA_FS_PATH_MAX];
    char bak[OTA_FS_PATH_MAX];
};

static int fs_paths(int r, const char *rel, struct fs_paths *p)
{
    if (path_fmt(p->stage, sizeof(p->stage), g_roots[r], "/.ota/stage/", rel) != 0 ||
        path_fmt(p->dst, sizeof(p->dst), g_roots[r], "/", rel) != 0 ||
        path_fmt(p->bak, sizeof(p->bak), g_roots[r], "/.ota/backup/", rel) != 0)
        return -1;
    return 0;
}

/* Swap one staged file in, or back up a deleted file.
 * States (S=stage, D=dst, B=backup exist):
 *   replace: (S,D,-) -> (S,-,B) -> (-,D,B)
 *   new:     (S,-,-) -> (-,D,-)
 *   delete:  (-,D,-) -> (-,-,B) */
static int swap_in_one(int r, char kind, const char *rel)
{
    struct fs_paths p;
    size_t skip = strlen(g_roots[r]);
    int s, d, b;

    if (fs_paths(r, rel, &p) != 0)
        return -1;
    d = path_exists(p.dst);
    b = path_exists(p.bak);

    if (kind == 'd') {
        if (!d)
            return 0; /* already deleted */
        if (!b) {
            if (mkdir_components(p.bak, skip, 0) != 0 || rename_synced(p.dst, p.bak) != 0) {
                fprintf(stderr, "[k230_ota] fs: backup deleted %s failed (errno=%d, file in use?)\n",
                        p.dst, errno);
                return -1;
            }
        } else if (unlink_synced(p.dst) != 0) {
            fprintf(stderr, "[k230_ota] fs: cannot remove stray %s (errno=%d)\n", p.dst, errno);
            return -1;
        }
        return 0;
    }

    s = path_exists(p.stage);
    if (!s) {
        if (d)
            return 0; /* already swapped in */
        fprintf(stderr, "[k230_ota] fs: %s missing from both stage and target\n", p.dst);
        return -1;
    }
    if (d) {
        if (!b) {
            if (mkdir_components(p.bak, skip, 0) != 0 || rename_synced(p.dst, p.bak) != 0) {
                fprintf(stderr, "[k230_ota] fs: backup %s failed (errno=%d, file in use?)\n",
                        p.dst, errno);
                return -1;
            }
        } else if (unlink_synced(p.dst) != 0) {
            /* Original already backed up; whatever reappeared at dst is not ours. */
            fprintf(stderr, "[k230_ota] fs: cannot remove stray %s (errno=%d)\n", p.dst, errno);
            return -1;
        }
    }
    if (mkdir_components(p.dst, skip, 0) != 0 || rename_synced(p.stage, p.dst) != 0) {
        fprintf(stderr, "[k230_ota] fs: install %s failed (errno=%d)\n", p.dst, errno);
        return -1;
    }
    return 0;
}

/* Undo swap_in_one. For writes, the new file is moved back to stage (never
 * deleted) so a re-run can tell "already reverted" (S exists) from "applied". */
static int revert_one(int r, char kind, const char *rel)
{
    struct fs_paths p;
    size_t skip = strlen(g_roots[r]);
    int s, d, b;

    if (fs_paths(r, rel, &p) != 0)
        return -1;
    d = path_exists(p.dst);
    b = path_exists(p.bak);

    if (kind == 'd') {
        if (b) {
            /* A directory here held files the package wrote under the deleted
             * file's name; revert_all() moved them back first. */
            if (d && remove_stray(p.dst) != 0) {
                fprintf(stderr, "[k230_ota] fs: cannot remove stray %s (errno=%d)\n", p.dst, errno);
                return -1;
            }
            if (mkdir_components(p.dst, skip, 0) != 0 || rename_synced(p.bak, p.dst) != 0) {
                fprintf(stderr, "[k230_ota] fs: restore deleted %s failed (errno=%d)\n", p.dst, errno);
                return -1;
            }
        }
        return 0;
    }

    s = path_exists(p.stage);
    if (d && !s) {
        if (mkdir_components(p.stage, skip, 0) != 0 || rename_synced(p.dst, p.stage) != 0) {
            fprintf(stderr, "[k230_ota] fs: revert %s failed (errno=%d, file in use?)\n",
                    p.dst, errno);
            return -1;
        }
        d = 0;
    }
    if (b) {
        if (d && unlink_synced(p.dst) != 0) {
            fprintf(stderr, "[k230_ota] fs: cannot remove stray %s (errno=%d)\n", p.dst, errno);
            return -1;
        }
        if (mkdir_components(p.dst, skip, 0) != 0 || rename_synced(p.bak, p.dst) != 0) {
            fprintf(stderr, "[k230_ota] fs: restore %s failed (errno=%d)\n", p.dst, errno);
            return -1;
        }
    }
    return 0;
}

/*
 * Deletions go first and are undone last, whatever the journal order (older
 * journals list them in stream order): a package may delete file "foo" and
 * write "foo/bar" (a file becoming a directory). Swapping in "foo/bar" needs
 * "foo" gone; restoring "foo" needs "foo/bar" moved back out of the directory.
 */
static int swap_in_all(int r, const struct fs_journal *j)
{
    for (int pass = 0; pass < 2; pass++) {
        for (uint32_t i = 0; i < j->n; i++) {
            if ((j->files[i].kind == 'd') != (pass == 0))
                continue;
            if (swap_in_one(r, j->files[i].kind, j->files[i].rel) != 0)
                return -1;
        }
    }
    return 0;
}

static int revert_all(int r, const struct fs_journal *j)
{
    int rc = 0;
    for (int pass = 0; pass < 2; pass++) {
        for (uint32_t i = j->n; i > 0; i--) {
            if ((j->files[i - 1].kind == 'd') != (pass == 1))
                continue;
            if (revert_one(r, j->files[i - 1].kind, j->files[i - 1].rel) != 0)
                rc = -1; /* keep going: restore as much as possible */
        }
    }
    return rc;
}

/* ==================== Recovery Decisions ==================== */

enum { ACT_KEEP, ACT_FINISH_KEEP, ACT_FINISH_FINALIZE, ACT_REVERT };

static char slot_ch(uint8_t s) { return (s & 1) ? 'B' : 'A'; }

static int journal_committed(const struct fs_journal *j, const k230_ota_info_t *info)
{
    const k230_ota_slot_info_t *si = &info->slots[j->slot & 1];
    return memcmp(si->manifest_sha256, j->manifest, 32) == 0 &&
           (si->state == K230_OTA_SLOT_TRIAL || si->state == K230_OTA_SLOT_GOOD);
}

static int decide(const struct fs_journal *j, const k230_ota_info_t *info, int confirmed)
{
    uint8_t booted = info->booted_slot & 1, s = j->slot & 1;
    const k230_ota_slot_info_t *si = &info->slots[s];

    if (!j->ab) {
        /*
         * FS-only update of the slot that was running. A confirm settles only
         * the booted slot's FS trial (the kernel clears FS_TRIAL only when
         * fs_slot is the booted slot): one applied while the other slot ran
         * keeps its backups until that slot's trial is settled.
         */
        int conf = confirmed && s == booted;

        if (j->state == J_STAGED)
            return ACT_REVERT;
        if (!conf && (info->fs_flags & K230_OTA_INFO_FLAG_FS_REVERT))
            return ACT_REVERT;
        /* No trial armed and no revert requested: the trial was settled (e.g.
         * msh ota_confirm, which only updates metadata) or never existed
         * (legacy SPL): nothing can ask for these backups any more. */
        if (conf || !(info->fs_flags & K230_OTA_INFO_FLAG_FS_TRIAL))
            return ACT_FINISH_FINALIZE;
        return ACT_FINISH_KEEP;
    }
    if (j->legacy) {
        /*
         * v1 metadata: no trial state, no rollback, no manifest to match.
         * Booting the slot is the commit; preferred (what the old SPL boots
         * next) shows whether VERIFY_COMMIT happened. Otherwise the session
         * died before its commit: discard, or this overlay would later be
         * applied on top of a different update to the same slot.
         */
        if (booted == s)
            return ACT_FINISH_FINALIZE;
        return (info->preferred_slot & 1) == s ? ACT_KEEP : ACT_REVERT;
    }
    if (journal_committed(j, info)) {
        if (booted == s)
            return (si->state == K230_OTA_SLOT_GOOD) ? ACT_FINISH_FINALIZE : ACT_FINISH_KEEP;
        if (info->preferred_slot == s && si->state == K230_OTA_SLOT_TRIAL)
            return ACT_KEEP; /* update pending reboot */
    }
    return ACT_REVERT; /* rolled back, slot failed, superseded, or never committed */
}

static k230_ota_err_t do_finish(int r, struct fs_journal *j)
{
    if (j->state != J_APPLIED) {
        if (j->state == J_STAGED) {
            j->state = J_APPLYING;
            if (journal_write(r, j, 1) != 0)
                return K230_OTA_ERR_IO;
        }
        if (swap_in_all(r, j) != 0) {
            fprintf(stderr, "[k230_ota] fs: %s: overlay for slot %c incomplete, will retry on next recovery\n",
                    g_roots[r], slot_ch(j->slot));
            return K230_OTA_ERR_IO;
        }
        j->state = J_APPLIED;
        if (journal_write(r, j, 1) != 0)
            return errno_to_fs_err(errno);
        printf("[k230_ota] fs: %s: completed overlay for slot %c (%u files)\n",
               g_roots[r], slot_ch(j->slot), j->n);
    }
    return K230_OTA_OK;
}

static k230_ota_err_t do_finalize(int r, const struct fs_journal *j)
{
    if (journal_remove_all(r, j) != 0) {
        fprintf(stderr, "[k230_ota] fs: %s: cannot remove journal\n", g_roots[r]);
        return K230_OTA_ERR_IO;
    }
    printf("[k230_ota] fs: %s: overlay for slot %c finalized (backups removed)\n",
           g_roots[r], slot_ch(j->slot));
    return K230_OTA_OK;
}

/*
 * Mark the journal STAGED before undoing any swap. An interrupted revert then
 * reads as "not applied": recovery reverts again (FS-only, or a slot that is
 * not committed) or swaps the rest back in (the committed slot booted). Left
 * APPLIED, a half-reverted root would be finished as a no-op and finalized.
 */
static int journal_mark_reverting(int r, struct fs_journal *j)
{
    if (j->state == J_STAGED)
        return 0;
    j->state = J_STAGED;
    return journal_write(r, j, 1);
}

static k230_ota_err_t do_revert(int r, struct fs_journal *j)
{
    int was_staged = (j->state == J_STAGED);

    if (journal_mark_reverting(r, j) != 0) {
        fprintf(stderr, "[k230_ota] fs: %s: cannot record the revert; overlay left as is\n", g_roots[r]);
        return K230_OTA_ERR_IO;
    }
    /* revert_one() is a no-op for files that were never swapped in */
    if (revert_all(r, j) != 0) {
        fprintf(stderr, "[k230_ota] fs: %s: revert incomplete, will retry on next recovery\n", g_roots[r]);
        return K230_OTA_ERR_IO;
    }
    if (journal_remove_all(r, j) != 0)
        return K230_OTA_ERR_IO;
    printf("[k230_ota] fs: %s: %s overlay for slot %c\n", g_roots[r],
           was_staged ? "discarded staged" : "reverted", slot_ch(j->slot));
    return K230_OTA_OK;
}

/* A file-less journal: its transaction was resolved, then a power cut
 * interrupted journal_remove_all(). Only the removal is left to do. */
static k230_ota_err_t do_cleanup(int r)
{
    if (journal_remove_all(r, NULL) != 0) {
        fprintf(stderr, "[k230_ota] fs: %s: cannot remove journal\n", g_roots[r]);
        return K230_OTA_ERR_IO;
    }
    printf("[k230_ota] fs: %s: removed leftovers of a finished overlay transaction\n", g_roots[r]);
    return K230_OTA_OK;
}

static k230_ota_err_t resolve_journal(int r, struct fs_journal *j, const k230_ota_info_t *info, int confirmed)
{
    k230_ota_err_t err = K230_OTA_OK;

    if (j->n == 0)
        return do_cleanup(r);
    switch (decide(j, info, confirmed)) {
    case ACT_KEEP:
        break;
    case ACT_FINISH_KEEP:
        err = do_finish(r, j);
        break;
    case ACT_FINISH_FINALIZE:
        err = do_finish(r, j);
        if (err == K230_OTA_OK)
            err = do_finalize(r, j);
        break;
    case ACT_REVERT:
    default:
        err = do_revert(r, j);
        break;
    }
    return err;
}

static int root_has_ota_dir(int r)
{
    char path[OTA_FS_PATH_MAX];
    return root_path(path, sizeof(path), r, "/.ota") == 0 && path_exists(path);
}

/* k230_ota.c: OTA_IOC_FS_REVERT_DONE (clears only FS_REVERT, in any boot state) */
#ifndef OTA_FS_CLEAR_REVERT
extern k230_ota_err_t ota_fs_clear_revert_flag(void);
#define OTA_FS_CLEAR_REVERT() ota_fs_clear_revert_flag()
#endif
/* k230_ota.c: CONFIRM_BOOT on a GOOD slot (disarms the booted slot's FS_TRIAL) */
#ifndef OTA_FS_DISARM_TRIAL
extern k230_ota_err_t ota_fs_disarm_trial(void);
#define OTA_FS_DISARM_TRIAL() ota_fs_disarm_trial()
#endif
/* k230_ota.c: OTA_IOC_ROLLBACK (an armed FS-only trial becomes FS_REVERT) */
#ifndef OTA_FS_REQUEST_REVERT
extern k230_ota_err_t ota_fs_request_revert(void);
#define OTA_FS_REQUEST_REVERT() ota_fs_request_revert()
#endif

/*
 * mode: 0 = boot recovery, 1 = after kernel confirm, 2 = revert journals of
 * the booted slot and any pending global FS-only revert. Lock must be held.
 * Modes 0 and 2 clear a pending
 * FS_REVERT once every root resolved: the kernel refuses new sessions (and
 * commits) while it is set, so it must not outlive the revert, nor be cleared
 * before all of it is done.
 */
static k230_ota_err_t fs_resolve_locked(int mode)
{
    k230_ota_info_t info;
    k230_ota_err_t err = K230_OTA_OK, e;
    int have_info = 0;

    for (int r = 0; r < OTA_FS_NROOTS; r++) {
        struct fs_journal j;
        int rc;

        if (!root_has_ota_dir(r))
            continue;
        rc = journal_load(r, &j);
        if (rc == 0)
            continue;
        if (rc < 0) {
            if (err == K230_OTA_OK)
                err = K230_OTA_ERR_IO;
            continue;
        }
        if (!have_info) {
            e = k230_ota_get_info(&info);
            if (e != K230_OTA_OK) {
                fprintf(stderr, "[k230_ota] fs: get_info failed (%s): journals left untouched\n",
                        k230_ota_err_str(e));
                journal_free(&j);
                err = e;
                break;
            }
            have_info = 1;
        }
        if (j.n == 0) {
            e = do_cleanup(r);
        } else if (mode == 2) {
            if ((j.slot & 1) == (info.booted_slot & 1) ||
                (!j.ab && (info.fs_flags & K230_OTA_INFO_FLAG_FS_REVERT)))
                e = do_revert(r, &j);
            else
                e = K230_OTA_OK;
        } else {
            e = resolve_journal(r, &j, &info, mode == 1);
        }
        if (e != K230_OTA_OK && err == K230_OTA_OK)
            err = e;
        journal_free(&j);
    }
    /* Clear only a request this pass acted on (the flags the journals were
     * resolved with): one raised meanwhile by a rollback in another process
     * is left for the next recovery. Without journals there is nothing to
     * revert, so the current flags decide. Any slot state: on a BAD fallback
     * boot the request must still be cleared, or BEGIN stays refused. */
    if (err == K230_OTA_OK && (mode == 0 || mode == 2) && !have_info &&
        k230_ota_get_info(&info) == K230_OTA_OK)
        have_info = 1;
    if (err == K230_OTA_OK && (mode == 0 || mode == 2) && have_info &&
        (info.fs_flags & K230_OTA_INFO_FLAG_FS_REVERT)) {
        e = OTA_FS_CLEAR_REVERT();
        if (e != K230_OTA_OK) {
            fprintf(stderr, "[k230_ota] fs: overlays reverted, but the revert request could not be "
                    "cleared (%s)\n", k230_ota_err_str(e));
            err = e;
        }
    }
    return err;
}

static k230_ota_err_t fs_resolve_all(int mode)
{
    k230_ota_err_t err = fs_lock();

    if (err != K230_OTA_OK)
        return err;
    err = fs_resolve_locked(mode);
    fs_unlock();
    return err;
}

enum { PEND_NONE, PEND_REVERT, PEND_INSTALL };

/*
 * After a recovery attempt, what must keep the booted slot unconfirmed:
 *   PEND_REVERT   a revert is requested and an FS-only journal is still there
 *                 (confirming clears the request and would keep its files)
 *   PEND_INSTALL  a journal of the booted slot still has files to install:
 *                 the A/B overlay of a booted TRIAL slot, or an FS-only
 *                 overlay under the armed FS trial; confirming would accept
 *                 firmware whose files are not (all) in place
 * Unreadable journals cannot be attributed to a slot and do not count.
 * Lock must be held.
 */
static int booted_overlay_pending_locked(const k230_ota_info_t *info)
{
    uint8_t booted = info->booted_slot & 1;
    int pending = PEND_NONE;

    if (info->legacy_spl)
        return PEND_NONE; /* no trial: the kernel confirm is a no-op */
    for (int r = 0; r < OTA_FS_NROOTS && pending == PEND_NONE; r++) {
        struct fs_journal j;

        if (!root_has_ota_dir(r) || journal_load(r, &j) != 1)
            continue;
        if (j.n > 0 && !j.ab && (info->fs_flags & K230_OTA_INFO_FLAG_FS_REVERT)) {
            pending = PEND_REVERT;
        } else if (j.n > 0 && (j.slot & 1) == booted && j.state != J_APPLIED) {
            if (j.ab ? (!j.legacy && info->slots[booted].state == K230_OTA_SLOT_TRIAL &&
                        journal_committed(&j, info))
                     : (info->fs_flags & K230_OTA_INFO_FLAG_FS_TRIAL) != 0)
                pending = PEND_INSTALL;
        }
        if (pending != PEND_NONE)
            fprintf(stderr, "[k230_ota] fs: %s: %s overlay for slot %c is still %s%s\n", g_roots[r],
                    j.ab ? "A/B" : "FS-only", slot_ch(j.slot), jstate_str(j.state),
                    pending == PEND_REVERT ? " (revert requested)" : "");
        journal_free(&j);
    }
    return pending;
}

/*
 * k230_ota_confirm_boot() with the overlay lock held throughout, so another
 * process's recovery, rollback or staging cannot interleave with the check,
 * the kernel confirm and the finalize. One recovery attempt first: it
 * installs the booted slot's overlays and performs a requested revert before
 * the kernel clears the request (the finalize would otherwise keep the files
 * being reverted). Refuses with FS_DEFERRED, without confirming, while the
 * booted slot's overlay is still incomplete: the trial then runs out and SPL
 * rolls it back.
 */
k230_ota_err_t ota_fs_confirm(k230_ota_err_t (*kconfirm)(void))
{
    k230_ota_info_t info;
    k230_ota_err_t err, e;

    err = fs_lock();
    if (err != K230_OTA_OK)
        return err;
    e = fs_resolve_locked(0);
    err = k230_ota_get_info(&info);
    if (err != K230_OTA_OK)
        goto out;
    switch (booted_overlay_pending_locked(&info)) {
    case PEND_REVERT:
        err = (e != K230_OTA_OK) ? e : K230_OTA_ERR_IO;
        fprintf(stderr, "[k230_ota] confirm: pending FS overlay revert failed (%s)\n", k230_ota_err_str(err));
        goto out;
    case PEND_INSTALL:
        fprintf(stderr, "[k230_ota] confirm: refused, the FS overlay of slot %c is not fully installed\n",
                slot_ch(info.booted_slot));
        err = K230_OTA_ERR_FS_DEFERRED;
        goto out;
    default:
        break;
    }
    err = kconfirm();
    if (err != K230_OTA_OK)
        goto out;
    /* The slot is confirmed; a failure here only delays dropping FS backups
     * (retried by the next k230_ota_fs_recover / confirm). */
    e = fs_resolve_locked(1);
    if (e != K230_OTA_OK)
        fprintf(stderr, "[k230_ota] confirm: FS overlay finalize incomplete (%s), will retry\n",
                k230_ota_err_str(e));
out:
    fs_unlock();
    return err;
}

/*
 * k230_ota_rollback(): the kernel rollback and the revert of the booted
 * slot's overlays under one lock hold. The slot switch does not wait for the
 * lock: if it stays busy, boot recovery reverts those overlays (the kernel
 * refuses new sessions until it has).
 */
k230_ota_err_t ota_fs_rollback(k230_ota_err_t (*krollback)(void))
{
    k230_ota_err_t err, e;

    if (fs_lock() != K230_OTA_OK) {
        err = krollback();
        if (err == K230_OTA_OK)
            fprintf(stderr, "[k230_ota] rollback: overlay lock busy; FS overlays are reverted by the "
                    "next k230_ota_fs_recover()\n");
        return err;
    }
    err = krollback();
    if (err == K230_OTA_OK) {
        /* If this fails, boot-time recovery reverts them (the slot is no
         * longer the committed/preferred one, or FS_REVERT is set). */
        e = fs_resolve_locked(2);
        if (e != K230_OTA_OK)
            fprintf(stderr, "[k230_ota] rollback: FS overlay revert incomplete (%s), "
                    "will be retried at next boot\n", k230_ota_err_str(e));
    }
    fs_unlock();
    return err;
}

k230_ota_err_t k230_ota_fs_recover(void)
{
    return fs_resolve_all(0);
}

k230_ota_err_t k230_ota_restore_fs_backups(void)
{
    return fs_resolve_all(2);
}

/* Internal hooks used by k230_ota.c */
k230_ota_err_t ota_fs_on_confirmed(void)
{
    return fs_resolve_all(1);
}

k230_ota_err_t ota_fs_on_rollback(void)
{
    return fs_resolve_all(2);
}

/* ==================== Streaming Stager ==================== */

enum { ST_HDR = 0, ST_ACTIVE, ST_OFF, ST_FAILED };
enum { P_HDR = 0, P_ENT, P_DATA, P_DONE };

struct fs_ram_entry {
    int      root;
    char     kind;                     /* 'w' write/replace, 'd' delete */
    int      is_gzip;                  /* 1 if `data[0..size]` is gzip-compressed */
    char    *rel;
    uint8_t *data;                     /* NULL for 'd' or zero-length file */
    size_t   size;                     /* stored byte count in `data` */
    uint64_t uncomp_size;              /* uncompressed output file size */
    uint64_t new_disk;                 /* low_space_check_roots(): blocks the new file takes */
    uint64_t old_disk;                 /* ... blocks its unlink frees (0: no old file) */
    uint32_t order;                    /* position in the package (sort tie-break) */
};

struct fs_bundle {
    int      root;
    char     sub[OTA_FS_SUB_MAX];
    uint64_t off;
    uint64_t size;
    uint64_t done;
    uint8_t  sha[32];
    ota_sha256_ctx whole;

    int      pst;
    uint8_t  acc[KFS1_ENTRY_SIZE];
    uint32_t acc_have;
    uint32_t nfiles;
    uint32_t idx;
    uint64_t file_left;
    ota_sha256_ctx fsha;
    uint8_t  fexp[32];
    int      fd;
    int      skip_cur;                 /* destination already matches SHA-256 (or already absent) */
    int      del_cur;                  /* KFS1_FLAG_DELETE entry */
    int      gzip_cur;                 /* KFS1_FLAG_GZIP entry */
    uint64_t uncomp_size;              /* uncompressed size of current entry */
    struct ota_gunzip *gz;             /* streaming gunzip decoder when gzip_cur */
    k230_ota_err_t     gz_err;         /* write error reported by gunzip callback */
    uint8_t *ram_buf;                  /* RAM staging buffer in low_space mode */
    size_t   ram_len;
    size_t   ram_pos;
    char     cur_rel[OTA_FS_REL_MAX];
};

struct fs_seen {
    int   root;
    int   is_del;
    char *rel;
};

struct ota_fs_stager {
    uint64_t pos;
    int      state;
    k230_ota_err_t err;
    uint8_t *hdr;
    uint32_t hdr_have;

    uint8_t  manifest[32];
    int      has_ab;
    int      legacy;
    int      low_space;                /* RAM-staged in-place overlay (no .ota/backup) */
    uint8_t  booted;
    uint8_t  target;

    uint32_t nb;
    struct fs_bundle b[KOTA_MAX_COMPS];

    int      owned[OTA_FS_NROOTS];     /* we created <root>/.ota for this session */
    int      reserved[OTA_FS_NROOTS];  /* <root>/.ota/.reserve created */
    struct fs_journal roots[OTA_FS_NROOTS];
    struct fs_ram_entry *ram_files;    /* staged entries in low_space mode */
    uint32_t ram_n;
    uint32_t ram_cap;
    uint64_t ram_bytes;
    uint32_t total_files;
    uint32_t skipped_files;            /* unchanged files skipped without staging */
    int      applied;                  /* handed over to the journal: keep on free */

    /* Every entry seen in this package (staged, RAM-staged, deleted or skipped),
     * for duplicate detection; compared case-insensitively (FAT roots). */
    struct fs_seen *seen;
    uint32_t seen_n;
    uint32_t seen_cap;
};

typedef k230_ota_err_t (*ota_fs_verify_fn)(void *arg, k230_ota_commit_result_t *res);

static void seen_free(struct ota_fs_stager *st)
{
    for (uint32_t i = 0; i < st->seen_n; i++)
        free(st->seen[i].rel);
    free(st->seen);
    st->seen = NULL;
    st->seen_n = 0;
    st->seen_cap = 0;
}

/* 1 if `anc` names a directory above `rel` ("a" above "a/b"), any case */
static int rel_is_ancestor(const char *anc, const char *rel)
{
    size_t n = strlen(anc);
    return strncasecmp(anc, rel, n) == 0 && rel[n] == '/';
}

enum { SEEN_OK = 0, SEEN_DUP, SEEN_NESTED, SEEN_TOO_MANY, SEEN_NOMEM };

/*
 * Record one package entry. Refused: the same path twice (any case: one file
 * on FAT); a path below another entry's path unless that one is a delete (a
 * written "foo" cannot also be the directory of "foo/bar", but deleting file
 * "foo" and writing "foo/bar" turns it into a directory); more than
 * OTA_FS_MAX_FILES entries, as the packer counts them (all bundles; skipped
 * and deleted entries included).
 */
static int seen_add(struct ota_fs_stager *st, int root, const char *rel, int is_del)
{
    for (uint32_t i = 0; i < st->seen_n; i++) {
        const struct fs_seen *s = &st->seen[i];

        if (s->root != root)
            continue;
        if (strcasecmp(s->rel, rel) == 0)
            return SEEN_DUP;
        if ((!s->is_del && rel_is_ancestor(s->rel, rel)) ||
            (!is_del && rel_is_ancestor(rel, s->rel)))
            return SEEN_NESTED;
    }
    if (st->seen_n >= OTA_FS_MAX_FILES)
        return SEEN_TOO_MANY;
    if (st->seen_n == st->seen_cap) {
        uint32_t ncap = st->seen_cap ? st->seen_cap * 2u : 32u;
        struct fs_seen *n = realloc(st->seen, (size_t)ncap * sizeof(*n));
        if (!n)
            return SEEN_NOMEM;
        st->seen = n;
        st->seen_cap = ncap;
    }
    st->seen[st->seen_n].rel = strdup(rel);
    if (!st->seen[st->seen_n].rel)
        return SEEN_NOMEM;
    st->seen[st->seen_n].root = root;
    st->seen[st->seen_n].is_del = is_del;
    st->seen_n++;
    return SEEN_OK;
}

static void ram_files_free(struct ota_fs_stager *st)
{
    for (uint32_t i = 0; i < st->ram_n; i++) {
        free(st->ram_files[i].rel);
        free(st->ram_files[i].data);
    }
    free(st->ram_files);
    st->ram_files = NULL;
    st->ram_n = 0;
    st->ram_cap = 0;
    st->ram_bytes = 0;
}

static int ram_files_add(struct ota_fs_stager *st, int root, char kind,
                         int is_gzip, const char *rel, uint8_t *data,
                         size_t size, uint64_t uncomp_size)
{
    if (st->ram_n == st->ram_cap) {
        uint32_t ncap = st->ram_cap ? st->ram_cap * 2 : 16;
        struct fs_ram_entry *nf = realloc(st->ram_files, sizeof(*nf) * ncap);
        if (!nf)
            return -1;
        st->ram_files = nf;
        st->ram_cap = ncap;
    }
    st->ram_files[st->ram_n].rel = strdup(rel);
    if (!st->ram_files[st->ram_n].rel)
        return -1;
    st->ram_files[st->ram_n].root = root;
    st->ram_files[st->ram_n].kind = kind;
    st->ram_files[st->ram_n].is_gzip = is_gzip;
    st->ram_files[st->ram_n].data = data;
    st->ram_files[st->ram_n].size = size;
    st->ram_files[st->ram_n].uncomp_size = uncomp_size;
    st->ram_files[st->ram_n].new_disk = 0;
    st->ram_files[st->ram_n].old_disk = 0;
    st->ram_files[st->ram_n].order = st->ram_n;
    st->ram_n++;
    /* `size` was charged to st->ram_bytes when bundle_start_file() allocated it */
    return 0;
}

static void stager_close_files(struct ota_fs_stager *st)
{
    for (uint32_t i = 0; i < st->nb; i++) {
        if (st->b[i].fd >= 0) {
            close(st->b[i].fd);
            st->b[i].fd = -1;
        }
        if (st->b[i].gz) {
            ota_gunzip_free(st->b[i].gz);
            st->b[i].gz = NULL;
        }
        if (st->b[i].ram_buf) {
            free(st->b[i].ram_buf);
            st->b[i].ram_buf = NULL;
            st->b[i].ram_len = 0;
            st->b[i].ram_pos = 0;
        }
    }
}

static k230_ota_err_t stager_fail(struct ota_fs_stager *st, k230_ota_err_t err)
{
    stager_close_files(st);
    st->state = ST_FAILED;
    st->err = err;
    return err;
}

struct ota_fs_stager *ota_fs_stager_new(void)
{
    struct ota_fs_stager *st = calloc(1, sizeof(*st));
    if (!st)
        return NULL;
    st->hdr = malloc(KOTA_HDR_SIZE);
    if (!st->hdr) {
        free(st);
        return NULL;
    }
    st->state = ST_HDR;
    return st;
}

void ota_fs_stager_set_low_space(struct ota_fs_stager *st, int enable)
{
    if (st)
        st->low_space = enable ? 1 : 0;
}

/* Nonzero if commit must go through ota_fs_stager_commit(): the package has
 * FS bundles, or staging failed (the failure must block the kernel commit). */
int ota_fs_stager_needed(const struct ota_fs_stager *st)
{
    return st && (st->state == ST_FAILED || (st->nb > 0 && st->state != ST_OFF));
}

/* Make <root>/.ota available for a new staging tree. Called with the lock held. */
static k230_ota_err_t stager_claim_root(struct ota_fs_stager *st, int r, const k230_ota_info_t *info)
{
    char path[OTA_FS_PATH_MAX];
    struct fs_journal j;
    int rc;

    if (!path_is_dir(g_roots[r])) {
        fprintf(stderr, "[k230_ota] fs: overlay root %s is not mounted\n", g_roots[r]);
        return K230_OTA_ERR_IO;
    }
    if (root_has_ota_dir(r)) {
        rc = journal_load(r, &j);
        if (rc < 0)
            return K230_OTA_ERR_IO;
        if (rc == 1 && j.n == 0) {
            k230_ota_err_t err = do_cleanup(r);

            journal_free(&j);
            if (err != K230_OTA_OK)
                return err;
            rc = 0;
        }
        if (rc == 1 && j.ab && (j.slot & 1) != (info->booted_slot & 1) && st->has_ab) {
            /*
             * An update to the peer slot is pending; this package overwrites
             * that slot, so its overlay is obsolete. Checked before
             * resolve_journal(): the kernel marked the peer slot EMPTY while
             * parsing this header (before these bytes reached the stager), so
             * decide() would only see an uncommitted overlay and discard it
             * without saying why.
             */
            k230_ota_err_t err;

            printf("[k230_ota] fs: %s: superseding pending overlay for slot %c\n",
                   g_roots[r], slot_ch(j.slot));
            err = do_revert(r, &j);
            journal_free(&j);
            if (err != K230_OTA_OK)
                return err;
            rc = 0;
        }
        if (rc == 1) {
            /* A failed revert or finish leaves state that must not be built on */
            k230_ota_err_t err = resolve_journal(r, &j, info, 0);

            journal_free(&j);
            if (err != K230_OTA_OK) {
                fprintf(stderr, "[k230_ota] fs: %s: earlier overlay transaction could not be resolved (%s)\n",
                        g_roots[r], k230_ota_err_str(err));
                return err;
            }
            rc = journal_load(r, &j);
            if (rc < 0)
                return K230_OTA_ERR_IO;
        }
        if (rc == 1) {
            /*
             * Still here after a successful resolve: an overlay that must
             * keep its journal (and backups). Never finalized from here:
             * not under a requested revert, and not an FS-only update whose
             * trial is still armed - its backups are its rollback, and this
             * new package is neither verified nor committed yet.
             */
            if (!j.ab && (info->fs_flags & K230_OTA_INFO_FLAG_FS_TRIAL))
                fprintf(stderr, "[k230_ota] fs: %s: the previous FS-only update (slot %c) is still on trial "
                        "with its backups; confirm it or let its trial boot settle it first\n",
                        g_roots[r], slot_ch(j.slot));
            else
                fprintf(stderr, "[k230_ota] fs: %s: unresolved %s overlay transaction for slot %c "
                        "(reboot or confirm first)\n", g_roots[r], jstate_str(j.state), slot_ch(j.slot));
            journal_free(&j);
            return K230_OTA_ERR_BUSY;
        }
    }

    /* No journal here: anything under .ota is leftover from an aborted session. */
    if (root_path(path, sizeof(path), r, "/.ota") != 0)
        return K230_OTA_ERR_IO;
    if (rm_rf(path) != 0 && path_exists(path)) {
        fprintf(stderr, "[k230_ota] fs: cannot clean %s\n", path);
        return K230_OTA_ERR_IO;
    }
    if (st->low_space)
        return K230_OTA_OK; /* RAM-staged: avoid touching disk before commit */

    st->owned[r] = 1;
    if (root_path(path, sizeof(path), r, "/.ota/stage") != 0)
        return K230_OTA_ERR_IO;
    if (mkdir_components(path, strlen(g_roots[r]), 1) != 0) {
        int e = errno;
        fprintf(stderr, "[k230_ota] fs: cannot create %s (errno=%d)\n", path, e);
        return errno_to_fs_err(e);
    }
    return K230_OTA_OK;
}

static k230_ota_err_t stager_parse_header(struct ota_fs_stager *st)
{
    const struct kota_hdr_u *hdr = (const struct kota_hdr_u *)st->hdr;
    ota_sha256_ctx sha;
    k230_ota_info_t info;
    k230_ota_err_t err;

    ota_sha256_init(&sha);
    ota_sha256_update(&sha, st->hdr, KOTA_HDR_SIZE);
    ota_sha256_final(&sha, st->manifest);

    if (hdr->comp_count == 0 || hdr->comp_count > KOTA_MAX_COMPS)
        return K230_OTA_ERR_INVALID_ARG;

    for (uint32_t i = 0; i < hdr->comp_count; i++) {
        const struct kota_comp_entry_u *c = &hdr->comps[i];
        struct fs_bundle *b;
        char cname[33];

        if (c->comp_type == KOTA_COMP_AB_RAW)
            st->has_ab = 1;
        if (c->comp_type != KOTA_COMP_FS_BUNDLE)
            continue;

        memcpy(cname, c->name, 32);
        cname[32] = '\0';
        b = &st->b[st->nb];
        memset(b, 0, sizeof(*b));
        b->fd = -1;
        if (parse_overlay_target(cname, &b->root, b->sub) != 0) {
            fprintf(stderr, "[k230_ota] fs: rejected overlay target '%s' (allowed: /sdcard, /data, /bin)\n",
                    cname);
            return K230_OTA_ERR_INVALID_ARG;
        }
        if (c->payload_offset < KOTA_HDR_SIZE || c->payload_size < KFS1_HDR_SIZE ||
            c->payload_offset + c->payload_size < c->payload_offset) {
            fprintf(stderr, "[k230_ota] fs: bundle '%s' has invalid bounds\n", cname);
            return K230_OTA_ERR_INVALID_ARG;
        }
        /* Bytes shared by two bundles would be parsed twice, once per target:
         * the file count and RAM budget would see neither copy in time. */
        for (uint32_t k = 0; k < st->nb; k++) {
            if (c->payload_offset < st->b[k].off + st->b[k].size &&
                st->b[k].off < c->payload_offset + c->payload_size) {
                fprintf(stderr, "[k230_ota] fs: bundle '%s' overlaps another bundle\n", cname);
                return K230_OTA_ERR_INVALID_ARG;
            }
        }
        b->off = c->payload_offset;
        b->size = c->payload_size;
        memcpy(b->sha, c->sha256, 32);
        ota_sha256_init(&b->whole);
        b->pst = P_HDR;
        st->nb++;
    }

    free(st->hdr);
    st->hdr = NULL;
    if (st->nb == 0) {
        st->state = ST_OFF;
        return K230_OTA_OK;
    }

    err = fs_lock();
    if (err != K230_OTA_OK)
        return err;
    /* Read under the lock: the claim decides on these flags, and another
     * process may change them while this one waits for the lock. */
    err = k230_ota_get_info(&info);
    if (err == K230_OTA_OK) {
        st->booted = info.booted_slot & 1;
        st->target = info.target_slot & 1;
        st->legacy = info.legacy_spl ? 1 : 0;
    }
    for (int r = 0; r < OTA_FS_NROOTS && err == K230_OTA_OK; r++) {
        int used = 0;
        for (uint32_t i = 0; i < st->nb; i++)
            used |= (st->b[i].root == r);
        if (used)
            err = stager_claim_root(st, r, &info);
    }
    fs_unlock();
    if (err != K230_OTA_OK)
        return err;

    st->state = ST_ACTIVE;
    return K230_OTA_OK;
}

static int sha256_is_zero(const uint8_t h[32])
{
    for (int i = 0; i < 32; i++) {
        if (h[i] != 0)
            return 0;
    }
    return 1;
}

/* Gunzip output callback used during streaming KFS1_FLAG_GZIP entries.
 * Always hashes decompressed bytes into b->fsha; writes to staged fd in normal
 * rollback mode (low_space mode keeps only compressed bytes in RAM). */
static int bundle_gz_out(void *vctx, const uint8_t *data, size_t len)
{
    struct fs_bundle *b = (struct fs_bundle *)vctx;

    ota_sha256_update(&b->fsha, data, len);
    if (b->fd >= 0 && write_all(b->fd, data, len) != 0) {
        int e = errno;
        fprintf(stderr, "[k230_ota] fs: write decompressed %s failed (errno=%d)\n",
                b->cur_rel, e);
        b->gz_err = errno_to_fs_err(e);
        return -1;
    }
    return 0;
}

static k230_ota_err_t bundle_finish_file(struct ota_fs_stager *st, struct fs_bundle *b)
{
    uint8_t digest[32];

    if (b->gz) {
        uint64_t got_out = 0;
        int grc = ota_gunzip_finish(b->gz, &got_out);
        ota_gunzip_free(b->gz);
        b->gz = NULL;
        if (grc != 0 || got_out != b->uncomp_size) {
            fprintf(stderr, "[k230_ota] fs: gzip decode failed for %s/%s "
                    "(got %llu, expected %llu B)\n", g_roots[b->root], b->cur_rel,
                    (unsigned long long)got_out, (unsigned long long)b->uncomp_size);
            if (b->fd >= 0) {
                close(b->fd);
                b->fd = -1;
            }
            free(b->ram_buf);
            b->ram_buf = NULL;
            b->ram_len = 0;
            b->ram_pos = 0;
            return (b->gz_err != K230_OTA_OK) ? b->gz_err : K230_OTA_ERR_INVALID_ARG;
        }
    }

    if (b->fd >= 0) {
        int err_no = 0;
        if (fsync_checked(b->fd) != 0)
            err_no = errno;
        if (close(b->fd) != 0 && err_no == 0)
            err_no = errno;
        b->fd = -1;
        if (err_no == 0) {
            char stage[OTA_FS_PATH_MAX];
            if (path_fmt(stage, sizeof(stage), g_roots[b->root], "/.ota/stage/", b->cur_rel) != 0 ||
                fsync_parent(stage) != 0)
                err_no = errno ? errno : EIO;
        }
        if (err_no != 0) {
            fprintf(stderr, "[k230_ota] fs: writing staged %s failed (errno=%d)\n", b->cur_rel, err_no);
            return errno_to_fs_err(err_no);
        }
    }
    if (!(b->skip_cur && b->gzip_cur)) {
        ota_sha256_final(&b->fsha, digest);
        if (!(b->del_cur && sha256_is_zero(b->fexp)) && memcmp(digest, b->fexp, 32) != 0) {
            fprintf(stderr, "[k230_ota] fs: SHA-256 mismatch for %s/%s\n", g_roots[b->root], b->cur_rel);
            free(b->ram_buf);
            b->ram_buf = NULL;
            b->ram_len = 0;
            b->ram_pos = 0;
            return K230_OTA_ERR_SHA256;
        }
    }
    if (b->skip_cur) {
        b->skip_cur = 0;
        b->del_cur = 0;
        b->gzip_cur = 0;
        st->skipped_files++;
    } else if (st->low_space) {
        char kind = b->del_cur ? 'd' : 'w';
        int is_gz = b->gzip_cur;
        uint64_t usz = b->uncomp_size;
        if (ram_files_add(st, b->root, kind, is_gz, b->cur_rel,
                          b->ram_buf, b->ram_len, usz) != 0) {
            free(b->ram_buf);
            b->ram_buf = NULL;
            b->ram_len = 0;
            b->ram_pos = 0;
            return K230_OTA_ERR_NO_SPACE;
        }
        b->ram_buf = NULL;
        b->ram_len = 0;
        b->ram_pos = 0;
        b->del_cur = 0;
        b->gzip_cur = 0;
        st->total_files++;
    } else {
        char kind = b->del_cur ? 'd' : 0;
        b->del_cur = 0;
        b->gzip_cur = 0;
        if (journal_add(&st->roots[b->root], kind, b->cur_rel) != 0)
            return K230_OTA_ERR_NO_SPACE;
        st->total_files++;
    }
    b->idx++;
    b->pst = (b->idx < b->nfiles) ? P_ENT : P_DONE;
    return K230_OTA_OK;
}

static k230_ota_err_t bundle_start_file(struct ota_fs_stager *st, struct fs_bundle *b)
{
    const struct kfs1_entry_u *ent = (const struct kfs1_entry_u *)b->acc;
    char rel[OTA_FS_SUB_MAX];
    char dst[OTA_FS_PATH_MAX];
    char stage[OTA_FS_PATH_MAX];
    uint64_t remaining = b->size - b->done;
    uint64_t later_hdrs = (uint64_t)(b->nfiles - b->idx - 1) * KFS1_ENTRY_SIZE;
    int is_del = (ent->flags & KFS1_FLAG_DELETE) != 0;
    int is_gzip = (ent->flags & KFS1_FLAG_GZIP) != 0;
    uint64_t target_size;
    int n;

    if (ent->flags & ~(KFS1_FLAG_DELETE | KFS1_FLAG_GZIP)) {
        fprintf(stderr, "[k230_ota] fs: unsupported KFS1 entry flags 0x%x\n", ent->flags);
        return K230_OTA_ERR_INVALID_ARG;
    }
    if (is_del && is_gzip) {
        fprintf(stderr, "[k230_ota] fs: KFS1 entry cannot set both DELETE and GZIP\n");
        return K230_OTA_ERR_INVALID_ARG;
    }
    if (is_del && ent->file_size != 0) {
        fprintf(stderr, "[k230_ota] fs: delete entry must have file_size == 0\n");
        return K230_OTA_ERR_INVALID_ARG;
    }
    if (is_gzip && ent->file_size < 18u) {
        fprintf(stderr, "[k230_ota] fs: gzip entry too small (%llu B)\n",
                (unsigned long long)ent->file_size);
        return K230_OTA_ERR_INVALID_ARG;
    }
    /* uncompressed_size is not covered by a hash until the whole bundle has
     * been read, yet it bounds the decoder output and the free-space check:
     * cap it at what DEFLATE can produce from file_size bytes. */
    if (is_gzip &&
        (ent->file_size > (UINT64_MAX - OTA_FS_GZIP_SLACK) / OTA_FS_GZIP_MAX_RATIO ||
         ent->uncompressed_size > ent->file_size * OTA_FS_GZIP_MAX_RATIO + OTA_FS_GZIP_SLACK)) {
        fprintf(stderr, "[k230_ota] fs: gzip entry declares %llu B from %llu B stored\n",
                (unsigned long long)ent->uncompressed_size, (unsigned long long)ent->file_size);
        return K230_OTA_ERR_INVALID_ARG;
    }
    if (memchr(ent->rel_path, '\0', sizeof(ent->rel_path)) == NULL)
        return K230_OTA_ERR_INVALID_ARG;
    memcpy(rel, ent->rel_path, sizeof(rel));
    if (!relpath_ok(rel, 0, OTA_FS_SUB_MAX)) {
        fprintf(stderr, "[k230_ota] fs: unsafe path '%s' in bundle\n", rel);
        return K230_OTA_ERR_INVALID_ARG;
    }
    if (ent->file_size > remaining || later_hdrs > remaining - ent->file_size) {
        fprintf(stderr, "[k230_ota] fs: entry '%s' exceeds bundle size\n", rel);
        return K230_OTA_ERR_INVALID_ARG;
    }

    n = b->sub[0] ? snprintf(b->cur_rel, sizeof(b->cur_rel), "%s/%s", b->sub, rel)
                  : snprintf(b->cur_rel, sizeof(b->cur_rel), "%s", rel);
    if (n < 0 || (size_t)n >= sizeof(b->cur_rel) || first_component_is(b->cur_rel, ".ota"))
        return K230_OTA_ERR_INVALID_ARG;
    /* Mount sub path and entry path are each at most OTA_FS_MAX_DEPTH deep;
     * together they must still be a path journal_parse() accepts. */
    if (!relpath_ok(b->cur_rel, 0, OTA_FS_REL_MAX)) {
        fprintf(stderr, "[k230_ota] fs: overlay path %s/%s is too deep\n", g_roots[b->root], b->cur_rel);
        return K230_OTA_ERR_INVALID_ARG;
    }
    switch (seen_add(st, b->root, b->cur_rel, is_del)) {
    case SEEN_OK:
        break;
    case SEEN_DUP:
        /* Also catches names differing only in case: one file on FAT */
        fprintf(stderr, "[k230_ota] fs: duplicate overlay file %s/%s\n", g_roots[b->root], b->cur_rel);
        return K230_OTA_ERR_INVALID_ARG;
    case SEEN_NESTED:
        fprintf(stderr, "[k230_ota] fs: overlay file %s/%s is nested in (or holds) another written file\n",
                g_roots[b->root], b->cur_rel);
        return K230_OTA_ERR_INVALID_ARG;
    case SEEN_TOO_MANY:
        fprintf(stderr, "[k230_ota] fs: more than %u overlay entries\n", OTA_FS_MAX_FILES);
        return K230_OTA_ERR_NO_SPACE;
    default:
        return K230_OTA_ERR_NO_SPACE;
    }

    if (path_fmt(dst, sizeof(dst), g_roots[b->root], "/", b->cur_rel) != 0)
        return K230_OTA_ERR_INVALID_ARG;
    if (path_is_dir(dst)) {
        fprintf(stderr, "[k230_ota] fs: overlay target %s is a directory\n", dst);
        return K230_OTA_ERR_INVALID_ARG;
    }

    target_size = is_gzip ? ent->uncompressed_size : ent->file_size;
    b->del_cur = is_del;
    b->gzip_cur = is_gzip;
    b->uncomp_size = target_size;
    b->skip_cur = 0;
    b->fd = -1;
    b->gz = NULL;
    b->gz_err = K230_OTA_OK;
    b->ram_buf = NULL;
    b->ram_len = 0;
    b->ram_pos = 0;

    if (is_del) {
        /* Nothing to delete if the file is already absent. */
        if (!path_exists(dst))
            b->skip_cur = 1;
    } else if (file_sha256_matches(dst, target_size, ent->sha256)) {
        /* Skip staging (and decompression) for unchanged files. */
        b->skip_cur = 1;
    } else if (st->low_space) {
        /* Charged when allocated, not when the file completes */
        if (st->ram_bytes > OTA_FS_RAM_STAGE_MAX ||
            ent->file_size > OTA_FS_RAM_STAGE_MAX - st->ram_bytes) {
            fprintf(stderr, "[k230_ota] fs: RAM staging budget exceeded for %s (%llu B)\n",
                    b->cur_rel, (unsigned long long)ent->file_size);
            return K230_OTA_ERR_NO_SPACE;
        }
        if (ent->file_size > 0) {
            b->ram_buf = malloc((size_t)ent->file_size);
            if (!b->ram_buf) {
                fprintf(stderr, "[k230_ota] fs: out of RAM staging %s (%llu B)\n",
                        b->cur_rel, (unsigned long long)ent->file_size);
                return K230_OTA_ERR_NO_SPACE;
            }
            b->ram_len = (size_t)ent->file_size;
            st->ram_bytes += ent->file_size;
        }
    } else {
        uint64_t avail = 0, bsize = 4096;
        int have_statfs = (fs_get_free_bytes(g_roots[b->root], &avail, &bsize) == 0);
        uint64_t file_disk = fs_file_disk(target_size, bsize);

        if (have_statfs) {
            /* The reserve file takes at least one block (a whole 128 KiB
             * erase block on UFFS) */
            uint64_t res_need = st->reserved[b->root] ? 0 : fs_round_up(OTA_FS_RESERVE_MIN, bsize);
            uint64_t need = sat_add_u64(file_disk, res_need + OTA_FS_MIN_MARGIN);
            if (avail < need) {
                fprintf(stderr, "[k230_ota] fs: not enough free space on %s for %s "
                        "(need %llu B, avail %llu B)\n",
                        g_roots[b->root], b->cur_rel,
                        (unsigned long long)need, (unsigned long long)avail);
                return K230_OTA_ERR_NO_SPACE;
            }
        }
        if (!st->reserved[b->root]) {
            size_t res_sz = OTA_FS_RESERVE_MAX;
            if (have_statfs && avail < sat_add_u64(file_disk, OTA_FS_RESERVE_MAX + OTA_FS_MIN_MARGIN))
                res_sz = OTA_FS_RESERVE_MIN;
            if (fs_create_reserve(b->root, res_sz) == 0) {
                st->reserved[b->root] = 1;
            } else if (errno_to_fs_err(errno) == K230_OTA_ERR_NO_SPACE) {
                fprintf(stderr, "[k230_ota] fs: cannot reserve %zu B for journal on %s\n",
                        res_sz, g_roots[b->root]);
                return K230_OTA_ERR_NO_SPACE;
            }
        }

        if (path_fmt(stage, sizeof(stage), g_roots[b->root], "/.ota/stage/", b->cur_rel) != 0)
            return K230_OTA_ERR_IO;
        if (mkdir_components(stage, strlen(g_roots[b->root]), 0) != 0)
            return errno_to_fs_err(errno);
        b->fd = open(stage, O_WRONLY | O_CREAT | O_TRUNC, 0644);
        if (b->fd < 0) {
            int e = errno;
            fprintf(stderr, "[k230_ota] fs: cannot create %s (errno=%d)\n", stage, e);
            return errno_to_fs_err(e);
        }
    }

    if (is_gzip && !b->skip_cur) {
        b->gz = ota_gunzip_new(bundle_gz_out, b, target_size);
        if (!b->gz)
            return K230_OTA_ERR_NO_SPACE;
    }

    ota_sha256_init(&b->fsha);
    memcpy(b->fexp, ent->sha256, 32);
    b->file_left = ent->file_size;
    b->acc_have = 0;
    if (b->file_left == 0)
        return bundle_finish_file(st, b);
    b->pst = P_DATA;
    return K230_OTA_OK;
}

static k230_ota_err_t bundle_feed(struct ota_fs_stager *st, struct fs_bundle *b,
                                  const uint8_t *data, size_t n)
{
    k230_ota_err_t err;

    ota_sha256_update(&b->whole, data, n);
    while (n > 0) {
        size_t k;

        switch (b->pst) {
        case P_HDR:
            k = KFS1_HDR_SIZE - b->acc_have;
            if (k > n)
                k = n;
            memcpy(b->acc + b->acc_have, data, k);
            b->acc_have += (uint32_t)k;
            b->done += k;
            data += k;
            n -= k;
            if (b->acc_have == KFS1_HDR_SIZE) {
                const struct kfs1_hdr_u *kh = (const struct kfs1_hdr_u *)b->acc;
                if (kh->magic != KFS1_MAGIC || kh->version != KFS1_VERSION)
                    return K230_OTA_ERR_BAD_MAGIC;
                if ((uint64_t)kh->file_count * KFS1_ENTRY_SIZE > b->size - KFS1_HDR_SIZE)
                    return K230_OTA_ERR_INVALID_ARG;
                if (st->total_files + kh->file_count > OTA_FS_MAX_FILES)
                    return K230_OTA_ERR_NO_SPACE;
                b->nfiles = kh->file_count;
                b->idx = 0;
                b->acc_have = 0;
                b->pst = b->nfiles ? P_ENT : P_DONE;
            }
            break;
        case P_ENT:
            k = KFS1_ENTRY_SIZE - b->acc_have;
            if (k > n)
                k = n;
            memcpy(b->acc + b->acc_have, data, k);
            b->acc_have += (uint32_t)k;
            b->done += k;
            data += k;
            n -= k;
            if (b->acc_have == KFS1_ENTRY_SIZE) {
                err = bundle_start_file(st, b);
                if (err != K230_OTA_OK)
                    return err;
            }
            break;
        case P_DATA:
            k = (b->file_left < n) ? (size_t)b->file_left : n;
            if (!b->skip_cur) {
                if (st->low_space) {
                    memcpy(b->ram_buf + b->ram_pos, data, k);
                    b->ram_pos += k;
                }
                if (b->gzip_cur) {
                    if (ota_gunzip_feed(b->gz, data, k) != 0)
                        return (b->gz_err != K230_OTA_OK) ? b->gz_err : K230_OTA_ERR_INVALID_ARG;
                } else {
                    if (!st->low_space && write_all(b->fd, data, k) != 0) {
                        int e = errno;
                        fprintf(stderr, "[k230_ota] fs: write staged %s failed (errno=%d)\n", b->cur_rel, e);
                        return errno_to_fs_err(e);
                    }
                    ota_sha256_update(&b->fsha, data, k);
                }
            } else if (!b->gzip_cur) {
                ota_sha256_update(&b->fsha, data, k);
            }
            b->file_left -= k;
            b->done += k;
            data += k;
            n -= k;
            if (b->file_left == 0) {
                err = bundle_finish_file(st, b);
                if (err != K230_OTA_OK)
                    return err;
            }
            break;
        case P_DONE:
        default:
            /* Bytes after the last entry are covered by the bundle SHA-256,
             * but a well-formed archive has none (or zero padding). */
            for (size_t i = 0; i < n; i++) {
                if (data[i] != 0)
                    return K230_OTA_ERR_INVALID_ARG;
            }
            b->done += n;
            n = 0;
            break;
        }
    }
    return K230_OTA_OK;
}

/* Feed bytes that /dev/ota has accepted, in stream order. */
k230_ota_err_t ota_fs_stager_feed(struct ota_fs_stager *st, const uint8_t *buf, size_t len)
{
    k230_ota_err_t err;

    if (!st || len == 0)
        return K230_OTA_OK;
    if (st->state == ST_FAILED)
        return st->err;
    if (st->state == ST_OFF) {
        st->pos += len;
        return K230_OTA_OK;
    }

    if (st->state == ST_HDR) {
        size_t take = KOTA_HDR_SIZE - st->hdr_have;
        if (take > len)
            take = len;
        memcpy(st->hdr + st->hdr_have, buf, take);
        st->hdr_have += (uint32_t)take;
        st->pos += take;
        buf += take;
        len -= take;

        if (st->hdr_have >= 4) {
            uint32_t magic;
            memcpy(&magic, st->hdr, 4);
            if (magic != KOTA_HDR_MAGIC) {
                /* Legacy .kdimg: no FS bundles possible */
                free(st->hdr);
                st->hdr = NULL;
                st->state = ST_OFF;
                st->pos += len;
                return K230_OTA_OK;
            }
        }
        if (st->hdr_have < KOTA_HDR_SIZE)
            return K230_OTA_OK;
        err = stager_parse_header(st);
        if (err != K230_OTA_OK)
            return stager_fail(st, err);
        if (st->state == ST_OFF) {
            st->pos += len;
            return K230_OTA_OK;
        }
    }

    if (len > 0) {
        uint64_t start_pos = st->pos, end_pos = st->pos + len;
        for (uint32_t i = 0; i < st->nb; i++) {
            struct fs_bundle *b = &st->b[i];
            uint64_t s = (start_pos > b->off) ? start_pos : b->off;
            uint64_t e = (end_pos < b->off + b->size) ? end_pos : b->off + b->size;
            if (s >= e)
                continue;
            if (s != b->off + b->done)
                return stager_fail(st, K230_OTA_ERR_IO); /* non-sequential stream */
            err = bundle_feed(st, b, buf + (s - start_pos), (size_t)(e - s));
            if (err != K230_OTA_OK)
                return stager_fail(st, err);
        }
        st->pos = end_pos;
    }
    return K230_OTA_OK;
}

/* 1 if `j` (from disk) is the STAGED journal stager_prepare_locked() wrote for `st` */
static int stager_owns_journal(const struct ota_fs_stager *st, const struct fs_journal *j)
{
    uint8_t slot = st->has_ab ? st->target : st->booted;

    return j->state == J_STAGED && j->ab == (uint8_t)(st->has_ab ? 1 : 0) &&
           (j->slot & 1) == slot && memcmp(j->manifest, st->manifest, 32) == 0;
}

/* Remove staging trees and STAGED journals we own. Lock must be held. A root
 * whose journal belongs to another transaction is left alone: that is another
 * session's state (or an unreadable journal), never this stager's to delete. */
static void stager_discard_locked(struct ota_fs_stager *st)
{
    stager_close_files(st);
    ram_files_free(st);
    seen_free(st);
    if (st->applied)
        return;
    for (int r = 0; r < OTA_FS_NROOTS; r++) {
        struct fs_journal j;
        int rc;

        if (!st->owned[r])
            continue;
        st->owned[r] = 0;
        st->reserved[r] = 0;
        rc = journal_load(r, &j);
        if (rc < 0) {
            fprintf(stderr, "[k230_ota] fs: %s: unreadable journal, staging left in place\n", g_roots[r]);
            continue;
        }
        if (rc == 1 && !stager_owns_journal(st, &j)) {
            fprintf(stderr, "[k230_ota] fs: %s: journal of another overlay transaction (%s, slot %c) "
                    "left in place\n", g_roots[r], jstate_str(j.state), slot_ch(j.slot));
            journal_free(&j);
            continue;
        }
        if (journal_remove_all(r, rc == 1 ? &j : NULL) != 0)
            fprintf(stderr, "[k230_ota] fs: %s: staging not fully removed (the next recovery or update "
                    "finishes it)\n", g_roots[r]);
        if (rc == 1)
            journal_free(&j);
    }
}

void ota_fs_stager_discard(struct ota_fs_stager *st)
{
    int owned = 0;

    if (!st)
        return;
    for (int r = 0; r < OTA_FS_NROOTS; r++)
        owned |= st->owned[r];
    if (st->applied || !owned || fs_lock() != K230_OTA_OK) {
        /* Free memory only. With a busy lock the next session or recovery
         * removes the journal-less (or uncommitted STAGED) staging tree;
         * forget it so a later call (after the kernel session is gone) does
         * not touch what may by then be another session's. */
        if (owned && !st->applied)
            fprintf(stderr, "[k230_ota] fs: staging left on disk; it is cleaned up by the next update\n");
        stager_close_files(st);
        ram_files_free(st);
        seen_free(st);
        memset(st->owned, 0, sizeof(st->owned));
        memset(st->reserved, 0, sizeof(st->reserved));
        return;
    }
    stager_discard_locked(st);
    fs_unlock();
}

void ota_fs_stager_free(struct ota_fs_stager *st)
{
    if (!st)
        return;
    ota_fs_stager_discard(st);
    for (int r = 0; r < OTA_FS_NROOTS; r++)
        journal_free(&st->roots[r]);
    free(st->hdr);
    free(st);
}

/* Write `data[0..size]` to `path`, syncing and closing cleanly. */
static int write_buf_to_file(const char *path, const uint8_t *data, size_t size)
{
    int fd = open(path, O_WRONLY | O_CREAT | O_TRUNC, 0644);
    int saved;

    if (fd < 0)
        return -1;
    if (size > 0 && write_all(fd, data, size) != 0) {
        saved = errno;
        close(fd);
        (void)unlink(path);
        errno = saved;
        return -1;
    }
    if (fsync_checked(fd) != 0 || close(fd) != 0) {
        saved = errno;
        (void)unlink(path);
        errno = saved;
        return -1;
    }
    return 0;
}

/* Gunzip output callback for writing a RAM-staged compressed entry to disk. */
struct ram_gz_out_ctx {
    int fd;
    int saved_errno;
};

static int ram_gz_out(void *vctx, const uint8_t *data, size_t len)
{
    struct ram_gz_out_ctx *c = (struct ram_gz_out_ctx *)vctx;
    if (write_all(c->fd, data, len) != 0) {
        c->saved_errno = errno;
        return -1;
    }
    return 0;
}

/* Write a RAM-staged entry (raw or gzip-compressed) to `path`, syncing cleanly. */
static int write_ram_entry_to_file(const char *path, const struct fs_ram_entry *e)
{
    if (!e->is_gzip)
        return write_buf_to_file(path, e->data, e->size);

    int fd = open(path, O_WRONLY | O_CREAT | O_TRUNC, 0644);
    if (fd < 0)
        return -1;

    struct ram_gz_out_ctx wctx = { .fd = fd, .saved_errno = 0 };
    struct ota_gunzip *g = ota_gunzip_new(ram_gz_out, &wctx, e->uncomp_size);
    if (!g) {
        close(fd);
        (void)unlink(path);
        errno = ENOMEM;
        return -1;
    }

    uint64_t got_out = 0;
    int bad = (ota_gunzip_feed(g, e->data, e->size) != 0) ||
              (ota_gunzip_finish(g, &got_out) != 0) ||
              (got_out != e->uncomp_size);
    ota_gunzip_free(g);
    if (bad) {
        int saved = wctx.saved_errno ? wctx.saved_errno : EIO;
        close(fd);
        (void)unlink(path);
        errno = saved;
        return -1;
    }
    if (fsync_checked(fd) != 0 || close(fd) != 0) {
        int saved = errno;
        (void)unlink(path);
        errno = saved;
        return -1;
    }
    return 0;
}

/* ==================== Commit Pre-Checks ==================== */

/*
 * First ancestor of `rel` (root `r`) that exists but is not a directory,
 * copied root-relative to `anc`: 1 found, 0 none, -1 path too long. There is
 * at most one (nothing exists below a file). A write below it fails at
 * mkdir() unless the package deletes it first.
 */
static int file_ancestor(int r, const char *rel, char anc[OTA_FS_REL_MAX])
{
    char path[OTA_FS_PATH_MAX];
    size_t skip = strlen(g_roots[r]) + 1;
    struct stat sb;

    if (path_fmt(path, sizeof(path), g_roots[r], "/", rel) != 0)
        return -1;
    for (size_t i = skip; path[i]; i++) {
        if (path[i] != '/')
            continue;
        path[i] = '\0';
        if (stat(path, &sb) != 0)
            return 0; /* missing: nothing below it exists either */
        if (!S_ISDIR(sb.st_mode)) {
            snprintf(anc, OTA_FS_REL_MAX, "%s", path + skip);
            return 1;
        }
        path[i] = '/';
    }
    return 0;
}

static int journal_deletes(const struct fs_journal *j, const char *rel)
{
    for (uint32_t i = 0; i < j->n; i++) {
        if (j->files[i].kind == 'd' && strcasecmp(j->files[i].rel, rel) == 0)
            return 1;
    }
    return 0;
}

static int ram_deletes(const struct ota_fs_stager *st, int r, const char *rel)
{
    for (uint32_t i = 0; i < st->ram_n; i++) {
        const struct fs_ram_entry *e = &st->ram_files[i];
        if (e->root == r && e->kind == 'd' && strcasecmp(e->rel, rel) == 0)
            return 1;
    }
    return 0;
}

/* Directory entry bytes for a `len`-byte name: a FAT short entry plus its
 * LFN entries (13 characters each); generous for JFFS2/UFFS dirents. */
static uint64_t dirent_bytes(size_t len)
{
    return 32u * (1u + ((uint64_t)len + 12u) / 13u);
}

static int cmp_rel(const void *a, const void *b)
{
    return strcmp(*(const char *const *)a, *(const char *const *)b);
}

/*
 * Space the rest of transaction `j` may take beyond what staging used (the
 * reserve must cover it): a second copy of the journal (journal_write()
 * writes the new one next to the old), the target directories the swap
 * creates for new files, and the directory entries it adds. The backup
 * directories are made before the commit (backup_dirs_create()).
 */
static int journal_reserve_need(int r, const struct fs_journal *j, uint64_t bsize, uint64_t *need)
{
    uint64_t unit = bsize > OTA_FS_ALLOC_UNIT_MIN ? bsize : OTA_FS_ALLOC_UNIT_MIN;
    uint64_t jlen = journal_text_max(j), ent = 0, ndirs = 0;
    const char **v = NULL;
    char path[OTA_FS_PATH_MAX];
    uint32_t m = 0;

    if (j->n > 0) {
        v = malloc(sizeof(*v) * j->n);
        if (!v)
            return -1;
    }
    for (uint32_t i = 0; i < j->n; i++) {
        const char *base = strrchr(j->files[i].rel, '/');
        base = base ? base + 1 : j->files[i].rel;
        ent += dirent_bytes(strlen(base));
        if (j->files[i].kind == 'n')
            v[m++] = j->files[i].rel;
    }
    /* Sorted, all paths below one directory are adjacent: a directory is
     * new to the count unless the previous path is below it too. */
    if (m > 1)
        qsort(v, m, sizeof(*v), cmp_rel);
    for (uint32_t k = 0; k < m; k++) {
        const char *p = v[k], *prev = k ? v[k - 1] : NULL;
        size_t start = 0;

        for (const char *s = strchr(p, '/'); s; s = strchr(s + 1, '/')) {
            size_t len = (size_t)(s - p);
            int n;

            if (!(prev && strncmp(prev, p, len) == 0 && prev[len] == '/')) {
                n = snprintf(path, sizeof(path), "%s/%.*s", g_roots[r], (int)len, p);
                if (n < 0 || (size_t)n >= sizeof(path)) {
                    free(v);
                    return -1;
                }
                if (!path_is_dir(path)) {
                    ndirs++;
                    ent += dirent_bytes(len - start);
                }
            }
            start = len + 1;
        }
    }
    free(v);
    *need = sat_add_u64(sat_add_u64(fs_round_up(sat_add_u64(jlen, jlen / 32u), unit), ndirs * unit),
                        fs_round_up(ent, unit));
    return 0;
}

/* Make .ota/backup/<dir> for every file the swap moves there, before the
 * commit: a full disk is then NO_SPACE while nothing is committed, and the
 * swap needs no new directories under backup/. */
static int backup_dirs_create(int r, const struct fs_journal *j)
{
    char path[OTA_FS_PATH_MAX];
    size_t skip = strlen(g_roots[r]);

    for (uint32_t i = 0; i < j->n; i++) {
        if (j->files[i].kind == 'n')
            continue;
        if (path_fmt(path, sizeof(path), g_roots[r], "/.ota/backup/", j->files[i].rel) != 0) {
            errno = ENAMETOOLONG;
            return -1;
        }
        if (mkdir_components(path, skip, 0) != 0)
            return -1;
    }
    return 0;
}

/* Grow .ota/.reserve to journal_reserve_need(): free space + reserve must
 * cover every later journal rewrite of this transaction. */
static k230_ota_err_t journal_reserve_grow(struct ota_fs_stager *st, int r, const struct fs_journal *j)
{
    char path[OTA_FS_PATH_MAX];
    struct stat sb;
    uint64_t avail = 0, bsize = 4096, need = 0, have = 0;
    int have_statfs = (fs_get_free_bytes(g_roots[r], &avail, &bsize) == 0);

    if (journal_reserve_need(r, j, bsize, &need) != 0 ||
        root_path(path, sizeof(path), r, "/.ota/.reserve") != 0)
        return K230_OTA_ERR_NO_SPACE;
    if (stat(path, &sb) == 0 && S_ISREG(sb.st_mode) && sb.st_size > 0)
        have = (uint64_t)sb.st_size;
    if (have < need) {
        if (have_statfs && avail < need - have) {
            fprintf(stderr, "[k230_ota] fs: not enough free space on %s to finish the overlay safely "
                    "(journal reserve needs %llu B more, avail %llu B)\n", g_roots[r],
                    (unsigned long long)(need - have), (unsigned long long)avail);
            return K230_OTA_ERR_NO_SPACE;
        }
        if (fs_grow_reserve(r, need) != 0) {
            int e = errno;
            fprintf(stderr, "[k230_ota] fs: cannot reserve %llu B for the journal on %s (errno=%d)\n",
                    (unsigned long long)need, g_roots[r], e);
            return errno_to_fs_err(e);
        }
    }
    st->reserved[r] = 1;
    return K230_OTA_OK;
}

/* Journal order: deletions first (swap_in_all() also runs them first) */
static int journal_deletes_first(struct fs_journal *j)
{
    struct fs_file *v;
    uint32_t k = 0;

    if (j->n < 2)
        return 0;
    v = malloc(sizeof(*v) * j->n);
    if (!v)
        return -1;
    for (int pass = 0; pass < 2; pass++) {
        for (uint32_t i = 0; i < j->n; i++) {
            if ((j->files[i].kind == 'd') == (pass == 0))
                v[k++] = j->files[i];
        }
    }
    memcpy(j->files, v, sizeof(*v) * j->n);
    free(v);
    return 0;
}

/* Phase 2 order: writes that free space (shrinking files) before writes that
 * take it, package order otherwise. Deletions sort first (Phase 1). */
static int cmp_ram_phase(const void *a, const void *b)
{
    const struct fs_ram_entry *x = (const struct fs_ram_entry *)a;
    const struct fs_ram_entry *y = (const struct fs_ram_entry *)b;

    if ((x->kind == 'd') != (y->kind == 'd'))
        return x->kind == 'd' ? -1 : 1;
    if (x->kind == 'w') {
        /* x->new - x->old < y->new - y->old, without signed overflow */
        uint64_t lx = sat_add_u64(x->new_disk, y->old_disk);
        uint64_t ly = sat_add_u64(y->new_disk, x->old_disk);
        if (lx != ly)
            return lx < ly ? -1 : 1;
    }
    return (x->order > y->order) - (x->order < y->order);
}

/*
 * Low-space pre-flight, before the kernel commit: no target is a directory
 * or below a file the package keeps, and stager_apply_low_space_locked()
 * fits at every step, simulated in the order it will run (deletions, then
 * the writes sorted by cmp_ram_phase()) with fs_file_disk() estimates. A
 * write goes through tmp+rename when free space holds the new file, else it
 * rewrites the file in place, which needs free space + the old file's
 * blocks to hold the new one.
 */
static k230_ota_err_t low_space_check_roots(struct ota_fs_stager *st)
{
    uint64_t avail[OTA_FS_NROOTS] = { 0 }, bsize[OTA_FS_NROOTS];
    int have_statfs[OTA_FS_NROOTS] = { 0 }; /* 0 not asked yet, 1 yes, -1 no */

    for (int r = 0; r < OTA_FS_NROOTS; r++)
        bsize[r] = 4096;
    for (uint32_t i = 0; i < st->ram_n; i++) {
        struct fs_ram_entry *e = &st->ram_files[i];
        char dst[OTA_FS_PATH_MAX], anc[OTA_FS_REL_MAX];
        struct stat sb;
        int r = e->root, rc;

        if (have_statfs[r] == 0)
            have_statfs[r] = (fs_get_free_bytes(g_roots[r], &avail[r], &bsize[r]) == 0) ? 1 : -1;
        if (path_fmt(dst, sizeof(dst), g_roots[r], "/", e->rel) != 0)
            return K230_OTA_ERR_INVALID_ARG;
        if (path_is_dir(dst)) {
            fprintf(stderr, "[k230_ota] fs: overlay target %s is a directory\n", dst);
            return K230_OTA_ERR_INVALID_ARG;
        }
        if (e->kind == 'w') {
            rc = file_ancestor(r, e->rel, anc);
            if (rc < 0)
                return K230_OTA_ERR_INVALID_ARG;
            if (rc > 0 && !ram_deletes(st, r, anc)) {
                fprintf(stderr, "[k230_ota] fs: overlay file %s/%s is below file %s/%s, which the "
                        "package does not delete\n", g_roots[r], e->rel, g_roots[r], anc);
                return K230_OTA_ERR_INVALID_ARG;
            }
        }
        e->old_disk = 0;
        if (stat(dst, &sb) == 0 && S_ISREG(sb.st_mode) && sb.st_size > 0)
            e->old_disk = ((uint64_t)sb.st_size / bsize[r]) * bsize[r];
        e->new_disk = (e->kind == 'w') ? fs_file_disk(e->uncomp_size, bsize[r]) : 0;
    }

    if (st->ram_n > 1)
        qsort(st->ram_files, st->ram_n, sizeof(*st->ram_files), cmp_ram_phase);

    for (int r = 0; r < OTA_FS_NROOTS; r++) {
        uint64_t free_b = avail[r];

        if (have_statfs[r] != 1)
            continue; /* no figures: stager_apply_low_space_locked() never rewrites in place */
        for (uint32_t i = 0; i < st->ram_n; i++) {
            const struct fs_ram_entry *e = &st->ram_files[i];
            if (e->root == r && e->kind == 'd')
                free_b = sat_add_u64(free_b, e->old_disk);
        }
        for (uint32_t i = 0; i < st->ram_n; i++) {
            const struct fs_ram_entry *e = &st->ram_files[i];
            uint64_t room;

            if (e->root != r || e->kind != 'w')
                continue;
            room = sat_add_u64(free_b, e->old_disk);
            if (room < e->new_disk) {
                fprintf(stderr, "[k230_ota] fs: low-space update on %s does not fit: %s needs %llu B, "
                        "%llu B free by then (old file included)\n", g_roots[r], e->rel,
                        (unsigned long long)e->new_disk, (unsigned long long)room);
                return K230_OTA_ERR_NO_SPACE;
            }
            free_b = room - e->new_disk;
        }
    }
    return K230_OTA_OK;
}

/*
 * Move `tmp` (the new contents of `e`) over `dst`. 0 done; 1 `dst` is open
 * (DFS rename() replaces a file itself but refuses an open one with EBUSY):
 * tmp removed, dst untouched; -1 error (errno), dst untouched. Once dst has
 * been unlinked, tmp is never deleted unless dst got the new contents.
 */
static int low_space_install_tmp(const char *tmp, const char *dst, const struct fs_ram_entry *e)
{
    int en;

    if (rename(tmp, dst) == 0)
        return 0;
    en = errno;
    if (en == EEXIST && path_exists(dst) && !path_is_dir(dst)) {
        /* A filesystem that does not replace on rename(), as POSIX would */
        if (unlink(dst) != 0) {
            en = errno;
        } else if (rename(tmp, dst) == 0) {
            return 0;
        } else {
            en = errno;
            /* The old file is gone; tmp is the only copy on disk */
            if (write_ram_entry_to_file(dst, e) == 0) {
                (void)unlink(tmp);
                return 0;
            }
            fprintf(stderr, "[k230_ota] fs: low-space install %s failed (errno=%d); "
                    "its new contents are in %s\n", dst, en, tmp);
            errno = en;
            return -1;
        }
    }
    (void)unlink(tmp);
    if (en == EBUSY)
        return 1;
    errno = en;
    return -1;
}

/* Apply RAM-staged entries in place, after the kernel commit (no backups):
 * deletes first to free space, then the writes in the order
 * low_space_check_roots() checked. */
static k230_ota_err_t stager_apply_low_space_locked(struct ota_fs_stager *st)
{
    uint32_t written = 0, deleted = 0;
    k230_ota_err_t err = K230_OTA_OK;

    /* Phase 1: execute all deletions first to immediately reclaim space. */
    for (uint32_t i = 0; i < st->ram_n; i++) {
        struct fs_ram_entry *e = &st->ram_files[i];
        char dst[OTA_FS_PATH_MAX];

        if (e->kind != 'd')
            continue;
        if (path_fmt(dst, sizeof(dst), g_roots[e->root], "/", e->rel) != 0) {
            err = K230_OTA_ERR_INVALID_ARG;
            break;
        }
        if (unlink(dst) != 0 && path_exists(dst)) {
            int en = errno;
            fprintf(stderr, "[k230_ota] fs: low-space delete %s failed (errno=%d)\n", dst, en);
            err = errno_to_fs_err(en);
            break;
        }
        deleted++;
    }

    /*
     * Phase 2: write new/replaced files one by one (low_space_check_roots()
     * put the ones that shrink first), freeing RAM as we go. A file is
     * replaced through tmp+rename when free space holds the new copy, else
     * rewritten in place, and only when free space plus the old file's
     * blocks hold the new one: otherwise the update stops with the old file
     * intact instead of deleting it and then running out of space.
     */
    for (uint32_t i = 0; i < st->ram_n && err == K230_OTA_OK; i++) {
        struct fs_ram_entry *e = &st->ram_files[i];
        char dst[OTA_FS_PATH_MAX], tmp[OTA_FS_PATH_MAX];
        uint64_t avail = 0, bsize = 4096, new_disk, old_disk = 0;
        struct stat sb;
        int have_statfs, tmp_ok, rc;

        if (e->kind != 'w')
            continue;
        if (path_fmt(dst, sizeof(dst), g_roots[e->root], "/", e->rel) != 0) {
            err = K230_OTA_ERR_INVALID_ARG;
            break;
        }
        tmp_ok = (path_fmt(tmp, sizeof(tmp), dst, ".ota.tmp", NULL) == 0);
        if (mkdir_components(dst, strlen(g_roots[e->root]), 0) != 0) {
            int en = errno;
            fprintf(stderr, "[k230_ota] fs: mkdir for %s failed (errno=%d)\n", dst, en);
            err = errno_to_fs_err(en);
            break;
        }

        have_statfs = (fs_get_free_bytes(g_roots[e->root], &avail, &bsize) == 0);
        new_disk = fs_file_disk(e->uncomp_size, bsize);
        if (tmp_ok && (!have_statfs || avail >= sat_add_u64(new_disk, OTA_FS_MIN_MARGIN))) {
            if (write_ram_entry_to_file(tmp, e) == 0) {
                rc = low_space_install_tmp(tmp, dst, e);
                if (rc == 0)
                    goto next_file;
                if (rc < 0) {
                    int en = errno;
                    fprintf(stderr, "[k230_ota] fs: low-space install %s failed (errno=%d)\n", dst, en);
                    err = errno_to_fs_err(en);
                    goto next_file;
                }
                /* rc == 1: the target is open; rewrite it in place */
            } else if (errno_to_fs_err(errno) != K230_OTA_ERR_NO_SPACE) {
                int en = errno;
                fprintf(stderr, "[k230_ota] fs: low-space write %s failed (errno=%d)\n", tmp, en);
                err = errno_to_fs_err(en);
                goto next_file;
            }
            /* tmp did not fit after all (estimates; JFFS2 GC overhead) */
            have_statfs = (fs_get_free_bytes(g_roots[e->root], &avail, &bsize) == 0);
        }

        /* In place: O_TRUNC releases the old blocks. No unlink(): DFS only
         * defers it for an open file, and the open below revives the name. */
        if (stat(dst, &sb) == 0 && S_ISREG(sb.st_mode) && sb.st_size > 0)
            old_disk = ((uint64_t)sb.st_size / bsize) * bsize;
        if (!have_statfs || sat_add_u64(avail, old_disk) < new_disk) {
            fprintf(stderr, "[k230_ota] fs: low-space update stopped: %s needs %llu B, %llu B free "
                    "+ %llu B of the old file; left unchanged\n", dst, (unsigned long long)new_disk,
                    (unsigned long long)avail, (unsigned long long)old_disk);
            err = K230_OTA_ERR_NO_SPACE;
            goto next_file;
        }
        if (write_ram_entry_to_file(dst, e) != 0) {
            int en = errno;
            fprintf(stderr, "[k230_ota] fs: low-space direct write %s failed (errno=%d); file lost\n",
                    dst, en);
            err = errno_to_fs_err(en);
        }

next_file:
        free(e->data);
        e->data = NULL;
        if (err == K230_OTA_OK)
            written++;
    }

    ram_files_free(st);
    st->applied = 1;
    if (err == K230_OTA_OK)
        printf("[k230_ota] fs: low-space overlay applied (%u written, %u deleted, %u unchanged skipped; "
               "no FS backups)\n", written, deleted, st->skipped_files);
    return err;
}

/* Bundles complete & verified -> STAGED journals (or RAM pre-flight check). Lock must be held. */
static k230_ota_err_t stager_prepare_locked(struct ota_fs_stager *st)
{
    if (st->state == ST_FAILED)
        return st->err;

    for (uint32_t i = 0; i < st->nb; i++) {
        struct fs_bundle *b = &st->b[i];
        uint8_t digest[32];

        if (b->done != b->size || b->pst != P_DONE) {
            fprintf(stderr, "[k230_ota] fs: bundle for %s%s%s truncated (%llu/%llu B)\n",
                    g_roots[b->root], b->sub[0] ? "/" : "", b->sub,
                    (unsigned long long)b->done, (unsigned long long)b->size);
            return K230_OTA_ERR_TRUNCATED;
        }
        ota_sha256_final(&b->whole, digest);
        if (memcmp(digest, b->sha, 32) != 0) {
            fprintf(stderr, "[k230_ota] fs: bundle for %s%s%s SHA-256 mismatch\n",
                    g_roots[b->root], b->sub[0] ? "/" : "", b->sub);
            return K230_OTA_ERR_SHA256;
        }
    }

    if (st->low_space)
        return low_space_check_roots(st);

    for (int r = 0; r < OTA_FS_NROOTS; r++) {
        struct fs_journal *j = &st->roots[r];
        k230_ota_err_t err;

        if (!st->owned[r] || j->n == 0)
            continue;
        if (journal_deletes_first(j) != 0)
            return K230_OTA_ERR_NO_SPACE;
        for (uint32_t i = 0; i < j->n; i++) {
            char dst[OTA_FS_PATH_MAX], anc[OTA_FS_REL_MAX];
            int rc;

            if (path_fmt(dst, sizeof(dst), g_roots[r], "/", j->files[i].rel) != 0)
                return K230_OTA_ERR_INVALID_ARG;
            if (path_is_dir(dst)) {
                fprintf(stderr, "[k230_ota] fs: overlay target %s is a directory\n", dst);
                return K230_OTA_ERR_INVALID_ARG;
            }
            if (j->files[i].kind == 'd')
                continue;
            j->files[i].kind = path_exists(dst) ? 'r' : 'n';
            /* Caught here, not at mkdir() in the swap after the commit */
            rc = file_ancestor(r, j->files[i].rel, anc);
            if (rc < 0)
                return K230_OTA_ERR_INVALID_ARG;
            if (rc > 0 && !journal_deletes(j, anc)) {
                fprintf(stderr, "[k230_ota] fs: overlay file %s/%s is below file %s/%s, which the "
                        "package does not delete\n", g_roots[r], j->files[i].rel, g_roots[r], anc);
                return K230_OTA_ERR_INVALID_ARG;
            }
        }
        j->slot = st->has_ab ? st->target : st->booted;
        j->ab = (uint8_t)st->has_ab;
        j->legacy = (uint8_t)st->legacy;
        j->state = J_STAGED;
        memcpy(j->manifest, st->manifest, 32);
        if (backup_dirs_create(r, j) != 0) {
            int e = errno;
            fprintf(stderr, "[k230_ota] fs: cannot create %s/.ota/backup (errno=%d)\n", g_roots[r], e);
            return errno_to_fs_err(e);
        }
        err = journal_reserve_grow(st, r, j);
        if (err != K230_OTA_OK)
            return err;
        /* Publishing STAGED makes even discard require another journal
         * write. Keep the reserve intact until that first write is durable. */
        if (journal_write(r, j, 0) != 0)
            return errno_to_fs_err(errno);
    }
    return K230_OTA_OK;
}

/*
 * An FS-only package failed to swap in after VERIFY_COMMIT armed its FS trial.
 * Every root restored: disarm the trial (CONFIRM_BOOT on the GOOD slot clears
 * FS_TRIAL), or the next boot would be a WDT0 trial of nothing. Some root
 * left installed or half reverted: turn the trial into a revert request
 * (OTA_IOC_ROLLBACK), so recovery reverts it rather than finishing it under
 * the trial and letting the next confirm accept a half-applied update.
 * ROLLBACK takes its FS-only branch only on a v2 GOOD slot whose FS trial is
 * armed; otherwise it would switch firmware slots (or, with a legacy SPL,
 * invalidate the running one), so any other state is left to recovery.
 */
static void fs_only_settle_failed_trial(int incomplete, int legacy)
{
    k230_ota_info_t info;
    k230_ota_err_t e;

    if (legacy || k230_ota_get_info(&info) != K230_OTA_OK || info.legacy_spl ||
        info.slots[info.booted_slot & 1].state != K230_OTA_SLOT_GOOD ||
        !(info.fs_flags & K230_OTA_INFO_FLAG_FS_TRIAL) || (info.fs_flags & K230_OTA_INFO_FLAG_FS_REVERT))
        return;
    if (!incomplete) {
        e = OTA_FS_DISARM_TRIAL();
        if (e == K230_OTA_OK)
            printf("[k230_ota] fs: FS-only trial disarmed (nothing was installed)\n");
        else
            fprintf(stderr, "[k230_ota] fs: could not disarm the FS-only trial (%s); the next boot is a "
                    "trial boot of the restored files\n", k230_ota_err_str(e));
    } else {
        e = OTA_FS_REQUEST_REVERT();
        if (e == K230_OTA_OK)
            fprintf(stderr, "[k230_ota] fs: FS-only trial turned into a revert request; "
                    "k230_ota_fs_recover() restores the remaining files\n");
        else
            fprintf(stderr, "[k230_ota] fs: could not request the FS revert (%s)\n", k230_ota_err_str(e));
    }
}

/* After a successful VERIFY_COMMIT: journaled swap (or low-space apply). Lock held. */
static k230_ota_err_t stager_apply_locked(struct ota_fs_stager *st, k230_ota_commit_result_t *kres)
{
    int touched[OTA_FS_NROOTS] = { 0 };
    int failed = 0;
    uint8_t slot = st->has_ab ? (kres->target_slot & 1) : st->booted;
    int legacy = st->legacy || (kres->flags & K230_OTA_RESULT_FLAG_LEGACY_META);

    if (st->low_space)
        return stager_apply_low_space_locked(st);

    if (st->has_ab) {
        /*
         * Defer A/B FS overlay activation to the first boot of the new slot
         * (k230_ota_fs_recover() / k230_ota_confirm_boot()). This avoids
         * old-firmware / new-file skew before reboot, avoids open-file rename
         * failures, and keeps the running slot's files completely untouched if
         * the trial slot fails to boot and rolls back.
         */
        for (int r = 0; r < OTA_FS_NROOTS; r++) {
            struct fs_journal *j = &st->roots[r];
            if (!st->owned[r])
                continue;
            if (j->n == 0) {
                (void)journal_remove_all(r, NULL);
                continue;
            }
            if (slot != j->slot || (uint8_t)legacy != j->legacy) {
                if (slot != j->slot)
                    fprintf(stderr, "[k230_ota] fs: kernel target slot %c differs from staged %c\n",
                            slot_ch(slot), slot_ch(j->slot));
                j->slot = slot;
                j->legacy = (uint8_t)legacy;
                if (journal_write(r, j, 1) != 0)
                    fprintf(stderr, "[k230_ota] fs: %s: failed to update STAGED journal metadata\n",
                            g_roots[r]);
            }
            kres->flags |= K230_OTA_RESULT_FLAG_FS_STAGED;
            printf("[k230_ota] fs: %s: overlay staged for slot %c (%u files); "
                   "will be applied on first boot of slot %c\n",
                   g_roots[r], slot_ch(slot), j->n, slot_ch(slot));
        }
        if (st->skipped_files > 0)
            printf("[k230_ota] fs: skipped %u unchanged file(s)\n", st->skipped_files);
        st->applied = 1;
        return K230_OTA_OK;
    }

    /* FS-only package (no A/B slot switch): swap in immediately and retain
     * backups until its trial is settled (confirm, or the trial boot's
     * revert). A later package for the same root is refused until then. */
    for (int r = 0; r < OTA_FS_NROOTS && !failed; r++) {
        struct fs_journal *j = &st->roots[r];
        if (!st->owned[r] || j->n == 0)
            continue;
        j->slot = slot;
        j->legacy = (uint8_t)legacy;
        j->state = J_APPLYING;
        if (journal_write(r, j, 1) != 0) {
            failed = 1;
            break;
        }
        touched[r] = 1;
        if (swap_in_all(r, j) != 0) {
            failed = 1;
            break;
        }
        j->state = J_APPLIED;
        if (journal_write(r, j, 1) != 0) {
            /* Every file is in place; an APPLYING journal is finished as a
             * no-op by recovery, so this is not a failure. */
            fprintf(stderr, "[k230_ota] fs: %s: journal stays APPLYING (recovery will complete it)\n",
                    g_roots[r]);
            j->state = J_APPLYING;
        }
    }

    if (failed) {
        int incomplete = 0;

        for (int r = OTA_FS_NROOTS - 1; r >= 0; r--) {
            struct fs_journal *j = &st->roots[r];
            if (!st->owned[r] || j->n == 0)
                continue;
            if (touched[r]) {
                /*
                 * On disk this root is APPLYING, or APPLIED if it finished
                 * before a later root failed. STAGED must be recorded before
                 * undoing anything (see journal_mark_reverting()).
                 */
                if (journal_mark_reverting(r, j) != 0) {
                    fprintf(stderr, "[k230_ota] fs: %s: cannot record the revert; overlay left installed "
                            "(k230_ota_fs_recover() completes it)\n", g_roots[r]);
                    st->owned[r] = 0; /* journal (APPLYING/APPLIED) must survive */
                    incomplete = 1;
                    continue;
                }
                if (revert_all(r, j) != 0) {
                    fprintf(stderr, "[k230_ota] fs: %s: revert incomplete; k230_ota_fs_recover() will finish it\n",
                            g_roots[r]);
                    st->owned[r] = 0; /* journal (STAGED) must survive */
                    incomplete = 1;
                    continue;
                }
            }
            if (journal_remove_all(r, j) != 0)
                fprintf(stderr, "[k230_ota] fs: %s: staging not removed (recovery finishes it)\n",
                        g_roots[r]);
            st->owned[r] = 0;
        }
        st->applied = 1;
        fs_only_settle_failed_trial(incomplete, legacy);
        if (incomplete)
            fprintf(stderr, "[k230_ota] FS-only update failed while swapping files; not every root could "
                    "be restored now (see above)\n");
        else
            fprintf(stderr, "[k230_ota] FS-only update failed while swapping files; previous files restored\n");
        return K230_OTA_ERR_IO;
    }

    for (int r = 0; r < OTA_FS_NROOTS; r++) {
        struct fs_journal *j = &st->roots[r];
        if (!st->owned[r] || j->n == 0)
            continue;
        printf("[k230_ota] fs: %s: overlay installed for slot %c (%u files); backups kept until confirm\n",
               g_roots[r], slot_ch(slot), j->n);
    }
    /* Roots that ended up without files: drop their empty staging tree */
    for (int r = 0; r < OTA_FS_NROOTS; r++) {
        if (st->owned[r] && st->roots[r].n == 0)
            (void)journal_remove_all(r, NULL);
    }
    if (st->skipped_files > 0)
        printf("[k230_ota] fs: skipped %u unchanged file(s)\n", st->skipped_files);
    st->applied = 1;
    return K230_OTA_OK;
}

/*
 * Full commit with FS bundles: verify + STAGED journal, then the kernel
 * VERIFY_COMMIT (`verify`), then the journaled swap. *kernel_committed is set
 * when VERIFY_COMMIT succeeded.
 */
k230_ota_err_t ota_fs_stager_commit(struct ota_fs_stager *st,
                                    ota_fs_verify_fn verify, void *arg,
                                    k230_ota_commit_result_t *kres,
                                    int *kernel_committed)
{
    k230_ota_err_t err;

    *kernel_committed = 0;
    err = fs_lock();
    if (err != K230_OTA_OK)
        return err; /* nothing committed; ota_fs_stager_free() drops the staging */
    err = stager_prepare_locked(st);
    if (err != K230_OTA_OK) {
        stager_discard_locked(st);
        fs_unlock();
        return err;
    }
    err = verify(arg, kres);
    if (err != K230_OTA_OK) {
        stager_discard_locked(st);
        fs_unlock();
        return err;
    }
    *kernel_committed = 1;
    err = stager_apply_locked(st, kres);
    fs_unlock();
    return err;
}

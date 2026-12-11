/* Copyright (c) 2026, Canaan Bright Sight Co., Ltd
 *
 * Redistribution and use in source and binary forms, with or without
 * modification, are permitted provided that the following conditions are met:
 * 1. Redistributions of source code must retain the above copyright
 * notice, this list of conditions and the following disclaimer.
 * 2. Redistributions in binary form must reproduce the above copyright
 * notice, this list of conditions and the following disclaimer in the
 * documentation and/or other materials provided with the distribution.
 *
 * THIS SOFTWARE IS PROVIDED BY THE COPYRIGHT HOLDERS AND
 * CONTRIBUTORS "AS IS" AND ANY EXPRESS OR IMPLIED WARRANTIES,
 * INCLUDING, BUT NOT LIMITED TO, THE IMPLIED WARRANTIES OF
 * MERCHANTABILITY AND FITNESS FOR A PARTICULAR PURPOSE ARE
 * DISCLAIMED. IN NO EVENT SHALL THE COPYRIGHT HOLDER OR
 * CONTRIBUTORS BE LIABLE FOR ANY DIRECT, INDIRECT, INCIDENTAL,
 * SPECIAL, EXEMPLARY, OR CONSEQUENTIAL DAMAGES (INCLUDING,
 * BUT NOT LIMITED TO, PROCUREMENT OF SUBSTITUTE GOODS OR
 * SERVICES; LOSS OF USE, DATA, OR PROFITS; OR BUSINESS
 * INTERRUPTION) HOWEVER CAUSED AND ON ANY THEORY OF LIABILITY,
 * WHETHER IN CONTRACT, STRICT LIABILITY, OR TORT (INCLUDING
 * NEGLIGENCE OR OTHERWISE) ARISING IN ANY WAY OUT OF THE USE
 * OF THIS SOFTWARE, EVEN IF ADVISED OF THE POSSIBILITY OF SUCH DAMAGE.
 */

#include "hal_modem.h"

#include <errno.h>
#include <fcntl.h>
#include <pthread.h>
#include <stdio.h>
#include <string.h>
#include <sys/time.h>
#include <unistd.h>

#include "drv_fpioa.h"
#include "drv_gpio.h"
#include "drv_pmu.h"
#include "hal_netmgmt.h"

#define MODEM_LOG(fmt, ...) printf("[modem] " fmt "\n", ##__VA_ARGS__)

#define MODEM_DEF_REQ_READY_GPIO  59
#define MODEM_DEF_WAKE_TIMEOUT_MS 60000
#define MODEM_DEF_AT_DEV          "/dev/ttyUSB2"
#define MODEM_DEF_DIAL_CMD        "AT+MDIALUP=1,1"
#define MODEM_DEF_DIAL_TIMEOUT_MS 30000
#define MODEM_POLL_MS             10
#define MODEM_WAKE_SRC_LEN        64   /* PMU wake-source name buffer */

/*
 * Light-controlled IR illuminator (trail-camera day/night switch). The CDS
 * photocell on GPIO7 reads low when it's dark; we then drive RLED on GPIO12
 * high to enable the IR-LED board, and low again in daylight.
 *
 * Polled on a dedicated thread, NOT a GPIO IRQ: drv_gpio IRQs are delivered via
 * a POSIX signal and the callback runs in signal context, while
 * drv_gpio_value_get/set take a process-wide mutex -> a CDS edge landing on a
 * thread that already holds that mutex (e.g. req_ready_set during wake) would
 * deadlock. A 200 ms poll is negligible next to the 4G/network load.
 */
#define MODEM_CDS_GPIO           7    /* photocell input; low = dark */
#define MODEM_RLED_GPIO          12   /* IR-LED board enable; high = IR on */
#define IRLED_POLL_MS            200
#define IRLED_DEBOUNCE_SAMPLES   3    /* consecutive stable reads before toggling */

#define AT_BUF_SIZE 512
#define AT_OPEN_RETRY_MS 100
#define AT_OPEN_WARN_MS  5000

static struct {
    int              inited;      /* modem_init() done */
    modem_cfg_t      cfg;         /* effective config (defaults + overrides) */
    drv_gpio_inst_t *req_ready;   /* REQ_READY output pin handle */
    drv_pmu_inst_t  *pmu;         /* PMU handle (shutdown / wake source) */

    /* Light-controlled IR illuminator (CDS -> RLED), see irled_fn. */
    drv_gpio_inst_t *cds;         /* CDS photocell input (low = dark) */
    drv_gpio_inst_t *rled;        /* IR-LED board enable output (high = on) */
    pthread_t        irled_thread;/* day/night poll loop */
    int              irled_started;
    volatile int     irled_run;

    char             wake_src[MODEM_WAKE_SRC_LEN]; /* wake-source name, "" if none */
    char             imei[MODEM_IMEI_LEN + 1];     /* cached IMEI string */
    int              imei_valid;  /* IMEI cached */

    /* AT subsystem: single-reader model (see at_reader_fn). */
    int              at_fd;        /* persistent AT port fd, -1 if closed */
    volatile int     at_reopen;    /* ask reader to drop and reopen the port */
    pthread_t        at_reader;    /* drain/capture reader thread */
    int              at_started;   /* reader thread created */
    volatile int     at_run;       /* reader loop keep-running flag */
    pthread_mutex_t  at_cmd_lock;  /* one AT command at a time */
    pthread_mutex_t  at_fd_lock;   /* serializes at_fd close/reopen vs write */
    pthread_mutex_t  at_buf_lock;  /* guards at_buf + at_capturing */
    volatile int     at_capturing; /* a command is awaiting its response */
    char             at_buf[AT_BUF_SIZE]; /* captured response bytes */
    size_t           at_len;       /* bytes in at_buf */
} g_modem;

static long now_ms(void)
{
    struct timeval tv;

    gettimeofday(&tv, NULL);
    return (long)tv.tv_sec * 1000 + tv.tv_usec / 1000;
}

static void sleep_ms(int ms)
{
    if (ms > 0)
        usleep((useconds_t)ms * 1000);
}

static void req_ready_set(int high)
{
    if (g_modem.req_ready)
        drv_gpio_value_set(g_modem.req_ready,
                           high ? GPIO_PV_HIGH : GPIO_PV_LOW);
}

/*
 * Poll the CDS photocell and mirror it onto RLED: dark (CDS low) -> IR on
 * (RLED high), light (CDS high) -> IR off. A reading must hold for
 * IRLED_DEBOUNCE_SAMPLES consecutive polls before it takes effect, so the
 * illuminator doesn't flicker around dusk/dawn or on sensor noise.
 */
static void *irled_fn(void *arg)
{
    gpio_pin_value_t applied = GPIO_PV_INVALID; /* CDS level currently reflected on RLED */
    gpio_pin_value_t cand    = GPIO_PV_INVALID; /* candidate level being debounced */
    int              stable  = 0;

    (void)arg;
    while (g_modem.irled_run) {
        gpio_pin_value_t v = drv_gpio_value_get(g_modem.cds);

        if (v == GPIO_PV_LOW || v == GPIO_PV_HIGH) {
            if (v == cand) {
                if (stable < IRLED_DEBOUNCE_SAMPLES)
                    stable++;
            } else {
                cand   = v;
                stable = 1;
            }

            if (stable >= IRLED_DEBOUNCE_SAMPLES && v != applied) {
                /* Only commit `applied` when the pin actually toggled; on a
                 * failed set, leave it so the next poll retries (v != applied
                 * still holds) instead of latching a wrong IR state. */
                if (drv_gpio_value_set(g_modem.rled,
                        v == GPIO_PV_LOW ? GPIO_PV_HIGH : GPIO_PV_LOW) == 0) {
                    applied = v;
                    MODEM_LOG("CDS %s -> IR %s",
                              v == GPIO_PV_LOW ? "dark" : "light",
                              v == GPIO_PV_LOW ? "on"   : "off");
                } else {
                    MODEM_LOG("irled: RLED set failed, retrying next poll");
                }
            }
        }
        sleep_ms(IRLED_POLL_MS);
    }
    return NULL;
}

static void irled_start(void)
{
    /* RLED enable output, default off. */
    drv_fpioa_set_pin_func(MODEM_RLED_GPIO, GPIO0 + MODEM_RLED_GPIO);
    if (drv_gpio_inst_create(MODEM_RLED_GPIO, &g_modem.rled) != 0) {
        MODEM_LOG("irled: create RLED gpio %d failed", MODEM_RLED_GPIO);
        g_modem.rled = NULL;
        return;
    }
    if (drv_gpio_mode_set(g_modem.rled, GPIO_DM_OUTPUT) != 0) {
        MODEM_LOG("irled: set RLED output failed");
        drv_gpio_inst_destroy(&g_modem.rled);
        return;
    }
    drv_gpio_value_set(g_modem.rled, GPIO_PV_LOW);

    /* CDS photocell input, no internal pull: the external sensor defines both
     * levels (day = high, dark = low) and its dark-state low is high-impedance,
     * so an internal pull-up would fight it and the node could never read low. */
    drv_fpioa_set_pin_func(MODEM_CDS_GPIO, GPIO0 + MODEM_CDS_GPIO);
    if (drv_gpio_inst_create(MODEM_CDS_GPIO, &g_modem.cds) != 0) {
        MODEM_LOG("irled: create CDS gpio %d failed", MODEM_CDS_GPIO);
        drv_gpio_inst_destroy(&g_modem.rled);
        return;
    }
    if (drv_gpio_mode_set(g_modem.cds, GPIO_DM_INPUT) != 0) {
        MODEM_LOG("irled: set CDS input failed");
        drv_gpio_inst_destroy(&g_modem.cds);
        drv_gpio_inst_destroy(&g_modem.rled);
        return;
    }

    g_modem.irled_run = 1;
    if (pthread_create(&g_modem.irled_thread, NULL, irled_fn, NULL) == 0) {
        g_modem.irled_started = 1;
        MODEM_LOG("irled: CDS=GPIO%d RLED=GPIO%d", MODEM_CDS_GPIO, MODEM_RLED_GPIO);
    } else {
        MODEM_LOG("irled: create thread failed");
        g_modem.irled_run = 0;
        drv_gpio_inst_destroy(&g_modem.cds);
        drv_gpio_inst_destroy(&g_modem.rled);
    }
}

static void irled_stop(void)
{
    if (g_modem.irled_started) {
        g_modem.irled_run = 0;
        pthread_join(g_modem.irled_thread, NULL);
        g_modem.irled_started = 0;
    }
    if (g_modem.cds)
        drv_gpio_inst_destroy(&g_modem.cds);
    if (g_modem.rled) {
        drv_gpio_value_set(g_modem.rled, GPIO_PV_LOW); /* IR off on teardown */
        drv_gpio_inst_destroy(&g_modem.rled);
    }
}

/*
 * Single-reader AT model. The modem keeps pushing URCs on the USB-ACM port, and
 * its write blocks until the host drains the IN endpoint; if nobody reads
 * /dev/ttyUSB2 the modem's USB TX stalls and the ECM NIC (same composite device)
 * stalls with it -> "has IP but no traffic", which a manual `rd` clears. The tty
 * has a single RX ring, so two concurrent readers would steal each other's
 * bytes. Hence one reader owns the fd: it discards bytes when idle (the drain
 * that fixes the stall) and appends them to at_buf while a command is in flight.
 *
 * Thread contract: the reader is started once in modem_init() and stopped in
 * modem_deinit(). AT callers (at_ready/dial/get_imei) must run from a single
 * caller thread; at_cmd_lock serializes commands, at_fd_lock serializes the
 * reader's close/reopen against the command write.
 */
static void at_capture(const char *data, size_t n)
{
    pthread_mutex_lock(&g_modem.at_buf_lock);
    if (g_modem.at_capturing) {
        if (n > AT_BUF_SIZE - 1) {                 /* keep the newest tail */
            data += n - (AT_BUF_SIZE - 1);
            n = AT_BUF_SIZE - 1;
        }
        if (g_modem.at_len + n > AT_BUF_SIZE - 1) {
            size_t drop = g_modem.at_len + n - (AT_BUF_SIZE - 1);
            memmove(g_modem.at_buf, g_modem.at_buf + drop, g_modem.at_len - drop);
            g_modem.at_len -= drop;
        }
        memcpy(g_modem.at_buf + g_modem.at_len, data, n);
        g_modem.at_len += n;
        g_modem.at_buf[g_modem.at_len] = '\0';
    }
    pthread_mutex_unlock(&g_modem.at_buf_lock);
}

static void at_fd_close(void)
{
    pthread_mutex_lock(&g_modem.at_fd_lock);
    if (g_modem.at_fd >= 0) {
        close(g_modem.at_fd);
        g_modem.at_fd = -1;
    }
    pthread_mutex_unlock(&g_modem.at_fd_lock);
}

static void *at_reader_fn(void *arg)
{
    char chunk[128];
    int  n;
    int open_wait_ms = 0;
    int next_warn_ms = AT_OPEN_WARN_MS;

    (void)arg;
    while (g_modem.at_run) {
        if (g_modem.at_reopen && g_modem.at_fd >= 0)
            at_fd_close();                     /* AT not answering -> fresh open */
        g_modem.at_reopen = 0;

        if (g_modem.at_fd < 0) {               /* port absent or being reopened */
            int fd = open(g_modem.cfg.at_dev, O_RDWR);

            if (fd < 0) {
                open_wait_ms += AT_OPEN_RETRY_MS;
                if (open_wait_ms >= next_warn_ms) {   /* warn at first crossing, then every AT_OPEN_WARN_MS */
                    MODEM_LOG("still unable to open %s after %d ms: errno=%d; retrying",
                              g_modem.cfg.at_dev, open_wait_ms, errno);
                    next_warn_ms += AT_OPEN_WARN_MS;
                }
                sleep_ms(AT_OPEN_RETRY_MS);
                continue;
            }
            open_wait_ms = 0;
            next_warn_ms = AT_OPEN_WARN_MS;
            fcntl(fd, F_SETFL, fcntl(fd, F_GETFL, 0) | O_NONBLOCK);
            pthread_mutex_lock(&g_modem.at_fd_lock);
            g_modem.at_fd = fd;
            pthread_mutex_unlock(&g_modem.at_fd_lock);
        }

        n = (int)read(g_modem.at_fd, chunk, sizeof(chunk));
        if (n > 0) {
            at_capture(chunk, (size_t)n);
        } else if (n < 0 && errno != EAGAIN && errno != EWOULDBLOCK) {
            at_fd_close();                     /* port gone -> reopen */
            sleep_ms(50);
        } else {
            sleep_ms(MODEM_POLL_MS);           /* idle */
        }
    }

    at_fd_close();
    return NULL;
}

static void at_start(void)
{
    pthread_mutex_init(&g_modem.at_cmd_lock, NULL);
    pthread_mutex_init(&g_modem.at_fd_lock, NULL);
    pthread_mutex_init(&g_modem.at_buf_lock, NULL);
    g_modem.at_fd  = -1;
    g_modem.at_run = 1;
    if (pthread_create(&g_modem.at_reader, NULL, at_reader_fn, NULL) == 0)
        g_modem.at_started = 1;
    else
        MODEM_LOG("create AT reader failed");
}

static void at_stop(void)
{
    if (g_modem.at_started) {
        g_modem.at_run = 0;
        pthread_join(g_modem.at_reader, NULL);
        g_modem.at_started = 0;
    }
    pthread_mutex_destroy(&g_modem.at_cmd_lock);
    pthread_mutex_destroy(&g_modem.at_fd_lock);
    pthread_mutex_destroy(&g_modem.at_buf_lock);
}

/* Write the whole buffer to the AT fd, retrying soft errors; at_fd_lock keeps
 * the reader from closing the fd mid-write. Returns bytes written. */
static int at_write_all(const char *buf, int len)
{
    long deadline = now_ms() + 1000;
    int  off = 0;

    while (off < len && now_ms() < deadline) {
        ssize_t w;

        pthread_mutex_lock(&g_modem.at_fd_lock);
        w = (g_modem.at_fd >= 0) ? write(g_modem.at_fd, buf + off, len - off) : -1;
        pthread_mutex_unlock(&g_modem.at_fd_lock);

        if (w > 0)
            off += (int)w;
        else if (w < 0 && (errno == EAGAIN || errno == EWOULDBLOCK || errno == EINTR))
            sleep_ms(MODEM_POLL_MS);
        else
            break;
    }
    return off;
}

/* Send one AT command and wait for OK/ERROR. 1=OK, 0=ERROR, -1=timeout/not ready. */
static int at_cmd(const char *cmd, char *resp, size_t resp_size, int timeout_ms)
{
    char line[64];
    long deadline;
    int  n, rc = -1;

    pthread_mutex_lock(&g_modem.at_cmd_lock);

    if (g_modem.at_fd < 0) {               /* port not ready yet (quiet) */
        pthread_mutex_unlock(&g_modem.at_cmd_lock);
        return -1;
    }

    pthread_mutex_lock(&g_modem.at_buf_lock);
    g_modem.at_len = 0;
    g_modem.at_buf[0] = '\0';
    g_modem.at_capturing = 1;
    pthread_mutex_unlock(&g_modem.at_buf_lock);

    n = snprintf(line, sizeof(line), "%s\r", cmd);
    if (n <= 0 || at_write_all(line, n) != n) {
        MODEM_LOG("write '%s' failed: errno=%d", cmd, errno);
    } else {
        deadline = now_ms() + timeout_ms;
        while (now_ms() < deadline) {
            pthread_mutex_lock(&g_modem.at_buf_lock);
            if (strstr(g_modem.at_buf, "ERROR"))
                rc = 0;
            else if (strstr(g_modem.at_buf, "OK\r") || strstr(g_modem.at_buf, "OK\n"))
                rc = 1;
            pthread_mutex_unlock(&g_modem.at_buf_lock);
            if (rc >= 0)
                break;
            sleep_ms(MODEM_POLL_MS);
        }
    }

    pthread_mutex_lock(&g_modem.at_buf_lock);
    if (resp && resp_size) {
        strncpy(resp, g_modem.at_buf, resp_size - 1);
        resp[resp_size - 1] = '\0';
    }
    g_modem.at_capturing = 0;
    pthread_mutex_unlock(&g_modem.at_buf_lock);
    pthread_mutex_unlock(&g_modem.at_cmd_lock);
    return rc;
}

static int at_ready(void)
{
    if (at_cmd("AT", NULL, 0, 500) == 1)
        return 1;
    g_modem.at_reopen = 1; /* reopen a fresh session until the channel answers */
    return 0;
}

static int net_is_online(void)
{
    char name[32] = { 0 };

    if (netmgmt_utils_get_default_dev(name) != 0)
        return 0;
    return strncmp(name, "eth", 3) == 0;
}

static int modem_dial(void)
{
    char resp[256];
    int  rc = at_cmd(g_modem.cfg.dial_cmd, resp, sizeof(resp),
                     g_modem.cfg.dial_timeout_ms);

    if (rc == 1)
        MODEM_LOG("dial '%s' -> OK", g_modem.cfg.dial_cmd);
    return rc; /* 1=OK, 0=ERROR (not ready, retry), -1=I/O error */
}

static int wait_until(int (*pred)(void), long deadline)
{
    while (!pred()) {
        if (now_ms() >= deadline)
            return -1;
        sleep_ms(MODEM_POLL_MS);
    }
    return 0;
}

static int dial_ready(void)
{
    return modem_dial() == 1 || net_is_online();
}

static int wake_attempt(void)
{
    long deadline = now_ms() + g_modem.cfg.wake_timeout_ms;

    req_ready_set(1);

    if (wait_until(at_ready, deadline) < 0) {
        MODEM_LOG("timeout waiting for AT channel %s", g_modem.cfg.at_dev);
        return -1;
    }

    if (wait_until(dial_ready, deadline) < 0) {
        MODEM_LOG("timeout: dial not accepted");
        return -1;
    }

    if (netmgmt_utils_renew_dhcp(RT_NET_DEV_LAN) != 0)
        MODEM_LOG("dhcp renew request failed (continuing)");

    if (wait_until(net_is_online, deadline) < 0) {
        MODEM_LOG("timeout: modem NIC did not come online");
        return -1;
    }
    MODEM_LOG("online");
    return 0;
}

static void apply_defaults(const modem_cfg_t *cfg)
{
    modem_cfg_t *d = &g_modem.cfg;

    d->req_ready_gpio  = MODEM_DEF_REQ_READY_GPIO;
    d->wake_timeout_ms = MODEM_DEF_WAKE_TIMEOUT_MS;
    d->at_dev          = MODEM_DEF_AT_DEV;
    d->dial_cmd        = MODEM_DEF_DIAL_CMD;
    d->dial_timeout_ms = MODEM_DEF_DIAL_TIMEOUT_MS;

    if (!cfg)
        return;

    if (cfg->req_ready_gpio > 0)  d->req_ready_gpio  = cfg->req_ready_gpio;
    if (cfg->wake_timeout_ms > 0) d->wake_timeout_ms = cfg->wake_timeout_ms;
    if (cfg->at_dev)              d->at_dev          = cfg->at_dev;
    if (cfg->dial_cmd)            d->dial_cmd        = cfg->dial_cmd;
    if (cfg->dial_timeout_ms > 0) d->dial_timeout_ms = cfg->dial_timeout_ms;
}

static void latch_wakeup_source(void)
{
    g_modem.wake_src[0] = '\0';
    if (!g_modem.pmu)
        return;

    if (drv_pmu_wakeup_source_get(g_modem.pmu, g_modem.wake_src,
                                  sizeof(g_modem.wake_src)) != 0) {
        g_modem.wake_src[0] = '\0';
        return;
    }
    MODEM_LOG("wakeup source: %s", g_modem.wake_src);
}

int modem_init(const modem_cfg_t *cfg)
{
    if (g_modem.inited)
        return 0;

    memset(&g_modem, 0, sizeof(g_modem));
    apply_defaults(cfg);

    if (g_modem.cfg.req_ready_gpio < 0 ||
        g_modem.cfg.req_ready_gpio >= FPIOA_PIN_MAX_NUM) {
        MODEM_LOG("invalid req_ready gpio %d", g_modem.cfg.req_ready_gpio);
        return -1;
    }

    drv_fpioa_set_pin_func(g_modem.cfg.req_ready_gpio,
                           GPIO0 + g_modem.cfg.req_ready_gpio);

    if (drv_gpio_inst_create(g_modem.cfg.req_ready_gpio,
                             &g_modem.req_ready) != 0) {
        MODEM_LOG("create req_ready gpio %d failed",
                  g_modem.cfg.req_ready_gpio);
        return -1;
    }

    if (drv_gpio_mode_set(g_modem.req_ready, GPIO_DM_OUTPUT) != 0) {
        MODEM_LOG("set req_ready output failed");
        drv_gpio_inst_destroy(&g_modem.req_ready);
        return -1;
    }
    req_ready_set(0);

    if (drv_pmu_inst_create(&g_modem.pmu) != 0) {
        MODEM_LOG("PMU unavailable; shutdown/wakeup-source disabled");
        g_modem.pmu = NULL;
    }

    latch_wakeup_source();
    at_start();
    irled_start();   /* light-controlled IR illuminator; independent of the AT link */

    g_modem.inited = 1;
    MODEM_LOG("init ok: req_ready=GPIO%d at=%s",
              g_modem.cfg.req_ready_gpio, g_modem.cfg.at_dev);
    return 0;
}

void modem_deinit(void)
{
    if (!g_modem.inited)
        return;

    at_stop();   /* stop the AT reader thread and close the port */
    irled_stop(); /* stop the day/night poll loop, IR off */

    if (g_modem.req_ready)
        drv_gpio_inst_destroy(&g_modem.req_ready);
    if (g_modem.pmu)
        drv_pmu_inst_destroy(&g_modem.pmu);

    g_modem.inited = 0;
}

const char *board_get_wakeup_source(void)
{
    return (g_modem.inited && g_modem.wake_src[0]) ? g_modem.wake_src : NULL;
}

int modem_wake(void)
{
    if (!g_modem.inited) {
        MODEM_LOG("wake before init");
        return -1;
    }

    if (wake_attempt() == 0) {
        return 0;
    }

    MODEM_LOG("wake failed");
    return -1;
}

int modem_get_imei(char *buf, size_t size)
{
    char resp[256];
    int  rc, i, start = -1;

    if (!g_modem.inited || !buf || size < MODEM_IMEI_LEN + 1)
        return -1;

    if (g_modem.imei_valid) {
        memcpy(buf, g_modem.imei, MODEM_IMEI_LEN + 1);
        return 0;
    }

    rc = at_cmd("AT+CGSN=1", resp, sizeof(resp), 5000);
    if (rc != 1) {
        MODEM_LOG("AT+CGSN=1 failed (%d)", rc);
        return -1;
    }

    for (i = 0; resp[i]; ) {
        int j;

        if (resp[i] < '0' || resp[i] > '9') {
            i++;
            continue;
        }
        for (j = i; resp[j] >= '0' && resp[j] <= '9'; j++)
            ;
        if (j - i == MODEM_IMEI_LEN) {
            start = i;
            break;
        }
        i = j;
    }

    if (start < 0) {
        MODEM_LOG("no IMEI in response");
        return -1;
    }

    memcpy(g_modem.imei, resp + start, MODEM_IMEI_LEN);
    g_modem.imei[MODEM_IMEI_LEN] = '\0';
    g_modem.imei_valid = 1;

    memcpy(buf, g_modem.imei, MODEM_IMEI_LEN + 1);
    MODEM_LOG("IMEI %s", g_modem.imei);
    return 0;
}

int modem_enter_edrx(void)
{
    if (!g_modem.inited) {
        MODEM_LOG("enter_edrx before init");
        return -1;
    }

    req_ready_set(0);
    MODEM_LOG("REQ_READY low, shutting down");

    if (!g_modem.pmu) {
        MODEM_LOG("no PMU handle; cannot shut down");
        return -1;
    }

    drv_pmu_shutdown_now(g_modem.pmu);

    MODEM_LOG("shutdown did not take effect");
    return -1;
}

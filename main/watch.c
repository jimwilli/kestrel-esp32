/*
 * Watch every Kestrel DROP in range.
 *
 * Everything here runs in the NimBLE host task: GAP and GATT callbacks, and
 * a 100 ms callout that drives timers. That keeps the device table free of
 * locking.
 *
 * Device life cycle:
 *
 *   HEARD ──connect──▶ CONNECTING ──▶ SETUP ──▶ WATCHING
 *     ▲                     │            │          │ disconnect / no readings
 *     └──── failed ─────────┴────────────┘          ▼
 *                                                  LOST: a "missed reading" line
 *                                                  in place of the first missed
 *                                                  reading, then a connection
 *                                                  attempt every retry interval
 *                                                  for the retry window
 *                                                     │ window over
 *                                                     ▼
 *                                                  DORMANT: reconnect only when
 *                                                  it is heard advertising
 */
#include "watch.h"

#include <inttypes.h>
#include <stdio.h>
#include <string.h>
#include <time.h>

#include "esp_log.h"
#include "esp_timer.h"
#include "host/ble_hs.h"
#include "host/util/util.h"
#include "kestrel/drop.h"
#include "kestrel/hdlc.h"
#include "kestrel/link.h"
#include "nimble/nimble_port.h"
#include "report.h"
#include "sdkconfig.h"

static const char *TAG = "watch";

#define S_US 1000000LL
#define TICK_MS 100
#define CONNECT_TIMEOUT_MS 15000
#define RETRY_INTERVAL_US ((int64_t)CONFIG_KESTREL_RETRY_INTERVAL_S * S_US)
#define RETRY_WINDOW_US ((int64_t)CONFIG_KESTREL_RETRY_WINDOW_MIN * 60 * S_US)
#define MAX_ATTEMPTS (int)(RETRY_WINDOW_US / RETRY_INTERVAL_US)
#define BATCH_DELAY_US (300 * 1000LL) /* notifications of one update settle */
#define MISSED_GRACE_US (2 * S_US)    /* late, before a reading counts as missed */
#define STALL_UPDATES 3               /* missed updates before dropping a link */
#define NAME_WAIT_US (1 * S_US)       /* let a scan response bring the name */
#define HEARD_HOLDOFF_US (30 * S_US)  /* after a failed connect on hearing it */
#define LINK_TIMEOUT_US (5 * S_US)
#define CLOCK_CHECK_US (24 * 3600 * S_US) /* how often a DROP's clock is checked */
#define CLOCK_RETRY_US (3600 * S_US)      /* after a check that failed */
#define CLOCK_TOLERANCE_S 2               /* a DROP clock this close is left alone */
#define DEFAULT_TX_S 5
#define MAX_MEAS 15
#define MAX_CHRS 40

enum state { ST_FREE, ST_HEARD, ST_CONNECTING, ST_SETUP, ST_WATCHING, ST_LOST, ST_DORMANT };
enum why { WHY_NEW, WHY_RETRY, WHY_HEARD_AGAIN };

enum step {
    STEP_DISC_SVC, STEP_DISC_CHRS, STEP_DISC_DSCS, STEP_READ_SETTINGS, STEP_READ_NAME,
    STEP_READ_SERIAL,
    STEP_MDS_SVC, STEP_MDS_CHRS, STEP_MDS_DSCS, STEP_MDS_CCCD, STEP_LINK_SEND,
    STEP_LINK_WAIT, STEP_LINK_ACK, STEP_SET_SEND, STEP_SET_WAIT, STEP_SUBSCRIBE, STEP_DONE,
};

struct meas_chr {
    uint16_t id, val, cccd;
    uint8_t props;
};

struct dev {
    enum state st;
    ble_addr_t addr;
    char addr_str[18];
    char name[KL_DROP_NAME_MAX + 1];
    const char *model;
    uint16_t model_code;
    char serial[24];
    uint16_t conn;

    /* Scheduling */
    enum why why;
    bool heard;           /* advertising seen since the last connect */
    int64_t not_before;   /* HEARD/DORMANT: earliest connect */
    int64_t lost_at;      /* LOST: when the connection went */
    int64_t missed_due;   /* LOST: when the first reading was missed */
    bool missed_said;
    int lost_reason;
    int attempt;          /* LOST: attempts made */
    int64_t next_attempt; /* LOST */
    int term_reason; /* we closed it: why (0: we did not) */

    /* GATT setup */
    enum step step;
    int idx;
    uint16_t svc_start, svc_end, mds_start, mds_end;
    uint16_t settings_h, name_h, p2c_val, p2c_cccd, c2p_val;
    struct meas_chr meas[MAX_MEAS];
    int nmeas, nsubscribed;
    uint16_t chr_vals[MAX_CHRS]; /* every characteristic value, for descriptors */
    int nchr;

    /* LiNK: reading and setting the DROP's clock */
    uint8_t tx[KL_HDLC_ENCODED_MAX(64) + KL_MDS_CHUNK];
    size_t tx_len, tx_off;
    int64_t link_deadline;
    bool link_got_ack, link_data_ready, link_nacked;
    uint8_t nack_reason;
    enum step after_send;
    bool link_ok;                 /* LiNK indications are on for this connection */
    enum kl_dt_layout dt_layout;  /* as the DROP sends its time */
    uint8_t dt_len;
    int64_t clock_checked;        /* when the DROP's clock was last compared (0: never) */
    int64_t drop_off_s;           /* DROP clock minus UTC, at the last check */
    bool clock_set_needed;

    /* Readings */
    uint8_t tx_s;
    int64_t watch_start, last_reading, batch_first;
    bool batch_pending;
    struct kl_measurement cur[MAX_MEAS];
    bool have[MAX_MEAS];
};

static struct dev s_devs[CONFIG_KESTREL_MAX_DEVICES];
static uint8_t s_own_addr_type;
static bool s_synced;
static struct dev *s_connecting;
static struct ble_npl_callout s_tick;
static struct kl_hdlc_decoder s_dec; /* one LiNK exchange at a time, ... */
static struct dev *s_link_dev;       /* ... by this device */
static bool s_table_full_said;
static ble_uuid_any_t s_drop_svc, s_mds_svc, s_mds_p2c, s_mds_c2p;

static int gap_event(struct ble_gap_event *ev, void *arg);
static void step(struct dev *d);
static void connect_failed(struct dev *d, int reason);

/* ---------- helpers ---------- */

static int64_t now_us(void) { return esp_timer_get_time(); }

static const char *who(const struct dev *d) { return d->name[0] ? d->name : d->addr_str; }

static struct report_dev rdev(const struct dev *d)
{
    return (struct report_dev){
        .slot = (int)(d - s_devs), .name = who(d), .address = d->addr_str,
        .serial = d->serial[0] ? d->serial : NULL, .model = d->model_code};
}

#define EVENT(t, d, code, a, b, c)                                                         \
    do {                                                                                   \
        struct report_dev r_ = rdev(d);                                                    \
        report_event((t), &r_, (code), (a), (b), (c));                                     \
    } while (0)

/* Reason code (see report.h) for a NimBLE status. */
static int norm_reason(int st)
{
    if (st == BLE_HS_ETIMEOUT)
        return REASON_NOT_FOUND;
    if (st > BLE_HS_ERR_HCI_BASE && st < BLE_HS_ERR_HCI_BASE + 0x100)
        return st - BLE_HS_ERR_HCI_BASE;
    return REASON_ERROR;
}

static struct dev *find_by_addr(const ble_addr_t *a)
{
    for (int i = 0; i < CONFIG_KESTREL_MAX_DEVICES; i++)
        if (s_devs[i].st != ST_FREE && ble_addr_cmp(&s_devs[i].addr, a) == 0)
            return &s_devs[i];
    return NULL;
}

static int connections_in_use(void)
{
    int n = 0;
    for (int i = 0; i < CONFIG_KESTREL_MAX_DEVICES; i++)
        if (s_devs[i].st == ST_CONNECTING || s_devs[i].st == ST_SETUP ||
            s_devs[i].st == ST_WATCHING)
            n++;
    return n;
}

/* DROP-service characteristic id from a 128-bit UUID, or -1. */
static int drop_chr_id(const ble_uuid_t *u)
{
    if (u->type != BLE_UUID_TYPE_128)
        return -1;
    const uint8_t *a = BLE_UUID128(u)->value, *b = s_drop_svc.u128.value;
    for (int i = 0; i < 16; i++)
        if (i != 12 && i != 13 && a[i] != b[i])
            return -1;
    return a[12] | (a[13] << 8);
}

/* ---------- scanning ---------- */

/* A DROP is being set up (GATT discovery, LiNK, subscribing). */
static bool setup_in_progress(void)
{
    for (int i = 0; i < CONFIG_KESTREL_MAX_DEVICES; i++)
        if (s_devs[i].st == ST_SETUP)
            return true;
    return false;
}

/*
 * Scan, except while connecting or setting up a DROP: setup is a burst of
 * GATT traffic, and scanning on top of it starved Wi-Fi of air time (it lost
 * the access point's beacons). The tick restarts the scan once setup is over.
 */
static volatile int64_t s_pause_until; /* esp_timer time */

void watch_scan_pause(uint32_t ms)
{
    s_pause_until = ms ? esp_timer_get_time() + (int64_t)ms * 1000 : 0;
    if (ms && s_synced && ble_gap_disc_active())
        ble_gap_disc_cancel(); /* the tick restarts it when the pause ends */
}

static void scan_start(void)
{
    if (!s_synced || s_connecting || setup_in_progress() || ble_gap_disc_active() ||
        esp_timer_get_time() < s_pause_until)
        return;
    struct ble_gap_disc_params p = {
        .itvl = 0x50, .window = 0x30, /* 50 ms every 80 ms: leaves air time for links */
        .passive = 0,                 /* scan responses carry the name */
        .filter_duplicates = 0,       /* keep hearing devices: DORMANT needs it */
    };
    int rc = ble_gap_disc(s_own_addr_type, BLE_HS_FOREVER, &p, gap_event, NULL);
    if (rc != 0 && rc != BLE_HS_EALREADY)
        ESP_LOGW(TAG, "scan start failed: %d", rc);
}

static void on_advert(const struct ble_gap_disc_desc *desc)
{
    struct ble_hs_adv_fields f;
    if (ble_hs_adv_parse_fields(&f, desc->data, desc->length_data) != 0)
        return;

    struct dev *d = find_by_addr(&desc->addr);
    const char *model = NULL;
    uint16_t model_code = 0;

    if (f.mfg_data && f.mfg_data_len >= 4 &&
        kl_get_le16(f.mfg_data) == KL_NK_COMPANY_ID) {
        model_code = kl_get_le16(f.mfg_data + 2);
        model = kl_drop_model_name(model_code);
    }
    if (!d && !model)
        return; /* not a DROP, or a scan response we cannot place yet */

    int64_t now = now_us();
    if (!d) {
        for (int i = 0; i < CONFIG_KESTREL_MAX_DEVICES && !d; i++)
            if (s_devs[i].st == ST_FREE)
                d = &s_devs[i];
        if (!d) {
            if (!s_table_full_said)
                report_event(now, NULL, EV_TABLE_FULL, CONFIG_KESTREL_MAX_DEVICES, 0, 0);
            s_table_full_said = true;
            return;
        }
        memset(d, 0, sizeof *d);
        d->addr = desc->addr;
        snprintf(d->addr_str, sizeof d->addr_str, "%02X:%02X:%02X:%02X:%02X:%02X",
                 desc->addr.val[5], desc->addr.val[4], desc->addr.val[3],
                 desc->addr.val[2], desc->addr.val[1], desc->addr.val[0]);
        d->st = ST_HEARD;
        d->why = WHY_NEW;
        d->conn = BLE_HS_CONN_HANDLE_NONE;
        d->not_before = now + NAME_WAIT_US;
    }
    if (model) {
        d->model = model;
        d->model_code = model_code;
    }
    if (f.name && f.name_len > 0 && d->st != ST_WATCHING) {
        size_t n = f.name_len < KL_DROP_NAME_MAX ? f.name_len : KL_DROP_NAME_MAX;
        memcpy(d->name, f.name, n);
        d->name[n] = '\0';
    }
    if (d->st == ST_HEARD || d->st == ST_DORMANT)
        d->heard = true;
}

/* ---------- connecting ---------- */

static void connect_start(struct dev *d, int64_t now)
{
    if (ble_gap_disc_active())
        ble_gap_disc_cancel();

    switch (d->why) {
    case WHY_NEW:
        EVENT(now, d, EV_FOUND, 0, 0, 0);
        break;
    case WHY_RETRY:
        EVENT(now, d, EV_RECONNECT_ATTEMPT, d->attempt, MAX_ATTEMPTS, 0);
        break;
    case WHY_HEARD_AGAIN:
        EVENT(now, d, EV_HEARD_AGAIN, 0, 0, 0);
        break;
    }

    d->heard = false;
    d->term_reason = 0;
    d->st = ST_CONNECTING;
    s_connecting = d;
    int rc = ble_gap_connect(s_own_addr_type, &d->addr, CONNECT_TIMEOUT_MS, NULL,
                             gap_event, d);
    if (rc != 0) {
        ESP_LOGW(TAG, "%s: connect request failed: %d", who(d), rc);
        s_connecting = NULL;
        connect_failed(d, REASON_ERROR);
    }
}

/* A connection attempt or its setup failed; the link (if any) is gone. */
static void connect_failed(struct dev *d, int reason)
{
    int64_t now = now_us();

    d->conn = BLE_HS_CONN_HANDLE_NONE;
    switch (d->why) {
    case WHY_NEW:
        EVENT(now, d, EV_CONNECT_FAILED, reason, 0, 0);
        d->st = ST_HEARD;
        d->not_before = now + HEARD_HOLDOFF_US;
        break;
    case WHY_HEARD_AGAIN:
        EVENT(now, d, EV_RECONNECT_FAILED, 0, MAX_ATTEMPTS, reason);
        d->st = ST_DORMANT;
        d->not_before = now + HEARD_HOLDOFF_US;
        break;
    case WHY_RETRY:
        EVENT(now, d, EV_RECONNECT_FAILED, d->attempt, MAX_ATTEMPTS, reason);
        if (d->attempt >= MAX_ATTEMPTS) {
            EVENT(now, d, EV_GAVE_UP, d->attempt, RETRY_WINDOW_US / S_US, 0);
            d->st = ST_DORMANT;
            d->not_before = 0;
        } else {
            d->st = ST_LOST;
        }
        break;
    }
    d->heard = false;
}

static void watching(struct dev *d)
{
    int64_t now = now_us();

    d->st = ST_WATCHING;
    d->watch_start = now;
    d->last_reading = 0;
    d->batch_pending = false;
    memset(d->have, 0, sizeof d->have);

    switch (d->why) {
    case WHY_NEW:
        EVENT(now, d, EV_WATCHING, d->nsubscribed, d->tx_s, 0);
        break;
    case WHY_RETRY:
        EVENT(now, d, EV_RECONNECTED, d->attempt, MAX_ATTEMPTS, (now - d->lost_at) / S_US);
        break;
    case WHY_HEARD_AGAIN:
        EVENT(now, d, EV_RECONNECTED, 0, MAX_ATTEMPTS, (now - d->lost_at) / S_US);
        break;
    }
}

static void print_batch(struct dev *d)
{
    d->batch_pending = false;
    d->last_reading = d->batch_first;
    struct report_dev r = rdev(d);
    report_reading(d->batch_first, &r, d->cur, d->have, d->nmeas);
}

static void connection_lost(struct dev *d, int reason)
{
    int64_t now = now_us();

    if (d->batch_pending)
        print_batch(d);
    d->lost_reason = d->term_reason ? d->term_reason : norm_reason(reason);
    d->st = ST_LOST;
    d->conn = BLE_HS_CONN_HANDLE_NONE;
    d->lost_at = now;
    d->attempt = 0;
    d->next_attempt = now + RETRY_INTERVAL_US;
    d->missed_said = false;
    /* The message goes in place of the first reading that does not come. */
    int64_t due = d->last_reading ? d->last_reading + d->tx_s * S_US + MISSED_GRACE_US : now;
    d->missed_due = due > now ? due : now;
}

static void say_missed(struct dev *d)
{
    EVENT(d->missed_due, d, EV_MISSED, d->lost_reason, d->lost_at, d->last_reading);
    d->missed_said = true;
}

/* ---------- GATT setup ---------- */

static bool setup_current(struct dev *d, uint16_t conn)
{
    return d->st == ST_SETUP && d->conn == conn;
}

static void setup_fail(struct dev *d, const char *what, int status)
{
    uint16_t conn = d->conn;

    ESP_LOGW(TAG, "%s: %s failed: error %d", who(d), what, status);
    /* connect_failed() moves the state on, so the disconnect event is ignored. */
    connect_failed(d, REASON_SETUP);
    ble_gap_terminate(conn, BLE_ERR_REM_USER_CONN_TERM);
}

static bool link_current(struct dev *d, uint16_t conn)
{
    return (d->st == ST_SETUP || d->st == ST_WATCHING) && d->conn == conn && s_link_dev == d;
}

/* The LiNK exchange is over: carry on with setup, or keep watching. */
static void link_done(struct dev *d)
{
    if (s_link_dev == d)
        s_link_dev = NULL;
    if (d->st == ST_SETUP) {
        d->step = STEP_SUBSCRIBE;
        d->idx = 0;
        step(d);
    } else {
        d->step = STEP_DONE;
    }
}

/* LiNK is optional: on any problem, carry on without it. */
static void link_skip(struct dev *d, const char *why)
{
    bool setting = d->step == STEP_SET_SEND || d->step == STEP_SET_WAIT;
    ESP_LOGW(TAG, "%s: clock not %s over LiNK: %s", who(d), setting ? "set" : "read", why);
    if (setting)
        EVENT(now_us(), d, EV_DROP_CLOCK, d->drop_off_s, d->link_nacked ? 1 : 2, d->nack_reason);
    if (clock_is_accurate()) /* try again in an hour */
        d->clock_checked = now_us() - CLOCK_CHECK_US + CLOCK_RETRY_US;
    link_done(d);
}

static int on_svc(uint16_t conn, const struct ble_gatt_error *err,
                  const struct ble_gatt_svc *svc, void *arg)
{
    struct dev *d = arg;
    bool mds = d->step == STEP_MDS_SVC;

    if (!setup_current(d, conn))
        return 0;
    if (err->status == 0) {
        if (mds) {
            d->mds_start = svc->start_handle;
            d->mds_end = svc->end_handle;
        } else if (!d->svc_start) {
            d->svc_start = svc->start_handle;
            d->svc_end = svc->end_handle;
        }
        return 0;
    }
    if (mds) {
        if (err->status != BLE_HS_EDONE || !d->mds_start) {
            link_skip(d, "no LiNK service");
            return 0;
        }
        d->step = STEP_MDS_CHRS;
    } else {
        if (err->status != BLE_HS_EDONE) {
            setup_fail(d, "service discovery", err->status);
            return 0;
        }
        if (!d->svc_start) {
            setup_fail(d, "DROP service lookup", 0);
            return 0;
        }
        d->step = STEP_DISC_CHRS;
    }
    step(d);
    return 0;
}

static int on_chr(uint16_t conn, const struct ble_gatt_error *err,
                  const struct ble_gatt_chr *chr, void *arg)
{
    struct dev *d = arg;
    bool mds = d->step == STEP_MDS_CHRS;

    if (!setup_current(d, conn))
        return 0;
    if (err->status == 0) {
        if (mds) {
            if (ble_uuid_cmp(&chr->uuid.u, &s_mds_p2c.u) == 0)
                d->p2c_val = chr->val_handle;
            else if (ble_uuid_cmp(&chr->uuid.u, &s_mds_c2p.u) == 0)
                d->c2p_val = chr->val_handle;
            return 0;
        }
        if (d->nchr < MAX_CHRS)
            d->chr_vals[d->nchr++] = chr->val_handle;
        int id = drop_chr_id(&chr->uuid.u);
        if (id >= 0x0001 && id <= 0x000F && d->nmeas < MAX_MEAS) {
            d->meas[d->nmeas++] = (struct meas_chr){
                .id = (uint16_t)id, .val = chr->val_handle, .props = chr->properties};
        } else if (id == KL_DROP_CHAR_SETTINGS) {
            d->settings_h = chr->val_handle;
        } else if (id == KL_DROP_CHAR_NAME) {
            d->name_h = chr->val_handle;
        }
        return 0;
    }
    if (mds) {
        if (err->status != BLE_HS_EDONE || !d->p2c_val || !d->c2p_val) {
            link_skip(d, "LiNK characteristics missing");
            return 0;
        }
        d->step = STEP_MDS_DSCS;
    } else {
        if (err->status != BLE_HS_EDONE) {
            setup_fail(d, "characteristic discovery", err->status);
            return 0;
        }
        if (d->nmeas == 0) {
            setup_fail(d, "measurement lookup", 0);
            return 0;
        }
        d->step = STEP_DISC_DSCS;
    }
    step(d);
    return 0;
}

static int on_dsc(uint16_t conn, const struct ble_gatt_error *err, uint16_t chr_val,
                  const struct ble_gatt_dsc *dsc, void *arg)
{
    struct dev *d = arg;
    bool mds = d->step == STEP_MDS_DSCS;

    if (!setup_current(d, conn))
        return 0;
    if (err->status == 0) {
        if (ble_uuid_u16(&dsc->uuid.u) != BLE_GATT_DSC_CLT_CFG_UUID16)
            return 0;
        if (mds) {
            /* The first CCCD after P2C's value, before C2P's (if C2P follows). */
            if (!d->p2c_cccd && dsc->handle > d->p2c_val &&
                (d->c2p_val < d->p2c_val || dsc->handle < d->c2p_val))
                d->p2c_cccd = dsc->handle;
            return 0;
        }
        /* A descriptor belongs to the closest characteristic value before it. */
        uint16_t owner = 0;
        for (int i = 0; i < d->nchr; i++)
            if (d->chr_vals[i] < dsc->handle && d->chr_vals[i] > owner)
                owner = d->chr_vals[i];
        for (int i = 0; i < d->nmeas; i++)
            if (d->meas[i].val == owner)
                d->meas[i].cccd = dsc->handle;
        return 0;
    }
    if (err->status != BLE_HS_EDONE) {
        if (mds)
            link_skip(d, "descriptor discovery failed");
        else
            setup_fail(d, "descriptor discovery", err->status);
        return 0;
    }
    if (mds) {
        if (!d->p2c_cccd) {
            link_skip(d, "no indication descriptor");
            return 0;
        }
        d->step = STEP_MDS_CCCD;
    } else {
        d->step = STEP_READ_SETTINGS;
    }
    step(d);
    return 0;
}

static int on_read(uint16_t conn, const struct ble_gatt_error *err,
                   struct ble_gatt_attr *attr, void *arg)
{
    struct dev *d = arg;
    uint8_t buf[32];
    uint16_t n = 0;

    if (!setup_current(d, conn))
        return 0;
    if (err->status == 0 && attr && attr->om)
        ble_hs_mbuf_to_flat(attr->om, buf, sizeof buf, &n);

    if (d->step == STEP_READ_SETTINGS) {
        struct kl_drop_settings s;
        if (err->status == 0 && kl_drop_settings_decode(buf, n, &s) &&
            s.tx_rate_s >= KL_DROP_TX_MIN && s.tx_rate_s <= KL_DROP_TX_MAX)
            d->tx_s = s.tx_rate_s;
        d->step = STEP_READ_NAME;
    } else {
        if (err->status == 0 && n > 0) {
            size_t len = strnlen((const char *)buf, n < KL_DROP_NAME_MAX ? n : KL_DROP_NAME_MAX);
            if (len > 0) {
                memcpy(d->name, buf, len);
                d->name[len] = '\0';
            }
        }
        d->step = STEP_READ_SERIAL;
    }
    step(d);
    return 0;
}

/* The serial number names the device in MQTT topics. Fall back on the
 * digits at the end of the name ("D3 - 3204547"), then the address. */
static void serial_fallback(struct dev *d)
{
    size_t n = strlen(d->name), i = n;
    while (i > 0 && d->name[i - 1] >= '0' && d->name[i - 1] <= '9')
        i--;
    if (n - i >= 4) {
        snprintf(d->serial, sizeof d->serial, "%s", d->name + i);
        return;
    }
    size_t o = 0;
    for (const char *p = d->addr_str; *p && o + 1 < sizeof d->serial; p++)
        if (*p != ':')
            d->serial[o++] = *p;
    d->serial[o] = '\0';
}

static int on_serial(uint16_t conn, const struct ble_gatt_error *err, struct ble_gatt_attr *attr,
                     void *arg)
{
    struct dev *d = arg;

    if (!setup_current(d, conn))
        return 0;
    if (err->status == 0) {
        uint8_t buf[sizeof d->serial];
        uint16_t n = 0;
        if (!d->serial[0] && attr && attr->om &&
            ble_hs_mbuf_to_flat(attr->om, buf, sizeof buf - 1, &n) == 0) {
            size_t o = 0;
            for (uint16_t i = 0; i < n; i++)
                if (buf[i] > ' ' && buf[i] < 0x7F && buf[i] != '/' && buf[i] != '+' &&
                    buf[i] != '#')
                    d->serial[o++] = (char)buf[i]; /* safe in a topic */
            d->serial[o] = '\0';
        }
        return 0;
    }
    if (!d->serial[0])
        serial_fallback(d);
    d->step = STEP_MDS_SVC;
    step(d);
    return 0;
}

static void link_send_chunk(struct dev *d);

static void clock_was_set(struct dev *d);

static int on_link_write(uint16_t conn, const struct ble_gatt_error *err,
                         struct ble_gatt_attr *attr, void *arg)
{
    struct dev *d = arg;

    if (!link_current(d, conn))
        return 0;
    if (err->status != 0) {
        link_skip(d, "write failed");
        return 0;
    }
    if (d->link_nacked) {
        link_skip(d, "refused");
        return 0;
    }
    d->tx_off += KL_MDS_CHUNK;
    if (d->tx_off < d->tx_len) {
        link_send_chunk(d);
        return 0;
    }
    if (d->after_send == STEP_LINK_WAIT && d->link_data_ready) {
        d->step = STEP_LINK_ACK;
    } else if (d->after_send == STEP_SET_WAIT && d->link_got_ack) {
        clock_was_set(d);
        return 0;
    } else if (d->after_send == STEP_DONE) { /* the time reply's ACK has gone */
        if (d->clock_set_needed)
            d->step = STEP_SET_SEND;
        else {
            link_done(d);
            return 0;
        }
    } else {
        d->step = d->after_send;
    }
    step(d);
    return 0;
}

static void link_send_chunk(struct dev *d)
{
    int rc = ble_gattc_write_flat(d->conn, d->c2p_val, d->tx + d->tx_off, KL_MDS_CHUNK,
                                  on_link_write, d);
    if (rc != 0)
        link_skip(d, "write failed");
}

/* Send a framed packet in zero-padded 20-byte writes, then go to next. */
static void link_send(struct dev *d, size_t n, enum step next)
{
    size_t padded = (n + KL_MDS_CHUNK - 1) / KL_MDS_CHUNK * KL_MDS_CHUNK;

    if (n == 0 || padded > sizeof d->tx) {
        link_skip(d, "frame too long");
        return;
    }
    memset(d->tx + n, 0, padded - n);
    d->tx_len = padded;
    d->tx_off = 0;
    d->after_send = next;
    link_send_chunk(d);
}

static time_t dt_to_unix(const struct kl_datetime *dt)
{
    struct tm tm = {
        .tm_year = dt->year - 1900, .tm_mon = dt->month - 1, .tm_mday = dt->day,
        .tm_hour = dt->hour, .tm_min = dt->minute, .tm_sec = dt->second,
    };
    return mktime(&tm); /* TZ is UTC (set in app_main) */
}

/* The DROP's time has arrived: set our clock from it, or decide to correct it. */
static void on_drop_time(struct dev *d, const struct kl_packet *p)
{
    struct kl_datetime dt;
    enum kl_dt_layout layout = KL_DT_UNKNOWN;

    if (!kl_datetime_decode(p->data, p->size, &dt, &layout)) {
        ESP_LOGW(TAG, "%s: time reply not understood", who(d));
        return;
    }
    d->dt_layout = layout;
    d->dt_len = (uint8_t)p->size;
    if (!clock_is_set()) {
        clock_set_utc(&dt);
        EVENT(now_us(), d, EV_CLOCK, CLOCK_DROP, (int64_t)time(NULL), 0);
        return;
    }
    if (!clock_is_accurate())
        return;
    int64_t utc = (clock_now_us() + S_US / 2) / S_US;
    d->drop_off_s = (int64_t)dt_to_unix(&dt) - utc;
    d->clock_checked = now_us();
    d->clock_set_needed = d->drop_off_s >= CLOCK_TOLERANCE_S || d->drop_off_s <= -CLOCK_TOLERANCE_S;
    if (!d->clock_set_needed)
        ESP_LOGW(TAG, "%s: clock is right (within %d s)", who(d), CLOCK_TOLERANCE_S);
}

static void clock_was_set(struct dev *d)
{
    ESP_LOGW(TAG, "%s: clock was %lld s %s; set to UTC", who(d),
             (long long)(d->drop_off_s < 0 ? -d->drop_off_s : d->drop_off_s),
             d->drop_off_s < 0 ? "behind" : "ahead");
    EVENT(now_us(), d, EV_DROP_CLOCK, d->drop_off_s, 0, 0);
    d->drop_off_s = 0;
    link_done(d);
}

static void on_link_frame(void *ctx, const uint8_t *payload, size_t n)
{
    struct dev *d = ctx;
    struct kl_packet p;

    if (s_link_dev != d || !kl_packet_parse(payload, n, &p))
        return;
    bool getting = d->step == STEP_LINK_SEND || d->step == STEP_LINK_WAIT;
    bool setting = d->step == STEP_SET_SEND || d->step == STEP_SET_WAIT;
    if ((!getting && !setting) || d->link_nacked || (getting && d->link_data_ready))
        return;
    switch (p.type) {
    case KL_PKT_ACK:
        d->link_got_ack = true;
        if (d->step == STEP_SET_WAIT) /* else on_link_write() finishes once the write is done */
            clock_was_set(d);
        break;
    case KL_PKT_NACK:
        d->link_nacked = true;
        {
            uint16_t reason;
            d->nack_reason = kl_packet_nack_reason(&p, &reason) ? (uint8_t)reason : 0xFF;
        }
        if (d->step == STEP_LINK_WAIT || d->step == STEP_SET_WAIT)
            link_skip(d, "refused"); /* else on_link_write() skips once the write is done */
        break;
    case KL_PKT_DATA:
        if (!getting)
            break;
        on_drop_time(d, &p);
        d->link_data_ready = true;
        if (d->step == STEP_LINK_WAIT) {
            d->step = STEP_LINK_ACK;
            step(d);
        }
        break;
    }
}

static int on_write(uint16_t conn, const struct ble_gatt_error *err,
                    struct ble_gatt_attr *attr, void *arg)
{
    struct dev *d = arg;

    if (!setup_current(d, conn))
        return 0;
    if (d->step == STEP_MDS_CCCD) {
        if (err->status != 0) {
            link_skip(d, "indications refused");
            return 0;
        }
        d->link_ok = true;
        /* Read the DROP's clock: to set ours, or to correct its. */
        if (clock_is_set() && !clock_is_accurate()) {
            d->step = STEP_SUBSCRIBE;
            d->idx = 0;
        } else {
            d->step = STEP_LINK_SEND;
        }
    } else { /* STEP_SUBSCRIBE */
        if (err->status == 0)
            d->nsubscribed++;
        else
            ESP_LOGW(TAG, "%s: subscribe to 0x%04x failed: %d", who(d),
                     d->meas[d->idx].id, err->status);
        d->idx++;
    }
    step(d);
    return 0;
}

static void step(struct dev *d)
{
    static const uint8_t indicate[2] = {0x02, 0x00};
    int rc = 0;
    size_t n;

    switch (d->step) {
    case STEP_DISC_SVC:
        rc = ble_gattc_disc_svc_by_uuid(d->conn, &s_drop_svc.u, on_svc, d);
        break;
    case STEP_DISC_CHRS:
        rc = ble_gattc_disc_all_chrs(d->conn, d->svc_start, d->svc_end, on_chr, d);
        break;
    case STEP_DISC_DSCS: {
        uint16_t first = 0xFFFF;
        for (int i = 0; i < d->nchr; i++)
            if (d->chr_vals[i] < first)
                first = d->chr_vals[i];
        rc = ble_gattc_disc_all_dscs(d->conn, first, d->svc_end, on_dsc, d);
        break;
    }
    case STEP_READ_SETTINGS:
        if (!d->settings_h) {
            d->step = STEP_READ_NAME;
            step(d);
            return;
        }
        rc = ble_gattc_read(d->conn, d->settings_h, on_read, d);
        break;
    case STEP_READ_NAME:
        if (!d->name_h) {
            d->step = STEP_READ_SERIAL;
            step(d);
            return;
        }
        rc = ble_gattc_read(d->conn, d->name_h, on_read, d);
        break;
    case STEP_READ_SERIAL:
        if (d->serial[0]) { /* known from an earlier connection */
            d->step = STEP_MDS_SVC;
            step(d);
            return;
        }
        rc = ble_gattc_read_by_uuid(d->conn, 1, 0xFFFF, BLE_UUID16_DECLARE(0x2A25), on_serial, d);
        break;
    case STEP_MDS_SVC:
        rc = ble_gattc_disc_svc_by_uuid(d->conn, &s_mds_svc.u, on_svc, d);
        if (rc != 0) {
            link_skip(d, "service discovery failed");
            return;
        }
        break;
    case STEP_MDS_CHRS:
        rc = ble_gattc_disc_all_chrs(d->conn, d->mds_start, d->mds_end, on_chr, d);
        if (rc != 0) {
            link_skip(d, "characteristic discovery failed");
            return;
        }
        break;
    case STEP_MDS_DSCS:
        rc = ble_gattc_disc_all_dscs(d->conn, d->p2c_val, d->mds_end, on_dsc, d);
        if (rc != 0) {
            link_skip(d, "descriptor discovery failed");
            return;
        }
        break;
    case STEP_MDS_CCCD:
        rc = ble_gattc_write_flat(d->conn, d->p2c_cccd, indicate, sizeof indicate, on_write, d);
        if (rc != 0) {
            link_skip(d, "indications refused");
            return;
        }
        break;
    case STEP_LINK_SEND:
        if (s_link_dev && s_link_dev != d) {
            d->step = STEP_SUBSCRIBE; /* another DROP's exchange is under way: skip */
            if (d->st == ST_SETUP) {
                d->idx = 0;
                step(d);
            } else {
                d->step = STEP_DONE;
            }
            return;
        }
        s_link_dev = d;
        kl_hdlc_decoder_init(&s_dec);
        d->link_got_ack = d->link_data_ready = d->link_nacked = false;
        d->clock_set_needed = false;
        d->link_deadline = now_us() + LINK_TIMEOUT_US;
        n = kl_command_frame(KL_CMD_GET_TIME, NULL, 0, d->tx, sizeof d->tx);
        link_send(d, n, STEP_LINK_WAIT);
        return;
    case STEP_LINK_WAIT:
    case STEP_SET_WAIT:
        return; /* the reply, or the tick's timeout, moves on */
    case STEP_LINK_ACK:
        n = kl_ack_frame(0xFFFF, d->tx, sizeof d->tx);
        link_send(d, n, STEP_DONE); /* on_link_write() decides what follows */
        return;
    case STEP_SET_SEND: {
        /* The current UTC second, in the layout and length the DROP uses. */
        uint8_t raw[16] = {0};
        time_t t = (time_t)((clock_now_us() + S_US / 2) / S_US);
        struct tm tm;
        gmtime_r(&t, &tm);
        struct kl_datetime dt = {
            .year = (uint16_t)(tm.tm_year + 1900), .month = (uint8_t)(tm.tm_mon + 1),
            .day = (uint8_t)tm.tm_mday, .hour = (uint8_t)tm.tm_hour,
            .minute = (uint8_t)tm.tm_min, .second = (uint8_t)tm.tm_sec,
        };
        size_t len = d->dt_len < 7 ? 7 : d->dt_len > sizeof raw ? sizeof raw : d->dt_len;
        kl_datetime_encode(&dt, d->dt_layout, raw);
        d->link_got_ack = d->link_nacked = false;
        d->nack_reason = 0;
        d->link_deadline = now_us() + LINK_TIMEOUT_US;
        n = kl_command_frame(KL_CMD_SET_TIME, raw, len, d->tx, sizeof d->tx);
        link_send(d, n, STEP_SET_WAIT);
        return;
    }
    case STEP_SUBSCRIBE:
        while (d->idx < d->nmeas &&
               (!d->meas[d->idx].cccd ||
                !(d->meas[d->idx].props & (BLE_GATT_CHR_PROP_NOTIFY | BLE_GATT_CHR_PROP_INDICATE))))
            d->idx++;
        if (d->idx >= d->nmeas) {
            if (d->nsubscribed == 0) {
                setup_fail(d, "subscribing to measurements", 0);
                return;
            }
            d->step = STEP_DONE;
            watching(d);
            return;
        } else {
            const struct meas_chr *m = &d->meas[d->idx];
            uint8_t v[2] = {(m->props & BLE_GATT_CHR_PROP_NOTIFY) ? 0x01 : 0x02, 0x00};
            rc = ble_gattc_write_flat(d->conn, m->cccd, v, sizeof v, on_write, d);
        }
        break;
    case STEP_DONE:
        return;
    }
    if (rc != 0)
        setup_fail(d, "GATT request", rc);
}

static void setup_begin(struct dev *d, uint16_t conn)
{
    d->conn = conn;
    d->st = ST_SETUP;
    d->svc_start = d->svc_end = d->mds_start = d->mds_end = 0;
    d->settings_h = d->name_h = d->p2c_val = d->p2c_cccd = d->c2p_val = 0;
    d->nmeas = d->nsubscribed = d->nchr = d->idx = 0;
    d->tx_s = DEFAULT_TX_S;
    d->link_ok = false;
    d->clock_checked = 0;
    d->step = STEP_DISC_SVC;
    step(d);
}

/* ---------- GAP events ---------- */

static void on_notify(struct dev *d, const struct ble_gap_event *ev)
{
    uint8_t buf[64];
    uint16_t n = 0;

    if (ble_hs_mbuf_to_flat(ev->notify_rx.om, buf, sizeof buf, &n) != 0 && n == 0)
        return;
    if ((d->st == ST_SETUP || d->st == ST_WATCHING) && d->p2c_val &&
        ev->notify_rx.attr_handle == d->p2c_val) {
        kl_hdlc_feed(&s_dec, buf, n, on_link_frame, d);
        return;
    }
    if (d->st != ST_WATCHING)
        return;
    for (int i = 0; i < d->nmeas; i++) {
        if (d->meas[i].val != ev->notify_rx.attr_handle)
            continue;
        struct kl_measurement m;
        if (!kl_drop_decode_measurement(d->meas[i].id, buf, n, NULL, &m))
            return;
        if (!d->batch_pending) {
            d->batch_pending = true;
            d->batch_first = now_us();
        }
        d->cur[i] = m;
        d->have[i] = true;
        return;
    }
}

static int gap_event(struct ble_gap_event *ev, void *arg)
{
    struct dev *d = arg;

    switch (ev->type) {
    case BLE_GAP_EVENT_DISC:
        on_advert(&ev->disc);
        break;
    case BLE_GAP_EVENT_CONNECT:
        if (s_connecting == d)
            s_connecting = NULL;
        if (ev->connect.status == 0)
            setup_begin(d, ev->connect.conn_handle);
        else
            connect_failed(d, norm_reason(ev->connect.status));
        scan_start();
        break;
    case BLE_GAP_EVENT_DISCONNECT:
        if (!d || d->conn != ev->disconnect.conn.conn_handle)
            break;
        if (d->st == ST_WATCHING) {
            connection_lost(d, ev->disconnect.reason);
        } else if (d->st == ST_SETUP) {
            connect_failed(d, norm_reason(ev->disconnect.reason));
        }
        break;
    case BLE_GAP_EVENT_NOTIFY_RX:
        if (d)
            on_notify(d, ev);
        break;
    default:
        break;
    }
    return 0;
}

/* ---------- timers ---------- */

static struct dev *next_to_connect(int64_t now)
{
    for (int i = 0; i < CONFIG_KESTREL_MAX_DEVICES; i++) {
        struct dev *d = &s_devs[i];
        if (d->st == ST_LOST && d->missed_said && now >= d->next_attempt) {
            d->attempt++;
            d->next_attempt += RETRY_INTERVAL_US;
            d->why = WHY_RETRY;
            return d;
        }
    }
    for (int i = 0; i < CONFIG_KESTREL_MAX_DEVICES; i++) {
        struct dev *d = &s_devs[i];
        if ((d->st == ST_HEARD || d->st == ST_DORMANT) && d->heard && now >= d->not_before) {
            d->why = d->st == ST_HEARD ? WHY_NEW : WHY_HEARD_AGAIN;
            return d;
        }
    }
    return NULL;
}

static void link_timeout(struct dev *d, int64_t now)
{
    if (s_link_dev != d || now <= d->link_deadline)
        return;
    if (d->step == STEP_LINK_WAIT)
        link_skip(d, d->link_got_ack ? "no time in the reply" : "no reply");
    else if (d->step == STEP_SET_WAIT)
        link_skip(d, "no reply");
}

static void tick(struct ble_npl_event *ev)
{
    int64_t now = now_us();

    for (int i = 0; i < CONFIG_KESTREL_MAX_DEVICES; i++) {
        struct dev *d = &s_devs[i];
        switch (d->st) {
        case ST_WATCHING: {
            if (d->batch_pending && now - d->batch_first >= BATCH_DELAY_US)
                print_batch(d);
            int64_t ref = d->last_reading ? d->last_reading : d->watch_start;
            int64_t limit = STALL_UPDATES * d->tx_s * S_US + MISSED_GRACE_US;
            if (!d->term_reason && now - ref > limit) {
                d->term_reason = REASON_NO_READINGS;
                ble_gap_terminate(d->conn, BLE_ERR_REM_USER_CONN_TERM);
            }
            /* Check the DROP's clock once ours is accurate, then daily. */
            if (d->step == STEP_DONE && d->link_ok && !s_link_dev && clock_is_accurate() &&
                now - d->watch_start > 5 * S_US &&
                (!d->clock_checked || now - d->clock_checked >= CLOCK_CHECK_US)) {
                d->step = STEP_LINK_SEND;
                step(d);
            }
            link_timeout(d, now);
            break;
        }
        case ST_SETUP:
            link_timeout(d, now);
            break;
        case ST_LOST:
            if (!d->missed_said && now >= d->missed_due)
                say_missed(d);
            break;
        default:
            break;
        }
    }

    if (s_link_dev && s_link_dev->st != ST_SETUP && s_link_dev->st != ST_WATCHING)
        s_link_dev = NULL; /* its connection went mid-exchange */

    report_tick(now);

    if (s_synced && !s_connecting) {
        struct dev *d = next_to_connect(now);
        if (d && connections_in_use() >= CONFIG_BT_NIMBLE_MAX_CONNECTIONS) {
            if (d->why == WHY_RETRY) {
                EVENT(now, d, EV_RECONNECT_ATTEMPT, d->attempt, MAX_ATTEMPTS, 0);
                connect_failed(d, REASON_NO_CONNECTION);
            }
            d = NULL;
        }
        if (d)
            connect_start(d, now);
    }
    scan_start();
    ble_npl_callout_reset(&s_tick, ble_npl_time_ms_to_ticks32(TICK_MS));
}

static void on_sync(void)
{
    static bool started;

    ble_hs_util_ensure_addr(0);
    ble_hs_id_infer_auto(0, &s_own_addr_type);
    s_synced = true;
    if (!started) {
        started = true;
        report_event(now_us(), NULL, EV_START, CONFIG_BT_NIMBLE_MAX_CONNECTIONS,
                     RETRY_INTERVAL_US / S_US, RETRY_WINDOW_US / S_US);
        ble_npl_callout_init(&s_tick, nimble_port_get_dflt_eventq(), tick, NULL);
    }
    scan_start();
    ble_npl_callout_reset(&s_tick, ble_npl_time_ms_to_ticks32(TICK_MS));
}

static void on_reset(int reason)
{
    s_synced = false;
    ESP_LOGW(TAG, "Bluetooth host reset: %d", reason);
}

void watch_init(void)
{
    ble_uuid_from_str(&s_drop_svc, KL_DROP_SERVICE_UUID);
    ble_uuid_from_str(&s_mds_svc, KL_MDS_SERVICE_UUID);
    ble_uuid_from_str(&s_mds_p2c, KL_MDS_P2C_UUID);
    ble_uuid_from_str(&s_mds_c2p, KL_MDS_C2P_UUID);
    ble_hs_cfg.sync_cb = on_sync;
    ble_hs_cfg.reset_cb = on_reset;
}

/*
 * GPS receiver (u-blox 7, such as a NEO-7M) on a UART, in UBX protocol.
 *
 * The receiver keeps no settings across a power cycle, so it is set up
 * whenever it is found: at start, and after it has gone quiet. It is found by
 * listening at each likely baud rate for a valid UBX message or NMEA
 * sentence (115200 first: the ESP32 may have restarted while the receiver
 * kept its settings; then 9600, its power-on default). It is then set to:
 *
 *   - UART1 at CONFIG_KESTREL_GPS_BAUD, UBX in and out (no NMEA)  CFG-PRT
 *   - dynamic platform model CONFIG_KESTREL_GPS_DYN_MODEL         CFG-NAV5
 *     (6: airborne <1g), read back to check
 *   - NAV-PVT and NAV-DOP each second, NAV-SVINFO every 5 s       CFG-MSG
 *
 * NAV-PVT gives the UTC time of the navigation epoch, which is the time
 * pulse just before it. Together they set the clock to within a few
 * microseconds; without the pulse, to within about half a second.
 */
#include "gps.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "driver/gpio.h"
#include "driver/uart.h"
#include "esp_log.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "report.h"
#include "sdkconfig.h"
#include "xtask.h"

#if CONFIG_KESTREL_GPS

static const char *TAG = "gps";

#define UART CONFIG_KESTREL_GPS_UART
#define S_US 1000000LL
#define SILENT_US (5 * S_US)  /* no valid data this long: receiver lost */
#define STATUS_US (60 * S_US) /* status line interval while there is no fix */
#define ECHO_MAX 4            /* NMEA lines echoed when found at its default */

static portMUX_TYPE s_lock = portMUX_INITIALIZER_UNLOCKED;
static struct gps_info s_info;    /* under s_lock */
static int64_t s_last_valid;      /* last checksummed UBX message or NMEA sentence */
static volatile int64_t s_pps_us; /* time of the last pulse */
static volatile uint32_t s_pps_count;
static uint8_t s_best;            /* strongest signal in the last NAV-SVINFO, dB-Hz */

/* Replies to commands. */
static volatile int s_acks, s_naks;
static volatile bool s_got_ver;
static volatile int s_dyn_model = -1; /* from a CFG-NAV5 reply */
static bool s_nmea_seen;              /* NMEA heard: the receiver is at its defaults */
static int s_echo;

/* ---------- time pulse ---------- */

static void IRAM_ATTR pps_isr(void *arg)
{
    s_pps_us = esp_timer_get_time();
    s_pps_count++;
}

static void pps_init(void)
{
#if CONFIG_KESTREL_GPS_PPS_GPIO >= 0
    gpio_config_t io = {
        .pin_bit_mask = 1ULL << CONFIG_KESTREL_GPS_PPS_GPIO,
        .mode = GPIO_MODE_INPUT,
        .pull_down_en = GPIO_PULLDOWN_ENABLE, /* no pulses if unconnected */
        .intr_type = GPIO_INTR_POSEDGE,
    };
    gpio_config(&io);
    esp_err_t err = gpio_install_isr_service(0);
    if (err != ESP_OK && err != ESP_ERR_INVALID_STATE)
        ESP_LOGW(TAG, "GPIO interrupts: %s", esp_err_to_name(err));
    gpio_isr_handler_add(CONFIG_KESTREL_GPS_PPS_GPIO, pps_isr, NULL);
#endif
}

/* ---------- little-endian fields ---------- */

static uint16_t u2(const uint8_t *p) { return (uint16_t)(p[0] | p[1] << 8); }
static uint32_t u4(const uint8_t *p)
{
    return (uint32_t)p[0] | (uint32_t)p[1] << 8 | (uint32_t)p[2] << 16 | (uint32_t)p[3] << 24;
}
static int32_t i4(const uint8_t *p) { return (int32_t)u4(p); }
static void put_u2(uint8_t *p, uint16_t v) { p[0] = (uint8_t)v; p[1] = (uint8_t)(v >> 8); }
static void put_u4(uint8_t *p, uint32_t v)
{
    for (int i = 0; i < 4; i++)
        p[i] = (uint8_t)(v >> (8 * i));
}

/* ---------- UBX out ---------- */

static void ubx_send(uint8_t cls, uint8_t id, const uint8_t *payload, uint16_t len)
{
    uint8_t hdr[6] = {0xB5, 0x62, cls, id, (uint8_t)len, (uint8_t)(len >> 8)};
    uint8_t a = 0, b = 0;
    for (int i = 2; i < 6; i++) {
        a += hdr[i];
        b += a;
    }
    for (uint16_t i = 0; i < len; i++) {
        a += payload[i];
        b += a;
    }
    uint8_t ck[2] = {a, b};
    uart_write_bytes(UART, hdr, sizeof hdr);
    if (len)
        uart_write_bytes(UART, payload, len);
    uart_write_bytes(UART, ck, sizeof ck);
    uart_wait_tx_done(UART, pdMS_TO_TICKS(200));
}

/* ---------- UBX in ---------- */

static int64_t days_from_civil(int y, int m, int d)
{
    y -= m <= 2;
    int64_t era = (y >= 0 ? y : y - 399) / 400;
    int64_t yoe = y - era * 400;
    int64_t doy = (153 * (m + (m > 2 ? -3 : 9)) + 2) / 5 + d - 1;
    int64_t doe = yoe * 365 + yoe / 4 - yoe / 100 + doy;
    return era * 146097 + doe - 719468;
}

static int64_t s_msg_us; /* when the current message's first byte arrived */

/* NAV-PVT: time, fix, position, altitude, velocity. 84 bytes on u-blox 7. */
static void nav_pvt(const uint8_t *p, uint16_t len)
{
    if (len < 84)
        return;
    uint8_t valid = p[11], fix_type = p[20], flags = p[21];
    bool fix_ok = (flags & 0x01) && fix_type >= 2 && fix_type <= 4;
    bool time_ok = (valid & 0x07) == 0x07; /* date, time, fully resolved */

    if (time_ok && fix_ok) {
        int64_t unix_us = (days_from_civil(u2(p + 4), p[6], p[7]) * 86400 + p[8] * 3600 +
                           p[9] * 60 + p[10]) * S_US + i4(p + 16) / 1000;
        int64_t pps = s_pps_us, since = s_msg_us - pps;
        if (pps && since > 0 && since < 950000) /* the pulse marks the whole second */
            clock_set_gps((unix_us + S_US / 2) / S_US * S_US, pps, true);
        else
            clock_set_gps(unix_us, s_msg_us, false);
    }

    int32_t gspeed = i4(p + 60);   /* mm/s */
    portENTER_CRITICAL(&s_lock);
    s_info.sats_used = p[23];
    if (fix_ok) {
        s_info.state = fix_type == 2 ? GPS_FIX_2D : GPS_FIX_3D;
        s_info.lon_e7 = i4(p + 24);
        s_info.lat_e7 = i4(p + 28);
        s_info.have_pos = true;
        s_info.fix_mono = s_msg_us;
        s_info.have_alt = s_info.state == GPS_FIX_3D;
        if (s_info.have_alt)
            s_info.alt_ft = (int32_t)(i4(p + 36) / 304.8 + (i4(p + 36) >= 0 ? 0.5 : -0.5));
        s_info.speed_dkn = (int32_t)(gspeed * 0.0194384 + 0.5); /* mm/s to 0.1 kn */
        /* Course only when moving (about 1 knot or more): it is noise otherwise. */
        s_info.course_dd = gspeed >= 500 ? (int32_t)((i4(p + 64) + 5000) / 10000) % 3600 : -1;
    } else {
        s_info.state = GPS_NO_FIX;
        s_info.have_alt = false;
    }
    portEXIT_CRITICAL(&s_lock);
}

/* NAV-DOP: hDOP at offset 12, in 0.01. */
static void nav_dop(const uint8_t *p, uint16_t len)
{
    if (len < 18)
        return;
    uint16_t h = u2(p + 12);
    portENTER_CRITICAL(&s_lock);
    s_info.hdop_x10 = h > 0 && h < 9900 ? (uint16_t)((h + 5) / 10) : 0; /* 99.99: none */
    portEXIT_CRITICAL(&s_lock);
}

/* NAV-SVINFO: 8 bytes, then 12 per channel (svid, flags, quality, cno, ...). */
static void nav_svinfo(const uint8_t *p, uint16_t len)
{
    if (len < 8)
        return;
    int n = p[4], view = 0, heard = 0, best = 0;
    for (int i = 0; i < n && 8 + 12 * (i + 1) <= len; i++) {
        const uint8_t *c = p + 8 + 12 * i;
        if (!c[1])
            continue; /* no satellite on this channel */
        view++;
        if (c[4] > 0) {
            heard++;
            if (c[4] > best)
                best = c[4];
        }
    }
    s_best = (uint8_t)best;
    portENTER_CRITICAL(&s_lock);
    s_info.sats_view = (uint8_t)view;
    s_info.sats_heard = (uint8_t)heard;
    portEXIT_CRITICAL(&s_lock);
}

static void ubx_message(uint8_t cls, uint8_t id, const uint8_t *p, uint16_t len)
{
    if (cls == 0x01 && id == 0x07) {
        nav_pvt(p, len);
    } else if (cls == 0x01 && id == 0x04) {
        nav_dop(p, len);
    } else if (cls == 0x01 && id == 0x30) {
        nav_svinfo(p, len);
    } else if (cls == 0x05) { /* ACK-ACK, ACK-NAK */
        if (id == 0x01)
            s_acks++;
        else
            s_naks++;
    } else if (cls == 0x06 && id == 0x24 && len >= 36) { /* CFG-NAV5 reply */
        s_dyn_model = p[2];
    } else if (cls == 0x0A && id == 0x04 && len >= 40) { /* MON-VER */
        char sw[31], hw[11], ext[31 * 4] = "";
        snprintf(sw, sizeof sw, "%.30s", (const char *)p);
        snprintf(hw, sizeof hw, "%.10s", (const char *)p + 30);
        for (uint16_t o = 40; o + 30 <= len && strlen(ext) < sizeof ext - 34; o += 30) {
            strcat(ext, strlen(ext) ? ", " : "");
            strncat(ext, (const char *)p + o, 30);
        }
        if (!s_got_ver)
            ESP_LOGW(TAG, "receiver: software %s, hardware %s%s%s", sw, hw, ext[0] ? ", " : "",
                     ext);
        s_got_ver = true;
    }
}

/* ---------- NMEA: only to recognise the receiver at its defaults ---------- */

static int hex(char c)
{
    return c >= '0' && c <= '9' ? c - '0' : c >= 'A' && c <= 'F' ? c - 'A' + 10 : -1;
}

static void nmea_line(char *s)
{
    char *star = strrchr(s, '*');
    if (!star || hex(star[1]) < 0 || hex(star[2]) < 0)
        return;
    uint8_t sum = 0;
    for (char *p = s + 1; p < star; p++)
        sum ^= (uint8_t)*p;
    if (sum != (hex(star[1]) << 4 | hex(star[2])))
        return;
    s_last_valid = esp_timer_get_time();
    s_nmea_seen = true;
    if (s_echo > 0) {
        s_echo--;
        ESP_LOGW(TAG, "< %s", s);
    }
}

/* ---------- byte stream: UBX messages and NMEA lines ---------- */

static struct {
    enum { IDLE, LINE, U1, U_CLS, U_ID, U_L1, U_L2, U_PAY, U_CKA, U_CKB } st;
    char line[100];
    size_t n;
    uint8_t cls, id, cka, a, b;
    uint16_t len, got;
    uint8_t pay[512]; /* NAV-SVINFO with 16 channels is 200 bytes; MON-VER under 200 */
} p;

static void feed(uint8_t c)
{
    switch (p.st) {
    case IDLE:
        if (c == '$') {
            p.st = LINE;
            p.n = 0;
            p.line[p.n++] = '$';
        } else if (c == 0xB5) {
            p.st = U1;
            s_msg_us = esp_timer_get_time();
        }
        break;
    case LINE:
        if (c == '\r' || c == '\n') {
            p.line[p.n] = '\0';
            nmea_line(p.line);
            p.st = IDLE;
        } else if (c < 0x20 || c > 0x7E || p.n + 1 >= sizeof p.line) {
            p.st = c == 0xB5 ? U1 : IDLE;
        } else {
            p.line[p.n++] = (char)c;
        }
        break;
    case U1: p.st = c == 0x62 ? U_CLS : IDLE; break;
    case U_CLS: p.cls = c; p.a = p.b = 0; p.a += c; p.b += p.a; p.st = U_ID; break;
    case U_ID: p.id = c; p.a += c; p.b += p.a; p.st = U_L1; break;
    case U_L1: p.len = c; p.a += c; p.b += p.a; p.st = U_L2; break;
    case U_L2:
        p.len |= (uint16_t)c << 8;
        p.a += c;
        p.b += p.a;
        p.got = 0;
        p.st = p.len ? U_PAY : U_CKA;
        break;
    case U_PAY:
        if (p.got < sizeof p.pay)
            p.pay[p.got] = c;
        p.got++;
        p.a += c;
        p.b += p.a;
        if (p.got == p.len)
            p.st = U_CKA;
        break;
    case U_CKA: p.cka = c; p.st = U_CKB; break;
    case U_CKB:
        if (p.cka == p.a && c == p.b && p.len <= sizeof p.pay) {
            s_last_valid = esp_timer_get_time();
            ubx_message(p.cls, p.id, p.pay, p.len);
        }
        p.st = IDLE;
        break;
    }
}

static void pump(int ms)
{
    uint8_t buf[256];
    int64_t until = esp_timer_get_time() + (int64_t)ms * 1000;
    do {
        int n = uart_read_bytes(UART, buf, sizeof buf, pdMS_TO_TICKS(20));
        for (int i = 0; i < n; i++)
            feed(buf[i]);
    } while (esp_timer_get_time() < until);
}

/* ---------- finding and setting up the receiver ---------- */

static void set_baud(int baud)
{
    uart_set_baudrate(UART, baud);
    uart_flush_input(UART);
    p.st = IDLE;
}

static bool listen_at(int baud)
{
    set_baud(baud);
    int64_t start = esp_timer_get_time();
    s_last_valid = 0;
    s_nmea_seen = false;
    pump(2500);
    return s_last_valid > start;
}

/* Send a CFG message and wait for its acknowledgement. */
static bool cfg(uint8_t id, const uint8_t *payload, uint16_t len)
{
    int acks = s_acks, naks = s_naks;
    ubx_send(0x06, id, payload, len);
    int64_t until = esp_timer_get_time() + 1000000;
    while (s_acks == acks && s_naks == naks && esp_timer_get_time() < until)
        pump(50);
    return s_acks != acks;
}

static bool poll_version(void)
{
    s_got_ver = false;
    for (int i = 0; i < 3 && !s_got_ver; i++) {
        ubx_send(0x0A, 0x04, NULL, 0); /* MON-VER poll */
        pump(500);
    }
    return s_got_ver;
}

static const char *model_name(int m)
{
    static const char *names[] = {"portable", "?", "stationary", "pedestrian", "automotive",
                                  "sea", "airborne <1g", "airborne <2g", "airborne <4g"};
    return m >= 0 && m < (int)(sizeof names / sizeof *names) ? names[m] : "?";
}

/* Returns false if the receiver could not be reached at the new baud rate. */
static bool configure(int found_baud)
{
    const int baud = CONFIG_KESTREL_GPS_BAUD;

    /* CFG-PRT: UART1, 8N1, the new baud rate, UBX in and out only. */
    uint8_t prt[20] = {0};
    prt[0] = 1;                    /* UART1 */
    put_u4(prt + 4, 0x000008D0);   /* 8 data bits, no parity, 1 stop bit */
    put_u4(prt + 8, (uint32_t)baud);
    put_u2(prt + 12, 0x0001);      /* in: UBX */
    put_u2(prt + 14, 0x0001);      /* out: UBX */
    ubx_send(0x06, 0x00, prt, sizeof prt);
    pump(150); /* the acknowledgement may come at either rate; it is not needed */
    if (baud != found_baud)
        set_baud(baud);
    if (!poll_version()) {
        ESP_LOGW(TAG, "no reply at %d baud after setting the port", baud);
        return false;
    }

    /* CFG-NAV5: only the dynamic platform model (mask bit 0). */
    uint8_t nav5[36] = {0};
    put_u2(nav5 + 0, 0x0001);
    nav5[2] = CONFIG_KESTREL_GPS_DYN_MODEL;
    bool nav5_ok = cfg(0x24, nav5, sizeof nav5);
    s_dyn_model = -1;
    ubx_send(0x06, 0x24, NULL, 0); /* read it back */
    pump(400);

    /* CFG-MSG: rate per navigation solution on this port. */
    static const uint8_t msgs[][3] = {
        {0x01, 0x07, 1}, /* NAV-PVT */
        {0x01, 0x04, 1}, /* NAV-DOP */
        {0x01, 0x30, 5}, /* NAV-SVINFO */
    };
    int on = 0;
    for (size_t i = 0; i < sizeof msgs / sizeof *msgs; i++)
        on += cfg(0x01, msgs[i], 3);

    if (s_dyn_model == CONFIG_KESTREL_GPS_DYN_MODEL)
        ESP_LOGW(TAG, "set to %d baud, UBX only, %s model; %d of %d messages on", baud,
                 model_name(s_dyn_model), on, (int)(sizeof msgs / sizeof *msgs));
    else
        ESP_LOGW(TAG, "set to %d baud, UBX only; dynamic model NOT confirmed (%s; reads %s); "
                 "%d of %d messages on", baud, nav5_ok ? "accepted" : "not accepted",
                 s_dyn_model < 0 ? "no reply" : model_name(s_dyn_model), on,
                 (int)(sizeof msgs / sizeof *msgs));
    return true;
}

static void status_line(void)
{
    struct gps_info g;
    gps_get(&g);
    static const char *st[] = {"no data", "no fix", "2D fix", "3D fix"};
    ESP_LOGW(TAG, "%s; %u satellites in view, %u with a signal (best %u dB-Hz), %u used; "
             "%lu time pulses", st[g.state], g.sats_view, g.sats_heard, s_best, g.sats_used,
             (unsigned long)s_pps_count);
}

static void gps_task(void *arg)
{
    /* The configured rate first, then the receiver's power-on default, then others. */
    static const int bauds[] = {CONFIG_KESTREL_GPS_BAUD, 9600, 38400, 57600, 19200, 4800, 115200};
    int64_t last_status = 0;
    uint8_t last_state = GPS_NO_DATA;
    bool warned = false;

    for (;;) {
        /* Find the receiver. */
        int baud = 0;
        for (size_t i = 0; i < sizeof bauds / sizeof *bauds && !baud; i++) {
            bool dup = false;
            for (size_t j = 0; j < i; j++)
                dup |= bauds[j] == bauds[i];
            if (!dup && listen_at(bauds[i]))
                baud = bauds[i];
        }
        if (!baud) {
            if (!warned)
                ESP_LOGW(TAG, "nothing heard from the GPS on GPIO%d at any usual baud rate; "
                         "still listening (is the GPS TXD wired to GPIO%d, and is it powered?)",
                         CONFIG_KESTREL_GPS_RX_GPIO, CONFIG_KESTREL_GPS_RX_GPIO);
            warned = true;
            continue;
        }
        warned = false;
        ESP_LOGW(TAG, "found at %d baud (%s)", baud,
                 s_nmea_seen ? "NMEA: power-on settings" : "UBX: already set up");
        s_echo = s_nmea_seen ? ECHO_MAX : 0;
        if (!configure(baud))
            continue; /* look for it again */
        last_status = esp_timer_get_time();

        /* Read until it goes quiet. */
        while (esp_timer_get_time() - s_last_valid < SILENT_US) {
            pump(200);
            int64_t now = esp_timer_get_time();
            struct gps_info g;
            gps_get(&g);
            if (g.state != last_state) {
                if (g.state >= GPS_FIX_2D || last_state >= GPS_FIX_2D)
                    status_line();
                last_state = g.state;
            }
            if (g.state < GPS_FIX_2D && now - last_status >= STATUS_US) {
                status_line();
                last_status = now;
            }
        }
        ESP_LOGW(TAG, "GPS went quiet");
        portENTER_CRITICAL(&s_lock);
        s_info.state = GPS_NO_DATA;
        s_info.have_alt = false;
        portEXIT_CRITICAL(&s_lock);
        last_state = GPS_NO_DATA;
    }
}

void gps_init(void)
{
    uart_config_t uc = {
        .baud_rate = CONFIG_KESTREL_GPS_BAUD,
        .data_bits = UART_DATA_8_BITS,
        .parity = UART_PARITY_DISABLE,
        .stop_bits = UART_STOP_BITS_1,
        .flow_ctrl = UART_HW_FLOWCTRL_DISABLE,
        .source_clk = UART_SCLK_DEFAULT,
    };
    esp_err_t err = uart_driver_install(UART, 4096, 0, 0, NULL, 0);
    if (err == ESP_OK)
        err = uart_param_config(UART, &uc);
    if (err == ESP_OK)
        err = uart_set_pin(UART, CONFIG_KESTREL_GPS_TX_GPIO, CONFIG_KESTREL_GPS_RX_GPIO,
                           UART_PIN_NO_CHANGE, UART_PIN_NO_CHANGE);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "UART setup failed: %s", esp_err_to_name(err));
        return;
    }
    pps_init();
    s_info.course_dd = -1;
    xtask_create(gps_task, "gps", 4096, NULL, 4, NULL);
}

bool gps_get(struct gps_info *out)
{
    portENTER_CRITICAL(&s_lock);
    *out = s_info;
    portEXIT_CRITICAL(&s_lock);
    out->pps = s_pps_count;
    return true;
}

#else /* GPS disabled */

void gps_init(void) {}

bool gps_get(struct gps_info *out)
{
    memset(out, 0, sizeof *out);
    return false;
}

#endif

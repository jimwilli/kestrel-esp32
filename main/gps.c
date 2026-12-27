/*
 * GPS receiver on a UART.
 *
 * The receiver's baud rate is found by listening for valid NMEA at each
 * likely rate. It is then asked for its version (UBX MON-VER) and set to
 * send only the sentences used here: RMC and GGA each second, GSA each
 * second, GSV every 5 s. These settings are not saved in the receiver, so
 * they are sent again whenever it is found (after power loss, say).
 *
 * The time pulse marks the start of each UTC second; the RMC sentence that
 * follows names that second. Together they set the clock to within a few
 * microseconds. Without the pulse the clock is set from RMC alone (to
 * within about half a second).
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

#if CONFIG_KESTREL_GPS

static const char *TAG = "gps";

#define UART CONFIG_KESTREL_GPS_UART
#define S_US 1000000LL
#define SILENT_US (5 * S_US)  /* no valid data this long: receiver lost */
#define ECHO_LINES 12         /* NMEA lines echoed to the console when found */
#define STATUS_US (60 * S_US) /* status line interval while there is no fix */

static portMUX_TYPE s_lock = portMUX_INITIALIZER_UNLOCKED;
static struct gps_info s_info;   /* under s_lock */
static int64_t s_last_valid;     /* last checksummed sentence or UBX message */
static volatile int64_t s_pps_us; /* time of the last pulse */
static volatile uint32_t s_pps_count;

/* Satellites in view, gathered over one GSV sequence. */
static uint8_t s_gsv_view, s_gsv_heard, s_gsv_best;
static uint8_t s_view, s_heard, s_best;

/* UBX acknowledgements and version reply. */
static volatile int s_acks, s_naks;
static volatile bool s_got_ver;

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

/* ---------- UBX ---------- */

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
}

static void ubx_message(uint8_t cls, uint8_t id, const uint8_t *p, uint16_t len)
{
    if (cls == 0x05) { /* ACK-ACK, ACK-NAK */
        if (id == 0x01)
            s_acks++;
        else
            s_naks++;
    } else if (cls == 0x0A && id == 0x04 && len >= 40) { /* MON-VER */
        char sw[31], hw[11], ext[31 * 4] = "";
        snprintf(sw, sizeof sw, "%.30s", (const char *)p);
        snprintf(hw, sizeof hw, "%.10s", (const char *)p + 30);
        for (uint16_t o = 40; o + 30 <= len && strlen(ext) < sizeof ext - 34; o += 30) {
            strcat(ext, strlen(ext) ? ", " : "");
            strncat(ext, (const char *)p + o, 30);
        }
        ESP_LOGW(TAG, "receiver: software %s, hardware %s%s%s", sw, hw, ext[0] ? ", " : "", ext);
        s_got_ver = true;
    }
}

/* ---------- NMEA ---------- */

static int split(char *s, char **f, int max)
{
    int n = 0;
    f[n++] = s;
    for (; *s && n < max; s++)
        if (*s == ',') {
            *s = '\0';
            f[n++] = s + 1;
        }
    return n;
}

static int64_t days_from_civil(int y, int m, int d)
{
    y -= m <= 2;
    int64_t era = (y >= 0 ? y : y - 399) / 400;
    int64_t yoe = y - era * 400;
    int64_t doy = (153 * (m + (m > 2 ? -3 : 9)) + 2) / 5 + d - 1;
    int64_t doe = yoe * 365 + yoe / 4 - yoe / 100 + doy;
    return era * 146097 + doe - 719468;
}

/* ddmm.mmmm (or dddmm.mmmm) and N/S/E/W to degrees x 1e7. */
static bool coord(const char *v, const char *hemi, int32_t *out)
{
    if (!v[0] || !hemi[0])
        return false;
    double x = strtod(v, NULL);
    double deg = (int)(x / 100);
    double d = deg + (x - deg * 100) / 60.0;
    if (hemi[0] == 'S' || hemi[0] == 'W')
        d = -d;
    *out = (int32_t)(d * 1e7 + (d >= 0 ? 0.5 : -0.5));
    return true;
}

static int64_t s_line_us; /* when the current line's '$' arrived */

static void on_rmc(char **f, int n)
{
    /* RMC,time,status,lat,N,lon,E,speed kn,course,date,... */
    if (n < 10)
        return;
    bool valid = f[2][0] == 'A';
    if (valid && strlen(f[1]) >= 6 && strlen(f[9]) == 6) {
        int hh = (f[1][0] - '0') * 10 + f[1][1] - '0';
        int mi = (f[1][2] - '0') * 10 + f[1][3] - '0';
        int ss = (f[1][4] - '0') * 10 + f[1][5] - '0';
        double frac = f[1][6] == '.' ? strtod(f[1] + 6, NULL) : 0;
        int dd = (f[9][0] - '0') * 10 + f[9][1] - '0';
        int mo = (f[9][2] - '0') * 10 + f[9][3] - '0';
        int yy = 2000 + (f[9][4] - '0') * 10 + f[9][5] - '0';
        int64_t unix_us = (days_from_civil(yy, mo, dd) * 86400 + hh * 3600 + mi * 60 + ss) * S_US +
                          (int64_t)(frac * S_US);
        int64_t pps = s_pps_us, since = s_line_us - pps;
        if (pps && since > 0 && since < 950000)
            clock_set_gps(unix_us, pps, true); /* this second began at the pulse */
        else
            clock_set_gps(unix_us, s_line_us, false);
    }
    portENTER_CRITICAL(&s_lock);
    if (valid) {
        int32_t lat, lon;
        if (coord(f[3], f[4], &lat) && coord(f[5], f[6], &lon)) {
            s_info.lat_e7 = lat;
            s_info.lon_e7 = lon;
            s_info.have_pos = true;
            s_info.fix_mono = s_line_us;
        }
        s_info.speed_dkn = f[7][0] ? (int32_t)(strtod(f[7], NULL) * 10 + 0.5) : 0;
        s_info.course_dd = f[8][0] ? (int32_t)(strtod(f[8], NULL) * 10 + 0.5) : -1;
        if (s_info.state < GPS_FIX_2D)
            s_info.state = GPS_FIX_2D; /* GSA says whether 3D */
    } else {
        s_info.state = GPS_NO_FIX;
        s_info.have_alt = false;
    }
    portEXIT_CRITICAL(&s_lock);
}

static void on_gga(char **f, int n)
{
    /* GGA,time,lat,N,lon,E,quality,used,hdop,alt,M,sep,M,... */
    if (n < 10)
        return;
    int q = atoi(f[6]);
    portENTER_CRITICAL(&s_lock);
    s_info.sats_used = (uint8_t)atoi(f[7]);
    double hdop = f[8][0] ? strtod(f[8], NULL) : 0;
    s_info.hdop_x10 = hdop > 0 && hdop < 99 ? (uint16_t)(hdop * 10 + 0.5) : 0; /* 99.99: none */
    if (q > 0 && f[9][0] && s_info.state == GPS_FIX_3D) {
        s_info.alt_ft = (int32_t)(strtod(f[9], NULL) / 0.3048 + 0.5);
        s_info.have_alt = true;
    }
    portEXIT_CRITICAL(&s_lock);
}

static void on_gsa(char **f, int n)
{
    /* GSA,mode,fix type (1 none, 2 2D, 3 3D),... */
    if (n < 3)
        return;
    int t = atoi(f[2]);
    portENTER_CRITICAL(&s_lock);
    if (t == 3)
        s_info.state = GPS_FIX_3D;
    else if (t == 2)
        s_info.state = GPS_FIX_2D;
    else
        s_info.state = GPS_NO_FIX;
    if (t != 3)
        s_info.have_alt = false;
    portEXIT_CRITICAL(&s_lock);
}

static void on_gsv(char **f, int n)
{
    /* GSV,messages,number,in view,{prn,elevation,azimuth,snr}... */
    if (n < 4)
        return;
    int total = atoi(f[1]), num = atoi(f[2]);
    if (num == 1)
        s_gsv_view = s_gsv_heard = s_gsv_best = 0;
    s_gsv_view = (uint8_t)atoi(f[3]);
    for (int i = 4; i + 3 < n; i += 4) {
        int snr = atoi(f[i + 3]);
        if (f[i + 3][0] && snr > 0) {
            s_gsv_heard++;
            if (snr > s_gsv_best)
                s_gsv_best = (uint8_t)snr;
        }
    }
    if (num == total) {
        s_view = s_gsv_view;
        s_heard = s_gsv_heard;
        s_best = s_gsv_best;
        portENTER_CRITICAL(&s_lock);
        s_info.sats_view = s_view;
        s_info.sats_heard = s_heard;
        portEXIT_CRITICAL(&s_lock);
    }
}

static int hex(char c)
{
    return c >= '0' && c <= '9' ? c - '0' : c >= 'A' && c <= 'F' ? c - 'A' + 10 : -1;
}

/* One line, from '$' up to (not including) CR LF. */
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
    if (s_echo > 0) {
        s_echo--;
        ESP_LOGW(TAG, "< %s", s);
    }
    *star = '\0';
    if (strlen(s) < 6)
        return;
    const char *type = s + 3; /* after "$GP", "$GN", ... */
    char *f[24];
    int n = split(s, f, 24);
    if (strncmp(type, "RMC", 3) == 0)
        on_rmc(f, n);
    else if (strncmp(type, "GGA", 3) == 0)
        on_gga(f, n);
    else if (strncmp(type, "GSA", 3) == 0)
        on_gsa(f, n);
    else if (strncmp(type, "GSV", 3) == 0)
        on_gsv(f, n);
    else if (strncmp(type, "TXT", 3) == 0 && n >= 5)
        ESP_LOGW(TAG, "receiver says: %s", f[4]);
}

/* ---------- byte stream: NMEA lines and UBX messages ---------- */

static struct {
    enum { IDLE, LINE, U1, U_CLS, U_ID, U_L1, U_L2, U_PAY, U_CKA, U_CKB } st;
    char line[100];
    size_t n;
    uint8_t cls, id, cka, ckb, a, b;
    uint16_t len, got;
    uint8_t pay[256];
} p;

static void feed(uint8_t c)
{
    switch (p.st) {
    case IDLE:
        if (c == '$') {
            p.st = LINE;
            p.n = 0;
            p.line[p.n++] = '$';
            s_line_us = esp_timer_get_time();
        } else if (c == 0xB5) {
            p.st = U1;
        }
        break;
    case LINE:
        if (c == '\r' || c == '\n') {
            p.line[p.n] = '\0';
            nmea_line(p.line);
            p.st = IDLE;
        } else if (c == '$') {
            p.n = 0;
            p.line[p.n++] = '$';
            s_line_us = esp_timer_get_time();
        } else if (c < 0x20 || c > 0x7E || p.n + 1 >= sizeof p.line) {
            p.st = IDLE;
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
        p.ckb = c;
        if (p.cka == p.a && p.ckb == p.b) {
            s_last_valid = esp_timer_get_time();
            ubx_message(p.cls, p.id, p.pay, p.len < sizeof p.pay ? p.len : sizeof p.pay);
        }
        p.st = IDLE;
        break;
    }
}

static void pump(int ms)
{
    uint8_t buf[128];
    int64_t until = esp_timer_get_time() + (int64_t)ms * 1000;
    do {
        int n = uart_read_bytes(UART, buf, sizeof buf, pdMS_TO_TICKS(50));
        for (int i = 0; i < n; i++)
            feed(buf[i]);
    } while (esp_timer_get_time() < until);
}

/* ---------- finding and setting up the receiver ---------- */

static bool listen_at(int baud)
{
    uart_set_baudrate(UART, baud);
    uart_flush_input(UART);
    p.st = IDLE;
    int64_t start = esp_timer_get_time();
    s_last_valid = 0;
    pump(2500);
    return s_last_valid > start;
}

static void configure(void)
{
    /* Rate per second on this port for each NMEA sentence (class 0xF0). */
    static const uint8_t rates[][2] = {
        {0x00, 1}, /* GGA */
        {0x01, 0}, /* GLL: off */
        {0x02, 1}, /* GSA */
        {0x03, 5}, /* GSV: every 5 s */
        {0x04, 1}, /* RMC */
        {0x05, 0}, /* VTG: off (RMC has speed and course) */
    };
    s_got_ver = false;
    ubx_send(0x0A, 0x04, NULL, 0); /* MON-VER poll */
    pump(600);
    if (!s_got_ver)
        ESP_LOGW(TAG, "no reply to the version request (is the GPS RXD wired to GPIO%d?)",
                 CONFIG_KESTREL_GPS_TX_GPIO);
    s_acks = s_naks = 0;
    for (size_t i = 0; i < sizeof rates / sizeof *rates; i++) {
        uint8_t m[3] = {0xF0, rates[i][0], rates[i][1]};
        ubx_send(0x06, 0x01, m, sizeof m); /* CFG-MSG */
        pump(150);
    }
    pump(300);
    ESP_LOGW(TAG, "sentence settings: %d of %d accepted%s", s_acks,
             (int)(sizeof rates / sizeof *rates), s_naks ? " (some refused)" : "");
}

static void status_line(void)
{
    struct gps_info g;
    gps_get(&g);
    static const char *st[] = {"no data", "no fix", "2D fix", "3D fix"};
    ESP_LOGW(TAG, "%s; %u satellites in view, %u with a signal (best %u dB-Hz), %u used; "
             "%lu time pulses", st[g.state], s_view, s_heard, s_best, g.sats_used,
             (unsigned long)s_pps_count);
}

static void gps_task(void *arg)
{
    static const int bauds[] = {CONFIG_KESTREL_GPS_BAUD, 9600, 38400, 115200, 57600, 19200, 4800};
    int64_t last_status = 0;
    uint8_t last_state = GPS_NO_DATA;
    bool warned = false;

    for (;;) {
        /* Find the receiver. */
        int baud = 0;
        for (size_t i = 0; i < sizeof bauds / sizeof *bauds && !baud; i++) {
            if (i && bauds[i] == bauds[0])
                continue;
            if (listen_at(bauds[i]))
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
        ESP_LOGW(TAG, "receiving NMEA at %d baud", baud);
        s_echo = ECHO_LINES;
        configure();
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
    esp_err_t err = uart_driver_install(UART, 2048, 0, 0, NULL, 0);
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
    xTaskCreate(gps_task, "gps", 4096, NULL, 4, NULL);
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

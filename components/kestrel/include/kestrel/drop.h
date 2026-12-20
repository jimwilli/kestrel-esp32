/*
 * Kestrel DROP BLE profile.
 *
 * The DROP family exposes measurements and settings as GATT characteristics
 * of a vendor service, and accepts LiNK packets over the NK Mass Data
 * service. Every DROP model carries the same full set of measurement
 * characteristics; a status byte on each says whether the model has it.
 * Nothing here depends on a particular DROP model.
 */
#ifndef KESTREL_DROP_H
#define KESTREL_DROP_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/* Bluetooth SIG company identifier used in manufacturer data. */
#define KL_NK_COMPANY_ID 0x00EAu

/* DROP vendor service; characteristics share the base with a 16-bit id. */
#define KL_DROP_SERVICE_UUID "12630000-cc25-497d-9854-9b6c02c77054"

/* NK Mass Data service, used to carry LiNK packets in 20-byte writes. */
#define KL_MDS_SERVICE_UUID "85920000-0338-4b83-ae4a-ac1d217adb03"
#define KL_MDS_P2C_UUID "85920100-0338-4b83-ae4a-ac1d217adb03" /* indicate */
#define KL_MDS_C2P_UUID "85920200-0338-4b83-ae4a-ac1d217adb03" /* write */
#define KL_MDS_CHUNK 20u

/* Characteristic ids within the DROP service. */
enum kl_drop_char {
    KL_DROP_CHAR_MEAS_FIRST = 0x0001,
    KL_DROP_CHAR_MEAS_LAST = 0x00FF,
    KL_DROP_CHAR_PASSWORD = 0x0100,
    KL_DROP_CHAR_SETTINGS = 0x0101,
    KL_DROP_CHAR_COMMANDS = 0x0102,
    KL_DROP_CHAR_NAME = 0x0103,
    KL_DROP_CHAR_DATETIME = 0x0104,
    KL_DROP_CHAR_BUTTON = 0x0105,
    KL_DROP_CHAR_PROFILE_VERSION = 0x0200,
};

#define KL_DROP_NAME_MAX 20u
#define KL_DROP_SETTINGS_LEN 20u
#define KL_DROP_COMMANDS_LEN 20u

/* UUID string for a characteristic id; out must hold 37 bytes. */
void kl_drop_uuid(uint16_t id, char out[37]);

/* If uuid (any case) is a DROP-service characteristic, store its id. */
bool kl_drop_uuid_id(const char *uuid, uint16_t *id);

/* Model codes from the manufacturer data in advertisements. */
const char *kl_drop_model_name(uint16_t model_code); /* NULL if not a DROP */

/* ---- Measurements ---- */

enum kl_quantity {
    KL_Q_UNKNOWN = 0,
    KL_Q_TEMPERATURE, /* degrees C */
    KL_Q_TEMP_DIFF,   /* degrees C difference */
    KL_Q_PERCENT,     /* percent */
    KL_Q_PRESSURE,    /* hPa (= mbar) */
    KL_Q_ALTITUDE,    /* metres */
    KL_Q_MIX_RATIO,   /* g/kg */
    KL_Q_INDEX,       /* unitless */
};

struct kl_meas_def {
    uint16_t id;
    const char *key;  /* stable machine name, e.g. "dry_bulb" */
    const char *name; /* human name */
    enum kl_quantity quantity;
    bool is_signed;
    uint16_t divisor; /* value = raw / divisor, in the quantity's base unit */
};

/* Status byte flags at the start of each measurement value. */
#define KL_MEAS_EXISTS 0x01u
#define KL_MEAS_ENABLED 0x02u
#define KL_MEAS_VALID 0x04u

struct kl_measurement {
    uint16_t id;
    uint8_t status;
    double value; /* in the base unit of quantity; meaningful if valid */
    enum kl_quantity quantity;
    const struct kl_meas_def *def; /* NULL if decoded from a descriptor */
};

/* Known measurement for an id, or NULL. */
const struct kl_meas_def *kl_drop_meas_def(uint16_t id);
/* Iterate the known measurements: returns NULL past the end. */
const struct kl_meas_def *kl_drop_meas_def_at(size_t index);

/* GATT Characteristic Presentation Format descriptor (0x2904). */
struct kl_pformat {
    uint8_t format;
    int8_t exponent;
    uint16_t unit;
};
bool kl_pformat_parse(const uint8_t *b, size_t n, struct kl_pformat *out);

/*
 * Decode a measurement characteristic value. Uses the built-in table for
 * known ids. For unknown ids, uses pf (if not NULL) to scale the value.
 * Returns false if the value is too short or cannot be interpreted.
 */
bool kl_drop_decode_measurement(uint16_t id, const uint8_t *v, size_t n,
                                const struct kl_pformat *pf,
                                struct kl_measurement *out);

/* ---- Settings ---- */

#define KL_DROP_LOG_IGNORE 0xFFFFFFu
#define KL_DROP_U8_IGNORE 0xFFu
#define KL_DROP_ALT_IGNORE ((int16_t)-32767) /* 0x8001 */

#define KL_DROP_LOG_MIN 2u
#define KL_DROP_LOG_MAX 86400u
#define KL_DROP_TX_MIN 2u
#define KL_DROP_TX_MAX 60u

enum kl_drop_security {
    KL_DROP_SECURITY_OPEN = 0,
    KL_DROP_SECURITY_SHARED = 1,
    KL_DROP_SECURITY_PRIVATE = 2,
};

struct kl_drop_settings {
    uint32_t log_interval_s;  /* KL_DROP_LOG_IGNORE if unsupported */
    uint8_t wrap_log;         /* 0/1, KL_DROP_U8_IGNORE if unsupported */
    uint8_t tx_rate_s;        /* measurement transmission interval */
    uint8_t security;         /* enum kl_drop_security */
    uint8_t setup_complete;   /* 0/1 */
    int16_t ref_altitude_m;   /* reference altitude for barometric pressure */
    uint8_t raw[KL_DROP_SETTINGS_LEN]; /* as read, so unknown bytes survive */
};

bool kl_drop_settings_decode(const uint8_t *v, size_t n, struct kl_drop_settings *s);
/* Encode s into a full settings value, starting from s->raw. */
void kl_drop_settings_encode(const struct kl_drop_settings *s,
                             uint8_t out[KL_DROP_SETTINGS_LEN]);

/* ---- Commands characteristic ---- */

enum kl_drop_action {
    KL_DROP_ACTION_ERASE_LOG = 0,
    KL_DROP_ACTION_BLINK = 1,
    KL_DROP_ACTION_RESTORE_DEFAULTS = 2,
};
void kl_drop_action_encode(enum kl_drop_action a, uint8_t out[KL_DROP_COMMANDS_LEN]);

/* ---- Date and time (7 bytes) ---- */

struct kl_datetime {
    uint16_t year;
    uint8_t month, day, hour, minute, second;
};

/*
 * Byte layout of the 7-byte date/time. The Bluetooth SIG Date Time layout is
 * year (LE), month, day, hour, minute, second. The DROP date/time
 * characteristic has been seen to use the fields in the opposite order
 * (second first, year LE last); decoding detects which one it is.
 */
enum kl_dt_layout {
    KL_DT_UNKNOWN = 0,
    KL_DT_SIG,
    KL_DT_REVERSED,
};

bool kl_datetime_decode(const uint8_t *b, size_t n, struct kl_datetime *dt,
                        enum kl_dt_layout *layout);
void kl_datetime_encode(const struct kl_datetime *dt, enum kl_dt_layout layout,
                        uint8_t out[7]);
bool kl_datetime_valid(const struct kl_datetime *dt);

#ifdef __cplusplus
}
#endif

#endif

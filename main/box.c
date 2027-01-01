/* The gateway's X25519 key and sealed settings (docs/provisioning.md). */
#include "box.h"

#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "cJSON.h"
#include "config.h"
#include "esp_log.h"
#include "nvs.h"
#include "psa/crypto.h"

static const char *TAG = "box";

#define NS "box"
#define LABEL_KEY "kestrel-gw-key-v1"
#define LABEL_SEAL "kestrel-gw-provision-v1"
#define SEALED_MAX (24 * 1024)

static uint8_t s_priv[32], s_pub[32];
static char s_fp[20]; /* XXXX-XXXX-XXXX-XXXX */
static bool s_ready;

/* ---------- encodings ---------- */

static const char B64URL[] = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789-_";

static void b64url_encode(const uint8_t *in, size_t n, char *out)
{
    size_t o = 0;
    for (size_t i = 0; i < n; i += 3) {
        uint32_t v = (uint32_t)in[i] << 16 | (i + 1 < n ? in[i + 1] << 8 : 0) | (i + 2 < n ? in[i + 2] : 0);
        out[o++] = B64URL[v >> 18 & 63];
        out[o++] = B64URL[v >> 12 & 63];
        if (i + 1 < n)
            out[o++] = B64URL[v >> 6 & 63];
        if (i + 2 < n)
            out[o++] = B64URL[v & 63];
    }
    out[o] = '\0';
}

/* Decodes base64url without padding into out (room for max bytes). Returns the length, or -1. */
static int b64url_decode(const char *in, uint8_t *out, size_t max)
{
    uint32_t v = 0;
    int bits = 0;
    size_t o = 0;
    for (; *in; in++) {
        const char *p = strchr(B64URL, *in);
        if (!p || !*in)
            return -1;
        v = v << 6 | (uint32_t)(p - B64URL);
        bits += 6;
        if (bits >= 8) {
            bits -= 8;
            if (o == max)
                return -1;
            out[o++] = (uint8_t)(v >> bits);
        }
    }
    if (bits >= 6 || (v & ((1u << bits) - 1)))
        return -1; /* a stray character, or bits left that are not zero */
    return (int)o;
}

static void fingerprint(const char *id, const uint8_t pub[32], char out[20])
{
    uint8_t msg[sizeof LABEL_KEY + 13 + 32], h[32];
    size_t n = 0, hl;
    memcpy(msg, LABEL_KEY, sizeof LABEL_KEY); /* with its zero byte */
    n += sizeof LABEL_KEY;
    memcpy(msg + n, id, 12);
    n += 12;
    msg[n++] = 0;
    memcpy(msg + n, pub, 32);
    n += 32;
    psa_hash_compute(PSA_ALG_SHA_256, msg, n, h, sizeof h, &hl);
    /* First 10 bytes in base32 (RFC 4648): 16 characters, in groups of 4. */
    static const char B32[] = "ABCDEFGHIJKLMNOPQRSTUVWXYZ234567";
    uint64_t hi = 0;
    for (int i = 0; i < 5; i++)
        hi = hi << 8 | h[i];
    uint64_t lo = 0;
    for (int i = 5; i < 10; i++)
        lo = lo << 8 | h[i];
    char c[16];
    for (int i = 0; i < 8; i++) {
        c[i] = B32[hi >> (35 - 5 * i) & 31];
        c[8 + i] = B32[lo >> (35 - 5 * i) & 31];
    }
    snprintf(out, 20, "%.4s-%.4s-%.4s-%.4s", c, c + 4, c + 8, c + 12);
}

/* ---------- keys ---------- */

static psa_status_t import_x25519(const uint8_t priv[32], psa_key_usage_t usage, psa_key_id_t *id)
{
    psa_key_attributes_t a = PSA_KEY_ATTRIBUTES_INIT;
    psa_set_key_type(&a, PSA_KEY_TYPE_ECC_KEY_PAIR(PSA_ECC_FAMILY_MONTGOMERY));
    psa_set_key_bits(&a, 255);
    psa_set_key_usage_flags(&a, usage);
    psa_set_key_algorithm(&a, PSA_ALG_ECDH);
    return psa_import_key(&a, priv, 32, id);
}

static bool make_key(void)
{
    psa_key_attributes_t a = PSA_KEY_ATTRIBUTES_INIT;
    psa_key_id_t k;
    size_t n;
    psa_set_key_type(&a, PSA_KEY_TYPE_ECC_KEY_PAIR(PSA_ECC_FAMILY_MONTGOMERY));
    psa_set_key_bits(&a, 255);
    psa_set_key_usage_flags(&a, PSA_KEY_USAGE_EXPORT);
    psa_set_key_algorithm(&a, PSA_ALG_ECDH);
    if (psa_generate_key(&a, &k) != PSA_SUCCESS)
        return false;
    bool ok = psa_export_key(k, s_priv, sizeof s_priv, &n) == PSA_SUCCESS && n == 32;
    psa_destroy_key(k);
    return ok;
}

void box_init(void)
{
    nvs_handle_t h;
    size_t n = sizeof s_priv;
    psa_crypto_init();
    if (nvs_open(NS, NVS_READWRITE, &h) != ESP_OK) {
        ESP_LOGE(TAG, "NVS unavailable: no key for sealed settings");
        return;
    }
    if (nvs_get_blob(h, "priv", s_priv, &n) != ESP_OK || n != sizeof s_priv) {
        if (!make_key() || nvs_set_blob(h, "priv", s_priv, sizeof s_priv) != ESP_OK ||
            nvs_commit(h) != ESP_OK) {
            ESP_LOGE(TAG, "could not make or save the key for sealed settings");
            nvs_close(h);
            memset(s_priv, 0, sizeof s_priv);
            return;
        }
        ESP_LOGW(TAG, "made a new key for sealed settings");
    }
    nvs_close(h);
    psa_key_id_t k;
    if (import_x25519(s_priv, 0, &k) != PSA_SUCCESS ||
        psa_export_public_key(k, s_pub, sizeof s_pub, &n) != PSA_SUCCESS || n != 32) {
        ESP_LOGE(TAG, "the key for sealed settings is unusable");
        return;
    }
    psa_destroy_key(k);
    fingerprint(gateway_id(), s_pub, s_fp);
    s_ready = true;
    printf("Gateway %s key fingerprint: %s\n", gateway_id(), s_fp);
}

const char *box_fingerprint(void) { return s_ready ? s_fp : ""; }

void box_info(cJSON *obj)
{
    if (!s_ready)
        return;
    char pub[45];
    b64url_encode(s_pub, 32, pub);
    cJSON *b = cJSON_AddObjectToObject(obj, "box");
    cJSON_AddNumberToObject(b, "v", 1);
    cJSON_AddStringToObject(b, "pub", pub);
    cJSON_AddStringToObject(b, "fp", s_fp);
}

/* ---------- opening ---------- */

static psa_status_t hmac_sha256(const uint8_t *key, size_t kl, const uint8_t *msg, size_t ml,
                                uint8_t out[32])
{
    psa_key_attributes_t a = PSA_KEY_ATTRIBUTES_INIT;
    psa_key_id_t k;
    size_t n;
    psa_set_key_type(&a, PSA_KEY_TYPE_HMAC);
    psa_set_key_bits(&a, kl * 8);
    psa_set_key_usage_flags(&a, PSA_KEY_USAGE_SIGN_MESSAGE);
    psa_set_key_algorithm(&a, PSA_ALG_HMAC(PSA_ALG_SHA_256));
    psa_status_t st = psa_import_key(&a, key, kl, &k);
    if (st != PSA_SUCCESS)
        return st;
    st = psa_mac_compute(k, PSA_ALG_HMAC(PSA_ALG_SHA_256), msg, ml, out, 32, &n);
    psa_destroy_key(k);
    return st;
}

/* HKDF-SHA256 (RFC 5869) for one 32-byte block: PRK = HMAC(salt, ikm); OKM = HMAC(PRK, info || 1). */
static psa_status_t hkdf32(const uint8_t *salt, size_t sl, const uint8_t *ikm, size_t il,
                           const char *info, uint8_t out[32])
{
    uint8_t prk[32], t[64];
    size_t n = strlen(info);
    psa_status_t st = hmac_sha256(salt, sl, ikm, il, prk);
    if (st == PSA_SUCCESS && n + 1 <= sizeof t) {
        memcpy(t, info, n);
        t[n] = 1;
        st = hmac_sha256(prk, sizeof prk, t, n + 1, out);
    }
    memset(prk, 0, sizeof prk);
    return st;
}

static const char *open_with(const uint8_t priv[32], const uint8_t pub[32], const char *gw,
                             const cJSON *sealed, const char *id, char **plain, size_t *len)
{
    const cJSON *v = cJSON_GetObjectItemCaseSensitive(sealed, "v");
    const cJSON *je = cJSON_GetObjectItemCaseSensitive(sealed, "epk");
    const cJSON *jn = cJSON_GetObjectItemCaseSensitive(sealed, "nonce");
    const cJSON *jc = cJSON_GetObjectItemCaseSensitive(sealed, "ct");
    if (!cJSON_IsObject(sealed) || !cJSON_IsNumber(v) || v->valuedouble != 1)
        return "sealed: unknown version.";
    if (!cJSON_IsString(je) || !cJSON_IsString(jn) || !cJSON_IsString(jc))
        return "sealed: needs epk, nonce and ct (base64url).";
    uint8_t epk[32], nonce[12];
    if (b64url_decode(je->valuestring, epk, sizeof epk) != 32)
        return "sealed: epk must be 32 bytes.";
    if (b64url_decode(jn->valuestring, nonce, sizeof nonce) != 12)
        return "sealed: nonce must be 12 bytes.";
    size_t cmax = strlen(jc->valuestring) * 3 / 4 + 1;
    if (cmax > SEALED_MAX + 16)
        return "sealed: too long.";
    uint8_t *ct = malloc(cmax), *pt = NULL;
    int cl = ct ? b64url_decode(jc->valuestring, ct, cmax) : -1;
    const char *err = NULL;
    psa_key_id_t pk = 0, ak = 0;
    uint8_t shared[32], key[32], salt[64];
    size_t n;

    if (cl < 17) {
        err = "sealed: ct is not valid.";
        goto out;
    }
    if (import_x25519(priv, PSA_KEY_USAGE_DERIVE, &pk) != PSA_SUCCESS ||
        psa_raw_key_agreement(PSA_ALG_ECDH, pk, epk, 32, shared, sizeof shared, &n) != PSA_SUCCESS ||
        n != 32) {
        err = "sealed: key agreement failed.";
        goto out;
    }
    uint8_t zero = 0;
    for (int i = 0; i < 32; i++)
        zero |= shared[i];
    if (!zero) {
        err = "sealed: bad epk.";
        goto out;
    }
    memcpy(salt, epk, 32);
    memcpy(salt + 32, pub, 32);
    if (hkdf32(salt, sizeof salt, shared, sizeof shared, LABEL_SEAL, key) != PSA_SUCCESS) {
        err = "sealed: key derivation failed.";
        goto out;
    }
    /* AAD: label, 0, gateway ID, 0, request id. */
    size_t il = id ? strlen(id) : 0;
    size_t al = sizeof LABEL_SEAL + strlen(gw) + 1 + il;
    uint8_t *aad = malloc(al);
    pt = malloc((size_t)cl - 16 + 1);
    if (!aad || !pt) {
        free(aad);
        err = "Out of memory.";
        goto out;
    }
    memcpy(aad, LABEL_SEAL, sizeof LABEL_SEAL);
    memcpy(aad + sizeof LABEL_SEAL, gw, strlen(gw));
    aad[sizeof LABEL_SEAL + strlen(gw)] = 0;
    memcpy(aad + sizeof LABEL_SEAL + strlen(gw) + 1, id ? id : "", il);

    psa_key_attributes_t a = PSA_KEY_ATTRIBUTES_INIT;
    psa_set_key_type(&a, PSA_KEY_TYPE_AES);
    psa_set_key_bits(&a, 256);
    psa_set_key_usage_flags(&a, PSA_KEY_USAGE_DECRYPT);
    psa_set_key_algorithm(&a, PSA_ALG_GCM);
    psa_status_t st = psa_import_key(&a, key, sizeof key, &ak);
    if (st == PSA_SUCCESS)
        st = psa_aead_decrypt(ak, PSA_ALG_GCM, nonce, sizeof nonce, aad, al, ct, (size_t)cl, pt,
                              (size_t)cl - 16, &n);
    free(aad);
    if (st != PSA_SUCCESS) {
        err = "Could not decrypt the sealed settings.";
        goto out;
    }
    pt[n] = '\0';
    *plain = (char *)pt;
    *len = n;
    pt = NULL;
out:
    if (pk)
        psa_destroy_key(pk);
    if (ak)
        psa_destroy_key(ak);
    memset(shared, 0, sizeof shared);
    memset(key, 0, sizeof key);
    if (pt) {
        memset(pt, 0, (size_t)cl - 16);
        free(pt);
    }
    free(ct);
    return err;
}

const char *box_open(const cJSON *sealed, const char *id, char **plain, size_t *len)
{
    if (!s_ready)
        return "This gateway has no key for sealed settings.";
    return open_with(s_priv, s_pub, gateway_id(), sealed, id, plain, len);
}

#ifdef CONFIG_KESTREL_BOX_SELFTEST
#include "box_vectors.h"
/* Opens the test vectors of docs/box-test-vectors.json at boot. */
void box_selftest(void)
{
    uint8_t priv[32], pub[32];
    psa_key_id_t k;
    size_t n;
    b64url_decode(BOX_TEST_PRIV, priv, sizeof priv);
    import_x25519(priv, 0, &k);
    psa_export_public_key(k, pub, sizeof pub, &n);
    psa_destroy_key(k);
    char fp[20];
    fingerprint(BOX_TEST_GATEWAY, pub, fp);
    printf("box self-test fingerprint: %s\n", strcmp(fp, BOX_TEST_FP) == 0 ? "PASS" : "FAIL");
    for (size_t i = 0; i < sizeof BOX_TESTS / sizeof *BOX_TESTS; i++) {
        cJSON *m = cJSON_Parse(BOX_TESTS[i].message);
        const cJSON *jid = cJSON_GetObjectItemCaseSensitive(m, "id");
        char *plain = NULL;
        size_t len;
        const char *err = open_with(priv, pub, BOX_TEST_GATEWAY,
                                    cJSON_GetObjectItemCaseSensitive(m, "sealed"),
                                    cJSON_IsString(jid) ? jid->valuestring : "", &plain, &len);
        bool pass = BOX_TESTS[i].plaintext ? (!err && strcmp(plain, BOX_TESTS[i].plaintext) == 0)
                                           : err != NULL;
        printf("box self-test %u (%s): %s%s%s\n", (unsigned)i, BOX_TESTS[i].name,
               pass ? "PASS" : "FAIL", err ? " - " : "", err ? err : "");
        free(plain);
        cJSON_Delete(m);
    }
}
#endif

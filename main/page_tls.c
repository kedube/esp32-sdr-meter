/* SPDX-License-Identifier: Apache-2.0 */
#include "page_tls.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include "address.h"
#include "bootloader_random.h"
#include "esp_app_desc.h"
#include "esp_heap_caps.h"
#include "esp_log.h"
#include "esp_random.h"
#include "mbedtls/oid.h"
#include "mbedtls/pk.h"
#include "mbedtls/x509_crt.h"
#include "psa/crypto.h"

static const char *TAG = "https";

#define DAY 86400
#define VALID_DAYS 820 /* Apple's devices refuse certificates for more than 825 days */
#define RENEW_DAYS 30
#define STAMP 15       /* "20270131235959", which can be compared as text */
#define MAX_PEM 2048   /* of the board's own */

static char *s_certificate, *s_key;
static bool s_own;
static char s_until[11]; /* "2027-01-31" */
static const char *s_problem = "";

/* ------------------------------------------------------------------- time */

/* The clock is not set after a power failure. It is never earlier than this version. */
static time_t now(void)
{
    const esp_app_desc_t *app = esp_app_get_description();
    char text[40];
    struct tm built = { 0 };
    snprintf(text, sizeof(text), "%s %s", app->date, app->time);
    time_t earliest = strptime(text, "%b %d %Y %H:%M:%S", &built) ? mktime(&built) : 0;
    time_t t = time(NULL);
    return t > earliest ? t : earliest;
}

static void stamp(time_t t, char out[STAMP])
{
    struct tm tm;
    gmtime_r(&t, &tm);
    strftime(out, STAMP, "%Y%m%d%H%M%S", &tm);
}

/* ------------------------------------------------------------------ check */

static bool parse(mbedtls_x509_crt *crt, const char *pem)
{
    mbedtls_x509_crt_init(crt);
    return !mbedtls_x509_crt_parse(crt, (const unsigned char *)pem, strlen(pem) + 1);
}

/* mbedtls_pk_check_pair() does not know the public half of RSA keys in the usual format,
 * "BEGIN PRIVATE KEY". */
static bool belong_together(mbedtls_pk_context *public, mbedtls_pk_context *private)
{
    static const uint8_t HASH[32] = "Any 32 bytes will do for this.";
    size_t len = 0;
    uint8_t *signature = malloc(MBEDTLS_PK_SIGNATURE_MAX_SIZE);
    bool ok = signature &&
              !mbedtls_pk_sign(private, MBEDTLS_MD_SHA256, HASH, sizeof(HASH), signature, MBEDTLS_PK_SIGNATURE_MAX_SIZE, &len) &&
              !mbedtls_pk_verify(public, MBEDTLS_MD_SHA256, HASH, sizeof(HASH), signature, len);
    free(signature);
    return ok;
}

const char *page_tls_check(const char *certificate, const char *key)
{
    if (strstr(certificate, "PRIVATE KEY")) {
        return "There is a private key in the field for the certificate. Paste it into the field for the key.";
    }
    if (psa_crypto_init() != PSA_SUCCESS) {
        return "Out of memory";
    }
    const char *problem = NULL;
    mbedtls_x509_crt crt;
    mbedtls_pk_context pk;
    mbedtls_pk_init(&pk);
    if (!parse(&crt, certificate)) {
        problem = "This is not a certificate for the page. It starts with -----BEGIN CERTIFICATE-----.";
    } else {
        int err = mbedtls_pk_parse_key(&pk, (const unsigned char *)key, strlen(key) + 1, NULL, 0);
        if (err == MBEDTLS_ERR_PK_PASSWORD_REQUIRED || strstr(key, "ENCRYPTED")) {
            problem = "The private key is protected with a password. The board needs it without one.";
        } else if (err) {
            problem = "The board cannot use this private key. It needs an RSA or EC key that starts with -----BEGIN.";
        } else if (!belong_together(&crt.pk, &pk)) {
            problem = "The private key does not belong to the first certificate.";
        }
    }
    mbedtls_pk_free(&pk);
    mbedtls_x509_crt_free(&crt);
    return problem;
}

static bool names(const mbedtls_x509_crt *crt, int type, const void *name, size_t len)
{
    for (const mbedtls_x509_sequence *s = &crt->subject_alt_names; s; s = s->next) {
        if ((s->buf.tag & MBEDTLS_ASN1_TAG_VALUE_MASK) == type && s->buf.len == len && !memcmp(s->buf.p, name, len)) {
            return true;
        }
    }
    return false;
}

/* ------------------------------------------------------------------- make */

/* What the board's own certificate is for. */
typedef struct {
    char name[HOST_NAME_SIZE], local[HOST_NAME_SIZE + 6];
    uint8_t ip[4];
    bool fixed_ip;
} identity_t;

static identity_t identity(const app_config_t *cfg)
{
    identity_t id = { 0 };
    uint32_t ip;
    app_config_host_name(cfg, id.name);
    snprintf(id.local, sizeof(id.local), "%s.local", id.name);
    if (cfg->ip_address[0] && address_parse(cfg->ip_address, &ip)) {
        id.fixed_ip = true;
        for (int i = 0; i < 4; i++) {
            id.ip[i] = (uint8_t)(ip >> (24 - 8 * i));
        }
    }
    return id;
}

static bool still_fits(const char *pem, const identity_t *id)
{
    mbedtls_x509_crt crt;
    char until[STAMP + 40], soon[STAMP]; /* the compiler does not know how long the numbers are */
    stamp(now() + RENEW_DAYS * DAY, soon);
    bool ok = parse(&crt, pem);
    if (ok) {
        const mbedtls_x509_time *t = &crt.valid_to;
        snprintf(until, sizeof(until), "%04d%02d%02d%02d%02d%02d", t->year, t->mon, t->day, t->hour, t->min, t->sec);
        ok = strcmp(until, soon) > 0 && names(&crt, MBEDTLS_X509_SAN_DNS_NAME, id->local, strlen(id->local)) &&
             (!id->fixed_ip || names(&crt, MBEDTLS_X509_SAN_IP_ADDRESS, id->ip, sizeof(id->ip)));
    }
    mbedtls_x509_crt_free(&crt);
    return ok;
}

static bool write_certificate(mbedtls_pk_context *pk, const identity_t *id, char *pem)
{
    char subject[sizeof(id->local) + 4], from[STAMP], until[STAMP];
    uint8_t serial[16];
    esp_fill_random(serial, sizeof(serial));
    serial[0] = (serial[0] & 0x7F) | 0x40; /* positive and always of the same length */
    snprintf(subject, sizeof(subject), "CN=%s", id->local);
    stamp(now() - 2 * DAY, from); /* the clocks of others may be slow */
    stamp(now() + VALID_DAYS * DAY, until);

    mbedtls_x509_san_list san[3] = { 0 };
    const void *data[] = { id->local, id->name, id->ip };
    const size_t len[] = { strlen(id->local), strlen(id->name), sizeof(id->ip) };
    int count = id->fixed_ip ? 3 : 2;
    for (int i = 0; i < count; i++) {
        san[i].node.type = i < 2 ? MBEDTLS_X509_SAN_DNS_NAME : MBEDTLS_X509_SAN_IP_ADDRESS;
        san[i].node.san.unstructured_name.p = (unsigned char *)data[i];
        san[i].node.san.unstructured_name.len = len[i];
        san[i].next = i + 1 < count ? &san[i + 1] : NULL;
    }
    mbedtls_asn1_sequence usage = {
        .buf = { MBEDTLS_ASN1_OID, MBEDTLS_OID_SIZE(MBEDTLS_OID_SERVER_AUTH), (unsigned char *)MBEDTLS_OID_SERVER_AUTH },
    };

    mbedtls_x509write_cert w;
    mbedtls_x509write_crt_init(&w);
    mbedtls_x509write_crt_set_version(&w, MBEDTLS_X509_CRT_VERSION_3);
    mbedtls_x509write_crt_set_md_alg(&w, MBEDTLS_MD_SHA256);
    mbedtls_x509write_crt_set_subject_key(&w, pk);
    mbedtls_x509write_crt_set_issuer_key(&w, pk);
    bool ok = !mbedtls_x509write_crt_set_serial_raw(&w, serial, sizeof(serial)) &&
              !mbedtls_x509write_crt_set_subject_name(&w, subject) &&
              !mbedtls_x509write_crt_set_issuer_name(&w, subject) &&
              !mbedtls_x509write_crt_set_validity(&w, from, until) &&
              !mbedtls_x509write_crt_set_basic_constraints(&w, 0, -1) &&
              !mbedtls_x509write_crt_set_key_usage(&w, MBEDTLS_X509_KU_DIGITAL_SIGNATURE) &&
              !mbedtls_x509write_crt_set_ext_key_usage(&w, &usage) &&
              !mbedtls_x509write_crt_set_subject_alternative_name(&w, san) &&
              !mbedtls_x509write_crt_pem(&w, (unsigned char *)pem, MAX_PEM);
    mbedtls_x509write_crt_free(&w);
    return ok;
}

/* Fills s_certificate and s_key. */
static bool make(const identity_t *id)
{
    s_certificate = heap_caps_calloc_prefer(1, MAX_PEM, 2, MALLOC_CAP_SPIRAM, MALLOC_CAP_DEFAULT);
    s_key = heap_caps_calloc_prefer(1, MAX_PEM, 2, MALLOC_CAP_SPIRAM, MALLOC_CAP_DEFAULT);
    if (!s_certificate || !s_key) {
        return false;
    }
    psa_key_attributes_t attributes = PSA_KEY_ATTRIBUTES_INIT;
    psa_set_key_type(&attributes, PSA_KEY_TYPE_ECC_KEY_PAIR(PSA_ECC_FAMILY_SECP_R1));
    psa_set_key_bits(&attributes, 256);
    psa_set_key_algorithm(&attributes, PSA_ALG_ECDSA(PSA_ALG_SHA_256));
    psa_set_key_usage_flags(&attributes, PSA_KEY_USAGE_SIGN_HASH | PSA_KEY_USAGE_VERIFY_HASH | PSA_KEY_USAGE_EXPORT);
    psa_key_id_t key = PSA_KEY_ID_NULL;
    mbedtls_pk_context pk;
    mbedtls_pk_init(&pk);
    /* Without the radio, random numbers need another source. */
    bootloader_random_enable();
    bool ok = psa_generate_key(&attributes, &key) == PSA_SUCCESS && !mbedtls_pk_copy_from_psa(key, &pk) &&
              !mbedtls_pk_write_key_pem(&pk, (unsigned char *)s_key, MAX_PEM) && write_certificate(&pk, id, s_certificate);
    bootloader_random_disable();
    mbedtls_pk_free(&pk);
    psa_destroy_key(key);
    return ok;
}

/* ------------------------------------------------------------------- load */

static void forget(void)
{
    free(s_certificate);
    free(s_key);
    s_certificate = s_key = NULL;
    s_own = false;
}

static bool load(pem_t certificate, pem_t key)
{
    s_certificate = app_config_load_pem(certificate);
    s_key = app_config_load_pem(key);
    if (!s_certificate || !s_key || page_tls_check(s_certificate, s_key)) {
        forget();
        return false;
    }
    return true;
}

void page_tls_prepare(const app_config_t *cfg)
{
    if (cfg->https == HTTPS_OFF) {
        return;
    }
    if (cfg->https == HTTPS_OWN) {
        s_own = load(PEM_PAGE, PEM_PAGE_KEY);
        if (!s_own) {
            s_problem = "Your certificate for the page cannot be used. The board uses its own one instead.";
        }
    }
    if (!s_own) {
        const identity_t id = identity(cfg);
        if (psa_crypto_init() != PSA_SUCCESS || !load(PEM_BOARD, PEM_BOARD_KEY) || !still_fits(s_certificate, &id)) {
            forget();
            ESP_LOGI(TAG, "making a certificate for %s", id.local);
            if (!make(&id)) {
                page_tls_failed();
                return;
            }
            if (app_config_save_pem(PEM_BOARD, s_certificate) != ESP_OK ||
                    app_config_save_pem(PEM_BOARD_KEY, s_key) != ESP_OK) {
                ESP_LOGE(TAG, "could not write the certificate to flash"); /* a new one after each restart */
            }
        }
    }
    mbedtls_x509_crt crt;
    if (parse(&crt, s_certificate)) {
        char text[40];
        snprintf(text, sizeof(text), "%04d-%02d-%02d", crt.valid_to.year, crt.valid_to.mon, crt.valid_to.day);
        memcpy(s_until, text, sizeof(s_until) - 1);
    }
    mbedtls_x509_crt_free(&crt);
}

const char *page_tls_certificate(void)
{
    return s_certificate;
}

const char *page_tls_key(void)
{
    return s_key;
}

void page_tls_failed(void)
{
    forget();
    ESP_LOGE(TAG, "HTTPS is not available");
    s_problem = "HTTPS could not be started, so the connection to this page is not encrypted.";
}

cJSON *page_tls_json(void)
{
    cJSON *o = cJSON_CreateObject();
    cJSON_AddBoolToObject(o, "on", s_certificate != NULL);
    cJSON_AddBoolToObject(o, "own", s_own);
    cJSON_AddStringToObject(o, "until", s_certificate ? s_until : "");
    cJSON_AddStringToObject(o, "problem", s_problem);
    return o;
}

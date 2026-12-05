/*
 * Assistant settings and the local web setup page.
 *
 * Two jobs in one file because they share the same store:
 *  - the NVS namespace "assist": relay URL/key, the relay's PEM certificate (a blob, up to 4 KB),
 *    the ChatGPT session cookie (a blob, up to 4 KB), voice, language, barge-in sensitivity,
 *    microphone gain and the wake word cutoff. The rest of the firmware reads it through
 *    assist_cfg_get_str()/assist_cfg_get_int();
 *  - a small esp_http_server on port 8080 with a single-page Russian form, live only while the
 *    «Ассистент» settings screen is open (plus 10 minutes since the last request). Every /api call
 *    needs the 6-digit PIN shown on the device; secrets are never returned, only «••••last4».
 *
 * Memory: the server task stack is internal (its handlers write NVS, i.e. flash), the HTML lives in
 * flash (EMBED_TXTFILES), request bodies (up to 8 KB) and the cookie read-back go to PSRAM. Only
 * the final config strings are copied to internal stack; cJSON allocates a few small nodes.
 * TLS is deliberately absent: the page is for the local network and only carries new settings.
 */
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "cJSON.h"
#include "esp_heap_caps.h"
#include "esp_http_server.h"
#include "esp_log.h"
#include "esp_random.h"
#include "esp_timer.h"
#include "nvs.h"
#include "aec.h"
#include "os_internal.h"
#include "wake_model.h"

#define TAG "os.assist"

#define CFG_NS              "assist"
#define CFG_RELAY_URL       "relay_url"
#define CFG_RELAY_KEY       "relay_key"
#define CFG_RELAY_CERT      "relay_cert"
#define CFG_COOKIE          "chatgpt_cookie"
#define CFG_VOICE           "voice"
#define CFG_LANGUAGE        "language"
#define CFG_BARGE_IN        "barge_in"
#define CFG_MIC_GAIN_DB     "mic_gain_db"
#define CFG_CUTOFF          "cutoff"
#define CFG_AEC_DELAY       "aec_delay"

#define RELAY_URL_MAX       192
#define RELAY_KEY_MAX       128
#define RELAY_CERT_MAX      4096
#define RELAY_CERT_BEGIN    "-----BEGIN CERTIFICATE-----"
#define COOKIE_MAX          4096
#define VOICE_MAX           32
#define LANGUAGE_MAX        16

#define VOICE_DEFAULT       "cove"
#define LANGUAGE_DEFAULT    "ru"
#define BARGE_IN_DEFAULT    0           /* 0 = level detector off; the stop word is always active */
#define BARGE_IN_LEGACY     50          /* the old default, replaced once by the migration */
#define MIC_GAIN_DEFAULT    24          /* digital uplink gain: the ES7210 PGA alone is far too quiet */
#define MIC_GAIN_LEGACY     0           /* the old default, which never took effect */
#define CFG_GAIN_MIGRATED   "mic_gain_mig"  /* NVS keys are at most 15 characters */
#define CFG_BARGE_MIGRATED  "barge_mig"

/* ---- web setup ---- */

#define SETUP_PORT          8080
#define SETUP_MAX_BODY      8192        /* larger requests are rejected with 413 */
#define SETUP_MAX_BAD_PIN   5           /* then the server stops */
#define SETUP_IDLE_US       (10 * 60 * 1000000LL)
#define SETUP_CLOSE_US      (150 * 1000)    /* let the /api/close response go out first */
#define SETUP_STACK         4096
#define SETUP_HEADERS       8
#define MASK_MAX            24          /* "••••" is 12 bytes, plus 4 and NUL */

extern const uint8_t assistant_setup_html_start[] asm("_binary_assistant_setup_html_start");
extern const uint8_t assistant_setup_html_end[] asm("_binary_assistant_setup_html_end");

static nvs_handle_t s_nvs;
static bool s_nvs_ok;

static uintptr_t s_server;              /* httpd_handle_t, exchanged atomically on stop */
static esp_timer_handle_t s_stop_timer;
static char s_pin[8];
static char s_url[64];
static int s_bad_pin;

static bool cfg_ready(void)
{
    if (s_nvs_ok) {
        return true;
    }
    if (nvs_open(CFG_NS, NVS_READWRITE, &s_nvs) == ESP_OK) {
        s_nvs_ok = true;
        return true;
    }
    return false;
}

static bool is_str_key(const char *key)
{
    return !strcmp(key, CFG_RELAY_URL) || !strcmp(key, CFG_RELAY_KEY) || !strcmp(key, CFG_COOKIE) ||
           !strcmp(key, CFG_RELAY_CERT) || !strcmp(key, CFG_VOICE) || !strcmp(key, CFG_LANGUAGE);
}

/* Secrets that hold PEM/header text too long for an NVS string: stored as a blob */
static bool is_blob_key(const char *key)
{
    return !strcmp(key, CFG_COOKIE) || !strcmp(key, CFG_RELAY_CERT);
}

static bool is_int_key(const char *key)
{
    return !strcmp(key, CFG_BARGE_IN) || !strcmp(key, CFG_MIC_GAIN_DB) ||
           !strcmp(key, CFG_CUTOFF) || !strcmp(key, CFG_AEC_DELAY);
}

/* Stored length of a string/blob key (string length includes the NUL); 0 when absent */
static size_t stored_len(const char *key, bool blob)
{
    if (!cfg_ready()) {
        return 0;
    }
    size_t len = 0;
    const esp_err_t err = blob ? nvs_get_blob(s_nvs, key, NULL, &len) : nvs_get_str(s_nvs, key, NULL, &len);
    return err == ESP_OK ? len : 0;
}

bool assist_cfg_get_str(const char *key, char *out, size_t cap)
{
    if (!key || !is_str_key(key)) {
        return false;
    }
    const bool blob = is_blob_key(key);
    const size_t len = stored_len(key, blob);
    if (blob ? len == 0 : len <= 1) {
        return false;
    }
    if (!out || cap == 0) {
        return true;                    /* the caller only asked whether it is set */
    }
    esp_err_t err;
    if (blob) {
        if (len >= cap) {
            return false;               /* would not fit with the terminating NUL */
        }
        size_t got = cap - 1;
        err = nvs_get_blob(s_nvs, key, out, &got);
        if (err == ESP_OK) {
            out[got] = '\0';
        }
    } else {
        if (len > cap) {
            return false;
        }
        size_t got = cap;
        err = nvs_get_str(s_nvs, key, out, &got);
    }
    return err == ESP_OK;
}

int assist_cfg_get_int(const char *key, int def)
{
    if (!key || !is_int_key(key) || !cfg_ready()) {
        return def;
    }
    int32_t v = 0;
    if (nvs_get_i32(s_nvs, key, &v) != ESP_OK) {
        return def;
    }
    if (!strcmp(key, CFG_BARGE_IN)) {
        return v < 0 ? 0 : v > 100 ? 100 : v;
    }
    if (!strcmp(key, CFG_MIC_GAIN_DB)) {
        return v < 0 ? 0 : v > 36 ? 36 : v;
    }
    if (!strcmp(key, CFG_AEC_DELAY)) {
        return v < 0 ? 0 : v > AEC_DELAY_MAX ? AEC_DELAY_MAX : v;
    }
    return v < 0 ? 0 : v > 255 ? 255 : v;
}

static esp_err_t cfg_erase(const char *key)
{
    const esp_err_t err = nvs_erase_key(s_nvs, key);
    return err == ESP_ERR_NVS_NOT_FOUND ? ESP_OK : err;
}

static esp_err_t cfg_set_str(const char *key, const char *val)
{
    if (!cfg_ready()) {
        return ESP_ERR_NVS_NOT_INITIALIZED;
    }
    return val[0] ? nvs_set_str(s_nvs, key, val) : cfg_erase(key);
}

static esp_err_t cfg_set_blob(const char *key, const char *val)
{
    if (!cfg_ready()) {
        return ESP_ERR_NVS_NOT_INITIALIZED;
    }
    return val[0] ? nvs_set_blob(s_nvs, key, val, strlen(val)) : cfg_erase(key);
}

static esp_err_t cfg_set_int(const char *key, int val)
{
    if (!cfg_ready()) {
        return ESP_ERR_NVS_NOT_INITIALIZED;
    }
    return nvs_set_i32(s_nvs, key, (int32_t)val);
}

static bool int_present(const char *key)
{
    int32_t v = 0;
    return nvs_get_i32(s_nvs, key, &v) == ESP_OK;
}

/* The saved cutoff must be live before the wake word service starts listening; absent values are
 * filled with their defaults once (so every reader sees the same "cove"/"ru"/0/24/127). */
void assist_cfg_init(void)
{
    if (!cfg_ready()) {
        ESP_LOGW(TAG, "config unavailable");
        return;
    }
    bool wrote = false;
    if (!assist_cfg_get_str(CFG_VOICE, NULL, 0)) {
        wrote |= cfg_set_str(CFG_VOICE, VOICE_DEFAULT) == ESP_OK;
    }
    if (!assist_cfg_get_str(CFG_LANGUAGE, NULL, 0)) {
        wrote |= cfg_set_str(CFG_LANGUAGE, LANGUAGE_DEFAULT) == ESP_OK;
    }
    if (!int_present(CFG_BARGE_IN)) {
        wrote |= cfg_set_int(CFG_BARGE_IN, BARGE_IN_DEFAULT) == ESP_OK;
    }
    if (!int_present(CFG_BARGE_MIGRATED)) {
        /* Older firmware defaulted barge_in to 50 (level detector on). A call with the mic next
         * to the speaker then barged in on ChatGPT's own voice, so the new default is 0: migrate
         * a stored 50 once, and keep any value the user picked deliberately. */
        int32_t stored = 0;
        const bool legacy = nvs_get_i32(s_nvs, CFG_BARGE_IN, &stored) == ESP_OK &&
                            stored == BARGE_IN_LEGACY;
        if (legacy) {
            wrote |= cfg_set_int(CFG_BARGE_IN, BARGE_IN_DEFAULT) == ESP_OK;
        }
        wrote |= cfg_set_int(CFG_BARGE_MIGRATED, 1) == ESP_OK;
    }
    const bool gain_set = int_present(CFG_MIC_GAIN_DB);
    if (!gain_set) {
        wrote |= cfg_set_int(CFG_MIC_GAIN_DB, MIC_GAIN_DEFAULT) == ESP_OK;
    }
    if (!int_present(CFG_GAIN_MIGRATED)) {
        /* Older firmware wrote 0 here and ignored the value: lift that legacy default to the new
         * one once, so a 0 picked after this upgrade keeps meaning 0 dB. */
        int32_t stored = 0;
        const bool legacy = gain_set && nvs_get_i32(s_nvs, CFG_MIC_GAIN_DB, &stored) == ESP_OK &&
                            stored == MIC_GAIN_LEGACY;
        if (legacy) {
            wrote |= cfg_set_int(CFG_MIC_GAIN_DB, MIC_GAIN_DEFAULT) == ESP_OK;
        }
        wrote |= cfg_set_int(CFG_GAIN_MIGRATED, 1) == ESP_OK;
    }
    if (!int_present(CFG_CUTOFF)) {
        wrote |= cfg_set_int(CFG_CUTOFF, WAKE_MODEL_CUTOFF) == ESP_OK;
    }
    if (wrote) {
        (void)nvs_commit(s_nvs);
    }
    const int cutoff = assist_cfg_get_int(CFG_CUTOFF, WAKE_MODEL_CUTOFF);
    voice_set_cutoff(cutoff);
    ESP_LOGI(TAG, "config: relay=%d key=%d cert=%d cookie=%d cutoff=%d barge_in=%d mic_gain_db=%d",
             assist_cfg_get_str(CFG_RELAY_URL, NULL, 0), assist_cfg_get_str(CFG_RELAY_KEY, NULL, 0),
             assist_cfg_get_str(CFG_RELAY_CERT, NULL, 0), assist_cfg_get_str(CFG_COOKIE, NULL, 0),
             cutoff, assist_cfg_get_int(CFG_BARGE_IN, BARGE_IN_DEFAULT),
             assist_cfg_get_int(CFG_MIC_GAIN_DB, MIC_GAIN_DEFAULT));
}

/* ---- HTTP: lifecycle ---- */

static void arm_timer(uint64_t us)
{
    if (!s_stop_timer) {
        return;
    }
    (void)esp_timer_stop(s_stop_timer);
    (void)esp_timer_start_once(s_stop_timer, us);
}

static void stop_timer_cb(void *arg)
{
    (void)arg;
    assist_setup_stop();
}

bool assist_setup_running(void)
{
    return __atomic_load_n(&s_server, __ATOMIC_ACQUIRE) != 0;
}

void assist_setup_stop(void)
{
    if (s_stop_timer) {
        (void)esp_timer_stop(s_stop_timer);
    }
    const uintptr_t h = __atomic_exchange_n(&s_server, 0, __ATOMIC_ACQ_REL);
    if (h) {
        (void)httpd_stop((httpd_handle_t)h);
        ESP_LOGI(TAG, "setup server stopped");
    }
    s_bad_pin = 0;
}

static void copy_outputs(char url_out[64], char pin_out[8])
{
    if (url_out) {
        memcpy(url_out, s_url, sizeof(s_url));
    }
    if (pin_out) {
        memcpy(pin_out, s_pin, sizeof(s_pin));
    }
}

/* ---- HTTP: helpers ---- */

static void add_common_headers(httpd_req_t *req)
{
    /* Filled after the default headers; values only, no secrets or echoed input */
    (void)httpd_resp_set_hdr(req, "Cache-Control", "no-store");
    (void)httpd_resp_set_hdr(req, "X-Frame-Options", "DENY");
    (void)httpd_resp_set_hdr(req, "X-Content-Type-Options", "nosniff");
    (void)httpd_resp_set_hdr(req, "Referrer-Policy", "no-referrer");
}

static esp_err_t send_json(httpd_req_t *req, const char *status, const char *body)
{
    (void)httpd_resp_set_status(req, status);
    (void)httpd_resp_set_type(req, "application/json; charset=utf-8");
    add_common_headers(req);
    return httpd_resp_send(req, body, HTTPD_RESP_USE_STRLEN);
}

static esp_err_t send_error(httpd_req_t *req, const char *status, const char *err)
{
    char body[64];
    (void)snprintf(body, sizeof(body), "{\"error\":\"%.32s\"}", err);
    return send_json(req, status, body);
}

static bool pin_ok(httpd_req_t *req)
{
    char got[8];
    if (s_pin[0] == '\0' ||
        httpd_req_get_hdr_value_str(req, "X-Setup-PIN", got, sizeof(got)) != ESP_OK ||
        strlen(got) != 6) {
        return false;
    }
    uint8_t diff = 0;
    for (int i = 0; i < 6; i++) {
        diff |= (uint8_t)(got[i] ^ s_pin[i]);
    }
    return diff == 0;
}

/* Every API call: true when it may proceed. Sends 401 itself otherwise. */
static bool require_pin(httpd_req_t *req)
{
    if (pin_ok(req)) {
        s_bad_pin = 0;
        return true;
    }
    if (++s_bad_pin >= SETUP_MAX_BAD_PIN) {
        ESP_LOGW(TAG, "too many wrong PINs, stopping");
        arm_timer(1 * 1000000LL);
    }
    (void)send_error(req, "401 Unauthorized", "pin");
    return false;
}

static esp_err_t read_body(httpd_req_t *req, char **out, size_t *out_len)
{
    const size_t len = req->content_len;
    if (len == 0) {
        return ESP_ERR_INVALID_ARG;
    }
    if (len > SETUP_MAX_BODY) {
        return ESP_ERR_INVALID_SIZE;
    }
    char *buf = heap_caps_malloc(len + 1, MALLOC_CAP_SPIRAM);
    if (!buf) {
        buf = malloc(len + 1);
    }
    if (!buf) {
        return ESP_ERR_NO_MEM;
    }
    size_t got = 0;
    int timeouts = 0;
    while (got < len) {
        const int r = httpd_req_recv(req, buf + got, len - got);
        if (r == HTTPD_SOCK_ERR_TIMEOUT) {
            if (++timeouts > 2) {
                free(buf);
                return ESP_FAIL;
            }
            continue;
        }
        if (r <= 0) {
            free(buf);
            return ESP_FAIL;
        }
        got += (size_t)r;
    }
    buf[got] = '\0';
    *out = buf;
    *out_len = got;
    return ESP_OK;
}

static void mask_secret(const char *val, char *out, size_t cap)
{
    if (cap < 17) {
        if (cap) {
            out[0] = '\0';
        }
        return;
    }
    const size_t len = strlen(val);
    if (len == 0) {
        out[0] = '\0';
        return;
    }
    memcpy(out, "\xE2\x80\xA2\xE2\x80\xA2\xE2\x80\xA2\xE2\x80\xA2", 12);   /* •••• */
    if (len <= 4) {
        out[12] = '\0';                 /* too short: showing the tail would reveal it all */
        return;
    }
    memcpy(out + 12, val + len - 4, 4);
    out[16] = '\0';
}

static bool ascii_printable(const char *s)
{
    for (; *s; s++) {
        const unsigned char c = (unsigned char)*s;
        if (c < 0x20 || c > 0x7E) {
            return false;
        }
    }
    return true;
}

/* A relay certificate: PEM text, ASCII with line breaks, and the first line must be the
 * certificate marker (the setup page sends the textarea contents verbatim). */
static bool pem_ok(const char *s)
{
    if (strncmp(s, RELAY_CERT_BEGIN, sizeof(RELAY_CERT_BEGIN) - 1) != 0) {
        return false;
    }
    for (; *s; s++) {
        const unsigned char c = (unsigned char)*s;
        if (c != '\n' && c != '\r' && c != '\t' && (c < 0x20 || c > 0x7E)) {
            return false;
        }
    }
    return true;
}

/* ---- POST /api/config ---- */

typedef struct {
    bool relay_url_set, relay_key_set, relay_cert_set, cookie_set, voice_set, language_set;
    bool barge_set, gain_set, cutoff_set, volume_set, delay_set;
    const char *relay_url, *relay_key, *relay_cert, *cookie, *voice, *language;
    int barge, gain, cutoff, volume, delay;
} update_t;

static bool str_field(const cJSON *root, const char *name, size_t max, const char **out, bool *set)
{
    const cJSON *it = cJSON_GetObjectItemCaseSensitive(root, name);
    if (!it) {
        return true;
    }
    if (!cJSON_IsString(it) || !it->valuestring || strlen(it->valuestring) > max ||
        !ascii_printable(it->valuestring)) {
        return false;
    }
    *out = it->valuestring;
    *set = true;
    return true;
}

static bool int_field(const cJSON *root, const char *name, int lo, int hi, int *out, bool *set)
{
    const cJSON *it = cJSON_GetObjectItemCaseSensitive(root, name);
    if (!it) {
        return true;
    }
    if (!cJSON_IsNumber(it)) {
        return false;
    }
    const double d = it->valuedouble;
    if (d < (double)lo || d > (double)hi || d != (double)(int)d) {
        return false;
    }
    *out = (int)d;
    *set = true;
    return true;
}

static bool cert_field(const cJSON *root, const char **out, bool *set)
{
    const cJSON *it = cJSON_GetObjectItemCaseSensitive(root, "relay_cert");
    if (!it) {
        return true;
    }
    if (!cJSON_IsString(it) || !it->valuestring || strlen(it->valuestring) > RELAY_CERT_MAX ||
        (it->valuestring[0] && !pem_ok(it->valuestring))) {
        return false;
    }
    *out = it->valuestring;
    *set = true;
    return true;
}

static bool parse_update(const cJSON *root, update_t *u)
{
    memset(u, 0, sizeof(*u));
    if (!str_field(root, "relay_url", RELAY_URL_MAX - 1, &u->relay_url, &u->relay_url_set) ||
        !str_field(root, "relay_key", RELAY_KEY_MAX, &u->relay_key, &u->relay_key_set) ||
        !cert_field(root, &u->relay_cert, &u->relay_cert_set) ||
        !str_field(root, "chatgpt_cookie", COOKIE_MAX, &u->cookie, &u->cookie_set) ||
        !str_field(root, "voice", VOICE_MAX - 1, &u->voice, &u->voice_set) ||
        !str_field(root, "language", LANGUAGE_MAX - 1, &u->language, &u->language_set) ||
        !int_field(root, "barge_in", 0, 100, &u->barge, &u->barge_set) ||
        !int_field(root, "mic_gain_db", 0, 36, &u->gain, &u->gain_set) ||
        !int_field(root, "cutoff", 0, 255, &u->cutoff, &u->cutoff_set) ||
        !int_field(root, "aec_delay", 0, AEC_DELAY_MAX, &u->delay, &u->delay_set) ||
        !int_field(root, "volume", 0, 100, &u->volume, &u->volume_set)) {
        return false;
    }
    if (u->relay_url_set && u->relay_url[0] && strncmp(u->relay_url, "wss://", 6) != 0) {
        return false;                   /* the relay leg is TLS-only */
    }
    if ((u->voice_set && !u->voice[0]) || (u->language_set && !u->language[0])) {
        return false;
    }
    return true;
}

static esp_err_t apply_update(const update_t *u)
{
    esp_err_t err = ESP_OK;
    if (u->relay_url_set) {
        err = cfg_set_str(CFG_RELAY_URL, u->relay_url);
    }
    if (err == ESP_OK && u->relay_key_set && u->relay_key[0]) {
        err = cfg_set_str(CFG_RELAY_KEY, u->relay_key);
    }
    if (err == ESP_OK && u->relay_cert_set && u->relay_cert[0]) {
        err = cfg_set_blob(CFG_RELAY_CERT, u->relay_cert);
    }
    if (err == ESP_OK && u->cookie_set && u->cookie[0]) {
        err = cfg_set_blob(CFG_COOKIE, u->cookie);
    }
    if (err == ESP_OK && u->voice_set) {
        err = cfg_set_str(CFG_VOICE, u->voice);
    }
    if (err == ESP_OK && u->language_set) {
        err = cfg_set_str(CFG_LANGUAGE, u->language);
    }
    if (err == ESP_OK && u->barge_set) {
        err = cfg_set_int(CFG_BARGE_IN, u->barge);
    }
    if (err == ESP_OK && u->gain_set) {
        err = cfg_set_int(CFG_MIC_GAIN_DB, u->gain);
    }
    if (err == ESP_OK && u->delay_set) {
        err = cfg_set_int(CFG_AEC_DELAY, u->delay);
    }
    if (err == ESP_OK && u->cutoff_set) {
        err = cfg_set_int(CFG_CUTOFF, u->cutoff);
        if (err == ESP_OK) {
            voice_set_cutoff(u->cutoff);
        }
    }
    if (err == ESP_OK && s_nvs_ok) {
        err = nvs_commit(s_nvs);
    }
    if (err == ESP_OK && u->volume_set) {
        err = os_setting_set(OS_SETTING_VOLUME, u->volume);   /* publishes OS_EVT_SETTING_CHANGED */
    }
    return err;
}

static esp_err_t config_post(httpd_req_t *req)
{
    if (!require_pin(req)) {
        return ESP_OK;
    }
    arm_timer(SETUP_IDLE_US);
    if (req->content_len > SETUP_MAX_BODY) {
        (void)httpd_resp_set_hdr(req, "Connection", "close");
        return send_error(req, "413 Payload Too Large", "too_large");
    }
    if (req->content_len == 0) {
        return send_error(req, "400 Bad Request", "empty");
    }
    char type[40];
    if (httpd_req_get_hdr_value_str(req, "Content-Type", type, sizeof(type)) == ESP_OK &&
        !strstr(type, "application/json")) {
        return send_error(req, "415 Unsupported Media Type", "type");
    }

    char *body = NULL;
    size_t len = 0;
    esp_err_t err = read_body(req, &body, &len);
    if (err != ESP_OK) {
        return send_error(req, err == ESP_ERR_INVALID_SIZE ? "413 Payload Too Large" : "400 Bad Request",
                          err == ESP_ERR_INVALID_SIZE ? "too_large" : "body");
    }
    cJSON *root = cJSON_ParseWithLength(body, len);
    free(body);
    if (!root || !cJSON_IsObject(root)) {
        cJSON_Delete(root);
        return send_error(req, "400 Bad Request", "json");
    }
    update_t u;
    const bool valid = parse_update(root, &u);
    if (!valid) {
        cJSON_Delete(root);
        return send_error(req, "400 Bad Request", "value");
    }
    /* u holds pointers into root (relay_url/relay_key/cookie): apply before deleting it. */
    err = apply_update(&u);
    cJSON_Delete(root);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "save failed: %s", esp_err_to_name(err));
        return send_error(req, "500 Internal Server Error", "save");
    }
    return send_json(req, "200 OK", "{\"ok\":true}");
}

/* ---- GET /api/config ---- */

static esp_err_t config_get(httpd_req_t *req)
{
    if (!require_pin(req)) {
        return ESP_OK;
    }
    arm_timer(SETUP_IDLE_US);

    char url[RELAY_URL_MAX] = "";
    const bool url_set = assist_cfg_get_str(CFG_RELAY_URL, url, sizeof(url)) && url[0];

    char key[RELAY_KEY_MAX + 1] = "";
    char key_mask[MASK_MAX] = "";
    const bool key_set = assist_cfg_get_str(CFG_RELAY_KEY, key, sizeof(key)) && key[0];
    if (key_set) {
        mask_secret(key, key_mask, sizeof(key_mask));
    }

    /* The certificate is a public value, but 4 KB has no place in a config reply: report that it
     * is set and the first line, so the page can show which file is pinned. */
    char cert_first[64] = "";
    bool cert_set = false;
    char *cert = heap_caps_malloc(RELAY_CERT_MAX + 1, MALLOC_CAP_SPIRAM);
    if (cert && assist_cfg_get_str(CFG_RELAY_CERT, cert, RELAY_CERT_MAX + 1) && cert[0]) {
        cert_set = true;
        size_t n = 0;
        while (cert[n] && cert[n] != '\n' && cert[n] != '\r' && n < sizeof(cert_first) - 1) {
            cert_first[n] = cert[n];
            n++;
        }
        cert_first[n] = '\0';
    } else if (!cert) {
        cert_set = assist_cfg_get_str(CFG_RELAY_CERT, NULL, 0);
    }
    free(cert);

    char cookie_mask[MASK_MAX] = "";
    bool cookie_set = false;
    char *cookie = heap_caps_malloc(COOKIE_MAX + 1, MALLOC_CAP_SPIRAM);
    if (cookie && assist_cfg_get_str(CFG_COOKIE, cookie, COOKIE_MAX + 1) && cookie[0]) {
        cookie_set = true;
        mask_secret(cookie, cookie_mask, sizeof(cookie_mask));
    } else if (!cookie) {
        cookie_set = assist_cfg_get_str(CFG_COOKIE, NULL, 0);
        if (cookie_set) {
            memcpy(cookie_mask, "\xE2\x80\xA2\xE2\x80\xA2\xE2\x80\xA2\xE2\x80\xA2", 12);
            cookie_mask[12] = '\0';
        }
    }
    free(cookie);

    char voice[VOICE_MAX] = "";
    const bool voice_set = assist_cfg_get_str(CFG_VOICE, voice, sizeof(voice)) && voice[0];
    char language[LANGUAGE_MAX] = "";
    const bool language_set = assist_cfg_get_str(CFG_LANGUAGE, language, sizeof(language)) && language[0];

    cJSON *r = cJSON_CreateObject();
    if (!r) {
        return send_error(req, "500 Internal Server Error", "memory");
    }
    cJSON_AddStringToObject(r, "relay_url", url_set ? url : "");
    cJSON_AddStringToObject(r, "relay_key", key_set ? key_mask : "");
    cJSON_AddBoolToObject(r, "relay_key_set", key_set);
    cJSON_AddStringToObject(r, "relay_cert", cert_set ? "задан" : "");
    cJSON_AddBoolToObject(r, "relay_cert_set", cert_set);
    cJSON_AddStringToObject(r, "relay_cert_first", cert_first);
    cJSON_AddStringToObject(r, "chatgpt_cookie", cookie_set ? cookie_mask : "");
    cJSON_AddBoolToObject(r, "chatgpt_cookie_set", cookie_set);
    cJSON_AddStringToObject(r, "voice", voice_set ? voice : VOICE_DEFAULT);
    cJSON_AddStringToObject(r, "language", language_set ? language : LANGUAGE_DEFAULT);
    cJSON_AddNumberToObject(r, "barge_in", assist_cfg_get_int(CFG_BARGE_IN, BARGE_IN_DEFAULT));
    cJSON_AddNumberToObject(r, "mic_gain_db", assist_cfg_get_int(CFG_MIC_GAIN_DB, MIC_GAIN_DEFAULT));
    cJSON_AddNumberToObject(r, "cutoff", assist_cfg_get_int(CFG_CUTOFF, WAKE_MODEL_CUTOFF));
    cJSON_AddNumberToObject(r, "aec_delay", assist_cfg_get_int(CFG_AEC_DELAY, AEC_DELAY_DEFAULT));
    cJSON_AddNumberToObject(r, "volume", os_setting_get(OS_SETTING_VOLUME, OS_VOLUME_DEFAULT));
    char *js = cJSON_PrintUnformatted(r);
    cJSON_Delete(r);
    if (!js) {
        return send_error(req, "500 Internal Server Error", "memory");
    }
    const esp_err_t err = send_json(req, "200 OK", js);
    cJSON_free(js);
    return err;
}

/* ---- GET /api/status ---- */

static esp_err_t status_get(httpd_req_t *req)
{
    if (!require_pin(req)) {
        return ESP_OK;
    }
    arm_timer(SETUP_IDLE_US);

    os_wifi_status_t st;
    os_wifi_get_status(&st);
    cJSON *r = cJSON_CreateObject();
    if (!r) {
        return send_error(req, "500 Internal Server Error", "memory");
    }
    cJSON_AddStringToObject(r, "wifi_ip", st.state == OS_WIFI_CONNECTED ? st.ip : "");
    cJSON_AddBoolToObject(r, "wifi", st.state == OS_WIFI_CONNECTED);
    cJSON_AddNullToObject(r, "relay_ok");       /* no relay round-trip from the setup page */
    cJSON_AddBoolToObject(r, "relay_cert_set", assist_cfg_get_str(CFG_RELAY_CERT, NULL, 0));
    cJSON_AddNumberToObject(r, "assistant_state", assistant_state());
    cJSON_AddNumberToObject(r, "cutoff", assist_cfg_get_int(CFG_CUTOFF, WAKE_MODEL_CUTOFF));
    cJSON_AddNumberToObject(r, "volume", os_setting_get(OS_SETTING_VOLUME, OS_VOLUME_DEFAULT));
    cJSON_AddNumberToObject(r, "uptime_s", (double)(esp_timer_get_time() / 1000000));
    char *js = cJSON_PrintUnformatted(r);
    cJSON_Delete(r);
    if (!js) {
        return send_error(req, "500 Internal Server Error", "memory");
    }
    const esp_err_t err = send_json(req, "200 OK", js);
    cJSON_free(js);
    return err;
}

/* ---- GET / and POST /api/close ---- */

static esp_err_t root_get(httpd_req_t *req)
{
    arm_timer(SETUP_IDLE_US);
    (void)httpd_resp_set_type(req, "text/html; charset=utf-8");
    add_common_headers(req);
    return httpd_resp_send(req, (const char *)assistant_setup_html_start,
                           (ssize_t)(assistant_setup_html_end - assistant_setup_html_start));
}

static esp_err_t close_post(httpd_req_t *req)
{
    if (!require_pin(req)) {
        return ESP_OK;
    }
    const esp_err_t err = send_json(req, "200 OK", "{\"ok\":true}");
    arm_timer(SETUP_CLOSE_US);          /* stop from the timer task, not from this handler */
    return err;
}

static const httpd_uri_t SETUP_URIS[] = {
    { .uri = "/", .method = HTTP_GET, .handler = root_get },
    { .uri = "/api/config", .method = HTTP_GET, .handler = config_get },
    { .uri = "/api/config", .method = HTTP_POST, .handler = config_post },
    { .uri = "/api/status", .method = HTTP_GET, .handler = status_get },
    { .uri = "/api/close", .method = HTTP_POST, .handler = close_post },
};

/* ---- HTTP: start ---- */

static esp_err_t ensure_timer(void)
{
    if (s_stop_timer) {
        return ESP_OK;
    }
    const esp_timer_create_args_t args = {
        .callback = stop_timer_cb,
        .name = "assist_setup",
    };
    return esp_timer_create(&args, &s_stop_timer);
}

esp_err_t assist_setup_start(char url_out[64], char pin_out[8])
{
    if (url_out) {
        url_out[0] = '\0';
    }
    if (pin_out) {
        pin_out[0] = '\0';
    }
    if (assist_setup_running()) {
        copy_outputs(url_out, pin_out);
        return ESP_OK;
    }

    os_wifi_status_t st;
    os_wifi_get_status(&st);
    if (st.state != OS_WIFI_CONNECTED || !st.ip[0]) {
        return ESP_ERR_INVALID_STATE;   /* the page is only reachable over the station link */
    }
    assist_cfg_init();
    esp_err_t err = ensure_timer();
    if (err != ESP_OK) {
        return err;
    }

    const unsigned rnd = (unsigned)(esp_random() % 1000000u);
    (void)snprintf(s_pin, sizeof(s_pin), "%06u", rnd);
    (void)snprintf(s_url, sizeof(s_url), "http://%s:%u/", st.ip, (unsigned)SETUP_PORT);

    httpd_config_t cfg = HTTPD_DEFAULT_CONFIG();
    cfg.server_port = SETUP_PORT;
    cfg.max_open_sockets = 2;
    cfg.max_uri_handlers = 6;
    cfg.max_resp_headers = SETUP_HEADERS;
    cfg.max_req_hdr_len = 1024;
    cfg.lru_purge_enable = true;
    cfg.stack_size = SETUP_STACK;
    cfg.task_priority = 3;              /* below the UI (5): a page load must not steal frame time */
    cfg.core_id = 0;                    /* the UI runs on core 1 */
    cfg.recv_wait_timeout = 5;
    cfg.send_wait_timeout = 5;

    httpd_handle_t h = NULL;
    err = httpd_start(&h, &cfg);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "httpd_start: %s", esp_err_to_name(err));
        return err;
    }
    for (size_t i = 0; i < sizeof(SETUP_URIS) / sizeof(SETUP_URIS[0]); i++) {
        err = httpd_register_uri_handler(h, &SETUP_URIS[i]);
        if (err != ESP_OK) {
            ESP_LOGE(TAG, "register %s: %s", SETUP_URIS[i].uri, esp_err_to_name(err));
            (void)httpd_stop(h);
            return err;
        }
    }
    s_bad_pin = 0;
    __atomic_store_n(&s_server, (uintptr_t)h, __ATOMIC_RELEASE);
    arm_timer(SETUP_IDLE_US);
    copy_outputs(url_out, pin_out);
    ESP_LOGI(TAG, "setup page on %s (PIN on screen, idle stop in 10 min)", s_url);
    return ESP_OK;
}

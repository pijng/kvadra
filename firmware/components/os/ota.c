/*
 * Firmware update from the GitHub releases of the firmware repository (no server of our own,
 * docs/STORE.md).
 *
 * Check: GET api.github.com/repos/pijng/kvadra/releases/latest, tag `fw-vX.Y.Z`, assets `ota.bin`
 * and `ota.sig` (browser_download_url). The tag is compared with the running version
 * (PROJECT_VER, esp_app_get_description()->version).
 *
 * Install: ota.bin streams into the spare OTA slot (esp_ota_write) while a SHA-256 digest is
 * computed; ota.sig holds an ECDSA P-256 signature of that digest in DER form, exactly what
 * `openssl dgst -sha256 -sign keys/ota_private.pem` writes (71 bytes here, 68..72 possible).
 * Only a verified image becomes the boot target; every failure aborts the slot and leaves the
 * running image in place. tools/sign_ota.py produces the two release assets.
 *
 * The worker task calls esp_ota_*; those erase and write flash with the caches off, so its stack
 * and its read buffer must be in internal RAM (spi_flash asserts on a PSRAM stack, and the S3
 * flash driver copies through a 32-byte internal bounce buffer otherwise).
 *
 * After an update the bootloader starts the new slot in PENDING_VERIFY; a 30 s one-shot timer
 * confirms a stable boot with esp_ota_mark_app_valid_cancel_rollback(); a crash or reset before
 * that lets the bootloader fall back to the previous slot (CONFIG_BOOTLOADER_APP_ROLLBACK_ENABLE).
 */
#include <stdbool.h>
#include <stdio.h>
#include <string.h>

#include "cJSON.h"
#include "esp_app_desc.h"
#include "esp_attr.h"
#include "esp_crt_bundle.h"
#include "esp_heap_caps.h"
#include "esp_http_client.h"
#include "esp_log.h"
#include "esp_ota_ops.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/queue.h"
#include "freertos/task.h"
#include "mbedtls/pk.h"
#include "mbedtls/sha256.h"
#include "os_internal.h"
#include "ota_pubkey.h"

static const char *TAG = "os.ota";

#define OTA_API_URL         "https://api.github.com/repos/pijng/kvadra/releases/latest"
#define OTA_UA              "kvadra-ota"
#define OTA_TAG_PREFIX      "fw-v"
#define OTA_HTTP_TIMEOUT_MS 15000
#define OTA_MAX_REDIRECTS   5
#define OTA_JSON_MAX        (64 * 1024)   /* release JSON with the notes; PSRAM */
#define OTA_CHUNK           4096          /* read/write chunk; internal (flash writes from DRAM) */
#define OTA_SIG_MAX         160           /* DER P-256 signature: 68..72 bytes */
#define OTA_NOTES_MAX       2048
#define OTA_VERSION_MAX     24
#define OTA_TASK_STACK      8192          /* internal: TLS + esp_ota_*; PSRAM would fault on writes */
#define OTA_TASK_PRIO       2
#define OTA_TASK_CORE       0
#define OTA_CONFIRM_US      (30LL * 1000 * 1000)   /* a boot is stable after 30 s */

/* Failure reasons, published as OS_EVT_OTA.key while the state is OS_OTA_ERROR */
#define OTA_ERR_NET         "net"           /* no Wi-Fi, DNS, TLS or HTTP failure */
#define OTA_ERR_RELEASE     "release"       /* no release, no ota.bin/ota.sig, bad tag */
#define OTA_ERR_DOWNLOAD    "download"      /* the asset download broke or came short */
#define OTA_ERR_SIGNATURE   "signature"     /* the ECDSA check failed */
#define OTA_ERR_SPACE       "space"         /* the image does not fit the OTA partition */
#define OTA_ERR_FLASH       "flash"         /* esp_ota_begin/write/end/set_boot_partition failed */
#define OTA_ERR_MEMORY      "memory"        /* out of RAM for the JSON or the read buffer */

/* SubjectPublicKeyInfo header of a P-256 key (OID id-ecPublicKey, curve prime256v1, BIT STRING);
 * OTA_PUBLIC_KEY follows it as the uncompressed point, see keys/ota_public.der */
static const uint8_t SPKI_P256[26] = {
    0x30, 0x59, 0x30, 0x13, 0x06, 0x07, 0x2A, 0x86, 0x48, 0xCE, 0x3D, 0x02, 0x01,
    0x06, 0x08, 0x2A, 0x86, 0x48, 0xCE, 0x3D, 0x03, 0x01, 0x07, 0x03, 0x42, 0x00,
};

enum { CMD_CHECK, CMD_INSTALL, CMD_CONFIRM, CMD_COUNT };

static portMUX_TYPE s_mux = portMUX_INITIALIZER_UNLOCKED;
static int s_state = OS_OTA_IDLE;       /* os_ota_state_t, atomic */
static int s_progress;                  /* percent, atomic */
static int s_busy;                      /* a command is queued or running, atomic */
static char s_version[OTA_VERSION_MAX]; /* the release's version, "" when up to date */
static EXT_RAM_BSS_ATTR char s_url_bin[256];
static EXT_RAM_BSS_ATTR char s_url_sig[256];
static EXT_RAM_BSS_ATTR char s_notes[OTA_NOTES_MAX];
static QueueHandle_t s_queue;

/* ---- state and getters (any task) ---- */

static void set_state(int state, const char *reason)
{
    __atomic_store_n(&s_state, state, __ATOMIC_RELEASE);
    os_event_t ev = { .id = OS_EVT_OTA, .value = state };
    if (reason) {
        snprintf(ev.key, sizeof(ev.key), "%s", reason);
    }
    if (reason) {
        ESP_LOGW(TAG, "state %d: %s", state, reason);
    } else {
        ESP_LOGI(TAG, "state %d", state);
    }
    os_publish(&ev);
}

/* The percent of a running download (the state event has the same value every time) */
static void publish_progress(int pct)
{
    __atomic_store_n(&s_progress, pct, __ATOMIC_RELEASE);
    const os_event_t ev = { .id = OS_EVT_OTA, .value = OS_OTA_DOWNLOADING };
    os_publish(&ev);
}

int ota_state(void)
{
    return __atomic_load_n(&s_state, __ATOMIC_ACQUIRE);
}

int ota_progress(void)
{
    return __atomic_load_n(&s_progress, __ATOMIC_ACQUIRE);
}

void ota_available(char *out, size_t n)
{
    if (!out || !n) {
        return;
    }
    portENTER_CRITICAL(&s_mux);
    snprintf(out, n, "%s", s_version);
    portEXIT_CRITICAL(&s_mux);
}

const char *ota_notes(void)
{
    return s_notes;   /* static: valid until the next check; the UI may keep the pointer */
}

/* ---- queue ---- */

static esp_err_t post(int cmd)
{
    if (!s_queue) {
        return ESP_ERR_INVALID_STATE;
    }
    if (__atomic_exchange_n(&s_busy, 1, __ATOMIC_ACQ_REL)) {
        return ESP_ERR_INVALID_STATE;   /* check/install already queued or running */
    }
    const uint8_t c = (uint8_t)cmd;
    if (xQueueSend(s_queue, &c, 0) != pdTRUE) {
        __atomic_store_n(&s_busy, 0, __ATOMIC_RELEASE);
        return ESP_ERR_NO_MEM;
    }
    return ESP_OK;
}

esp_err_t ota_check(void)
{
    return post(CMD_CHECK);
}

esp_err_t ota_install(void)
{
    if (ota_state() != OS_OTA_AVAILABLE) {
        return ESP_ERR_INVALID_STATE;
    }
    return post(CMD_INSTALL);
}

/* ---- versions ---- */

/* "0.6.1" -> { 0, 6, 1 }; false when it is not one to three dotted numbers */
static bool ver_parse(const char *s, int v[3])
{
    int n = 0;
    v[0] = v[1] = v[2] = 0;
    while (*s) {
        if (*s < '0' || *s > '9' || n >= 3) {
            return false;
        }
        int x = 0;
        while (*s >= '0' && *s <= '9') {
            x = x * 10 + (*s++ - '0');
            if (x > 9999) {
                return false;
            }
        }
        v[n++] = x;
        if (*s == '.') {
            if (n == 3 || !s[1]) {
                return false;
            }
            s++;
        } else if (*s) {
            return false;
        }
    }
    return n > 0;
}

static int ver_cmp(const int a[3], const int b[3])
{
    for (int i = 0; i < 3; i++) {
        if (a[i] != b[i]) {
            return a[i] < b[i] ? -1 : 1;
        }
    }
    return 0;
}

/* Tag "fw-v0.6.1" -> "0.6.1" */
static bool tag_version(const char *tag, char out[OTA_VERSION_MAX])
{
    if (strncmp(tag, OTA_TAG_PREFIX, sizeof(OTA_TAG_PREFIX) - 1) != 0) {
        return false;
    }
    int v[3];
    const char *ver = tag + sizeof(OTA_TAG_PREFIX) - 1;
    if (!ver_parse(ver, v) || strlen(ver) >= OTA_VERSION_MAX) {
        return false;
    }
    snprintf(out, OTA_VERSION_MAX, "%s", ver);
    return true;
}

/* ---- HTTP ---- */

/* GET url following redirects (GitHub assets go to objects.githubusercontent.com). On ESP_OK the
 * client is open and reading the body; *status is 200 and *len the announced size (-1 when the
 * server does not say, e.g. chunked). On failure the client is cleaned up. */
static esp_err_t http_open(const char *url, esp_http_client_handle_t *out, int64_t *len, int *status)
{
    const esp_http_client_config_t cfg = {
        .url = url,
        .timeout_ms = OTA_HTTP_TIMEOUT_MS,
        .buffer_size = 2048,
        .buffer_size_tx = 1024,
        .crt_bundle_attach = esp_crt_bundle_attach,
        .user_agent = OTA_UA,
    };
    esp_http_client_handle_t c = esp_http_client_init(&cfg);
    if (!c) {
        return ESP_ERR_NO_MEM;
    }
    esp_http_client_set_header(c, "Accept", "application/vnd.github+json");

    *status = 0;
    esp_err_t err = ESP_FAIL;
    for (int hop = 0; hop <= OTA_MAX_REDIRECTS; hop++) {
        if (esp_http_client_open(c, 0) != ESP_OK) {
            err = ESP_ERR_HTTP_CONNECT;
            break;
        }
        const int64_t body = esp_http_client_fetch_headers(c);
        *status = esp_http_client_get_status_code(c);
        if (*status == 200 && body >= 0) {
            *len = body > 0 ? body : -1;
            err = ESP_OK;
            break;
        }
        if (*status >= 300 && *status < 400 && hop < OTA_MAX_REDIRECTS &&
            esp_http_client_set_redirection(c) == ESP_OK) {
            esp_http_client_close(c);
            continue;
        }
        err = ESP_ERR_INVALID_RESPONSE;
        break;
    }
    if (err != ESP_OK) {
        esp_http_client_close(c);
        esp_http_client_cleanup(c);
        return err;
    }
    *out = c;
    return ESP_OK;
}

/* Read the whole body into buf (NUL-terminated); ESP_ERR_INVALID_SIZE when it does not fit */
static esp_err_t http_read_body(esp_http_client_handle_t c, char *buf, size_t cap, size_t *out_len)
{
    size_t off = 0;
    while (off + 1 < cap) {
        const int n = esp_http_client_read(c, buf + off, (int)(cap - 1 - off));
        if (n < 0) {
            return ESP_FAIL;
        }
        if (n == 0) {
            break;
        }
        off += (size_t)n;
    }
    buf[off] = 0;
    *out_len = off;
    if (!esp_http_client_is_complete_data_received(c)) {
        return ESP_ERR_INVALID_SIZE;
    }
    return ESP_OK;
}

/* Download a small file (the signature) into buf */
static esp_err_t http_fetch(const char *url, uint8_t *buf, size_t cap, size_t *out_len)
{
    esp_http_client_handle_t c = NULL;
    int64_t len = -1;
    int status = 0;
    esp_err_t err = http_open(url, &c, &len, &status);
    if (err != ESP_OK) {
        return err;
    }
    if (len > (int64_t)cap) {
        err = ESP_ERR_INVALID_SIZE;
    } else {
        size_t off = 0;
        while (off < cap) {
            const int n = esp_http_client_read(c, (char *)buf + off, (int)(cap - off));
            if (n < 0) {
                err = ESP_FAIL;
                break;
            }
            if (n == 0) {
                break;
            }
            off += (size_t)n;
        }
        *out_len = off;
        if (err == ESP_OK && !esp_http_client_is_complete_data_received(c)) {
            err = ESP_FAIL;
        }
    }
    esp_http_client_close(c);
    esp_http_client_cleanup(c);
    return err;
}

/* ---- check ---- */

/* Find an asset's browser_download_url by name ("" when missing) */
static void asset_url(const cJSON *assets, const char *name, char *out, size_t cap)
{
    out[0] = 0;
    const cJSON *a = NULL;
    cJSON_ArrayForEach(a, assets) {
        const cJSON *n = cJSON_GetObjectItemCaseSensitive(a, "name");
        const cJSON *u = cJSON_GetObjectItemCaseSensitive(a, "browser_download_url");
        if (cJSON_IsString(n) && cJSON_IsString(u) && !strcmp(n->valuestring, name)) {
            if (strlen(u->valuestring) >= cap) {
                return;   /* out stays "": the release is unusable, reported as such */
            }
            snprintf(out, cap, "%s", u->valuestring);
            return;
        }
    }
}

static void store_release(const char *version, const char *bin, const char *sig, const char *notes)
{
    portENTER_CRITICAL(&s_mux);
    snprintf(s_version, sizeof(s_version), "%s", version);
    snprintf(s_url_bin, sizeof(s_url_bin), "%s", bin);
    snprintf(s_url_sig, sizeof(s_url_sig), "%s", sig);
    snprintf(s_notes, sizeof(s_notes), "%s", notes);
    portEXIT_CRITICAL(&s_mux);
}

static bool wifi_connected(void)
{
    os_wifi_status_t wifi;
    os_wifi_get_status(&wifi);
    return wifi.state == OS_WIFI_CONNECTED;
}

static void do_check(void)
{
    __atomic_store_n(&s_progress, 0, __ATOMIC_RELEASE);
    set_state(OS_OTA_CHECKING, NULL);
    if (!wifi_connected()) {
        set_state(OS_OTA_ERROR, OTA_ERR_NET);
        return;
    }

    char *json = heap_caps_malloc(OTA_JSON_MAX + 1, MALLOC_CAP_SPIRAM);
    if (!json) {
        set_state(OS_OTA_ERROR, OTA_ERR_MEMORY);
        return;
    }

    esp_http_client_handle_t c = NULL;
    int64_t len = -1;
    int status = 0;
    size_t json_len = 0;
    const char *err = NULL;

    if (http_open(OTA_API_URL, &c, &len, &status) != ESP_OK) {
        err = status == 404 ? OTA_ERR_RELEASE : OTA_ERR_NET;
    } else {
        if (http_read_body(c, json, OTA_JSON_MAX + 1, &json_len) != ESP_OK) {
            err = status == 404 ? OTA_ERR_RELEASE : OTA_ERR_NET;
        }
        esp_http_client_close(c);
        esp_http_client_cleanup(c);
    }
    if (err) {
        set_state(OS_OTA_ERROR, err);
        heap_caps_free(json);
        return;
    }

    cJSON *root = cJSON_ParseWithLength(json, json_len);
    heap_caps_free(json);
    if (!root) {
        set_state(OS_OTA_ERROR, OTA_ERR_RELEASE);
        return;
    }

    char version[OTA_VERSION_MAX] = "";
    char bin[sizeof(s_url_bin)] = "";
    char sig[sizeof(s_url_sig)] = "";
    char notes[OTA_NOTES_MAX] = "";
    const cJSON *tag = cJSON_GetObjectItemCaseSensitive(root, "tag_name");
    const cJSON *assets = cJSON_GetObjectItemCaseSensitive(root, "assets");
    const cJSON *body = cJSON_GetObjectItemCaseSensitive(root, "body");
    if (!cJSON_IsString(tag) || !tag_version(tag->valuestring, version) || !cJSON_IsArray(assets)) {
        cJSON_Delete(root);
        set_state(OS_OTA_ERROR, OTA_ERR_RELEASE);
        return;
    }
    asset_url(assets, "ota.bin", bin, sizeof(bin));
    asset_url(assets, "ota.sig", sig, sizeof(sig));
    if (!bin[0] || !sig[0]) {
        ESP_LOGW(TAG, "release %s has no ota.bin/ota.sig", tag->valuestring);
        cJSON_Delete(root);
        set_state(OS_OTA_ERROR, OTA_ERR_RELEASE);
        return;
    }
    if (cJSON_IsString(body) && body->valuestring) {
        snprintf(notes, sizeof(notes), "%s", body->valuestring);
    }
    cJSON_Delete(root);

    int release[3], running[3];
    ver_parse(version, release);
    if (!ver_parse(esp_app_get_description()->version, running)) {
        ESP_LOGW(TAG, "running version '%s' is not x.y.z, treating it as 0.0.0",
                 esp_app_get_description()->version);
        running[0] = running[1] = running[2] = 0;
    }
    if (ver_cmp(release, running) > 0) {
        ESP_LOGI(TAG, "update %s -> %s", esp_app_get_description()->version, version);
        store_release(version, bin, sig, notes);
        set_state(OS_OTA_AVAILABLE, NULL);
    } else {
        ESP_LOGI(TAG, "up to date (%s)", esp_app_get_description()->version);
        store_release("", "", "", "");
        set_state(OS_OTA_IDLE, NULL);
    }
}

/* ---- install ---- */

/* ECDSA P-256 verification of the image digest: OTA_PUBLIC_KEY wrapped as SubjectPublicKeyInfo,
 * the signature in DER as openssl writes it */
static bool verify_signature(const uint8_t digest[32], const uint8_t *sig, size_t sig_len)
{
    if (sig_len < 8 || sig_len > OTA_SIG_MAX) {
        return false;
    }
    uint8_t spki[sizeof(SPKI_P256) + sizeof(OTA_PUBLIC_KEY)];
    memcpy(spki, SPKI_P256, sizeof(SPKI_P256));
    memcpy(spki + sizeof(SPKI_P256), OTA_PUBLIC_KEY, sizeof(OTA_PUBLIC_KEY));

    mbedtls_pk_context pk;
    mbedtls_pk_init(&pk);
    unsigned char *p = spki;
    bool ok = false;
    if (mbedtls_pk_parse_subpubkey(&p, spki + sizeof(spki), &pk) == 0 && p == spki + sizeof(spki)) {
        ok = mbedtls_pk_verify(&pk, MBEDTLS_MD_SHA256, digest, 32, sig, sig_len) == 0;
    }
    mbedtls_pk_free(&pk);
    return ok;
}

static void do_install(void)
{
    char url_bin[sizeof(s_url_bin)];
    char url_sig[sizeof(s_url_sig)];
    char want[OTA_VERSION_MAX];
    portENTER_CRITICAL(&s_mux);
    snprintf(url_bin, sizeof(url_bin), "%s", s_url_bin);
    snprintf(url_sig, sizeof(url_sig), "%s", s_url_sig);
    snprintf(want, sizeof(want), "%s", s_version);
    portEXIT_CRITICAL(&s_mux);

    if (!wifi_connected()) {
        set_state(OS_OTA_ERROR, OTA_ERR_NET);
        return;
    }
    if (!url_bin[0] || !url_sig[0]) {
        set_state(OS_OTA_ERROR, OTA_ERR_RELEASE);
        return;
    }
    const esp_partition_t *part = esp_ota_get_next_update_partition(NULL);
    if (!part) {
        set_state(OS_OTA_ERROR, OTA_ERR_FLASH);
        return;
    }

    const char *reason = NULL;
    esp_http_client_handle_t c = NULL;
    int64_t len = -1;
    int status = 0;
    esp_ota_handle_t handle = 0;
    bool opened = false;
    uint8_t *chunk = NULL;
    mbedtls_sha256_context sha;
    mbedtls_sha256_init(&sha);
    uint8_t digest[32];
    uint8_t sig[OTA_SIG_MAX];
    size_t sig_len = 0;
    bool ok = false;

    __atomic_store_n(&s_progress, 0, __ATOMIC_RELEASE);
    set_state(OS_OTA_DOWNLOADING, NULL);

    if (http_open(url_bin, &c, &len, &status) != ESP_OK) {
        reason = status == 404 ? OTA_ERR_RELEASE : OTA_ERR_DOWNLOAD;
        goto out;
    }
    if (len > 0 && (uint64_t)len > part->size) {
        ESP_LOGW(TAG, "image %lld bytes, partition %s is %u", (long long)len, part->label,
                 (unsigned)part->size);
        reason = OTA_ERR_SPACE;
        goto out;
    }
    /* Sequential writes erase each sector just before it is written: the network read is not
     * left idle through a multi-second full-partition erase */
    if (esp_ota_begin(part, OTA_WITH_SEQUENTIAL_WRITES, &handle) != ESP_OK) {
        reason = OTA_ERR_FLASH;
        goto out;
    }
    opened = true;
    chunk = heap_caps_malloc(OTA_CHUNK, MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT);
    if (!chunk) {
        reason = OTA_ERR_MEMORY;
        goto out;
    }
    if (mbedtls_sha256_starts(&sha, 0) != 0) {
        reason = OTA_ERR_DOWNLOAD;
        goto out;
    }

    uint64_t total = 0;
    int last_pct = 0;
    for (;;) {
        const int n = esp_http_client_read(c, (char *)chunk, OTA_CHUNK);
        if (n < 0) {
            reason = OTA_ERR_DOWNLOAD;
            goto out;
        }
        if (n == 0) {
            break;
        }
        total += (uint64_t)n;
        if (total > part->size) {
            reason = OTA_ERR_SPACE;
            goto out;
        }
        if (len > 0 && total > (uint64_t)len) {
            reason = OTA_ERR_DOWNLOAD;
            goto out;
        }
        if (esp_ota_write(handle, chunk, (size_t)n) != ESP_OK) {
            reason = OTA_ERR_FLASH;
            goto out;
        }
        mbedtls_sha256_update(&sha, chunk, (size_t)n);
        if (len > 0) {
            const int pct = (int)(total * 100 / (uint64_t)len);
            if (pct / 5 != last_pct / 5) {
                last_pct = pct;
                publish_progress(pct);
            }
        }
    }
    if ((len > 0 && total != (uint64_t)len) || !esp_http_client_is_complete_data_received(c)) {
        reason = OTA_ERR_DOWNLOAD;
        goto out;
    }
    mbedtls_sha256_finish(&sha, digest);
    esp_http_client_close(c);
    esp_http_client_cleanup(c);
    c = NULL;
    if (len > 0) {
        publish_progress(100);
    }

    set_state(OS_OTA_VERIFYING, NULL);
    if (http_fetch(url_sig, sig, sizeof(sig), &sig_len) != ESP_OK) {
        reason = OTA_ERR_DOWNLOAD;
        goto out;
    }
    if (!verify_signature(digest, sig, sig_len)) {
        ESP_LOGW(TAG, "signature rejected (%u bytes)", (unsigned)sig_len);
        reason = OTA_ERR_SIGNATURE;
        goto out;
    }

    opened = false;   /* esp_ota_end frees the handle even when it fails */
    if (esp_ota_end(handle) != ESP_OK) {
        reason = OTA_ERR_FLASH;
        goto out;
    }
    esp_app_desc_t desc;
    if (esp_ota_get_partition_description(part, &desc) == ESP_OK && strcmp(desc.version, want) != 0) {
        ESP_LOGW(TAG, "image version %s does not match the release %s", desc.version, want);
        reason = OTA_ERR_RELEASE;
        goto out;
    }
    if (esp_ota_set_boot_partition(part) != ESP_OK) {
        reason = OTA_ERR_FLASH;
        goto out;
    }
    ok = true;

out:
    if (c) {
        esp_http_client_close(c);
        esp_http_client_cleanup(c);
    }
    if (chunk) {
        heap_caps_free(chunk);
    }
    mbedtls_sha256_free(&sha);
    if (opened) {
        esp_ota_abort(handle);
    }
    if (!ok) {
        set_state(OS_OTA_ERROR, reason ? reason : OTA_ERR_DOWNLOAD);   /* the old image keeps running */
        return;
    }
    ESP_LOGI(TAG, "%s installed, rebooting", want);
    set_state(OS_OTA_DONE, NULL);
    vTaskDelay(pdMS_TO_TICKS(1000));   /* let the event reach the UI */
    esp_restart();
}

/* ---- boot confirmation and task ---- */

static void confirm_boot(void)
{
    const esp_partition_t *p = esp_ota_get_running_partition();
    esp_ota_img_states_t st;
    if (!p || esp_ota_get_state_partition(p, &st) != ESP_OK || st != ESP_OTA_IMG_PENDING_VERIFY) {
        return;   /* not a fresh OTA boot (first flash, or already confirmed) */
    }
    const esp_err_t err = esp_ota_mark_app_valid_cancel_rollback();
    ESP_LOGI(TAG, "30 s up: boot %s", err == ESP_OK ? "confirmed" : esp_err_to_name(err));
}

static void confirm_timer(void *arg)
{
    (void)arg;
    const uint8_t cmd = CMD_CONFIRM;
    if (s_queue && xQueueSend(s_queue, &cmd, 0) != pdTRUE) {
        ESP_LOGW(TAG, "boot confirmation dropped");
    }
}

static void ota_task(void *arg)
{
    (void)arg;
    for (;;) {
        uint8_t cmd = 0;
        if (xQueueReceive(s_queue, &cmd, portMAX_DELAY) != pdTRUE) {
            continue;
        }
        if (cmd == CMD_CHECK) {
            do_check();
        } else if (cmd == CMD_INSTALL) {
            do_install();   /* does not return on success */
        } else if (cmd == CMD_CONFIRM) {
            confirm_boot();
        }
        __atomic_store_n(&s_busy, 0, __ATOMIC_RELEASE);
    }
}

void ota_start(void)
{
    if (s_queue) {
        return;
    }
    s_queue = xQueueCreate(CMD_COUNT, sizeof(uint8_t));
    if (s_queue && xTaskCreatePinnedToCore(ota_task, "ota", OTA_TASK_STACK, NULL, OTA_TASK_PRIO,
                                          NULL, OTA_TASK_CORE) != pdPASS) {
        vQueueDelete(s_queue);
        s_queue = NULL;
    }
    if (!s_queue) {
        ESP_LOGW(TAG, "no OTA service");
        return;
    }
    const esp_timer_create_args_t args = {
        .callback = confirm_timer,
        .name = "ota.confirm",
    };
    esp_timer_handle_t timer = NULL;
    if (esp_timer_create(&args, &timer) == ESP_OK) {
        esp_timer_start_once(timer, OTA_CONFIRM_US);
    }
}

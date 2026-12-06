/* Configurable OTA. Check URL is user-set; JSON matches stock:
 * { "code": 0, "data": { "version", "content", "attach1file" } }
 */

#include "cJSON.h"
#include "esp_app_desc.h"
#include "esp_crt_bundle.h"
#include "esp_http_client.h"
#include "esp_https_ota.h"
#include "esp_log.h"
#include "esp_ota_ops.h"
#include "esp_partition.h"
#include "esp_system.h"
#include "nvs.h"

#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"
#include "freertos/task.h"

#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#include "hp10_bringup.h"
#include "nvs_space.h"
#include "pins.h"

static const char *TAG = "ota";

#define FW_URL_MAX 256
#define RESP_CAP   2048
#define OTA_POLL_OK_MS   (24u * 60u * 60u * 1000u)
#define OTA_POLL_FAIL_MS (30u * 60u * 1000u)
#define OTA_POLL_WAIT_MS (30u * 1000u)

typedef struct {
    char   *buf;
    size_t  n;
    size_t  cap;
} resp_acc_t;

static char     s_fw_url[FW_URL_MAX];
static char     s_ver[32];
static char     s_notes[256];
static char     s_msg[320];
static bool     s_has_update;
static volatile bool     s_busy;
static volatile bool     s_fail;
static volatile bool     s_ok;
static volatile uint32_t s_done;
static volatile uint32_t s_total;
static esp_ota_handle_t s_local;
static const esp_partition_t *s_part;
static bool s_hdr_ok;
static SemaphoreHandle_t s_mu;
static char s_save_url[FW_URL_MAX];
static char s_save_ver[32];
static char s_save_notes[256];
static char s_save_msg[320];

static void ota_lock(void)
{
    if (s_mu)
        xSemaphoreTake(s_mu, portMAX_DELAY);
}

static void ota_unlock(void)
{
    if (s_mu)
        xSemaphoreGive(s_mu);
}

/* With two app slots, an update from an unconfirmed image would overwrite
 * the healthy one that the trial falls back to. */
static bool s_trial;
#define TRIAL_BUSY_MSG "Wait until this firmware is confirmed (about 30 s after boot)"

bool hp10_ota_url_ok(const char *url)
{
    if (!url || !url[0])
        return false;
    if (strlen(url) >= HP10_UPLOAD_URL_MAX)
        return false;
    return strncmp(url, "http://", 7) == 0 || strncmp(url, "https://", 8) == 0;
}

bool hp10_ota_has_update(void)
{
    return s_has_update;
}

bool hp10_ota_busy(void)
{
    return s_busy;
}

bool hp10_ota_failed(void)
{
    return s_fail;
}

bool hp10_ota_ok(void)
{
    return s_ok;
}

const char *hp10_ota_msg(void)
{
    if (!s_msg[0])
        snprintf(s_msg, sizeof s_msg, "Current version: %s", HP10_VERSION);
    return s_msg;
}

unsigned hp10_ota_pct(void)
{
    if (!s_total)
        return s_busy ? 1 : 0;
    unsigned p = (unsigned)((s_done * 100u) / s_total);
    if (p > 100)
        p = 100;
    return p;
}

static esp_err_t http_evt(esp_http_client_event_t *e)
{
    if (e->event_id != HTTP_EVENT_ON_DATA || !e->data || e->data_len <= 0)
        return ESP_OK;
    resp_acc_t *a = e->user_data;
    if (!a || !a->buf)
        return ESP_OK;
    size_t room = a->cap - a->n - 1;
    size_t take = (size_t)e->data_len < room ? (size_t)e->data_len : room;
    memcpy(a->buf + a->n, e->data, take);
    a->n += take;
    a->buf[a->n] = 0;
    return ESP_OK;
}

static int json_code(cJSON *code)
{
    if (!code)
        return -1;
    if (cJSON_IsNumber(code))
        return code->valueint;
    if (cJSON_IsString(code) && code->valuestring)
        return atoi(code->valuestring);
    return -1;
}

/* "WittSky_1.2.3" -> 1,2,3. Anything without a dotted number fails. */
static bool ver_parse(const char *s, unsigned v[3])
{
    v[0] = v[1] = v[2] = 0;
    while (*s && (*s < '0' || *s > '9'))
        s++;
    if (!*s)
        return false;
    for (int i = 0; i < 3; i++) {
        if (*s < '0' || *s > '9')
            return i > 0;
        unsigned n = 0;
        while (*s >= '0' && *s <= '9') {
            if (n < 100000)
                n = n * 10 + (unsigned)(*s - '0');
            s++;
        }
        v[i] = n;
        if (*s != '.')
            return true;
        s++;
    }
    return true;
}

/* A published build is only offered when it is newer than the running one.
 * Equal or older is never an update, so a camera ahead of the published
 * release is not pushed back to it. An unparsable remote keeps the old rule
 * (offer if it differs). */
static bool ver_offered(const char *remote)
{
    unsigned r[3], l[3];
    if (!ver_parse(remote, r) || !ver_parse(HP10_VERSION, l))
        return strcmp(remote, HP10_VERSION) != 0;
    for (int i = 0; i < 3; i++) {
        if (r[i] != l[i])
            return r[i] > l[i];
    }
    return false;
}

static int ota_check_impl(void)
{
    s_has_update = false;
    s_fw_url[0] = 0;
    s_ver[0] = 0;
    s_notes[0] = 0;
    snprintf(s_msg, sizeof s_msg, "Current version: %s", HP10_VERSION);

    if (!hp10_ota_url_ok(g_ota_url)) {
        snprintf(s_msg, sizeof s_msg, "Set an OTA URL");
        return -1;
    }
    if (!hp10_sta_has_ip()) {
        snprintf(s_msg, sizeof s_msg, "Waiting for router connection");
        return -1;
    }

    char *resp = calloc(1, RESP_CAP);
    if (!resp)
        return -1;
    resp_acc_t acc = { .buf = resp, .n = 0, .cap = RESP_CAP };
    bool https = strncmp(g_ota_url, "https://", 8) == 0;
    esp_http_client_config_t cfg = {
        .url = g_ota_url,
        .method = HTTP_METHOD_GET,
        .timeout_ms = 15000,
        .crt_bundle_attach = https ? esp_crt_bundle_attach : NULL,
        .event_handler = http_evt,
        .user_data = &acc,
        .buffer_size = 2048,
        .buffer_size_tx = 2048,
    };
    esp_http_client_handle_t cli = esp_http_client_init(&cfg);
    if (!cli) {
        free(resp);
        snprintf(s_msg, sizeof s_msg, "OTA check failed");
        return -1;
    }
    esp_err_t err = esp_http_client_perform(cli);
    int status = esp_http_client_get_status_code(cli);
    esp_http_client_cleanup(cli);
    if (err != ESP_OK || status < 200 || status > 299 || !acc.n) {
        snprintf(s_msg, sizeof s_msg, "OTA check failed (%s %d)",
                 esp_err_to_name(err), status);
        free(resp);
        return -1;
    }

    const char *brace = strchr(resp, '{');
    cJSON *o = cJSON_Parse(brace ? brace : resp);
    free(resp);
    if (!o) {
        snprintf(s_msg, sizeof s_msg, "OTA JSON invalid");
        return -1;
    }
    cJSON *data = cJSON_GetObjectItem(o, "data");
    if (json_code(cJSON_GetObjectItem(o, "code")) != 0 || !data) {
        cJSON_Delete(o);
        snprintf(s_msg, sizeof s_msg, "Current version: %s", HP10_VERSION);
        return 0;
    }
    cJSON *it = cJSON_GetObjectItem(data, "version");
    if (it && cJSON_IsString(it) && it->valuestring)
        strlcpy(s_ver, it->valuestring, sizeof s_ver);
    it = cJSON_GetObjectItem(data, "content");
    if (it && cJSON_IsString(it) && it->valuestring)
        strlcpy(s_notes, it->valuestring, sizeof s_notes);
    it = cJSON_GetObjectItem(data, "attach1file");
    if (it && cJSON_IsString(it) && it->valuestring)
        strlcpy(s_fw_url, it->valuestring, sizeof s_fw_url);
    cJSON_Delete(o);

    if (!s_fw_url[0] || (strncmp(s_fw_url, "http://", 7) &&
                         strncmp(s_fw_url, "https://", 8))) {
        snprintf(s_msg, sizeof s_msg, "OTA reply has no firmware URL");
        return -1;
    }
    if (!s_ver[0] || !ver_offered(s_ver)) {
        snprintf(s_msg, sizeof s_msg, "Current version: %s", HP10_VERSION);
        return 0;
    }
    s_has_update = true;
    if (s_notes[0])
        snprintf(s_msg, sizeof s_msg, "New Version: %s\n%s", s_ver, s_notes);
    else
        snprintf(s_msg, sizeof s_msg, "New Version: %s", s_ver);
    ESP_LOGI(TAG, "update %s -> %s", HP10_VERSION, s_fw_url);
    return 1;
}

static void offer_save(void)
{
    memcpy(s_save_url, s_fw_url, sizeof s_save_url);
    memcpy(s_save_ver, s_ver, sizeof s_save_ver);
    memcpy(s_save_notes, s_notes, sizeof s_save_notes);
    memcpy(s_save_msg, s_msg, sizeof s_save_msg);
}

static void offer_restore(void)
{
    memcpy(s_fw_url, s_save_url, sizeof s_fw_url);
    memcpy(s_ver, s_save_ver, sizeof s_ver);
    memcpy(s_notes, s_save_notes, sizeof s_notes);
    memcpy(s_msg, s_save_msg, sizeof s_msg);
    s_has_update = true;
}

static int ota_check_guarded(bool keep_offer)
{
    ota_lock();
    if (s_busy) {
        ota_unlock();
        return -1;
    }
    bool had = keep_offer && s_has_update;
    if (had)
        offer_save();
    int rc = ota_check_impl();
    if (rc < 0 && had)
        offer_restore();
    ota_unlock();
    return rc;
}

int hp10_ota_check(void)
{
    return ota_check_guarded(false);
}

static bool ota_poll_due(void)
{
    if (s_busy || !hp10_ota_url_ok(g_ota_url) || !hp10_sta_has_ip())
        return false;
    if (strncmp(g_ota_url, "https://", 8) == 0) {
        time_t now = 0;
        time(&now);
        if (now < 1600000000)
            return false;
    }
    return true;
}

static void delay_ms(uint32_t ms)
{
    /* pdMS_TO_TICKS(24h) overflows a 32-bit tick count at 100 Hz. */
    while (ms) {
        uint32_t step = ms > 60000u ? 60000u : ms;
        vTaskDelay(pdMS_TO_TICKS(step));
        ms -= step;
    }
}

/* An image still on trial cannot update (see s_trial). The first check can
 * land before the confirm about 30 s after boot, so wait up to 10 min. A
 * failed download is retried at the next daily check, not sooner. */
static void ota_auto_install(void)
{
    int rc = hp10_ota_start();
    for (int i = 0; rc == -2 && i < 20; i++) {
        vTaskDelay(pdMS_TO_TICKS(OTA_POLL_WAIT_MS));
        rc = hp10_ota_start();
    }
    if (rc == 1)
        ESP_LOGI(TAG, "auto install %s", s_ver);
    else
        ESP_LOGW(TAG, "auto install did not start (%d)", rc);
}

static void ota_poll_task(void *arg)
{
    (void)arg;
    ESP_LOGI(TAG, "OTA poll every 24h");
    for (;;) {
        while (!ota_poll_due())
            vTaskDelay(pdMS_TO_TICKS(OTA_POLL_WAIT_MS));
        int rc = ota_check_guarded(true);
        if (rc < 0)
            ESP_LOGW(TAG, "periodic check failed, retry in 30 min");
        else if (rc == 1 && g_ota_auto)
            ota_auto_install();
        delay_ms(rc < 0 ? OTA_POLL_FAIL_MS : OTA_POLL_OK_MS);
    }
}

void hp10_ota_poll_start(void)
{
    if (!s_mu)
        s_mu = xSemaphoreCreateMutex();
    /* Measured: 8.8 KB of 12 KB were never touched. Internal RAM is tight. */
    xTaskCreate(ota_poll_task, "ota_poll", 8192, NULL, 3, NULL);
}

static void ota_task(void *arg)
{
    (void)arg;
    bool https = strncmp(s_fw_url, "https://", 8) == 0;
    /* GitHub release URLs 302 to a signed link of about 900 bytes.
       The default 512-byte client buffer cannot send that request. */
    esp_http_client_config_t http = {
        .url = s_fw_url,
        .timeout_ms = 60000,
        .crt_bundle_attach = https ? esp_crt_bundle_attach : NULL,
        .keep_alive_enable = true,
        .buffer_size = 2048,
        .buffer_size_tx = 2048,
    };
    esp_https_ota_config_t cfg = { .http_config = &http };
    esp_https_ota_handle_t h = NULL;
    if (esp_https_ota_begin(&cfg, &h) != ESP_OK) {
        ESP_LOGE(TAG, "begin failed");
        s_fail = true;
        s_busy = false;
        vTaskDelete(NULL);
        return;
    }
    esp_app_desc_t desc;
    if (esp_https_ota_get_img_desc(h, &desc) != ESP_OK) {
        ESP_LOGE(TAG, "bad image header");
        esp_https_ota_abort(h);
        s_fail = true;
        s_busy = false;
        vTaskDelete(NULL);
        return;
    }
    ESP_LOGI(TAG, "image %s", desc.version);
    int sz = esp_https_ota_get_image_size(h);
    if (sz > 0)
        s_total = (uint32_t)sz;

    esp_err_t err;
    do {
        err = esp_https_ota_perform(h);
        int done = esp_https_ota_get_image_len_read(h);
        if (done > 0)
            s_done = (uint32_t)done;
        if (s_total == 0 && done > 0)
            s_total = (uint32_t)done + 1;
    } while (err == ESP_ERR_HTTPS_OTA_IN_PROGRESS);

    if (err != ESP_OK) {
        ESP_LOGE(TAG, "OTA fail %s", esp_err_to_name(err));
        esp_https_ota_abort(h);
        s_fail = true;
        s_busy = false;
        vTaskDelete(NULL);
        return;
    }
    if (esp_https_ota_finish(h) != ESP_OK) {
        ESP_LOGE(TAG, "OTA finish fail");
        s_fail = true;
        s_busy = false;
        vTaskDelete(NULL);
        return;
    }
    s_done = s_total ? s_total : s_done;
    s_ok = true;
    ESP_LOGI(TAG, "OTA ok, reboot");
    vTaskDelay(pdMS_TO_TICKS(1500));
    esp_restart();
}

int hp10_ota_start(void)
{
    ota_lock();
    if (s_busy) {
        ota_unlock();
        return 0;
    }
    if (s_trial) {
        snprintf(s_msg, sizeof s_msg, TRIAL_BUSY_MSG);
        ota_unlock();
        return -2;
    }
    if (!s_has_update || !s_fw_url[0] || !hp10_sta_has_ip()) {
        ota_unlock();
        return -1;
    }
    s_fail = false;
    s_ok = false;
    s_done = 0;
    s_total = 0;
    s_busy = true;
    ota_unlock();
    if (xTaskCreate(ota_task, "http_ota", 10240, NULL, 7, NULL) != pdPASS) {
        s_busy = false;
        return 0;
    }
    return 1;
}

static void reboot_task(void *arg)
{
    (void)arg;
    vTaskDelay(pdMS_TO_TICKS(1500));
    esp_restart();
}

void hp10_ota_reboot_soon(void)
{
    /* Without this restart a finished upgrade never starts. Internal RAM is
     * tight enough for the task to fail, so fall back to restarting here. */
    if (xTaskCreate(reboot_task, "ota_rb", 2048, NULL, 5, NULL) != pdPASS) {
        ESP_LOGE(TAG, "reboot task failed, restarting inline");
        vTaskDelay(pdMS_TO_TICKS(1500));
        esp_restart();
    }
}

esp_err_t hp10_ota_local_begin(size_t total)
{
    ota_lock();
    if (s_busy) {
        snprintf(s_msg, sizeof s_msg, "upgrade task is going on...");
        ota_unlock();
        return ESP_ERR_INVALID_STATE;
    }
    if (s_trial) {
        snprintf(s_msg, sizeof s_msg, TRIAL_BUSY_MSG);
        ota_unlock();
        return ESP_ERR_INVALID_STATE;
    }
    s_part = esp_ota_get_next_update_partition(NULL);
    if (!s_part) {
        snprintf(s_msg, sizeof s_msg, "No OTA slot");
        ota_unlock();
        return ESP_FAIL;
    }
    if (total < 0x200 || total > s_part->size) {
        snprintf(s_msg, sizeof s_msg, "Bad firmware size");
        ota_unlock();
        return ESP_ERR_INVALID_SIZE;
    }
    s_fail = false;
    s_ok = false;
    s_done = 0;
    s_total = (uint32_t)total;
    s_local = 0;
    s_hdr_ok = false;
    s_busy = true;
    snprintf(s_msg, sizeof s_msg, "Flashing from PC");
    ota_unlock();
    return ESP_OK;
}

esp_err_t hp10_ota_local_write(const void *data, size_t n)
{
    if (!s_busy || s_fail || !data || !n)
        return ESP_FAIL;
    const uint8_t *p = data;
    if (!s_hdr_ok) {
        if (n >= 4 && p[0] == 0x7F && p[1] == 'E' && p[2] == 'L' && p[3] == 'F') {
            snprintf(s_msg, sizeof s_msg, "That is an ELF, not an app .bin");
            s_fail = true;
            s_busy = false;
            return ESP_ERR_OTA_VALIDATE_FAILED;
        }
        if (p[0] != 0xE9) {
            snprintf(s_msg, sizeof s_msg, "Not an ESP32 app image");
            s_fail = true;
            s_busy = false;
            return ESP_ERR_OTA_VALIDATE_FAILED;
        }
        esp_err_t e = esp_ota_begin(s_part, s_total, &s_local);
        if (e != ESP_OK) {
            snprintf(s_msg, sizeof s_msg, "OTA begin failed");
            s_fail = true;
            s_busy = false;
            return e;
        }
        s_hdr_ok = true;
    }
    esp_err_t e = esp_ota_write(s_local, data, n);
    if (e != ESP_OK) {
        snprintf(s_msg, sizeof s_msg, "Flash write failed");
        esp_ota_abort(s_local);
        s_local = 0;
        s_fail = true;
        s_busy = false;
        return e;
    }
    s_done += (uint32_t)n;
    return ESP_OK;
}

esp_err_t hp10_ota_local_finish(void)
{
    if (!s_busy || !s_hdr_ok || s_fail) {
        hp10_ota_local_abort();
        return ESP_FAIL;
    }
    if (s_done != s_total) {
        snprintf(s_msg, sizeof s_msg, "Upload truncated");
        hp10_ota_local_abort();
        return ESP_FAIL;
    }
    esp_err_t e = esp_ota_end(s_local);
    s_local = 0;
    if (e != ESP_OK) {
        snprintf(s_msg, sizeof s_msg, "Firmware verify failed");
        s_fail = true;
        s_busy = false;
        s_hdr_ok = false;
        return e;
    }
    e = esp_ota_set_boot_partition(s_part);
    if (e != ESP_OK) {
        snprintf(s_msg, sizeof s_msg, "Could not select new slot");
        s_fail = true;
        s_busy = false;
        s_hdr_ok = false;
        return e;
    }
    s_ok = true;
    snprintf(s_msg, sizeof s_msg, "Flash from PC ok");
    ESP_LOGI(TAG, "local OTA ok, reboot");
    return ESP_OK;
}

void hp10_ota_local_abort(void)
{
    if (s_local) {
        esp_ota_abort(s_local);
        s_local = 0;
    }
    if (s_busy && !s_ok)
        s_fail = true;
    s_busy = false;
    s_hdr_ok = false;
}

/* App-level rollback.
 *
 * HP10s installed through the OTA spoof keep Ecowitt's IDF 4.4 bootloader,
 * which never rolls back, and rewriting a bootloader over the air can brick
 * a classic ESP32. So the app checks itself. NVS remembers the slot that
 * last proved healthy ("ota_ok"). Running any other slot is a trial. Each
 * trial boot is counted, and after OTA_TRIAL_MAX boots without
 * hp10_ota_trial_confirm() the healthy slot is selected again.
 *
 * No hook in the OTA paths is needed, so the first update into this
 * version is covered too: with no "ota_ok" yet, the fallback is the other
 * slot, but only if it holds a WittSky image (never the stock firmware).
 * The bootloader still covers images that are corrupt or fail to load.
 */
#define OTA_TRIAL_MAX 3

static uint8_t s_trial_boots;
static uint8_t s_blrb; /* 0 unknown, 1 app only, 2 bootloader as well */
static char    s_trial_note[128];

static const esp_partition_t *app_at(uint32_t addr)
{
    const esp_partition_t *found = NULL;
    esp_partition_iterator_t it =
        esp_partition_find(ESP_PARTITION_TYPE_APP, ESP_PARTITION_SUBTYPE_ANY, NULL);
    for (; it; it = esp_partition_next(it)) {
        const esp_partition_t *p = esp_partition_get(it);
        if (p->address == addr) {
            found = p;
            break;
        }
    }
    esp_partition_iterator_release(it);
    return found;
}

static bool wittsky_image(const esp_partition_t *p, esp_app_desc_t *out)
{
    const esp_app_desc_t *me = esp_app_get_description();
    if (!p || esp_ota_get_partition_description(p, out) != ESP_OK)
        return false;
    return strncmp(out->project_name, me->project_name, sizeof out->project_name) == 0;
}

/* Slot address mixed with the start of the app's ELF SHA-256, so a new
 * build written into the same slot gets a new id. */
static uint32_t image_id(const esp_partition_t *run, const esp_app_desc_t *me)
{
    uint32_t id = run->address;
    for (int i = 0; i < 4; i++)
        id ^= (uint32_t)me->app_elf_sha256[i] << (8 * i);
    return id;
}

static void trial_note(nvs_handle_t h, const char *fmt, ...)
    __attribute__((format(printf, 2, 3)));

static void trial_note(nvs_handle_t h, const char *fmt, ...)
{
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(s_trial_note, sizeof s_trial_note, fmt, ap);
    va_end(ap);
    hp10_nvs_set_str(h, "ota_note", s_trial_note);
    ESP_LOGW(TAG, "%s", s_trial_note);
}

void hp10_ota_trial_boot(void)
{
    const esp_partition_t *run = esp_ota_get_running_partition();
    const esp_partition_t *boot = esp_ota_get_boot_partition();
    const esp_app_desc_t *me = esp_app_get_description();
    esp_app_desc_t prev_desc;
    nvs_handle_t h;
    uint32_t ok_addr = 0;
    bool have_ok;

    if (!run || nvs_open("hp10", NVS_READWRITE, &h) != ESP_OK)
        return;
    have_ok = nvs_get_u32(h, "ota_ok", &ok_addr) == ESP_OK;
    nvs_get_u8(h, "ota_boots", &s_trial_boots);
    nvs_get_u8(h, "ota_blrb", &s_blrb);
    size_t n = sizeof s_trial_note;
    if (nvs_get_str(h, "ota_note", s_trial_note, &n) != ESP_OK)
        s_trial_note[0] = 0;

    if (have_ok && run->address == ok_addr) {
        /* The bootloader refused the selected update and fell back here.
         * Point otadata back at this slot so it stops retrying every boot. */
        if (boot && boot->address != run->address) {
            if (wittsky_image(boot, &prev_desc))
                trial_note(h, "Update to %s did not start. Kept %s.",
                           prev_desc.version, me->version);
            else
                trial_note(h, "Update did not start. Kept %s.", me->version);
            esp_ota_set_boot_partition(run);
        }
        if (s_trial_boots) {
            s_trial_boots = 0;
            hp10_nvs_set_u8(h, "ota_boots", 0);
        }
        hp10_nvs_commit(h);
        nvs_close(h);
        return;
    }

    /* The count belongs to one image. A count left over from an earlier
     * image (a confirm that never reached flash) must not fail a new one. */
    uint32_t img = image_id(run, me), saved_img = 0;
    if (nvs_get_u32(h, "ota_img", &saved_img) != ESP_OK || saved_img != img) {
        if (s_trial_boots)
            ESP_LOGW(TAG, "trial count %u was for another image, restarting it",
                     (unsigned)s_trial_boots);
        s_trial_boots = 0;
        hp10_nvs_set_u32(h, "ota_img", img);
    }

    if (s_trial_boots == 0) {
        /* A bootloader built with rollback shows a fresh image as pending.
         * Ecowitt's leaves it NEW or UNDEFINED. */
        esp_ota_img_states_t st;
        if (esp_ota_get_state_partition(run, &st) == ESP_OK)
            s_blrb = st == ESP_OTA_IMG_PENDING_VERIFY ? 2 : 1;
        else
            s_blrb = 1;
        hp10_nvs_set_u8(h, "ota_blrb", s_blrb);
    }
    if (s_trial_boots < 255)
        s_trial_boots++;
    hp10_nvs_set_u8(h, "ota_boots", s_trial_boots);
    s_trial = true;
    ESP_LOGW(TAG, "trial boot %u/%u of %s in %s", (unsigned)s_trial_boots,
             (unsigned)OTA_TRIAL_MAX, me->version, run->label);

    if (s_trial_boots > OTA_TRIAL_MAX) {
        const esp_partition_t *prev = have_ok ? app_at(ok_addr)
                                              : esp_ota_get_next_update_partition(run);
        if (prev && prev->address != run->address &&
            wittsky_image(prev, &prev_desc) &&
            esp_ota_set_boot_partition(prev) == ESP_OK) {
            trial_note(h, "%s failed to start %u times. Went back to %s.",
                       me->version, (unsigned)OTA_TRIAL_MAX, prev_desc.version);
            hp10_nvs_set_u8(h, "ota_boots", 0);
            hp10_nvs_commit(h);
            nvs_close(h);
            esp_restart();
        }
        /* Nothing healthy to go back to. Stay here and keep counting. */
        ESP_LOGE(TAG, "trial failed but no WittSky image to roll back to");
    }
    hp10_nvs_commit(h);
    nvs_close(h);
}

void hp10_ota_trial_confirm(void)
{
    const esp_partition_t *run = esp_ota_get_running_partition();
    esp_ota_img_states_t st;
    nvs_handle_t h;

    if (run && esp_ota_get_state_partition(run, &st) == ESP_OK &&
        st == ESP_OTA_IMG_PENDING_VERIFY)
        esp_ota_mark_app_valid_cancel_rollback();
    if (!s_trial || !run || nvs_open("hp10", NVS_READWRITE, &h) != ESP_OK)
        return;
    hp10_nvs_set_u32(h, "ota_ok", run->address);
    hp10_nvs_set_u8(h, "ota_boots", 0);
    trial_note(h, "Running %s, confirmed healthy.", esp_app_get_description()->version);
    hp10_nvs_commit(h);
    nvs_close(h);
    s_trial = false;
    s_trial_boots = 0;
    ESP_LOGI(TAG, "%s confirmed in %s", esp_app_get_description()->version, run->label);
}

void hp10_ota_trial_add_json(cJSON *o)
{
    if (!o)
        return;
    cJSON_AddNumberToObject(o, "ota_trial", s_trial ? 1 : 0);
    cJSON_AddNumberToObject(o, "ota_trial_boots", s_trial_boots);
    cJSON_AddNumberToObject(o, "ota_trial_max", OTA_TRIAL_MAX);
    cJSON_AddStringToObject(o, "ota_note", s_trial_note);
    cJSON_AddStringToObject(o, "ota_rollback",
                            s_blrb == 2 ? "app+bootloader" : s_blrb == 1 ? "app" : "");
}

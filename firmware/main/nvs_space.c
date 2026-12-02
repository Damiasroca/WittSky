/* NVS space: boot-time pruning of foreign namespaces, write error counting,
 * and the "nvs" block in /get_health. See nvs_space.h. */

#include "nvs_space.h"

#include "cJSON.h"
#include "esp_log.h"
#include "freertos/FreeRTOS.h"
#include "nvs_flash.h"

#include <stdio.h>
#include <string.h>

static const char *TAG = "nvs";

/* Prune when fewer than one page (126 entries) is left for new values. */
#define PRUNE_BELOW 126
#define NS_MAX      10

/* "hp10" holds every WittSky setting. "phy" is the RF calibration, which
 * the IDF rewrites at once if it is missing, so there is no gain in it. */
static const char *const s_keep[] = { "hp10", "phy" };

typedef struct {
    char   name[NVS_NS_NAME_MAX_SIZE];
    size_t entries;
    bool   erased;
} ns_info_t;

static ns_info_t   s_ns[NS_MAX];
static int         s_ns_n;
static nvs_stats_t s_boot;      /* before pruning */
static bool        s_boot_ok;
static bool        s_pruned;
static size_t      s_after_avail;

static portMUX_TYPE s_mux = portMUX_INITIALIZER_UNLOCKED;
static uint32_t     s_err_n;
static char         s_err_last[48];

static bool keep(const char *ns)
{
    for (size_t i = 0; i < sizeof s_keep / sizeof s_keep[0]; i++)
        if (strcmp(ns, s_keep[i]) == 0)
            return true;
    return false;
}

static void scan_namespaces(void)
{
    nvs_iterator_t it = NULL;
    esp_err_t e = nvs_entry_find(NVS_DEFAULT_PART_NAME, NULL, NVS_TYPE_ANY, &it);

    s_ns_n = 0;
    while (e == ESP_OK) {
        nvs_entry_info_t info;
        nvs_entry_info(it, &info);
        int i;
        for (i = 0; i < s_ns_n; i++)
            if (strcmp(s_ns[i].name, info.namespace_name) == 0)
                break;
        if (i == s_ns_n && s_ns_n < NS_MAX) {
            strlcpy(s_ns[i].name, info.namespace_name, sizeof s_ns[i].name);
            s_ns_n++;
        }
        e = nvs_entry_next(&it);
    }
    nvs_release_iterator(it);

    for (int i = 0; i < s_ns_n; i++) {
        nvs_handle_t h;
        s_ns[i].entries = 0;
        if (nvs_open(s_ns[i].name, NVS_READONLY, &h) == ESP_OK) {
            nvs_get_used_entry_count(h, &s_ns[i].entries);
            nvs_close(h);
        }
    }
}

void hp10_nvs_prune(void)
{
    s_boot_ok = nvs_get_stats(NULL, &s_boot) == ESP_OK;
    if (!s_boot_ok) {
        ESP_LOGE(TAG, "stats unavailable");
        return;
    }
    scan_namespaces();
    ESP_LOGI(TAG, "used %u, available %u of %u entries, %u namespaces",
             (unsigned)s_boot.used_entries, (unsigned)s_boot.available_entries,
             (unsigned)s_boot.total_entries, (unsigned)s_boot.namespace_count);
    for (int i = 0; i < s_ns_n; i++)
        ESP_LOGI(TAG, "  %-15s %u entries", s_ns[i].name, (unsigned)s_ns[i].entries);

    if (s_boot.available_entries >= PRUNE_BELOW)
        return;

    ESP_LOGW(TAG, "only %u entries free, erasing namespaces WittSky does not use",
             (unsigned)s_boot.available_entries);
    for (int i = 0; i < s_ns_n; i++) {
        nvs_handle_t h;
        if (keep(s_ns[i].name))
            continue;
        if (nvs_open(s_ns[i].name, NVS_READWRITE, &h) != ESP_OK)
            continue;
        if (nvs_erase_all(h) == ESP_OK && nvs_commit(h) == ESP_OK) {
            s_ns[i].erased = true;
            s_pruned = true;
            ESP_LOGW(TAG, "erased namespace %s (%u entries)", s_ns[i].name,
                     (unsigned)s_ns[i].entries);
        }
        nvs_close(h);
    }
    nvs_stats_t after;
    if (nvs_get_stats(NULL, &after) == ESP_OK) {
        s_after_avail = after.available_entries;
        ESP_LOGW(TAG, "now %u entries available", (unsigned)s_after_avail);
    }
}

esp_err_t hp10_nvs_check(esp_err_t e, const char *key)
{
    if (e == ESP_OK)
        return e;
    char msg[sizeof s_err_last];
    snprintf(msg, sizeof msg, "%s: %s", key ? key : "?", esp_err_to_name(e));
    portENTER_CRITICAL(&s_mux);
    s_err_n++;
    memcpy(s_err_last, msg, sizeof s_err_last);
    portEXIT_CRITICAL(&s_mux);
    ESP_LOGE(TAG, "write failed, %s", msg);
    return e;
}

void hp10_nvs_add_json(cJSON *o)
{
    cJSON *n = cJSON_AddObjectToObject(o, "nvs");
    if (!n)
        return;

    nvs_stats_t st;
    if (nvs_get_stats(NULL, &st) == ESP_OK) {
        cJSON_AddNumberToObject(n, "used", st.used_entries);
        cJSON_AddNumberToObject(n, "available", st.available_entries);
        cJSON_AddNumberToObject(n, "total", st.total_entries);
        cJSON_AddNumberToObject(n, "namespaces", st.namespace_count);
    }
    if (s_boot_ok) {
        cJSON_AddNumberToObject(n, "boot_used", s_boot.used_entries);
        cJSON_AddNumberToObject(n, "boot_available", s_boot.available_entries);
    }
    cJSON *arr = cJSON_AddArrayToObject(n, "boot_ns");
    for (int i = 0; arr && i < s_ns_n; i++) {
        cJSON *e = cJSON_CreateObject();
        if (!e)
            break;
        cJSON_AddStringToObject(e, "name", s_ns[i].name);
        cJSON_AddNumberToObject(e, "entries", s_ns[i].entries);
        cJSON_AddBoolToObject(e, "erased", s_ns[i].erased);
        cJSON_AddItemToArray(arr, e);
    }
    cJSON_AddBoolToObject(n, "pruned", s_pruned);
    if (s_pruned)
        cJSON_AddNumberToObject(n, "pruned_available", s_after_avail);

    uint32_t err_n;
    char last[sizeof s_err_last];
    portENTER_CRITICAL(&s_mux);
    err_n = s_err_n;
    memcpy(last, s_err_last, sizeof last);
    portEXIT_CRITICAL(&s_mux);
    cJSON_AddNumberToObject(n, "write_errors", err_n);
    cJSON_AddStringToObject(n, "last_error", last);
}

#pragma once

/* NVS space checks and checked writes.
 *
 * The NVS partition is only 16 KB (4 pages, one kept free for garbage
 * collection). A camera converted from stock Ecowitt firmware can arrive
 * with that space taken by the old firmware's namespaces, and then every
 * nvs_set_* fails and settings quietly revert at the next reboot.
 */

#include <stdint.h>

#include "esp_err.h"
#include "nvs.h"

struct cJSON;

/* Call right after nvs_flash_init(). When space is low it erases every
 * namespace WittSky does not use and logs what it removed. */
void hp10_nvs_prune(void);

/* Adds an "nvs" object with live usage, the boot snapshot and the count
 * of failed writes. */
void hp10_nvs_add_json(struct cJSON *o);

/* Logs and counts a failed write. Returns e unchanged. */
esp_err_t hp10_nvs_check(esp_err_t e, const char *key);

static inline esp_err_t hp10_nvs_set_u8(nvs_handle_t h, const char *k, uint8_t v)
{
    return hp10_nvs_check(nvs_set_u8(h, k, v), k);
}

static inline esp_err_t hp10_nvs_set_i8(nvs_handle_t h, const char *k, int8_t v)
{
    return hp10_nvs_check(nvs_set_i8(h, k, v), k);
}

static inline esp_err_t hp10_nvs_set_u16(nvs_handle_t h, const char *k, uint16_t v)
{
    return hp10_nvs_check(nvs_set_u16(h, k, v), k);
}

static inline esp_err_t hp10_nvs_set_i16(nvs_handle_t h, const char *k, int16_t v)
{
    return hp10_nvs_check(nvs_set_i16(h, k, v), k);
}

static inline esp_err_t hp10_nvs_set_u32(nvs_handle_t h, const char *k, uint32_t v)
{
    return hp10_nvs_check(nvs_set_u32(h, k, v), k);
}

static inline esp_err_t hp10_nvs_set_i32(nvs_handle_t h, const char *k, int32_t v)
{
    return hp10_nvs_check(nvs_set_i32(h, k, v), k);
}

static inline esp_err_t hp10_nvs_set_str(nvs_handle_t h, const char *k, const char *v)
{
    return hp10_nvs_check(nvs_set_str(h, k, v), k);
}

static inline esp_err_t hp10_nvs_set_blob(nvs_handle_t h, const char *k,
                                          const void *v, size_t n)
{
    return hp10_nvs_check(nvs_set_blob(h, k, v, n), k);
}

static inline esp_err_t hp10_nvs_commit(nvs_handle_t h)
{
    return hp10_nvs_check(nvs_commit(h), "(commit)");
}

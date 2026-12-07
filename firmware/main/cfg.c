#include "esp_log.h"
#include "nvs.h"

#include <string.h>

#include "cam_cfg.h"
#include "cam_exp.h"
#include "hp10_bringup.h"
#include "nvs_space.h"
#include "overlay_cfg.h"
#include "sky_cfg.h"
#include "upload_priv.h"

static const char *TAG = "upload";

bool    g_upload_en;
bool    g_ecowitt_en;
char    g_upload_url[HP10_UPLOAD_URL_MAX];
uint8_t g_ost_interval = 1;
bool     g_ftp_en;
char     g_ftp_host[HP10_FTP_HOST_MAX];
uint16_t g_ftp_port = 21;
char     g_ftp_user[HP10_FTP_USER_MAX];
char     g_ftp_pass[HP10_FTP_PASS_MAX];
char     g_ftp_path[HP10_FTP_PATH_MAX];
bool     g_ftp_tmp = true;
void hp10_url_redact(char *dst, size_t n, const char *url)
{
    const char *p = url ? url : "";
    const char *host = strstr(p, "://");
    const char *at = NULL;
    size_t o = 0;

    if (!dst || !n)
        return;
    host = host ? host + 3 : p;
    for (const char *q = host; *q && *q != '/' && *q != '?' && *q != '#'; q++) {
        if (*q == '@')
            at = q;
    }
    for (const char *q = p; q < host && o + 1 < n; q++)
        dst[o++] = *q;
    p = at ? at + 1 : host;
    for (; *p && *p != '?' && *p != '#' && o + 1 < n; p++)
        dst[o++] = *p;
    if ((*p == '?' || *p == '#') && o + 4 < n) {
        memcpy(dst + o, "?...", 4);
        o += 4;
    }
    dst[o] = 0;
}

char    g_ota_url[HP10_UPLOAD_URL_MAX] = HP10_OTA_CHECK_URL;
bool    g_ota_auto;
_Static_assert(sizeof(HP10_OTA_CHECK_URL) <= HP10_UPLOAD_URL_MAX, "OTA check URL longer than 127 characters");

bool hp10_upload_url_ok(const char *url)
{
    if (!url || !url[0])
        return false;
    if (strlen(url) >= HP10_UPLOAD_URL_MAX)
        return false;
    if (strncmp(url, "http://", 7) && strncmp(url, "https://", 8))
        return false;
    char lower[HP10_UPLOAD_URL_MAX];
    strlcpy(lower, url, sizeof lower);
    for (char *p = lower; *p; p++) {
        if (*p >= 'A' && *p <= 'Z')
            *p = (char)(*p - 'A' + 'a');
    }
    if (strstr(lower, "ecowitt.net"))
        return false;
    return true;
}

/* Hostname or IPv4 address. */
bool hp10_ftp_host_ok(const char *s)
{
    if (!s || !s[0] || strlen(s) >= HP10_FTP_HOST_MAX)
        return false;
    for (const char *p = s; *p; p++) {
        char c = *p;
        if (!((c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') ||
              (c >= '0' && c <= '9') || c == '.' || c == '-' || c == '_'))
            return false;
    }
    return s[0] != '.' && s[0] != '-';
}

/* Anything that goes into an FTP command line. CR or LF would let a value
 * smuggle in a second command. */
bool hp10_ftp_text_ok(const char *s, size_t max)
{
    if (!s || strlen(s) >= max)
        return false;
    for (const unsigned char *p = (const unsigned char *)s; *p; p++) {
        if (*p < 0x20 || *p == 0x7f)
            return false;
    }
    return true;
}

/* A file path: optional directories, then a name. */
bool hp10_ftp_path_ok(const char *s)
{
    if (!s || !s[0] || !hp10_ftp_text_ok(s, HP10_FTP_PATH_MAX))
        return false;
    const char *name = strrchr(s, '/');
    name = name ? name + 1 : s;
    return name[0] && strcmp(name, ".") && strcmp(name, "..");
}

bool hp10_ftp_cfg_ok(void)
{
    return hp10_ftp_host_ok(g_ftp_host) && g_ftp_port &&
           hp10_ftp_path_ok(g_ftp_path);
}

uint32_t hp10_ost_minutes(uint8_t ost)
{
    return ost == HP10_OST_1MIN ? 1 : (uint32_t)ost * 5;
}

static void exclusive_fixup(void)
{
    if (g_ecowitt_en && g_upload_en)
        g_upload_en = false;
    if (g_ftp_en && (g_ecowitt_en || g_upload_en))
        g_ftp_en = false;
    if (g_ost_interval > HP10_OST_1MIN)
        g_ost_interval = 1;
    if (g_ecowitt_en && g_ost_interval == HP10_OST_1MIN)
        g_ost_interval = 1;
}

void hp10_cfg_load(void)
{
    hp10_cam_exp_init();
    nvs_handle_t h;
    if (nvs_open("hp10", NVS_READONLY, &h) != ESP_OK)
        return;
    uint8_t en = 0, eco = 0, ost = 1;
    nvs_get_u8(h, "up_en", &en);
    nvs_get_u8(h, "eco_en", &eco);
    nvs_get_u8(h, "ost", &ost);
    size_t n = sizeof g_upload_url;
    nvs_get_str(h, "up_url", g_upload_url, &n);
    n = sizeof g_szStaSsid;
    nvs_get_str(h, "ssid", g_szStaSsid, &n);
    n = sizeof g_szStaPwd;
    nvs_get_str(h, "pwd", g_szStaPwd, &n);
    n = sizeof g_ota_url;
    if (nvs_get_str(h, "ota_url", g_ota_url, &n) != ESP_OK)
        strlcpy(g_ota_url, HP10_OTA_CHECK_URL, sizeof g_ota_url);
    uint8_t ota_auto = 0;
    nvs_get_u8(h, "ota_auto", &ota_auto);
    g_ota_auto = ota_auto != 0;
    uint8_t wsen = 0, wslvl = 3;
    nvs_get_u8(h, "wsl_en", &wsen);
    nvs_get_u8(h, "wsl_lvl", &wslvl);
    n = sizeof g_ws_log_url;
    nvs_get_str(h, "wsl_url", g_ws_log_url, &n);
    n = sizeof g_szApPwd;
    nvs_get_str(h, "appwd", g_szApPwd, &n);
    n = sizeof g_mdns_host;
    nvs_get_str(h, "mdns_host", g_mdns_host, &n);
    uint8_t ap_auto = 0, ap_on = 1, wd_en = 1, cam_n = 3, up_n = 3, cap_n = 3;
    uint16_t cap_m = 60;
    nvs_get_u8(h, "ap_auto", &ap_auto);
    nvs_get_u8(h, "ap_on", &ap_on);
    nvs_get_u8(h, "wd_en", &wd_en);
    nvs_get_u8(h, "wd_cam_n", &cam_n);
    nvs_get_u8(h, "wd_up_n", &up_n);
    nvs_get_u8(h, "wd_cap_n", &cap_n);
    nvs_get_u16(h, "wd_cap_m", &cap_m);
    uint8_t ftp_en = 0, ftp_tmp = 1;
    uint16_t ftp_port = 21;
    nvs_get_u8(h, "ftp_en", &ftp_en);
    nvs_get_u8(h, "ftp_tmp", &ftp_tmp);
    nvs_get_u16(h, "ftp_port", &ftp_port);
    n = sizeof g_ftp_host;
    nvs_get_str(h, "ftp_host", g_ftp_host, &n);
    n = sizeof g_ftp_user;
    nvs_get_str(h, "ftp_user", g_ftp_user, &n);
    n = sizeof g_ftp_pass;
    nvs_get_str(h, "ftp_pass", g_ftp_pass, &n);
    n = sizeof g_ftp_path;
    nvs_get_str(h, "ftp_path", g_ftp_path, &n);
    hp10_sky_cfg_load(h);
    hp10_cam_cfg_load(h);
    hp10_cam_exp_load(h);
    hp10_overlay_cfg_load(h);
    nvs_close(h);
    g_ap_auto = ap_auto != 0;
    g_ap_on = ap_on != 0;
    g_wd_en = wd_en != 0;
    g_wd_cam_n = cam_n ? cam_n : 3;
    g_wd_up_n = up_n ? up_n : 3;
    g_wd_cap_n = cap_n ? cap_n : 3;
    g_wd_cap_m = cap_m ? cap_m : 60;
    if (!hp10_mdns_host_ok(g_mdns_host))
        strlcpy(g_mdns_host, "camera", sizeof g_mdns_host);
    if (!hp10_ap_pwd_ok(g_szApPwd))
        g_szApPwd[0] = 0;
    g_ws_log_en = wsen != 0;
    g_ws_log_level = wslvl;
    if (g_ws_log_level < 1)
        g_ws_log_level = 1;
    if (g_ws_log_level > CONFIG_LOG_MAXIMUM_LEVEL)
        g_ws_log_level = CONFIG_LOG_MAXIMUM_LEVEL;
    if (!hp10_ws_log_url_ok(g_ws_log_url)) {
        g_ws_log_url[0] = 0;
        g_ws_log_en = false;
    }
    g_upload_en = en != 0;
    g_ecowitt_en = eco != 0;
    g_ost_interval = ost;
    g_ftp_en = ftp_en != 0;
    g_ftp_tmp = ftp_tmp != 0;
    g_ftp_port = ftp_port ? ftp_port : 21;
    if (g_ftp_host[0] && !hp10_ftp_host_ok(g_ftp_host))
        g_ftp_host[0] = 0;
    if (!hp10_ftp_text_ok(g_ftp_user, sizeof g_ftp_user))
        g_ftp_user[0] = 0;
    if (!hp10_ftp_text_ok(g_ftp_pass, sizeof g_ftp_pass))
        g_ftp_pass[0] = 0;
    if (g_ftp_path[0] && !hp10_ftp_path_ok(g_ftp_path))
        g_ftp_path[0] = 0;
    if (!hp10_ftp_cfg_ok())
        g_ftp_en = false;
    if (!hp10_upload_url_ok(g_upload_url)) {
        g_upload_url[0] = 0;
        g_upload_en = false;
    }
    exclusive_fixup();
    if (g_ota_url[0] && !hp10_ota_url_ok(g_ota_url))
        g_ota_url[0] = 0;
    log_cfg("nvs load");
}

void hp10_cfg_save(void)
{
    exclusive_fixup();
    nvs_handle_t h;
    if (nvs_open("hp10", NVS_READWRITE, &h) != ESP_OK) {
        ESP_LOGE(TAG, "nvs save open failed");
        return;
    }
    hp10_nvs_set_u8(h, "up_en", g_upload_en ? 1 : 0);
    hp10_nvs_set_u8(h, "eco_en", g_ecowitt_en ? 1 : 0);
    hp10_nvs_set_u8(h, "ost", g_ost_interval);
    hp10_nvs_set_str(h, "up_url", g_upload_url);
    hp10_nvs_set_u8(h, "ftp_en", g_ftp_en ? 1 : 0);
    hp10_nvs_set_u8(h, "ftp_tmp", g_ftp_tmp ? 1 : 0);
    hp10_nvs_set_u16(h, "ftp_port", g_ftp_port);
    hp10_nvs_set_str(h, "ftp_host", g_ftp_host);
    hp10_nvs_set_str(h, "ftp_user", g_ftp_user);
    hp10_nvs_set_str(h, "ftp_pass", g_ftp_pass);
    hp10_nvs_set_str(h, "ftp_path", g_ftp_path);
    hp10_nvs_set_str(h, "ssid", g_szStaSsid);
    hp10_nvs_set_str(h, "pwd", g_szStaPwd);
    hp10_nvs_set_str(h, "ota_url", g_ota_url);
    hp10_nvs_set_u8(h, "ota_auto", g_ota_auto ? 1 : 0);
    hp10_nvs_set_u8(h, "wsl_en", g_ws_log_en ? 1 : 0);
    hp10_nvs_set_u8(h, "wsl_lvl", g_ws_log_level);
    hp10_nvs_set_str(h, "wsl_url", g_ws_log_url);
    hp10_nvs_set_str(h, "appwd", g_szApPwd);
    hp10_nvs_set_str(h, "mdns_host", g_mdns_host);
    hp10_nvs_set_u8(h, "ap_auto", g_ap_auto ? 1 : 0);
    hp10_nvs_set_u8(h, "ap_on", g_ap_on ? 1 : 0);
    hp10_nvs_set_u8(h, "wd_en", g_wd_en ? 1 : 0);
    hp10_nvs_set_u8(h, "wd_cam_n", g_wd_cam_n);
    hp10_nvs_set_u8(h, "wd_up_n", g_wd_up_n);
    hp10_nvs_set_u8(h, "wd_cap_n", g_wd_cap_n);
    hp10_nvs_set_u16(h, "wd_cap_m", g_wd_cap_m);
    hp10_sky_cfg_save(h);
    hp10_cam_cfg_save(h);
    hp10_cam_exp_save(h);
    hp10_overlay_cfg_save(h);
    hp10_nvs_commit(h);
    nvs_close(h);
    log_cfg("nvs save");
}

/* Plain FTP upload: passive mode, binary, optional temporary name then rename.
 * No TLS. The password crosses the network in clear text. */

#include "esp_log.h"
#include "esp_timer.h"
#include "lwip/netdb.h"
#include "lwip/sockets.h"

#include "freertos/FreeRTOS.h"
#include "freertos/task.h"

#include <ctype.h>
#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#include "hp10_bringup.h"
#include "overlay.h"
#include "upload_priv.h"

static const char *TAG = "upload";

#define FTP_CONNECT_MS 10000
#define FTP_IO_S       15
#define FTP_PART_EXT   ".part"
#define FTP_NAME_MAX   (HP10_FTP_PATH_MAX + 32)

typedef struct {
    int                fd;
    struct sockaddr_in peer;
    char               rx[512];
    int                rx_n;
    char               line[200];
} ftp_t;

/* A reply the server sent that says no. Not a network fault. */
#define FTP_REFUSED (-2)

static int tcp_connect(const struct sockaddr_in *sa)
{
    int fd = socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
    if (fd < 0)
        return -1;
    int fl = fcntl(fd, F_GETFL, 0);
    fcntl(fd, F_SETFL, fl | O_NONBLOCK);
    int r = connect(fd, (const struct sockaddr *)sa, sizeof *sa);
    if (r < 0 && errno != EINPROGRESS)
        goto fail;
    if (r < 0) {
        fd_set wf;
        FD_ZERO(&wf);
        FD_SET(fd, &wf);
        struct timeval tv = {
            .tv_sec = FTP_CONNECT_MS / 1000,
            .tv_usec = (FTP_CONNECT_MS % 1000) * 1000,
        };
        r = select(fd + 1, NULL, &wf, NULL, &tv);
        if (r <= 0) {
            if (r == 0)
                errno = ETIMEDOUT;
            goto fail;
        }
        int err = 0;
        socklen_t len = sizeof err;
        if (getsockopt(fd, SOL_SOCKET, SO_ERROR, &err, &len) < 0)
            goto fail;
        if (err) {
            errno = err;
            goto fail;
        }
    }
    fcntl(fd, F_SETFL, fl);
    struct timeval to = { .tv_sec = FTP_IO_S };
    setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &to, sizeof to);
    setsockopt(fd, SOL_SOCKET, SO_SNDTIMEO, &to, sizeof to);
    return fd;
fail: {
    int e = errno;
    close(fd);
    errno = e;
    return -1;
}
}

static int send_all(int fd, const void *p, size_t n)
{
    const uint8_t *b = p;
    while (n) {
        size_t chunk = n > 4096 ? 4096 : n;
        int w = send(fd, b, chunk, 0);
        if (w < 0 && errno == EINTR)
            continue;
        if (w <= 0)
            return -1;
        b += w;
        n -= (size_t)w;
    }
    return 0;
}

/* One reply line into s->line, CRLF stripped and control characters blanked
 * so a hostile server cannot forge log lines. Long lines are truncated. */
static int read_line(ftp_t *s)
{
    size_t o = 0;
    for (;;) {
        for (int i = 0; i < s->rx_n; i++) {
            char c = s->rx[i];
            if (c == '\n') {
                memmove(s->rx, s->rx + i + 1, (size_t)(s->rx_n - i - 1));
                s->rx_n -= i + 1;
                while (o && s->line[o - 1] == ' ')
                    o--;
                s->line[o] = 0;
                return 0;
            }
            if (o + 1 < sizeof s->line)
                s->line[o++] = ((unsigned char)c < 0x20) ? ' ' : c;
        }
        s->rx_n = 0;
        int n = recv(s->fd, s->rx, sizeof s->rx, 0);
        if (n <= 0)
            return -1;
        s->rx_n = n;
    }
}

/* The 3-digit code of the reply, or -1 on a network or protocol error.
 * A multi-line reply ("123-" ... "123 ") returns once its last line is in. */
static int read_reply(ftp_t *s)
{
    for (;;) {
        if (read_line(s))
            return -1;
        const char *l = s->line;
        if (!isdigit((unsigned char)l[0]) || !isdigit((unsigned char)l[1]) ||
            !isdigit((unsigned char)l[2]))
            return -1;
        int code = (l[0] - '0') * 100 + (l[1] - '0') * 10 + (l[2] - '0');
        if (l[3] == '-') {
            char end[4] = { l[0], l[1], l[2], ' ' };
            do {
                if (read_line(s))
                    return -1;
            } while (strncmp(s->line, end, 4) != 0 &&
                     !(strncmp(s->line, end, 3) == 0 && s->line[3] == 0));
        }
        ESP_LOGI(TAG, "ftp < %s", s->line);
        /* 120: service ready in a moment. Wait for the real greeting. */
        if (code != 120)
            return code;
    }
}

static int cmd(ftp_t *s, const char *verb, const char *arg)
{
    char out[FTP_NAME_MAX + 16];
    int n = arg ? snprintf(out, sizeof out, "%s %s\r\n", verb, arg)
                : snprintf(out, sizeof out, "%s\r\n", verb);
    if (n <= 0 || n >= (int)sizeof out)
        return -1;
    if (strcmp(verb, "PASS") == 0)
        ESP_LOGI(TAG, "ftp > PASS ***");
    else
        ESP_LOGI(TAG, "ftp > %s%s%s", verb, arg ? " " : "", arg ? arg : "");
    if (send_all(s->fd, out, (size_t)n))
        return -1;
    return read_reply(s);
}

static bool ok2(int code)
{
    return code >= 200 && code < 300;
}

/* Opens the passive data connection. EPSV first, PASV if the server does
 * not know it. The address in a PASV reply is ignored: servers behind NAT
 * often report a private one, so the data connection always goes to the
 * host the control connection reached. */
static int open_data(ftp_t *s)
{
    unsigned port = 0;
    int code = cmd(s, "EPSV", NULL);
    if (code < 0)
        return -1;
    if (code == 229) {
        const char *p = strchr(s->line, '(');
        if (p && p[1] && p[2] == p[1] && p[3] == p[1])
            port = (unsigned)strtoul(p + 4, NULL, 10);
    }
    if (!port || port > 65535) {
        port = 0;
        code = cmd(s, "PASV", NULL);
        if (code < 0)
            return -1;
        if (code != 227)
            return FTP_REFUSED;
        const char *p = s->line + 3;
        while (*p && !isdigit((unsigned char)*p))
            p++;
        unsigned h[4], p1, p2;
        if (sscanf(p, "%u,%u,%u,%u,%u,%u", &h[0], &h[1], &h[2], &h[3], &p1, &p2) != 6 ||
            p1 > 255 || p2 > 255)
            return FTP_REFUSED;
        port = p1 * 256 + p2;
    }
    if (!port)
        return FTP_REFUSED;
    struct sockaddr_in sa = s->peer;
    sa.sin_port = htons((uint16_t)port);
    int fd = tcp_connect(&sa);
    if (fd < 0)
        ESP_LOGW(TAG, "ftp data connect port %u failed errno=%d", port, errno);
    return fd;
}

/* Changes to the directory part of path, creating what is missing, and
 * leaves *file pointing at the name. path is modified. */
static int enter_dir(ftp_t *s, char *path, const char **file)
{
    char *slash = strrchr(path, '/');
    if (!slash) {
        *file = path;
        return 0;
    }
    *file = slash + 1;
    if (slash == path) {
        int code = cmd(s, "CWD", "/");
        if (code < 0)
            return -1;
        return ok2(code) ? 0 : FTP_REFUSED;
    }
    *slash = 0;
    int code = cmd(s, "CWD", path);
    if (code < 0)
        return -1;
    if (ok2(code))
        return 0;

    /* Walk it one level at a time. A failed CWD leaves the directory as it was. */
    char *p = path;
    if (*p == '/') {
        code = cmd(s, "CWD", "/");
        if (code < 0)
            return -1;
        if (!ok2(code))
            return FTP_REFUSED;
        p++;
    }
    while (p && *p) {
        char *next = strchr(p, '/');
        if (next)
            *next = 0;
        if (*p) {
            code = cmd(s, "CWD", p);
            if (code < 0)
                return -1;
            if (!ok2(code)) {
                if (cmd(s, "MKD", p) < 0)
                    return -1;
                code = cmd(s, "CWD", p);
                if (code < 0)
                    return -1;
                if (!ok2(code))
                    return FTP_REFUSED;
            }
        }
        p = next ? next + 1 : NULL;
    }
    return 0;
}

static int store(ftp_t *s, const char *name, const uint8_t *data, size_t n)
{
    int dfd = open_data(s);
    if (dfd < 0)
        return dfd;
    int code = cmd(s, "STOR", name);
    if (code < 0 || code < 100 || code >= 200) {
        close(dfd);
        return code < 0 ? -1 : FTP_REFUSED;
    }
    int64_t t0 = esp_timer_get_time();
    int sent = send_all(dfd, data, n);
    int eno = errno;
    shutdown(dfd, SHUT_WR);
    close(dfd);
    if (sent) {
        ESP_LOGW(TAG, "ftp data send failed errno=%d", eno);
        return -1;
    }
    ESP_LOGI(TAG, "ftp sent %u bytes in %u ms", (unsigned)n,
             (unsigned)((esp_timer_get_time() - t0) / 1000));
    code = read_reply(s);
    if (code < 0)
        return -1;
    return ok2(code) ? 0 : FTP_REFUSED;
}

/* Renames tmp over name. Some servers refuse to rename onto an existing
 * file, so on a refusal the old file is deleted and the rename tried again. */
static int replace(ftp_t *s, const char *tmp, const char *name)
{
    for (int attempt = 0; attempt < 2; attempt++) {
        if (attempt && cmd(s, "DELE", name) < 0)
            return -1;
        int code = cmd(s, "RNFR", tmp);
        if (code < 0)
            return -1;
        if (code != 350)
            return FTP_REFUSED;
        code = cmd(s, "RNTO", name);
        if (code < 0)
            return -1;
        if (ok2(code))
            return 0;
    }
    return FTP_REFUSED;
}

/* Expands strftime tokens in the configured path. */
static esp_err_t remote_path(char *out, size_t n, char *msg, size_t msg_n)
{
    if (!strchr(g_ftp_path, '%')) {
        strlcpy(out, g_ftp_path, n);
        return ESP_OK;
    }
    time_t now = time(NULL);
    if (now < 1600000000) {
        snprintf(msg, msg_n, "ftp clock not set yet");
        return ESP_ERR_INVALID_STATE;
    }
    struct tm tm;
    localtime_r(&now, &tm);
    size_t k = strftime(out, n, g_ftp_path, &tm);
    if (!k || !hp10_ftp_path_ok(out)) {
        snprintf(msg, msg_n, "ftp file path is invalid");
        return ESP_ERR_INVALID_ARG;
    }
    return ESP_OK;
}

/* One attempt. ESP_FAIL for network trouble, ESP_ERR_INVALID_RESPONSE when
 * the server refused a step (msg says which and quotes its reply). */
static esp_err_t ftp_put(const char *path_in, const uint8_t *data, size_t n,
                         char *msg, size_t msg_n)
{
    char path[HP10_FTP_PATH_MAX];
    char tmp[FTP_NAME_MAX];
    const char *file = NULL;
    const char *step = "connect";
    int code = 0, r = 0;
    strlcpy(path, path_in, sizeof path);

    struct addrinfo hints = { .ai_family = AF_INET, .ai_socktype = SOCK_STREAM };
    struct addrinfo *res = NULL;
    if (getaddrinfo(g_ftp_host, NULL, &hints, &res) != 0 || !res) {
        snprintf(msg, msg_n, "ftp cannot resolve %.40s", g_ftp_host);
        return ESP_FAIL;
    }
    ftp_t *s = psram_malloc(sizeof *s);
    if (!s) {
        freeaddrinfo(res);
        snprintf(msg, msg_n, "ftp out of memory");
        return ESP_ERR_NO_MEM;
    }
    memset(s, 0, sizeof *s);
    memcpy(&s->peer, res->ai_addr, sizeof s->peer);
    freeaddrinfo(res);
    s->peer.sin_port = htons(g_ftp_port);
    char ip[16];
    inet_ntoa_r(s->peer.sin_addr, ip, sizeof ip);
    ESP_LOGI(TAG, "ftp connect %s:%u", ip, (unsigned)g_ftp_port);

    s->fd = tcp_connect(&s->peer);
    if (s->fd < 0) {
        snprintf(msg, msg_n, "ftp connect to %s:%u failed errno=%d",
                 ip, (unsigned)g_ftp_port, errno);
        free(s);
        return ESP_FAIL;
    }

    step = "greeting";
    code = read_reply(s);
    if (code != 220) {
        r = code < 0 ? -1 : FTP_REFUSED;
        goto out;
    }

    step = "login";
    code = cmd(s, "USER", g_ftp_user[0] ? g_ftp_user : "anonymous");
    if (code == 331)
        code = cmd(s, "PASS", g_ftp_pass[0] ? g_ftp_pass : "wittsky@");
    if (!ok2(code)) {
        r = code < 0 ? -1 : FTP_REFUSED;
        goto out;
    }

    step = "TYPE I";
    code = cmd(s, "TYPE", "I");
    if (!ok2(code)) {
        r = code < 0 ? -1 : FTP_REFUSED;
        goto out;
    }

    step = "directory";
    r = enter_dir(s, path, &file);
    if (r)
        goto out;

    step = "upload";
    if (g_ftp_tmp)
        snprintf(tmp, sizeof tmp, "%s" FTP_PART_EXT, file);
    else
        strlcpy(tmp, file, sizeof tmp);
    r = store(s, tmp, data, n);
    if (r)
        goto out;

    if (g_ftp_tmp) {
        step = "rename";
        r = replace(s, tmp, file);
        if (r == FTP_REFUSED) {
            /* Keep the refusal for the message, not the cleanup's reply. */
            char why[sizeof s->line];
            strlcpy(why, s->line, sizeof why);
            cmd(s, "DELE", tmp);
            strlcpy(s->line, why, sizeof s->line);
        }
        if (r)
            goto out;
    }

    cmd(s, "QUIT", NULL);

out:
    close(s->fd);
    esp_err_t err;
    if (r == 0) {
        err = ESP_OK;
        snprintf(msg, msg_n, "ftp ok");
    } else if (r == FTP_REFUSED) {
        err = ESP_ERR_INVALID_RESPONSE;
        snprintf(msg, msg_n, "ftp %s refused: %.60s", step, s->line);
    } else {
        err = ESP_FAIL;
        snprintf(msg, msg_n, "ftp %s failed (network)", step);
    }
    free(s);
    return err;
}

esp_err_t upload_ftp(void)
{
    ESP_LOGI(TAG, "ftp start host=%s port=%u", g_ftp_host, (unsigned)g_ftp_port);
    log_sta();
    if (!want_ftp()) {
        ESP_LOGW(TAG, "ftp abort: not selected");
        return ESP_ERR_INVALID_STATE;
    }
    if (!hp10_sta_has_ip()) {
        ESP_LOGW(TAG, "ftp abort: no STA IP");
        return ESP_ERR_INVALID_STATE;
    }
    char msg[96];
    char path[HP10_FTP_PATH_MAX];
    esp_err_t err = remote_path(path, sizeof path, msg, sizeof msg);
    if (err != ESP_OK) {
        ESP_LOGW(TAG, "%s", msg);
        hp10_upload_result_set(false, msg);
        return err;
    }

    ov_sample_t wx;
    bool overlay = false;
    hp10_overlay_prepare(OV_DEST_CUSTOM, &wx, &overlay);
    camera_fb_t *fb = grab_frame();
    if (!fb) {
        hp10_upload_result_set(false, "camera grab failed");
        return ESP_FAIL;
    }
    sky_stats_on_frame(fb, NULL, 0);
    uint8_t *ov = NULL;
    size_t ov_n = 0;
    const uint8_t *jpg = fb->buf;
    size_t jpg_n = fb->len;
    if (overlay &&
        hp10_overlay_render(&wx, fb->buf, fb->len, &ov, &ov_n) == ESP_OK) {
        jpg = ov;
        jpg_n = ov_n;
    } else if ((ov = psram_malloc(fb->len)) != NULL) {
        memcpy(ov, fb->buf, fb->len);
        jpg = ov;
        jpg_n = fb->len;
    }
    /* Hand the camera back before a transfer that can take a while. */
    if (ov) {
        drop_frame(fb);
        fb = NULL;
    }

    ESP_LOGI(TAG, "ftp jpeg=%u file=%s tmp=%d", (unsigned)jpg_n, path, g_ftp_tmp ? 1 : 0);
    err = ESP_FAIL;
    for (int attempt = 0; attempt < 2; attempt++) {
        if (attempt) {
            if (!hp10_sta_has_ip())
                break;
            ESP_LOGW(TAG, "ftp retry");
            vTaskDelay(pdMS_TO_TICKS(2000));
        }
        err = ftp_put(path, jpg, jpg_n, msg, sizeof msg);
        ESP_LOGI(TAG, "%s", msg);
        if (err == ESP_OK || err == ESP_ERR_INVALID_RESPONSE)
            break;
    }
    free(ov);
    if (fb)
        drop_frame(fb);
    ESP_LOGI(TAG, "ftp done %s", esp_err_to_name(err));
    if (err == ESP_OK) {
        hp10_upload_result_set(true, "ftp ok");
        hp10_wd_note_upload_ok();
    } else if (!hp10_sta_has_ip()) {
        hp10_upload_result_set(false, "no STA IP");
    } else if (err == ESP_ERR_INVALID_RESPONSE) {
        /* The server answered, so the network stack is fine. */
        hp10_upload_result_set(false, msg);
        hp10_wd_note_upload_ok();
    } else {
        hp10_upload_result_set(false, msg);
        hp10_wd_note_upload_fail("upload");
    }
    return err;
}

/*
 * agent_debug.c — 生命周期、JSON/HTTP 小工具、status/selfcheck、1 Hz 采样任务
 */
#include "agent_internal.h"

#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "esp_app_desc.h"
#include "esp_heap_caps.h"
#include "esp_log.h"
#include "esp_ota_ops.h"
#include "esp_system.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"

static const char *TAG = "AGENT_DBG";

ag_ctx_t g_ag;

/* ======================= 通用 ======================= */

uint32_t ag_ms(void)
{
    return (uint32_t)(esp_timer_get_time() / 1000);
}

bool ag_lock(uint32_t timeout_ms)
{
    return g_ag.port.lock ? g_ag.port.lock(timeout_ms) : false;
}

void ag_unlock(void)
{
    if (g_ag.port.unlock) {
        g_ag.port.unlock();
    }
}

bool ag_take_busy(void)
{
    return !__atomic_exchange_n(&g_ag.busy, true, __ATOMIC_ACQ_REL);
}

void ag_release_busy(void)
{
    __atomic_store_n(&g_ag.busy, false, __ATOMIC_RELEASE);
}

/* ======================= JSON ======================= */

void jb_init(jb_t *j, char *buf, size_t cap)
{
    j->buf = buf;
    j->cap = cap;
    j->len = 0;
    j->ovf = false;
    if (cap) {
        buf[0] = 0;
    }
}

void jb_printf(jb_t *j, const char *fmt, ...)
{
    if (j->ovf || j->len + 1 >= j->cap) {
        j->ovf = true;
        return;
    }
    va_list ap;
    va_start(ap, fmt);
    int n = vsnprintf(j->buf + j->len, j->cap - j->len, fmt, ap);
    va_end(ap);
    if (n < 0) {
        j->ovf = true;
        return;
    }
    if ((size_t)n >= j->cap - j->len) {
        j->len = j->cap - 1;
        j->ovf = true;
        return;
    }
    j->len += (size_t)n;
}

void jb_raw(jb_t *j, const char *s)
{
    if (!s) {
        s = "";
    }
    jb_printf(j, "%s", s);
}

static void jb_escaped(jb_t *j, const char *s)
{
    if (!s) {
        s = "";
    }
    for (const unsigned char *p = (const unsigned char *)s; *p; p++) {
        switch (*p) {
        case '"':  jb_raw(j, "\\\""); break;
        case '\\': jb_raw(j, "\\\\"); break;
        case '\n': jb_raw(j, "\\n");  break;
        case '\r': jb_raw(j, "\\r");  break;
        case '\t': jb_raw(j, "\\t");  break;
        default:
            if (*p < 0x20) {
                jb_printf(j, "\\u%04x", (unsigned)*p);
            } else {
                jb_printf(j, "%c", *p);
            }
            break;
        }
    }
}

void jb_str(jb_t *j, const char *s)
{
    jb_raw(j, "\"");
    jb_escaped(j, s);
    jb_raw(j, "\"");
}

void jb_key(jb_t *j, const char *k)
{
    jb_str(j, k);
    jb_raw(j, ":");
}

/* ======================= HTTP 工具 ======================= */

static const char *status_text(int code)
{
    switch (code) {
    case 200: return "200 OK";
    case 202: return "202 Accepted";
    case 400: return "400 Bad Request";
    case 403: return "403 Forbidden";
    case 404: return "404 Not Found";
    case 405: return "405 Method Not Allowed";
    case 409: return "409 Conflict";
    case 413: return "413 Payload Too Large";
    case 500: return "500 Internal Server Error";
    case 501: return "501 Not Implemented";
    case 503: return "503 Service Unavailable";
    default:  return "500 Internal Server Error";
    }
}

esp_err_t ag_json_send(httpd_req_t *req, int status, const char *json)
{
    httpd_resp_set_status(req, status_text(status));
    httpd_resp_set_type(req, "application/json");
    httpd_resp_set_hdr(req, "Cache-Control", "no-store");
    return httpd_resp_send(req, json ? json : "{}", HTTPD_RESP_USE_STRLEN);
}

esp_err_t ag_err(httpd_req_t *req, int status, const char *fmt, ...)
{
    char msg[160];
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(msg, sizeof(msg), fmt, ap);
    va_end(ap);

    char body[256];
    jb_t j;
    jb_init(&j, body, sizeof(body));
    jb_raw(&j, "{\"ok\":false,\"err\":");
    jb_str(&j, msg);
    jb_raw(&j, "}");
    return ag_json_send(req, status, j.ovf ? "{\"ok\":false,\"err\":\"too long\"}" : body);
}

static void url_decode(char *s)
{
    char *w = s;
    for (char *r = s; *r; r++) {
        if (*r == '%' && r[1] && r[2]) {
            int hi = r[1] >= '0' && r[1] <= '9' ? r[1] - '0'
                   : (r[1] >= 'a' && r[1] <= 'f' ? r[1] - 'a' + 10
                   : (r[1] >= 'A' && r[1] <= 'F' ? r[1] - 'A' + 10 : -1));
            int lo = r[2] >= '0' && r[2] <= '9' ? r[2] - '0'
                   : (r[2] >= 'a' && r[2] <= 'f' ? r[2] - 'a' + 10
                   : (r[2] >= 'A' && r[2] <= 'F' ? r[2] - 'A' + 10 : -1));
            if (hi >= 0 && lo >= 0) {
                *w++ = (char)((hi << 4) | lo);
                r += 2;
                continue;
            }
        }
        if (*r == '+') {
            *w++ = ' ';
        } else {
            *w++ = *r;
        }
    }
    *w = 0;
}

bool ag_q_str(httpd_req_t *req, const char *key, char *out, size_t n)
{
    if (!out || n == 0) {
        return false;
    }
    out[0] = 0;
    char qry[1024];
    if (httpd_req_get_url_query_str(req, qry, sizeof(qry)) != ESP_OK) {
        return false;
    }
    if (httpd_query_key_value(qry, key, out, n) != ESP_OK) {
        return false;
    }
    url_decode(out);
    return true;
}

int ag_q_int(httpd_req_t *req, const char *key, int def)
{
    char tmp[24];
    if (!ag_q_str(req, key, tmp, sizeof(tmp)) || !tmp[0]) {
        return def;
    }
    return (int)strtol(tmp, NULL, 0);
}

bool ag_token_ok(httpd_req_t *req)
{
    if (g_ag.token[0] == 0) {
        return false;
    }
    char got[48] = {0};
    if (httpd_req_get_hdr_value_str(req, "X-AG-Token", got, sizeof(got)) != ESP_OK) {
        if (!ag_q_str(req, "t", got, sizeof(got))) {
            return false;
        }
    }
    return strcmp(got, g_ag.token) == 0;
}

bool ag_write_guard(httpd_req_t *req)
{
    if (ag_token_ok(req)) {
        return true;
    }
    ag_err(req, 403, "write requires X-AG-Token");
    return false;
}

/* ======================= 小工具 ======================= */

int ag_hex2bin(const char *hex, uint8_t *out, int out_max)
{
    if (!hex || !out) {
        return -1;
    }
    int n = (int)strlen(hex);
    if (n < 2 || (n & 1) || n / 2 > out_max) {
        return -1;
    }
    for (int i = 0; i < n / 2; i++) {
        int hi = hex[i * 2];
        int lo = hex[i * 2 + 1];
        hi = (hi >= '0' && hi <= '9') ? hi - '0'
           : (hi >= 'a' && hi <= 'f') ? hi - 'a' + 10
           : (hi >= 'A' && hi <= 'F') ? hi - 'A' + 10 : -1;
        lo = (lo >= '0' && lo <= '9') ? lo - '0'
           : (lo >= 'a' && lo <= 'f') ? lo - 'a' + 10
           : (lo >= 'A' && lo <= 'F') ? lo - 'A' + 10 : -1;
        if (hi < 0 || lo < 0) {
            return -1;
        }
        out[i] = (uint8_t)((hi << 4) | lo);
    }
    return n / 2;
}

void ag_bin2hex(const uint8_t *in, int n, char *out, int out_n)
{
    static const char hx[] = "0123456789abcdef";
    if (!in || !out || out_n <= 0) {
        return;
    }
    int k = 0;
    for (int i = 0; i < n && k + 2 < out_n; i++) {
        out[k++] = hx[in[i] >> 4];
        out[k++] = hx[in[i] & 0xF];
    }
    out[k] = 0;
}

const char *ag_reset_reason_name(int reason)
{
    switch (reason) {
    case ESP_RST_POWERON:  return "poweron";
    case ESP_RST_EXT:      return "ext";
    case ESP_RST_SW:       return "sw";
    case ESP_RST_PANIC:    return "panic";
    case ESP_RST_INT_WDT:  return "int_wdt";
    case ESP_RST_TASK_WDT: return "task_wdt";
    case ESP_RST_WDT:      return "wdt";
    case ESP_RST_DEEPSLEEP:return "deepsleep";
    case ESP_RST_BROWNOUT: return "brownout";
    case ESP_RST_SDIO:     return "sdio";
    default:               return "unknown";
    }
}

/* ======================= status / selfcheck ======================= */

esp_err_t ag_http_status(httpd_req_t *req)
{
    char buf[3072];
    jb_t j;
    jb_init(&j, buf, sizeof(buf));

    agent_debug_app_state_t st = {0};
    if (g_ag.port.app_state) {
        g_ag.port.app_state(&st);
    }

    char sta_ip[20] = "", ap_ip[20] = "", ssid[40] = "";
    int clients = 0, role = 0;
    if (g_ag.port.net_info) {
        g_ag.port.net_info(sta_ip, sizeof(sta_ip), ap_ip, sizeof(ap_ip),
                           ssid, sizeof(ssid), &clients, &role);
    }
    bool sta_online = (sta_ip[0] != 0);   /* 只看 STA 是否真拿到 IP；AP 有客户端不等于 STA 在线 */
    bool net_ready = g_ag.port.net_ready ? g_ag.port.net_ready() : sta_online;

    int sc_ok = 0, sc_fail = 0, sc_total = 0;
    char sc[64];
    if (g_ag.port.selfcheck_dump) {
        g_ag.port.selfcheck_dump(sc, sizeof(sc), &sc_ok, &sc_fail, &sc_total);
    }

    const esp_app_desc_t *desc = esp_app_get_description();
    const esp_partition_t *run = esp_ota_get_running_partition();
    uint32_t up_s = (uint32_t)((esp_timer_get_time() - g_ag.boot_us) / 1000000LL);

    jb_raw(&j, "{\"ok\":true");
    jb_raw(&j, ",\"uptime_s\":");
    jb_printf(&j, "%u", (unsigned)up_s);
    jb_raw(&j, ",\"reset\":{\"code\":");
    jb_printf(&j, "%d", (int)esp_reset_reason());
    jb_raw(&j, ",\"name\":");
    jb_str(&j, ag_reset_reason_name((int)esp_reset_reason()));
    jb_raw(&j, "}");
    jb_raw(&j, ",\"app\":{");
    jb_raw(&j, "\"ver\":");
    jb_str(&j, desc ? desc->version : "?");
    jb_raw(&j, ",\"build\":");
    {
        char b[40];
        snprintf(b, sizeof(b), "%s %s", desc ? desc->date : "?", desc ? desc->time : "?");
        jb_str(&j, b);
    }
    jb_raw(&j, ",\"slot\":");
    jb_str(&j, run ? run->label : "?");
    jb_raw(&j, "}");
    jb_raw(&j, ",\"heap\":{");
    jb_raw(&j, "\"int_free\":");
    jb_printf(&j, "%u", (unsigned)heap_caps_get_free_size(MALLOC_CAP_INTERNAL));
    jb_raw(&j, ",\"int_largest\":");
    jb_printf(&j, "%u", (unsigned)heap_caps_get_largest_free_block(MALLOC_CAP_INTERNAL));
    jb_raw(&j, ",\"psram_free\":");
    jb_printf(&j, "%u", (unsigned)heap_caps_get_free_size(MALLOC_CAP_SPIRAM));
    jb_raw(&j, "}");
    jb_raw(&j, ",\"wifi\":{");
    jb_raw(&j, "\"role\":");
    jb_str(&j, role == 1 ? "sta" : "apsta");
    jb_raw(&j, ",\"sta_online\":");
    jb_printf(&j, "%d", (int)sta_online);
    jb_raw(&j, ",\"net_ready\":");
    jb_printf(&j, "%d", (int)net_ready);
    jb_raw(&j, ",\"sta_ip\":");
    jb_str(&j, sta_ip);
    jb_raw(&j, ",\"ap_ip\":");
    jb_str(&j, ap_ip);
    jb_raw(&j, ",\"ssid\":");
    jb_str(&j, ssid);
    jb_raw(&j, ",\"clients\":");
    jb_printf(&j, "%d", clients);
    jb_raw(&j, "}");
    jb_raw(&j, ",\"ui\":{\"tab\":");
    jb_printf(&j, "%d", st.tab);
    jb_raw(&j, "}");
    jb_raw(&j, ",\"cam\":");
    jb_printf(&j, "%d", st.cam);
    jb_raw(&j, ",\"mic\":");
    jb_printf(&j, "%d", st.mic);
    jb_raw(&j, ",\"bt\":{\"on\":");
    jb_printf(&j, "%d", st.bt_on);
    jb_raw(&j, ",\"conn\":");
    jb_printf(&j, "%d", st.bt_conn);
    jb_raw(&j, "}");
    jb_raw(&j, ",\"selfcheck\":{\"ok\":");
    jb_printf(&j, "%d", sc_ok);
    jb_raw(&j, ",\"fail\":");
    jb_printf(&j, "%d", sc_fail);
    jb_raw(&j, ",\"total\":");
    jb_printf(&j, "%d", sc_total);
    jb_raw(&j, "}");
    jb_raw(&j, ",\"agent\":{\"frozen\":");
    jb_printf(&j, "%d", (int)g_ag.frozen);
    jb_raw(&j, ",\"busy\":");
    jb_printf(&j, "%d", (int)g_ag.busy);
    jb_raw(&j, ",\"port\":");
    jb_printf(&j, "%u", (unsigned)g_ag.cfg.http_port);
    jb_raw(&j, "}");
    jb_raw(&j, "}");

    if (j.ovf) {
        return ag_err(req, 500, "status json overflow");
    }
    return ag_json_send(req, 200, buf);
}

esp_err_t ag_http_selfcheck(httpd_req_t *req)
{
    char buf[4096];
    int ok = 0, fail = 0, total = 0;
    buf[0] = 0;
    if (g_ag.port.selfcheck_dump) {
        g_ag.port.selfcheck_dump(buf, sizeof(buf), &ok, &fail, &total);
    }
    if (!buf[0]) {
        snprintf(buf, sizeof(buf), "[]");
    }
    return ag_json_send(req, 200, buf);
}

/* ======================= 1 Hz 采样任务 ======================= */

static void ag_task(void *arg)
{
    (void)arg;
    for (;;) {
        ag_events_sample();
        ag_ota_tick();
        vTaskDelay(pdMS_TO_TICKS(1000));
    }
}

/* ======================= init ======================= */

esp_err_t agent_debug_init(const agent_debug_port_t *port, const agent_debug_cfg_t *cfg)
{
    if (!port || !port->lock || !port->unlock) {
        return ESP_ERR_INVALID_ARG;
    }
    if (g_ag.ready) {
        return ESP_OK;
    }

    memset(&g_ag, 0, sizeof(g_ag));
    g_ag.port = *port;
    g_ag.cfg.http_port = (cfg && cfg->http_port) ? cfg->http_port : 80;
    g_ag.cfg.enable_ota = cfg ? cfg->enable_ota : true;
    if (cfg && cfg->token && cfg->token[0]) {
        snprintf(g_ag.token, sizeof(g_ag.token), "%s", cfg->token);
    }
    g_ag.boot_us = esp_timer_get_time();

    g_ag.disp = port->display ? port->display() : lv_display_get_default();
    g_ag.indev = port->indev ? port->indev() : NULL;
    if (!g_ag.disp) {
        ESP_LOGE(TAG, "no LVGL display");
        return ESP_ERR_INVALID_STATE;
    }
    g_ag.w = (int)lv_display_get_horizontal_resolution(g_ag.disp);
    g_ag.h = (int)lv_display_get_vertical_resolution(g_ag.disp);

    if (!ag_lock(1000)) {
        ESP_LOGE(TAG, "lock failed at init");
        return ESP_ERR_TIMEOUT;
    }
    g_ag.root = lv_screen_active();
    ag_shot_install(g_ag.disp);
    ag_touch_install(g_ag.indev);
    ag_unlock();

    ag_log_install();
    ag_events_init();
    ag_ota_init();

    esp_err_t err = ag_http_start();
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "http start failed: %s", esp_err_to_name(err));
        return err;
    }

    if (xTaskCreate(ag_task, "agent_dbg", 4096, NULL, 3, NULL) != pdPASS) {
        ESP_LOGE(TAG, "task create failed");
        return ESP_ERR_NO_MEM;
    }

    g_ag.ready = true;
    ESP_LOGI(TAG, "ready on :%u  %dx%d  token=%s",
             (unsigned)g_ag.cfg.http_port, g_ag.w, g_ag.h, g_ag.token);
    return ESP_OK;
}

void agent_debug_event_push(const char *type, const char *detail)
{
    ag_events_push(type, detail);
}

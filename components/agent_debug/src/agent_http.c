/*
 * agent_http.c — HTTP 服务、路由表、写接口鉴权与简单动作端点
 */
#include "agent_internal.h"

#include <stdio.h>
#include <string.h>

#include "esp_heap_caps.h"
#include "esp_log.h"
#include "esp_system.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"

static const char *TAG = "AGENT_HTTP";

/* ======================= 简单 GET ======================= */

static esp_err_t h_perf(httpd_req_t *req)
{
    char buf[512];
    jb_t j;
    jb_init(&j, buf, sizeof(buf));
    uint32_t up = (uint32_t)((esp_timer_get_time() - g_ag.boot_us) / 1000000LL);
    jb_raw(&j, "{\"ok\":true,\"uptime_s\":");
    jb_printf(&j, "%u", (unsigned)up);
    jb_raw(&j, ",\"flush\":{\"count\":");
    jb_printf(&j, "%u", (unsigned)g_ag.flush_count);
    jb_raw(&j, ",\"last_us\":");
    jb_printf(&j, "%u", (unsigned)g_ag.flush_last_us);
    jb_raw(&j, ",\"max_us\":");
    jb_printf(&j, "%u", (unsigned)g_ag.flush_max_us);
    jb_raw(&j, ",\"fps\":");
    {
        unsigned fps10 = up ? (unsigned)((uint64_t)g_ag.flush_count * 10u / up) : 0;
        jb_printf(&j, "%u.%u", fps10 / 10u, fps10 % 10u);
    }
    jb_raw(&j, "},\"heap\":{\"int_free\":");
    jb_printf(&j, "%u", (unsigned)heap_caps_get_free_size(MALLOC_CAP_INTERNAL));
    jb_raw(&j, ",\"int_largest\":");
    jb_printf(&j, "%u", (unsigned)heap_caps_get_largest_free_block(MALLOC_CAP_INTERNAL));
    jb_raw(&j, ",\"psram_free\":");
    jb_printf(&j, "%u", (unsigned)heap_caps_get_free_size(MALLOC_CAP_SPIRAM));
    jb_raw(&j, "},\"frozen\":");
    jb_printf(&j, "%d", (int)g_ag.frozen);
    jb_raw(&j, "}");
    return ag_json_send(req, 200, buf);
}

/* ======================= touch ======================= */

static esp_err_t h_touch(httpd_req_t *req)
{
    if (!ag_write_guard(req)) {
        return ESP_OK;
    }
    if (g_ag.frozen) {
        return ag_err(req, 409, "screen frozen; resume first");
    }

    char action[12] = "tap";
    ag_q_str(req, "action", action, sizeof(action));
    int kind = 0;
    if (strcmp(action, "long") == 0) {
        kind = 1;
    } else if (strcmp(action, "drag") == 0) {
        kind = 2;
    } else if (strcmp(action, "tap") != 0) {
        return ag_err(req, 400, "action must be tap|long|drag");
    }

    int x = ag_q_int(req, "x", -1);
    int y = ag_q_int(req, "y", -1);
    if (x < 0 || y < 0 || x >= g_ag.w || y >= g_ag.h) {
        return ag_err(req, 400, "x/y out of range");
    }
    int x2 = ag_q_int(req, "x2", x);
    int y2 = ag_q_int(req, "y2", y);
    if (x2 < 0 || y2 < 0 || x2 >= g_ag.w || y2 >= g_ag.h) {
        return ag_err(req, 400, "x2/y2 out of range");
    }
    int hold = ag_q_int(req, "hold_ms", 450);
    int dur = ag_q_int(req, "dur_ms", 480);

    if (ag_touch_busy()) {
        return ag_err(req, 409, "another touch in progress");
    }
    if (ag_touch_inject(kind, x, y, x2, y2, hold, dur) != 0) {
        return ag_err(req, 409, "inject rejected");
    }

    uint32_t wait_ms = (uint32_t)((kind == 2 ? dur : hold) + 1200);
    uint32_t t0 = ag_ms();
    while (ag_touch_busy() && (ag_ms() - t0) < wait_ms) {
        vTaskDelay(pdMS_TO_TICKS(10));
    }
    if (ag_touch_busy()) {
        return ag_err(req, 500, "inject timeout");
    }

    char name[48] = "";
    int cx = 0, cy = 0, cw = 0, ch = 0;
    if (ag_lock(500)) {
        ag_ui_hit(kind == 2 ? x2 : x, kind == 2 ? y2 : y,
                  name, sizeof(name), &cx, &cy, &cw, &ch);
        ag_unlock();
    }

    char buf[512];
    jb_t j;
    jb_init(&j, buf, sizeof(buf));
    jb_raw(&j, "{\"ok\":true,\"hit\":{\"name\":");
    jb_str(&j, name);
    jb_raw(&j, ",\"x\":");
    jb_printf(&j, "%d", cx);
    jb_raw(&j, ",\"y\":");
    jb_printf(&j, "%d", cy);
    jb_raw(&j, ",\"w\":");
    jb_printf(&j, "%d", cw);
    jb_raw(&j, ",\"h\":");
    jb_printf(&j, "%d", ch);
    jb_raw(&j, "}}");
    return ag_json_send(req, 200, buf);
}

/* ======================= ui 动作 ======================= */

static esp_err_t h_tab_get(httpd_req_t *req)
{
    agent_debug_app_state_t st = {.tab = -1};
    if (g_ag.port.app_state) {
        g_ag.port.app_state(&st);
    }
    char buf[64];
    jb_t j;
    jb_init(&j, buf, sizeof(buf));
    jb_raw(&j, "{\"ok\":true,\"tab\":");
    jb_printf(&j, "%d", st.tab);
    jb_raw(&j, "}");
    return ag_json_send(req, 200, buf);
}

static esp_err_t h_tab(httpd_req_t *req)
{
    if (!ag_write_guard(req)) {
        return ESP_OK;
    }
    int i = ag_q_int(req, "i", -1);
    if (i < 0) {
        return ag_err(req, 400, "i required");
    }
    bool ok = false;
    if (g_ag.port.ui_tab_set) {
        ok = g_ag.port.ui_tab_set(i);
    }
    if (!ok) {
        return ag_err(req, 404, "tab switch not available");
    }
    ag_events_push("tab", "switched");
    return ag_json_send(req, 200, "{\"ok\":true}");
}

static void resume_cb(void *arg)
{
    (void)arg;
    ag_shot_freeze(false);
}

static esp_err_t h_pause(httpd_req_t *req)
{
    if (!ag_write_guard(req)) {
        return ESP_OK;
    }
    int ms = ag_q_int(req, "ms", -1);
    /* 语义：ms<0 冻结直到显式 ms=0；ms=0 恢复；ms>0 冻结后自动恢复 */
    static esp_timer_handle_t s_resume;
    if (ms == 0) {
        ag_shot_freeze(false);
        if (s_resume) {
            esp_timer_stop(s_resume);
        }
        return ag_json_send(req, 200, "{\"ok\":true,\"frozen\":0}");
    }

    ag_shot_freeze(true);
    /* 让可能已经在 trans_sem 上等待的那一帧落屏；之后 flush 才真正被扣住 */
    vTaskDelay(pdMS_TO_TICKS(120));
    if (ms > 0) {
        if (!s_resume) {
            esp_timer_create_args_t a = {.callback = resume_cb, .arg = NULL, .name = "ag_resume"};
            if (esp_timer_create(&a, &s_resume) != ESP_OK) {
                return ag_err(req, 500, "timer create failed");
            }
        }
        esp_timer_stop(s_resume);
        esp_timer_start_once(s_resume, (uint64_t)ms * 1000ULL);
    } else if (s_resume) {
        esp_timer_stop(s_resume);
    }
    return ag_json_send(req, 200, "{\"ok\":true,\"frozen\":1}");
}

static esp_err_t h_reset(httpd_req_t *req)
{
    if (!ag_write_guard(req)) {
        return ESP_OK;
    }
    /* ui_reset 自己会拿 LVGL 锁（可重入），这里不要再套一层，避免非重入端口死锁 */
    /* reset 是恢复基线，先解冻，否则画面永远停在旧帧 */
    if (g_ag.frozen) {
        ag_shot_freeze(false);
    }
    if (g_ag.port.ui_reset) {
        g_ag.port.ui_reset();
    } else if (ag_lock(1000)) {
        lv_obj_invalidate(g_ag.root);
        ag_unlock();
    }
    ag_events_push("reset", "baseline");
    return ag_json_send(req, 200, "{\"ok\":true}");
}

static esp_err_t h_act(httpd_req_t *req)
{
    return ag_ui_act(req);
}

/* ======================= 外设动作 ======================= */

static esp_err_t h_keys(httpd_req_t *req)
{
    if (!ag_write_guard(req)) {
        return ESP_OK;
    }
    char key[12] = "";
    char action[12] = "click";
    if (!ag_q_str(req, "key", key, sizeof(key)) || !key[0]) {
        return ag_err(req, 400, "key required (set|mode|vol-|vol+)");
    }
    ag_q_str(req, "action", action, sizeof(action));
    if (!g_ag.port.key_inject) {
        return ag_err(req, 501, "key injection not wired");
    }
    int err = g_ag.port.key_inject(key, strcmp(action, "long") == 0);
    if (err != 0) {
        return ag_err(req, 400, "unknown key: %s", key);
    }
    ag_events_push("key", key);
    return ag_json_send(req, 200, "{\"ok\":true}");
}

static esp_err_t h_cam(httpd_req_t *req)
{
    if (!ag_write_guard(req)) {
        return ESP_OK;
    }
    int on = ag_q_int(req, "on", -1);
    if (on < 0) {
        return ag_err(req, 400, "on=0|1 required");
    }
    if (!g_ag.port.cam_set) {
        return ag_err(req, 501, "cam control not wired");
    }
    esp_err_t e = g_ag.port.cam_set(on);
    if (e != ESP_OK) {
        return ag_err(req, 500, "cam_set: %s", esp_err_to_name(e));
    }
    ag_events_push("cam", on ? "on" : "off");
    return ag_json_send(req, 200, "{\"ok\":true}");
}

static esp_err_t h_mic(httpd_req_t *req)
{
    if (!ag_write_guard(req)) {
        return ESP_OK;
    }
    int on = ag_q_int(req, "on", -1);
    if (on < 0) {
        return ag_err(req, 400, "on=0|1 required");
    }
    if (!g_ag.port.mic_set) {
        return ag_err(req, 501, "mic control not wired");
    }
    esp_err_t e = g_ag.port.mic_set(on);
    if (e != ESP_OK) {
        return ag_err(req, 500, "mic_set: %s", esp_err_to_name(e));
    }
    ag_events_push("mic", on ? "on" : "off");
    return ag_json_send(req, 200, "{\"ok\":true}");
}

static esp_err_t h_wifi_role(httpd_req_t *req)
{
    if (!ag_write_guard(req)) {
        return ESP_OK;
    }
    int sta = ag_q_int(req, "sta", -1);
    if (sta < 0) {
        return ag_err(req, 400, "sta=0|1 required");
    }
    if (!g_ag.port.wifi_set_role) {
        return ag_err(req, 501, "wifi role not wired");
    }
    esp_err_t e = g_ag.port.wifi_set_role(sta);
    if (e != ESP_OK) {
        return ag_err(req, 500, "wifi role: %s", esp_err_to_name(e));
    }
    ag_events_push("wifi", sta ? "sta" : "apsta");
    return ag_json_send(req, 200, "{\"ok\":true}");
}

static esp_err_t h_reboot(httpd_req_t *req)
{
    if (!ag_write_guard(req)) {
        return ESP_OK;
    }
    ag_json_send(req, 202, "{\"ok\":true,\"reboot\":true}");
    vTaskDelay(pdMS_TO_TICKS(300));
    esp_restart();
    return ESP_OK;
}

/* ======================= 路由 ======================= */

#define GET(u, fn) {.uri = u, .method = HTTP_GET,  .handler = fn, .user_ctx = NULL}
#define POST(u, fn) {.uri = u, .method = HTTP_POST, .handler = fn, .user_ctx = NULL}

static const httpd_uri_t k_routes[] = {
    GET("/api/system/status",   ag_http_status),
    GET("/api/selfcheck",       ag_http_selfcheck),
    GET("/api/log",             ag_log_send),
    GET("/api/events",          ag_events_send),
    GET("/api/display/shot",    ag_shot_send),
    GET("/api/display/frame",   ag_frame_send),
    GET("/api/display/hash",    ag_hash_send),
    GET("/api/perf",            h_perf),
    GET("/api/ui/tree",         ag_ui_tree),
    GET("/api/ui/lint",         ag_ui_lint),
    GET("/api/ui/tab",          h_tab_get),
    POST("/api/ui/tab",         h_tab),
    POST("/api/ui/touch",       h_touch),
    POST("/api/ui/act",         h_act),
    POST("/api/ui/pause",       h_pause),
    POST("/api/ui/reset",       h_reset),
    POST("/api/system/reboot",  h_reboot),
    POST("/api/keys",           h_keys),
    POST("/api/cam",            h_cam),
    POST("/api/mic",            h_mic),
    POST("/api/wifi/role",      h_wifi_role),
    GET("/api/ota/status",      ag_ota_status_req),
    POST("/api/ota",            ag_ota_start_req),
    POST("/api/ota/abort",      ag_ota_abort_req),
    POST("/api/ota/switch",     ag_ota_switch_req),
};

esp_err_t ag_http_start(void)
{
    httpd_config_t cfg = HTTPD_DEFAULT_CONFIG();
    cfg.server_port = g_ag.cfg.http_port;
    cfg.max_uri_handlers = 32;
    cfg.max_open_sockets = 4;
    cfg.lru_purge_enable = true;
    cfg.stack_size = 16384;
    cfg.task_priority = 4;
    cfg.recv_wait_timeout = 10;
    cfg.send_wait_timeout = 10;

    if (httpd_start(&g_ag.httpd, &cfg) != ESP_OK) {
        return ESP_FAIL;
    }
    for (size_t i = 0; i < sizeof(k_routes) / sizeof(k_routes[0]); i++) {
        if (!g_ag.cfg.enable_ota && strncmp(k_routes[i].uri, "/api/ota", 8) == 0) {
            continue;
        }
        esp_err_t e = httpd_register_uri_handler(g_ag.httpd, &k_routes[i]);
        if (e != ESP_OK) {
            ESP_LOGW(TAG, "register %s failed: %s", k_routes[i].uri, esp_err_to_name(e));
        }
    }
    ESP_LOGI(TAG, "httpd on :%u, %u routes", (unsigned)cfg.server_port,
             (unsigned)(sizeof(k_routes) / sizeof(k_routes[0])));
    return ESP_OK;
}

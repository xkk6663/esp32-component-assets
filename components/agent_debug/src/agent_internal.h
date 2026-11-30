/* 组件内部共享定义：不要被 main/ 引用 */
#pragma once

#include <stdarg.h>
#include <stdbool.h>
#include <stdint.h>

#include "agent_debug.h"
#include "esp_http_server.h"
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"
#include "lvgl.h"

#ifdef __cplusplus
extern "C" {
#endif

#define AG_W_DEFAULT 800
#define AG_H_DEFAULT 480
#define AG_JSON_MAX  32

typedef struct {
    agent_debug_port_t port;
    agent_debug_cfg_t  cfg;
    char               token[40];

    lv_display_t *disp;
    lv_indev_t   *indev;
    lv_obj_t     *root;
    int           w;
    int           h;

    httpd_handle_t httpd;
    bool           ready;
    volatile bool  busy;       /* 长操作单飞闸门 */
    volatile bool  frozen;     /* 画面冻结（pause） */

    uint8_t  *shot_buf;        /* PSRAM, w*h*2 */
    uint32_t  flush_count;
    uint32_t  flush_last_us;
    uint32_t  flush_max_us;
    int64_t   boot_us;
} ag_ctx_t;

extern ag_ctx_t g_ag;

/* ---------- 通用 ---------- */
uint32_t ag_ms(void);
bool     ag_lock(uint32_t timeout_ms);
void     ag_unlock(void);
bool     ag_take_busy(void);
void     ag_release_busy(void);

/* ---------- JSON ---------- */
typedef struct {
    char  *buf;
    size_t cap;
    size_t len;
    bool   ovf;
} jb_t;

void jb_init(jb_t *j, char *buf, size_t cap);
void jb_printf(jb_t *j, const char *fmt, ...) __attribute__((format(printf, 2, 3)));
void jb_raw(jb_t *j, const char *s);
void jb_str(jb_t *j, const char *s);       /* 带引号并转义 */
void jb_key(jb_t *j, const char *k);       /* "k": */

/* ---------- HTTP 工具 ---------- */
esp_err_t ag_json_send(httpd_req_t *req, int status, const char *json);
esp_err_t ag_err(httpd_req_t *req, int status, const char *fmt, ...) __attribute__((format(printf, 3, 4)));
bool      ag_q_str(httpd_req_t *req, const char *key, char *out, size_t n);
int       ag_q_int(httpd_req_t *req, const char *key, int def);
bool      ag_token_ok(httpd_req_t *req);
bool      ag_write_guard(httpd_req_t *req);
esp_err_t ag_http_start(void);

/* status / selfcheck */
esp_err_t ag_http_status(httpd_req_t *req);
esp_err_t ag_http_selfcheck(httpd_req_t *req);

/* ---------- shot ---------- */
void      ag_shot_install(lv_display_t *disp);
esp_err_t ag_shot_send(httpd_req_t *req);
esp_err_t ag_frame_send(httpd_req_t *req);
esp_err_t ag_hash_send(httpd_req_t *req);
void      ag_shot_freeze(bool on);

/* ---------- ui ---------- */
esp_err_t ag_ui_tree(httpd_req_t *req);
esp_err_t ag_ui_act(httpd_req_t *req);
esp_err_t ag_ui_lint(httpd_req_t *req);
int       ag_ui_depth(lv_obj_t *o, int d);
lv_obj_t *ag_obj_by_path(lv_obj_t *root, const char *path);
void      ag_ui_hit(int x, int y, char *name, size_t n,
                    int *cx, int *cy, int *cw, int *ch);

/* ---------- touch ---------- */
void ag_touch_install(lv_indev_t *indev);
bool ag_touch_busy(void);
/* kind: 0 tap, 1 long, 2 drag。返回 0 已启动 / -1 busy / -2 参数错 */
int  ag_touch_inject(int kind, int x, int y, int x2, int y2,
                     int hold_ms, int dur_ms);

/* ---------- log ---------- */
void      ag_log_install(void);
esp_err_t ag_log_send(httpd_req_t *req);

/* ---------- events ---------- */
void      ag_events_init(void);
void      ag_events_push(const char *type, const char *detail);
void      ag_events_sample(void);
esp_err_t ag_events_send(httpd_req_t *req);

/* ---------- ota ---------- */
void      ag_ota_init(void);
void      ag_ota_tick(void);
esp_err_t ag_ota_start_req(httpd_req_t *req);
esp_err_t ag_ota_status_req(httpd_req_t *req);
esp_err_t ag_ota_abort_req(httpd_req_t *req);
esp_err_t ag_ota_switch_req(httpd_req_t *req);

/* ---------- 小工具 ---------- */
int  ag_hex2bin(const char *hex, uint8_t *out, int out_max);
void ag_bin2hex(const uint8_t *in, int n, char *out, int out_n);
const char *ag_reset_reason_name(int reason);
const char *ag_class_name(const lv_obj_t *obj);

#ifdef __cplusplus
}
#endif

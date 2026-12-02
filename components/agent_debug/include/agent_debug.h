/*
 * agent_debug.h — 独立的「Agent 闭环调试」组件公开接口
 *
 * 设计约束：
 *   · 本组件不 include 任何 main/ 或 BSP 头文件；
 *   · 不依赖其他 xkk6663 命名空间组件；OTA 能力通过可选的 backend 注入；
 *   · 所有板级能力通过 agent_debug_port_t 注入（锁 / framebuffer / LVGL 句柄 /
 *     复位 / 网络 / 自检 / 按键 / 相机 / 麦克风）；
 *   · 只依赖 ESP-IDF 基础组件、LVGL、esp_new_jpeg，不依赖其他 xkk6663 组件。
 *
 * 端点、鉴权与工具链见 docs/项目规划/Agent闭环调试组件_P0-P2可执行计划.md。
 */
#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "esp_err.h"
#include "lvgl.h"

#ifdef __cplusplus
extern "C" {
#endif

/* OTA 任务状态快照。由应用注入的 backend 填充，agent_debug 不感知具体实现。 */
typedef struct {
    bool     busy;
    char     stage[24];
    char     target[24];
    uint32_t got;
    uint32_t total;
    char     sha_calc[65];
    char     sha_want[65];
    int      err;
    bool     done;
} agent_debug_ota_status_t;

/* OTA 后端接口。应用可适配 ota_engine，也可接任意自定义升级实现。 */
typedef struct {
    esp_err_t (*init)(void);
    void      (*status)(agent_debug_ota_status_t *out);
    esp_err_t (*start)(const char *url, size_t size,
                       const char *sha256_hex, const char *version);
    esp_err_t (*abort)(void);
    esp_err_t (*switch_slot)(const char *slot, const char *version);
} agent_debug_ota_backend_t;

/* 应用状态快照：1 Hz 采样，用于 status 与事件差分 */
typedef struct {
    int tab;       /* 当前 tab index */
    int root_locked; /* 根对象是否被应用锁住（本工程无 Lua，固定 0） */
    int cam;       /* 相机是否在跑 */
    int mic;       /* 麦克风可视化是否开 */
    int bt_on;     /* 蓝牙射频是否开 */
    int bt_conn;   /* 蓝牙是否已连 */
} agent_debug_app_state_t;

typedef struct {
    /* ---- 显示/输入（必需） ---- */
    bool          (*lock)(uint32_t timeout_ms);
    void          (*unlock)(void);
    esp_err_t     (*fb_get)(void **fb0, void **fb1);
    lv_display_t *(*display)(void);
    lv_indev_t   *(*indev)(void);

    /* ---- UI（可空） ---- */
    const char   *(*ui_root_name)(void);          /* 根对象名，默认 "scr" */
    void          (*ui_reset)(void);              /* 回到已知基线：tab0 + 停相机/麦克风 */
    bool          (*ui_tab_set)(int idx);         /* 切 tab；空则内部查找 tabview */

    /* ---- 状态（可空） ---- */
    void          (*app_state)(agent_debug_app_state_t *out);

    /* ---- 网络（可空） ---- */
    bool          (*net_ready)(void);             /* STA 是否真的拿到 IP */
    esp_err_t     (*net_info)(char *sta_ip, size_t sta_n,
                              char *ap_ip, size_t ap_n,
                              char *ssid, size_t ssid_n,
                              int *clients, int *role);

    /* ---- 自检 / 动作（可空） ---- */
    /* 返回写入 buf 的字节数；buf 是 [{name,ok,detail},...] 的 JSON 数组 */
    int           (*selfcheck_dump)(char *buf, size_t cap,
                                    int *ok, int *fail, int *total);
    int           (*key_inject)(const char *key, int long_press);   /* 0=ok */
    esp_err_t     (*cam_set)(int on);
    esp_err_t     (*mic_set)(int on);
    esp_err_t     (*wifi_set_role)(int sta);      /* 1=pure STA, 0=APSTA */

    /* ---- OTA（可空；cfg.enable_ota=true 时必须提供） ---- */
    const agent_debug_ota_backend_t *ota;
} agent_debug_port_t;

typedef struct {
    uint16_t    http_port;        /* 默认 80 */
    const char *token;            /* 写接口 token；NULL/空 => 写接口全 403 */
    bool        enable_ota;       /* 是否注册 /api/ota* */
} agent_debug_cfg_t;

/**
 * @brief 启动调试组件：HTTP 服务 + 1 Hz 采样任务 + 各钩子安装
 *
 * 必须在 disp_start() / ui_tabs_start() 之后、selfcheck_report("boot") 之后调用。
 */
esp_err_t agent_debug_init(const agent_debug_port_t *port, const agent_debug_cfg_t *cfg);

/** 可选：应用侧主动推一条事件（type/detail 均按值拷贝） */
void agent_debug_event_push(const char *type, const char *detail);

#ifdef __cplusplus
}
#endif

/*
 * ota_engine.h — 可复用的 ESP-IDF 双槽 OTA 引擎
 *
 * 设计边界：只负责“HTTP 拉流 → 写备用槽 → SHA/版本校验 → 切槽”。
 * 不包含 HTTP server、JSON、LVGL、板级初始化，也不替调用方重启。
 */
#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "esp_err.h"

#ifdef __cplusplus
extern "C" {
#endif

#define OTA_ENGINE_STAGE_MAX    24
#define OTA_ENGINE_VERSION_MAX  40
#define OTA_ENGINE_LABEL_MAX    17
#define OTA_ENGINE_SHA_HEX      65

typedef struct {
    bool     busy;
    bool     done;
    int      err;                         /* 0 = 成功/进行中，非 0 = esp_err 或 HTTP 状态 */
    char     stage[OTA_ENGINE_STAGE_MAX]; /* begin/connect/transfer/end/sha/set-boot/success... */
    char     target[OTA_ENGINE_LABEL_MAX];/* ota_0 / ota_1 */
    char     version[OTA_ENGINE_VERSION_MAX];
    size_t   got;
    size_t   total;
    char     sha_calc[OTA_ENGINE_SHA_HEX];/* 回读分区算出的 SHA-256 */
    char     sha_want[OTA_ENGINE_SHA_HEX];/* 请求声明的 SHA-256 */
} ota_engine_status_t;

/* 初始化，建议 boot 时调用一次。 */
esp_err_t ota_engine_init(void);

/*
 * 异步启动升级。
 * - url: http:// 或 https://
 * - size: 镜像字节数
 * - sha256_hex: 64 个 hex 字符
 * - version: 可选；非 NULL/空串时校验目标镜像 app_desc.version
 * 返回 ESP_OK 表示任务已创建；进度/结果看 ota_engine_get_status()。
 */
esp_err_t ota_engine_start(const char *url, size_t size,
                           const char *sha256_hex, const char *version);

/* 读取当前状态（结构体快照）。 */
void ota_engine_get_status(ota_engine_status_t *out);

/* 请求中止当前升级；不在升级中返回 ESP_ERR_INVALID_STATE。 */
esp_err_t ota_engine_abort(void);

/*
 * 手动切槽。slot: "ota_0" / "ota_1"；version 可为 NULL。
 * 会校验目标槽有有效 app 镜像，版本非空时校验 app_desc.version。
 */
esp_err_t ota_engine_switch(const char *slot, const char *version);

/*
 * 当前运行镜像若处于 PENDING_VERIFY，标记 valid 并取消回滚。
 * 必须在 app_main 入口、任何高电流外设（LCD/背光/音频/WiFi）初始化之前调用；
 * 不是 PENDING_VERIFY 时返回 ESP_OK。
 */
esp_err_t ota_engine_mark_valid(void);

#ifdef __cplusplus
}
#endif

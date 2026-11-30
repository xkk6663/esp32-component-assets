# ota_engine — 可复用的 ESP-IDF 双槽 OTA 引擎

## 安装

```powershell
idf.py add-dependency "xkk6663/ota_engine^0.1.0"
```

`ota_engine` 只做一件事：把“从 HTTP 拉一个 app 镜像，安全写到备用 OTA 槽，校验通过后切槽”做成不依赖业务/网络框架的组件。

它不包含：

- HTTP server / JSON / LVGL / UI；
- 板级初始化；
- 自动重启策略（由调用方决定何时重启）。

## 依赖

- ESP-IDF v5.x+（`esp_http_client`、`app_update`、`esp_partition`、`mbedtls`/PSA）；
- 分区表里至少两个 `ota_0` / `ota_1` app 分区；
- `CONFIG_BOOTLOADER_APP_ROLLBACK_ENABLE=y`（建议，用于回滚保护）。

## 最小用法

```c
#include "ota_engine.h"

void app_main(void)
{
    /* 关键：新镜像以 PENDING_VERIFY 启动时，必须在 app 入口、任何
     * LCD/背光/音频/WiFi 等高电流初始化之前先转正；否则启动早期一次
     * 掉电/复位就会被 bootloader 判成 aborted 并回滚旧槽。 */
    ota_engine_mark_valid();

    ESP_ERROR_CHECK(ota_engine_init());

    /* 调用方先拿到镜像大小和 SHA-256（64 位 hex，大小写不敏感） */
    esp_err_t e = ota_engine_start("http://192.168.1.10:8000/app.bin",
                                   3269600,
                                   "04294bf977c4d1577ab93e21884be67a84158ebd3dee839afa3a7eda9c020516",
                                   "1.0.0-agdebug.10");
    if (e == ESP_OK) {
        /* 轮询状态，失败/成功都在 status 里 */
        ota_engine_status_t st = {0};
        do {
            ota_engine_get_status(&st);
            vTaskDelay(pdMS_TO_TICKS(500));
        } while (!st.done);

        /* 切槽成功后重启生效 */
        if (st.err == 0) {
            esp_restart();
        }
    }
}
```

## 回滚契约（必读）

`CONFIG_BOOTLOADER_APP_ROLLBACK_ENABLE=y` 时，新镜像第一次启动处于
`PENDING_VERIFY`。**推荐在 `app_main` 第一行、文件系统/显示/网络初始化之前调用
`ota_engine_mark_valid()`**，而不是等业务自检通过后再调用。

本项目实测：`.9` 把 `mark_valid` 放在 3.1 s，结果首启 1.36 s 在 GT1151
触摸初始化附近出现 `rst:0x1 (POWERON)`，bootloader 将 `ota_1` 标成
`aborted` 并回滚 `.8`。`.10` 前移到 `app_main` 入口后，`mark_valid` 在
1.304 s 完成，正反向 OTA 均正常回网。

代价是：镜像能跑到应用入口就被认为“可启动”，后续外设初始化失败由自检/日志
暴露，而不是靠 bootloader 回滚。对“驱动/外设可能挂、但网络必须回来”的调试板，
这是更合适的选择；若产品要求“外设全自检通过才算有效”，则应保留业务侧
`mark_valid`，并接受启动早期掉电会回滚。

## API

| API | 作用 |
|---|---|
| `ota_engine_init()` | 初始化状态；建议 boot 时调用一次 |
| `ota_engine_start(url, size, sha256_hex, version)` | 异步启动升级任务；`version` 可为 `NULL`，非空时会校验镜像内 `app_desc.version` |
| `ota_engine_get_status(&st)` | 读取 busy/stage/got/total/err/sha_calc/sha_want |
| `ota_engine_abort()` | 请求中止当前升级 |
| `ota_engine_switch(slot, version)` | 手动切到 `ota_0`/`ota_1`，可选校验版本 |
| `ota_engine_mark_valid()` | 当前镜像若 `PENDING_VERIFY`，标记为 valid 并取消回滚 |

## 校验顺序

```text
size / URL / SHA 格式
→ esp_ota_begin(next_update_partition)
→ HTTP GET 流式 esp_ota_write
→ esp_ota_end（镜像结构/校验和）
→ 回读整个目标分区，重新算 SHA-256
→ 与声明 SHA 比对
→ 可选 app_desc.version 比对
→ esp_ota_set_boot_partition
→ 调用方 reboot
```

**为什么回读再算 SHA**：收流缓冲在底层写 flash 后不保证仍是原内容；只信流式摘要会在“数据其实写对了”时误报。回读分区是最终事实。

## 失败语义

- 任何失败都会 `done=true`、`err!=0`、`stage` 保留失败点；
- 失败不会 `set_boot`，当前运行槽不变；
- 如果 `esp_ota_end` 已成功但 SHA/版本失败，目标槽不会成为启动槽；
- `ota_engine_abort()` 只置中止标志，真正清理由升级任务完成。

## 移植

把整个 `components/ota_engine/` 拷到目标工程 `components/` 下，确保分区表有双 OTA 槽即可。组件没有对 `main/` 或任何项目本地头文件的引用。

最小接入清单：

1. 拷目录：`components/ota_engine/`（`CMakeLists.txt`、`include/`、`src/`、本 README）；
2. 确认分区表有 `ota_0` / `ota_1` 两个 app 分区，且 `sdkconfig` 开 `CONFIG_BOOTLOADER_APP_ROLLBACK_ENABLE`；
3. 在 `app_main` 入口、高电流外设初始化之前调用 `ota_engine_mark_valid()`；
4. 初始化阶段调用 `ota_engine_init()`；
5. 升级入口调用 `ota_engine_start(url, size, sha256, version)`，轮询 `ota_engine_get_status()`；
6. 切槽成功后由调用方 `esp_restart()`。

不需要改 `main/`，也不需要带 `agent_debug` 的 HTTP server。如果目标工程没有 HTTP server，可以直接用按键/串口/定时器触发 `ota_engine_start()`。

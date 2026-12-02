# agent_debug

LVGL 应用的局域网闭环调试组件。板级能力通过 `agent_debug_port_t` 注入，不 include `main/` 或 BSP 头文件，也不依赖 `xkk6663` 命名空间下的其他组件。

## 能力

- `GET /api/system/status`：版本、运行槽、Wi-Fi 角色、自检摘要
- `GET /api/selfcheck`：自检 JSON 数组
- `GET /api/display/shot?fmt=bmp|jpg`：framebuffer 截图
- `GET /api/display/frame`：原始 RGB565 帧
- `GET /api/display/hash`：画面分区 hash，用于判断是否真的刷新
- `GET /api/perf`：flush 次数/FPS/最大耗时
- `GET /api/ui/tree`：LVGL 对象树
- `GET /api/ui/lint`：未命名/零尺寸/离屏/遮挡对象统计
- `GET|POST /api/ui/tab`：读取/切换 tab
- `POST /api/ui/touch`：触摸注入
- `POST /api/ui/act`：按对象名触发点击
- `POST /api/ui/pause|reset`：暂停自动刷新/回到基线
- `POST /api/keys`：逻辑按键注入（`set`/`mode`/`vol+`/`vol-`）
- `POST /api/cam`、`POST /api/mic`、`POST /api/wifi/role`：板级动作
- `GET /api/log`、`GET /api/events`：日志与事件
- `GET /api/ota/status`、`POST /api/ota|/api/ota/abort|/api/ota/switch`：通过应用注入的 OTA backend

所有 `POST` 写接口要求请求头 `X-AG-Token`；`cfg.token` 为空时写接口全部 403。只建议在可信局域网使用。

## 依赖

- ESP-IDF `>=5.0`
- `lvgl/lvgl` 9.x
- `espressif/esp_new_jpeg` 1.x

不依赖 `ota_engine` 或 `xkk6663` 命名空间下的其他组件。OTA 是可选的运行期能力，由应用注入。

## 安装

```powershell
idf.py add-dependency "xkk6663/agent_debug^0.2.0"
```

仓库尚未发布 registry 时，用 Git 路径：

```yaml
dependencies:
  agent_debug:
    git: https://github.com/xkk6663/esp32-component-assets.git
    path: components/agent_debug
```

## 最小接入

```c
#include "agent_debug.h"

static const agent_debug_port_t port = {
    .lock = my_lvgl_lock,
    .unlock = my_lvgl_unlock,
    .fb_get = my_fb_get,
    .display = my_display,
    .indev = my_indev,
    .ui_root_name = my_root_name,
    .ui_reset = my_ui_reset,
    .ui_tab_set = my_tab_set,
    .app_state = my_app_state,
    .net_ready = my_net_ready,
    .net_info = my_net_info,
    .selfcheck_dump = my_selfcheck_dump,
    .key_inject = my_key_inject,
    .cam_set = my_cam_set,
    .mic_set = my_mic_set,
    .wifi_set_role = my_wifi_role,
    .ota = NULL,                 /* 不用 OTA 时置空 */
};

static const agent_debug_cfg_t cfg = {
    .http_port = 80,
    .token = "ag-xxxxxx",
    .enable_ota = false,
};

void app_main(void)
{
    /* 先完成显示/UI/网络/自检，再启动 agent */
    agent_debug_init(&port, &cfg);
}
```

`agent_debug_init()` 必须在 `disp_start()` / `ui_tabs_start()` / `selfcheck_report("boot")` 之后调用。

## OTA backend 注入

`agent_debug` 只定义 OTA 接口，不实现升级。应用可以适配 `ota_engine`，也可以接任意自定义实现；组件之间没有编译期依赖。

```c
#include "agent_debug.h"
#include "ota_engine.h"

static void ota_status(agent_debug_ota_status_t *out)
{
    ota_engine_status_t st = {0};
    ota_engine_get_status(&st);
    out->busy = st.busy;
    out->got = st.got;
    out->total = st.total;
    out->err = st.err;
    out->done = st.done;
    snprintf(out->stage, sizeof(out->stage), "%s", st.stage);
    snprintf(out->target, sizeof(out->target), "%s", st.target);
    snprintf(out->sha_calc, sizeof(out->sha_calc), "%s", st.sha_calc);
    snprintf(out->sha_want, sizeof(out->sha_want), "%s", st.sha_want);
}

static const agent_debug_ota_backend_t s_ota_backend = {
    .init = ota_engine_init,
    .status = ota_status,
    .start = ota_engine_start,
    .abort = ota_engine_abort,
    .switch_slot = ota_engine_switch,
};
```

然后把 `port.ota = &s_ota_backend`，并把 `cfg.enable_ota` 设为 `true`。这段适配代码属于应用工程；`agent_debug` 本身仍可单独安装、单独发版。

OTA 的 `mark_valid` 不由本组件负责；调用方应在 `app_main` 入口、高电流外设初始化之前调用 `ota_engine_mark_valid()`。

## 设计边界

- 不拥有 Wi-Fi、显示、摄像头、麦克风；这些通过 `agent_debug_port_t` 注入。
- 不替调用方重启；`POST /api/system/reboot` 只是调用注入的复位路径。
- OTA 只做 HTTP/JSON 适配；升级、校验、切槽由应用注入的 backend 负责。
- 截图缓冲优先放 PSRAM；没有 PSRAM 的板子需要按帧大小评估内存。

## 许可证

MIT。见 `LICENSE`。

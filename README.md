# ESP32 Component Assets

可复用的 ESP-IDF 组件集合。一个仓库、多个独立组件；每个 `components/<name>/` 都可以单独打包、单独发版、单独被 `idf.py add-dependency` 拉取。

当前收录 8 个组件：

| 组件 | 用途 | 版本 | 许可证 |
|---|---|---|---|
| [`ota_engine`](components/ota_engine) | 双槽 OTA：HTTP 拉流、SHA-256 回读校验、切槽、回滚安全 | 0.1.0 | MIT |
| [`agent_debug`](components/agent_debug) | LVGL 局域网闭环调试：截图、对象树、触摸/按键注入、日志、可选 OTA backend 注入 | 0.2.0 | MIT |
| [`mcu_avi_mjpeg`](components/mcu_avi_mjpeg) | AVI(MJPG) 封装/解封装，纯 C99，可脱离 IDF 单测 | 0.1.0 | MIT |
| [`mcu_breath_sync`](components/mcu_breath_sync) | 按绝对 UTC 同步的多设备呼吸灯核心，纯 C | 0.1.0 | MIT |
| [`mcu_rgb565_bmp`](components/mcu_rgb565_bmp) | RGB565 帧缓冲转 24-bit BMP，纯 C | 0.1.0 | MIT |
| [`mcu_static_pool`](components/mcu_static_pool) | 编译期静态内部 RAM 池，避免堆碎片 | 0.1.0 | MIT |
| [`mcu_text_paging`](components/mcu_text_paging) | UTF-8 中文/长文本分页，header-only | 0.1.0 | MIT |
| [`mcu_ringbuf`](components/mcu_ringbuf) | 单生产/单消费字节环形缓冲 | 0.1.0 | Apache-2.0 |

## 已发布到 ESP Component Registry

命名空间：`xkk6663`

| 组件 | Registry 版本 |
|---|---|
| `ota_engine` | [0.1.0](https://components.espressif.com/components/xkk6663/ota_engine/versions/0.1.0) |
| `agent_debug` | [0.2.0](https://components.espressif.com/components/xkk6663/agent_debug/versions/0.2.0) |
| `mcu_avi_mjpeg` | [0.1.0](https://components.espressif.com/components/xkk6663/mcu_avi_mjpeg/versions/0.1.0) |
| `mcu_breath_sync` | [0.1.0](https://components.espressif.com/components/xkk6663/mcu_breath_sync/versions/0.1.0) |
| `mcu_rgb565_bmp` | [0.1.0](https://components.espressif.com/components/xkk6663/mcu_rgb565_bmp/versions/0.1.0) |
| `mcu_static_pool` | [0.1.0](https://components.espressif.com/components/xkk6663/mcu_static_pool/versions/0.1.0) |
| `mcu_text_paging` | [0.1.0](https://components.espressif.com/components/xkk6663/mcu_text_paging/versions/0.1.0) |
| `mcu_ringbuf` | [0.1.0](https://components.espressif.com/components/xkk6663/mcu_ringbuf/versions/0.1.0) |

## 独立性与解耦

- 8 个组件之间没有 `REQUIRES` 或 `idf_component.yml` 依赖，也没有跨组件 `#include`。
- 每个 `components/<name>/` 都可以单独拷贝、单独打包、单独发版；不需要先安装本仓库里的另一个组件。
- `agent_debug` 的 OTA 能力通过 `agent_debug_ota_backend_t` 由应用注入。需要接 `ota_engine` 时，在应用层写一个很薄的 adapter；`agent_debug` 本身不依赖它。
- 组件只声明自己的外部依赖：ESP-IDF、LVGL、`esp_new_jpeg` 等第三方包；不互相耦合。

## 使用方式

### 方式一：从 Git 仓库按组件路径拉取

```yaml
# 以 ota_engine 为例
dependencies:
  ota_engine:
    git: https://github.com/xkk6663/esp32-component-assets.git
    path: components/ota_engine
```

每个组件单独声明；需要同时使用时并列添加，不存在先后安装顺序：

```yaml
dependencies:
  ota_engine:
    git: https://github.com/xkk6663/esp32-component-assets.git
    path: components/ota_engine
  agent_debug:
    git: https://github.com/xkk6663/esp32-component-assets.git
    path: components/agent_debug
```

### 方式二：从 ESP Component Registry 安装

```powershell
idf.py add-dependency "xkk6663/ota_engine^0.1.0"
idf.py add-dependency "xkk6663/agent_debug^0.2.0"
idf.py add-dependency "xkk6663/mcu_avi_mjpeg^0.1.0"
idf.py add-dependency "xkk6663/mcu_breath_sync^0.1.0"
idf.py add-dependency "xkk6663/mcu_rgb565_bmp^0.1.0"
idf.py add-dependency "xkk6663/mcu_static_pool^0.1.0"
idf.py add-dependency "xkk6663/mcu_text_paging^0.1.0"
idf.py add-dependency "xkk6663/mcu_ringbuf^0.1.0"
```

## 目录约定

```text
components/<name>/
├── CMakeLists.txt
├── idf_component.yml
├── include/
├── src/                 # header-only 组件可没有
├── test/                # host 侧测试（可选）
├── README.md
└── LICENSE
```

## 版本与发布

- 每个组件独立版本，不共用仓库 tag。
- 建议 tag 形如 `ota_engine-v0.1.0`、`agent_debug-v0.2.0`。
- 纯 C 组件已在 host 上跑过测试，见 [`docs/HOST_TESTS.md`](docs/HOST_TESTS.md)。
- 发布前在组件目录执行：

```powershell
compote registry login --profile "default" --registry-url "https://components.espressif.com" --default-namespace xkk6663
compote component upload --name ota_engine
```

组件之间没有发布顺序要求；每个组件独立上传、独立版本。

## 许可证

- 本仓库自研组件默认 MIT。
- `mcu_ringbuf` 派生自 RT-Thread ringbuff，按 Apache-2.0 分发；原始版权与署名见该组件 `NOTICE`。
- 第三方组件（LVGL、esp_new_jpeg 等）按各自许可证使用，不在本仓库重新打包。

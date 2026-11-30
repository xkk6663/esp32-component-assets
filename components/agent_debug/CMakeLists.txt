# agent_debug — 独立「Agent 闭环调试」组件
#
# 刻意不依赖 main/：板级能力全部通过 agent_debug_port_t 注入。
idf_component_register(
    SRCS
        "src/agent_debug.c"
        "src/agent_http.c"
        "src/agent_shot.c"
        "src/agent_ui.c"
        "src/agent_touch.c"
        "src/agent_log.c"
        "src/agent_events.c"
        "src/agent_ota.c"
    INCLUDE_DIRS "include"
    PRIV_INCLUDE_DIRS "src"
    REQUIRES esp_http_server esp_http_client app_update mbedtls esp_timer
             esp_partition esp_app_format lvgl__lvgl espressif__esp_new_jpeg
             ota_engine
)

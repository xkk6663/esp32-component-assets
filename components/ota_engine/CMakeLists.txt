# ota_engine — 可复用双槽 OTA 引擎
#
# 不依赖 main/、agent_debug、LVGL、HTTP server。
idf_component_register(
    SRCS "src/ota_engine.c"
    INCLUDE_DIRS "include"
    REQUIRES esp_http_client app_update esp_partition esp_app_format mbedtls
)

/*
 * ota_engine.c — 双槽 OTA 引擎实现
 *
 * 只依赖 ESP-IDF：esp_http_client / app_update / esp_partition / PSA crypto。
 * 与 agent_debug、LVGL、HTTP server 完全解耦。
 */
#include "ota_engine.h"

#include <stdio.h>
#include <string.h>

#include "esp_app_desc.h"
#include "esp_heap_caps.h"
#include "esp_http_client.h"
#include "esp_log.h"
#include "esp_ota_ops.h"
#include "esp_partition.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "psa/crypto.h"
#include "sdkconfig.h"

static const char *TAG = "OTA_ENGINE";

#define OTA_MAX_BYTES (4800 * 1024)
#define OTA_IO_CHUNK  4096

static volatile bool s_abort;
static ota_engine_status_t s_status;
static char s_url[192];
static uint8_t s_sha_wanted[32];

static void set_stage(const char *stage)
{
    snprintf(s_status.stage, sizeof(s_status.stage), "%s", stage ? stage : "?");
}

static void fail_job(int err, const char *stage)
{
    s_status.err = err;
    set_stage(stage);
    s_status.busy = false;
    s_status.done = true;
    ESP_LOGE(TAG, "failed: %s (%d)", s_status.stage, err);
}

static int hex_nibble(char c)
{
    if (c >= '0' && c <= '9') return c - '0';
    if (c >= 'a' && c <= 'f') return c - 'a' + 10;
    if (c >= 'A' && c <= 'F') return c - 'A' + 10;
    return -1;
}

static int hex_to_bin(const char *hex, uint8_t *out, size_t out_len)
{
    if (!hex || !out || strlen(hex) != out_len * 2) {
        return -1;
    }
    for (size_t i = 0; i < out_len; i++) {
        int hi = hex_nibble(hex[i * 2]);
        int lo = hex_nibble(hex[i * 2 + 1]);
        if (hi < 0 || lo < 0) {
            return -1;
        }
        out[i] = (uint8_t)((hi << 4) | lo);
    }
    return 0;
}

static void bin_to_hex(const uint8_t *in, size_t n, char *out, size_t out_len)
{
    static const char *digits = "0123456789abcdef";
    if (!out || out_len < n * 2 + 1) {
        return;
    }
    for (size_t i = 0; i < n; i++) {
        out[i * 2] = digits[in[i] >> 4];
        out[i * 2 + 1] = digits[in[i] & 0x0f];
    }
    out[n * 2] = '\0';
}

static const esp_partition_t *find_ota_slot(const char *label)
{
    if (!label) {
        return NULL;
    }
    const esp_partition_t *p =
        esp_partition_find_first(ESP_PARTITION_TYPE_APP, ESP_PARTITION_SUBTYPE_APP_OTA_0, NULL);
    if (p && strcmp(p->label, label) == 0) {
        return p;
    }
    p = esp_partition_find_first(ESP_PARTITION_TYPE_APP, ESP_PARTITION_SUBTYPE_APP_OTA_1, NULL);
    if (p && strcmp(p->label, label) == 0) {
        return p;
    }
    return NULL;
}

static bool image_is_pending(const esp_partition_t *p)
{
    esp_ota_img_states_t st;
    return p && esp_ota_get_state_partition(p, &st) == ESP_OK &&
           st == ESP_OTA_IMG_PENDING_VERIFY;
}

static void ota_task(void *arg)
{
    (void)arg;
    uint8_t *buf = heap_caps_malloc(OTA_IO_CHUNK, MALLOC_CAP_INTERNAL);
    if (!buf) {
        fail_job(ESP_ERR_NO_MEM, "buf");
        vTaskDelete(NULL);
        return;
    }

    const esp_partition_t *target = esp_ota_get_next_update_partition(NULL);
    if (!target) {
        heap_caps_free(buf);
        fail_job(ESP_ERR_NOT_FOUND, "no-slot");
        vTaskDelete(NULL);
        return;
    }
    snprintf(s_status.target, sizeof(s_status.target), "%s", target->label);

    esp_err_t e = ESP_OK;
    int fail_err = ESP_FAIL;
    const char *fail_stage = "fail";
    esp_ota_handle_t handle = 0;
    bool ended = false;
    esp_http_client_handle_t cli = NULL;

    set_stage("begin");
    e = esp_ota_begin(target, s_status.total, &handle);
    if (e != ESP_OK) {
        fail_err = (int)e;
        fail_stage = "ota_begin";
        goto fail;
    }

    esp_http_client_config_t cfg = {
        .url = s_url,
        .timeout_ms = 20000,
        .buffer_size = 4096,
        .buffer_size_tx = 1024,
        .keep_alive_enable = false,
    };

    cli = esp_http_client_init(&cfg);
    if (!cli) {
        fail_err = ESP_FAIL;
        fail_stage = "http_init";
        goto fail;
    }

    set_stage("connect");
    e = esp_http_client_open(cli, 0);
    if (e != ESP_OK) {
        fail_err = (int)e;
        fail_stage = "connect";
        goto fail;
    }
    esp_http_client_fetch_headers(cli);
    int code = esp_http_client_get_status_code(cli);
    int clen = esp_http_client_get_content_length(cli);
    if (code != 200) {
        fail_err = code;
        fail_stage = "http_status";
        goto fail;
    }
    if (clen > 0 && (size_t)clen != s_status.total) {
        ESP_LOGW(TAG, "content-length %d != declared %u", clen, (unsigned)s_status.total);
        fail_err = ESP_ERR_INVALID_SIZE;
        fail_stage = "size-mismatch";
        goto fail;
    }

    set_stage("transfer");
    while (s_status.got < s_status.total) {
        if (s_abort) {
            fail_err = ESP_ERR_INVALID_STATE;
            fail_stage = "aborted";
            goto fail;
        }
        size_t left = s_status.total - s_status.got;
        int want = (int)(left < OTA_IO_CHUNK ? left : OTA_IO_CHUNK);
        int n = esp_http_client_read(cli, (char *)buf, want);
        if (n <= 0) {
            fail_err = ESP_FAIL;
            fail_stage = "transfer";
            goto fail;
        }
        e = esp_ota_write(handle, buf, (size_t)n);
        if (e != ESP_OK) {
            fail_err = (int)e;
            fail_stage = "ota_write";
            goto fail;
        }
        s_status.got += (size_t)n;
    }

    esp_http_client_close(cli);
    esp_http_client_cleanup(cli);
    cli = NULL;

    set_stage("end");
    e = esp_ota_end(handle);
    ended = true;
    if (e != ESP_OK) {
        fail_err = (int)e;
        fail_stage = "ota_end";
        goto fail;
    }

    /* 回读整个目标分区再算 SHA：收流缓冲在写 flash 后不保证仍是原内容。 */
    set_stage("sha");
    psa_status_t ps = psa_crypto_init();
    if (ps != PSA_SUCCESS) {
        fail_err = ESP_FAIL;
        fail_stage = "psa-init";
        goto fail;
    }
    psa_hash_operation_t hash = PSA_HASH_OPERATION_INIT;
    ps = psa_hash_setup(&hash, PSA_ALG_SHA_256);
    if (ps != PSA_SUCCESS) {
        fail_err = ESP_FAIL;
        fail_stage = "sha-setup";
        goto fail;
    }
    for (size_t off = 0; off < s_status.total;) {
        size_t n = s_status.total - off < OTA_IO_CHUNK ? s_status.total - off : OTA_IO_CHUNK;
        e = esp_partition_read(target, off, buf, n);
        if (e != ESP_OK) {
            psa_hash_abort(&hash);
            fail_err = (int)e;
            fail_stage = "sha-read";
            goto fail;
        }
        if (psa_hash_update(&hash, buf, n) != PSA_SUCCESS) {
            psa_hash_abort(&hash);
            fail_err = ESP_FAIL;
            fail_stage = "sha-update";
            goto fail;
        }
        off += n;
    }
    uint8_t digest[32];
    size_t dlen = 0;
    ps = psa_hash_finish(&hash, digest, sizeof(digest), &dlen);
    if (ps != PSA_SUCCESS || dlen != sizeof(digest)) {
        fail_err = ESP_FAIL;
        fail_stage = "sha";
        goto fail;
    }
    bin_to_hex(digest, sizeof(digest), s_status.sha_calc, sizeof(s_status.sha_calc));
    if (memcmp(digest, s_sha_wanted, sizeof(digest)) != 0) {
        ESP_LOGE(TAG, "sha mismatch: calc=%s want=%s", s_status.sha_calc, s_status.sha_want);
        fail_err = ESP_ERR_INVALID_CRC;
        fail_stage = "sha-mismatch";
        goto fail;
    }
    ESP_LOGI(TAG, "sha ok: %s", s_status.sha_calc);

    if (s_status.version[0]) {
        esp_app_desc_t d;
        if (esp_ota_get_partition_description(target, &d) != ESP_OK) {
            fail_err = ESP_ERR_NOT_FOUND;
            fail_stage = "version";
            goto fail;
        }
        if (strncmp(d.version, s_status.version, sizeof(s_status.version)) != 0) {
            ESP_LOGW(TAG, "version mismatch: want %s got %s", s_status.version, d.version);
            fail_err = ESP_ERR_INVALID_VERSION;
            fail_stage = "version-mismatch";
            goto fail;
        }
    }

    set_stage("set-boot");
    e = esp_ota_set_boot_partition(target);
    if (e != ESP_OK) {
        fail_err = (int)e;
        fail_stage = "set_boot";
        goto fail;
    }

    s_status.err = 0;
    s_status.busy = false;
    s_status.done = true;
    set_stage("success");
    ESP_LOGI(TAG, "OTA ok -> %s, reboot to apply", target->label);

fail:
    if (cli) {
        esp_http_client_close(cli);
        esp_http_client_cleanup(cli);
    }
    if (handle && !ended) {
        esp_ota_abort(handle);
    }
    if (fail_stage && strcmp(fail_stage, "fail") != 0) {
        fail_job(fail_err, fail_stage);
    }
    heap_caps_free(buf);
    vTaskDelete(NULL);
}

esp_err_t ota_engine_init(void)
{
    memset(&s_status, 0, sizeof(s_status));
    set_stage("idle");
    s_status.err = 0;
    s_status.busy = false;
    s_status.done = false;
    s_abort = false;
#ifdef CONFIG_BOOTLOADER_APP_ROLLBACK_ENABLE
    ESP_LOGI(TAG, "rollback enabled");
#else
    ESP_LOGW(TAG, "CONFIG_BOOTLOADER_APP_ROLLBACK_ENABLE is off");
#endif
    return ESP_OK;
}

esp_err_t ota_engine_start(const char *url, size_t size,
                           const char *sha256_hex, const char *version)
{
    if (s_status.busy) {
        return ESP_ERR_INVALID_STATE;
    }
    if (!url || !sha256_hex || size == 0 || size > OTA_MAX_BYTES) {
        return ESP_ERR_INVALID_ARG;
    }
    if (strncmp(url, "http://", 7) != 0 && strncmp(url, "https://", 8) != 0) {
        return ESP_ERR_INVALID_ARG;
    }
    uint8_t sha[32];
    if (hex_to_bin(sha256_hex, sha, sizeof(sha)) != 0) {
        return ESP_ERR_INVALID_ARG;
    }

    const esp_partition_t *target = esp_ota_get_next_update_partition(NULL);
    if (!target) {
        return ESP_ERR_NOT_FOUND;
    }
    if (size > target->size) {
        return ESP_ERR_INVALID_SIZE;
    }
    if (image_is_pending(esp_ota_get_running_partition()) ||
        image_is_pending(target)) {
        return ESP_ERR_INVALID_STATE;
    }

    memset(&s_status, 0, sizeof(s_status));
    snprintf(s_status.version, sizeof(s_status.version), "%s", version ? version : "");
    s_status.total = size;
    s_status.busy = true;
    s_status.done = false;
    s_status.err = 0;
    snprintf(s_status.sha_want, sizeof(s_status.sha_want), "%s", sha256_hex);
    memcpy(s_sha_wanted, sha, sizeof(s_sha_wanted));
    snprintf(s_url, sizeof(s_url), "%s", url);
    set_stage("queue");
    s_abort = false;

    if (xTaskCreate(ota_task, "ota_engine", 8192, NULL, 5, NULL) != pdPASS) {
        s_status.busy = false;
        s_status.done = true;
        s_status.err = ESP_ERR_NO_MEM;
        set_stage("task-create");
        return ESP_ERR_NO_MEM;
    }
    return ESP_OK;
}

void ota_engine_get_status(ota_engine_status_t *out)
{
    if (out) {
        *out = s_status;
    }
}

esp_err_t ota_engine_abort(void)
{
    if (!s_status.busy) {
        return ESP_ERR_INVALID_STATE;
    }
    s_abort = true;
    return ESP_OK;
}

esp_err_t ota_engine_switch(const char *slot, const char *version)
{
    if (s_status.busy) {
        return ESP_ERR_INVALID_STATE;
    }
    const esp_partition_t *p = find_ota_slot(slot);
    if (!p) {
        return ESP_ERR_NOT_FOUND;
    }
    if (p == esp_ota_get_running_partition()) {
        return ESP_ERR_INVALID_STATE;
    }
    esp_app_desc_t d;
    if (esp_ota_get_partition_description(p, &d) != ESP_OK) {
        return ESP_ERR_NOT_FOUND;
    }
    if (version && version[0] && strcmp(d.version, version) != 0) {
        return ESP_ERR_INVALID_VERSION;
    }
    return esp_ota_set_boot_partition(p);
}

esp_err_t ota_engine_mark_valid(void)
{
    const esp_partition_t *run = esp_ota_get_running_partition();
    if (run && image_is_pending(run)) {
        return esp_ota_mark_app_valid_cancel_rollback();
    }
    return ESP_OK;
}

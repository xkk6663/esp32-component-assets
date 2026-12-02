/*
 * agent_ota.c — agent_debug 的 OTA HTTP 适配层
 *
 * 本文件只做：参数校验 + JSON 状态 + agent 事件。具体升级实现由应用通过
 * agent_debug_ota_backend_t 注入；agent_debug 不依赖 ota_engine 或任何其他
 * xkk6663 命名空间组件。
 */
#include "agent_internal.h"

#include <stdio.h>
#include <string.h>

#include "esp_app_desc.h"
#include "esp_log.h"
#include "esp_ota_ops.h"
#include "esp_partition.h"

static const agent_debug_ota_backend_t *ota_backend(void)
{
    return g_ag.port.ota;
}

static const esp_partition_t *slot0(void)
{
    return esp_partition_find_first(ESP_PARTITION_TYPE_APP, ESP_PARTITION_SUBTYPE_APP_OTA_0, NULL);
}

static const esp_partition_t *slot1(void)
{
    return esp_partition_find_first(ESP_PARTITION_TYPE_APP, ESP_PARTITION_SUBTYPE_APP_OTA_1, NULL);
}

static const esp_partition_t *slot_by_label(const char *label)
{
    if (!label) {
        return NULL;
    }
    const esp_partition_t *p = slot0();
    if (p && strcmp(p->label, label) == 0) {
        return p;
    }
    p = slot1();
    if (p && strcmp(p->label, label) == 0) {
        return p;
    }
    return NULL;
}

static void slot_json(jb_t *j, const esp_partition_t *p, const char *running_label)
{
    jb_raw(j, "{\"label\":");
    jb_str(j, p ? p->label : "?");
    jb_raw(j, ",\"running\":");
    jb_printf(j, "%d", (p && running_label && strcmp(p->label, running_label) == 0) ? 1 : 0);

    esp_app_desc_t d;
    if (p && esp_ota_get_partition_description(p, &d) == ESP_OK) {
        jb_raw(j, ",\"ver\":");
        jb_str(j, d.version);
        jb_raw(j, ",\"build\":");
        char b[40];
        snprintf(b, sizeof(b), "%s %s", d.date, d.time);
        jb_str(j, b);
    } else {
        jb_raw(j, ",\"ver\":");
        jb_str(j, "");
    }

    esp_ota_img_states_t st;
    jb_raw(j, ",\"state\":");
    if (p && esp_ota_get_state_partition(p, &st) == ESP_OK) {
        const char *n = st == ESP_OTA_IMG_NEW ? "new"
                       : st == ESP_OTA_IMG_PENDING_VERIFY ? "pending"
                       : st == ESP_OTA_IMG_VALID ? "valid"
                       : st == ESP_OTA_IMG_INVALID ? "invalid"
                       : st == ESP_OTA_IMG_ABORTED ? "aborted" : "?";
        jb_str(j, n);
    } else {
        jb_str(j, "none");
    }
    jb_raw(j, "}");
}

esp_err_t ag_ota_status_req(httpd_req_t *req)
{
    char buf[1024];
    jb_t j;
    jb_init(&j, buf, sizeof(buf));

    const esp_partition_t *run = esp_ota_get_running_partition();
    const esp_partition_t *next = esp_ota_get_next_update_partition(NULL);
    const agent_debug_ota_backend_t *be = ota_backend();
    if (!be || !be->status) {
        return ag_err(req, 501, "ota backend not installed");
    }
    agent_debug_ota_status_t st = {0};
    be->status(&st);

    jb_raw(&j, "{\"ok\":true,\"running\":");
    jb_str(&j, run ? run->label : "?");
    jb_raw(&j, ",\"next\":");
    jb_str(&j, next ? next->label : "?");

    bool pending = false;
    if (run) {
        esp_ota_img_states_t s;
        if (esp_ota_get_state_partition(run, &s) == ESP_OK && s == ESP_OTA_IMG_PENDING_VERIFY) {
            pending = true;
        }
    }
    jb_raw(&j, ",\"pending_verify\":");
    jb_printf(&j, "%d", (int)pending);
    jb_raw(&j, ",\"rollback_enabled\":");
#ifdef CONFIG_BOOTLOADER_APP_ROLLBACK_ENABLE
    jb_raw(&j, "1");
#else
    jb_raw(&j, "0");
#endif
    jb_raw(&j, ",\"slots\":[");
    slot_json(&j, slot0(), run ? run->label : NULL);
    jb_raw(&j, ",");
    slot_json(&j, slot1(), run ? run->label : NULL);
    jb_raw(&j, "],\"job\":{\"busy\":");
    jb_printf(&j, "%d", (int)st.busy);
    jb_raw(&j, ",\"stage\":");
    jb_str(&j, st.stage);
    jb_raw(&j, ",\"target\":");
    jb_str(&j, st.target);
    jb_raw(&j, ",\"got\":");
    jb_printf(&j, "%u", (unsigned)st.got);
    jb_raw(&j, ",\"total\":");
    jb_printf(&j, "%u", (unsigned)st.total);
    jb_raw(&j, ",\"sha_calc\":");
    jb_str(&j, st.sha_calc);
    jb_raw(&j, ",\"sha_want\":");
    jb_str(&j, st.sha_want);
    jb_raw(&j, ",\"err\":");
    jb_printf(&j, "%d", st.err);
    jb_raw(&j, ",\"done\":");
    jb_printf(&j, "%d", (int)st.done);
    jb_raw(&j, "}}");
    return ag_json_send(req, 200, buf);
}

esp_err_t ag_ota_start_req(httpd_req_t *req)
{
    if (!ag_write_guard(req)) {
        return ESP_OK;
    }
    if (!g_ag.cfg.enable_ota) {
        return ag_err(req, 501, "ota disabled in cfg");
    }
    const agent_debug_ota_backend_t *be = ota_backend();
    if (!be || !be->start) {
        return ag_err(req, 501, "ota backend not installed");
    }
    if (g_ag.port.net_ready && !g_ag.port.net_ready()) {
        return ag_err(req, 409, "STA not online; cannot pull image");
    }

    char url[192] = "";
    char sha[80] = "";
    char ver[40] = "";
    ag_q_str(req, "url", url, sizeof(url));
    ag_q_str(req, "sha", sha, sizeof(sha));
    ag_q_str(req, "ver", ver, sizeof(ver));
    int size = ag_q_int(req, "size", 0);

    if (!url[0] || size <= 0) {
        return ag_err(req, 400, "url and size required");
    }

    esp_err_t e = be->start(url, (size_t)size, sha, ver);
    switch (e) {
    case ESP_OK:
        ag_events_push("ota", "start");
        return ag_json_send(req, 202,
            "{\"ok\":true,\"accepted\":true,\"target\":\"next\",\"poll\":\"/api/ota/status\"}");
    case ESP_ERR_INVALID_ARG:
        return ag_err(req, 400, "url/size/sha invalid (sha needs 64 hex chars)");
    case ESP_ERR_INVALID_SIZE:
        return ag_err(req, 400, "image larger than target slot");
    case ESP_ERR_NOT_FOUND:
        return ag_err(req, 404, "no OTA slot");
    case ESP_ERR_NOT_SUPPORTED:
        return ag_err(req, 501, "ota backend does not support start");
    case ESP_ERR_INVALID_STATE:
        return ag_err(req, 409, "ota busy or image pending verify");
    default:
        return ag_err(req, 500, "ota backend start: %s", esp_err_to_name(e));
    }
}

esp_err_t ag_ota_abort_req(httpd_req_t *req)
{
    if (!ag_write_guard(req)) {
        return ESP_OK;
    }
    const agent_debug_ota_backend_t *be = ota_backend();
    if (!be || !be->abort) {
        return ag_err(req, 501, "ota backend not installed");
    }
    esp_err_t e = be->abort();
    if (e != ESP_OK) {
        return ag_err(req, 409, "no ota in progress");
    }
    ag_events_push("ota", "abort");
    return ag_json_send(req, 202, "{\"ok\":true,\"aborting\":true}");
}

esp_err_t ag_ota_switch_req(httpd_req_t *req)
{
    if (!ag_write_guard(req)) {
        return ESP_OK;
    }
    char slot[16] = "";
    char ver[40] = "";
    ag_q_str(req, "slot", slot, sizeof(slot));
    ag_q_str(req, "ver", ver, sizeof(ver));

    const agent_debug_ota_backend_t *be = ota_backend();
    if (!be || !be->switch_slot) {
        return ag_err(req, 501, "ota backend not installed");
    }
    esp_err_t e = be->switch_slot(slot, ver);
    if (e != ESP_OK) {
        switch (e) {
        case ESP_ERR_NOT_FOUND:
            return ag_err(req, 404, "slot must be ota_0|ota_1 with a valid app image");
        case ESP_ERR_INVALID_STATE:
            return ag_err(req, 409, "already running %s or ota busy", slot);
        case ESP_ERR_INVALID_VERSION:
            return ag_err(req, 409, "version mismatch for %s", slot);
        default:
            return ag_err(req, 500, "set_boot: %s", esp_err_to_name(e));
        }
    }

    const esp_partition_t *p = slot_by_label(slot);
    esp_app_desc_t d;
    if (!p || esp_ota_get_partition_description(p, &d) != ESP_OK) {
        return ag_err(req, 500, "image description lost after switch");
    }

    ag_events_push("ota", "switch");
    char buf[256];
    jb_t j;
    jb_init(&j, buf, sizeof(buf));
    jb_raw(&j, "{\"ok\":true,\"next\":");
    jb_str(&j, slot);
    jb_raw(&j, ",\"ver\":");
    jb_str(&j, d.version);
    jb_raw(&j, ",\"reboot_required\":true}");
    return ag_json_send(req, 200, buf);
}

void ag_ota_init(void)
{
    const agent_debug_ota_backend_t *be = ota_backend();
    if (be && be->init) {
        esp_err_t e = be->init();
        if (e != ESP_OK) {
            ESP_LOGW("agent_ota", "ota backend init failed: %s", esp_err_to_name(e));
        }
    }
}

void ag_ota_tick(void)
{
    /* 任务自己收尾；这里保留钩子，不与 agent 主循环耦合。 */
}

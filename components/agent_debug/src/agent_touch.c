/*
 * agent_touch.c — 把触摸注入包在原有 indev read_cb 外面
 *
 * 不新开第二个 pointer indev：多设备会抢 LVGL 的 indev 状态，事件语义也会乱。
 * 注入期间完全由本模块生产帧；注入结束立刻回落到真实 GT1151。
 */
#include "agent_internal.h"

#include <string.h>

#include "esp_log.h"
#include "freertos/FreeRTOS.h"

static const char *TAG = "AGENT_TOUCH";

static lv_indev_read_cb_t s_orig_read;
static portMUX_TYPE s_mtx = portMUX_INITIALIZER_UNLOCKED;

static void ag_touch_read(lv_indev_t *indev, lv_indev_data_t *data);

static struct {
    bool active;
    bool started;
    bool finished;
    int kind;              /* 0 tap/long, 2 drag */
    int x0, y0, x1, y1;
    int hold, dur;
    uint32_t t0;
    bool pressed;
    int x, y;
} s_inj;

void ag_touch_install(lv_indev_t *indev)
{
    if (!indev) {
        ESP_LOGW(TAG, "no indev; touch injection disabled");
        return;
    }
    s_orig_read = lv_indev_get_read_cb(indev);
    lv_indev_set_read_cb(indev, ag_touch_read);
    ESP_LOGI(TAG, "installed, orig=%p", (void *)s_orig_read);
}

static void ag_touch_read(lv_indev_t *indev, lv_indev_data_t *data)
{
    uint32_t now = ag_ms();
    bool pressed = false;
    bool owned = false;   /* 这一帧由注入器负责，不再问真实触摸 */
    int x = 0, y = 0;

    portENTER_CRITICAL(&s_mtx);
    if (s_inj.active) {
        owned = true;
        if (!s_inj.started) {
            s_inj.started = true;
            s_inj.t0 = now;
        }
        uint32_t el = now - s_inj.t0;
        if (s_inj.kind == 2) {
            int d = s_inj.dur > 0 ? s_inj.dur : 1;
            int t = (int)(el < (uint32_t)d ? el : (uint32_t)d);
            x = s_inj.x0 + (s_inj.x1 - s_inj.x0) * t / d;
            y = s_inj.y0 + (s_inj.y1 - s_inj.y0) * t / d;
            pressed = el < (uint32_t)d;
            if (el >= (uint32_t)d) {
                s_inj.active = false;
                s_inj.finished = true;
            }
        } else {
            x = s_inj.x0;
            y = s_inj.y0;
            pressed = el < (uint32_t)s_inj.hold;
            if (el >= (uint32_t)s_inj.hold) {
                s_inj.active = false;
                s_inj.finished = true;
            }
        }
        s_inj.pressed = pressed;
        s_inj.x = x;
        s_inj.y = y;
    } else if (s_inj.finished) {
        /* 再补一帧 RELEASED，确保 LVGL 判定为一次完整点击 */
        s_inj.finished = false;
        owned = true;
        pressed = false;
        x = s_inj.x;
        y = s_inj.y;
    }
    portEXIT_CRITICAL(&s_mtx);

    if (owned) {
        data->state = pressed ? LV_INDEV_STATE_PRESSED : LV_INDEV_STATE_RELEASED;
        data->point.x = (lv_coord_t)x;
        data->point.y = (lv_coord_t)y;
        data->continue_reading = false;
        return;
    }

    if (s_orig_read) {
        s_orig_read(indev, data);
    } else {
        data->state = LV_INDEV_STATE_RELEASED;
        data->continue_reading = false;
    }
}

int ag_touch_inject(int kind, int x, int y, int x2, int y2, int hold_ms, int dur_ms)
{
    if (kind != 0 && kind != 1 && kind != 2) {
        return -1;
    }
    if (x < 0 || y < 0 || x >= g_ag.w || y >= g_ag.h) {
        return -1;
    }
    portENTER_CRITICAL(&s_mtx);
    bool was_active = s_inj.active || s_inj.finished;
    if (!was_active) {
        s_inj.active = true;
        s_inj.started = false;
        s_inj.finished = false;
        s_inj.kind = kind == 2 ? 2 : 0;
        s_inj.x0 = x;
        s_inj.y0 = y;
        s_inj.x1 = x2;
        s_inj.y1 = y2;
        s_inj.hold = hold_ms < 0 ? 40 : (hold_ms > 3000 ? 3000 : hold_ms);
        s_inj.dur = dur_ms < 20 ? 20 : (dur_ms > 5000 ? 5000 : dur_ms);
        s_inj.pressed = false;
        s_inj.x = x;
        s_inj.y = y;
    }
    portEXIT_CRITICAL(&s_mtx);
    if (was_active) {
        return -1;
    }
    ESP_LOGI(TAG, "inject kind=%d (%d,%d)->(%d,%d) hold=%d dur=%d",
             kind, x, y, x2, y2, hold_ms, dur_ms);
    return 0;
}

bool ag_touch_busy(void)
{
    portENTER_CRITICAL(&s_mtx);
    bool b = s_inj.active || s_inj.finished;
    portEXIT_CRITICAL(&s_mtx);
    return b;
}

/*
 * agent_ui.c — 对象树 / 语义动作 / hit-test / lint
 *
 * 定位策略双通道：
 *   path  "#0/2/1"   从 screen 逐级 lv_obj_get_child，不依赖对象名，永远可用
 *   name  "btn_play" lv_obj_find_by_name，需要 main 侧给关键控件 set_name
 */
#include "agent_internal.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "esp_heap_caps.h"
#include "esp_log.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"

static const char *TAG = "AGENT_UI";

/* ======================= 类名 ======================= */

/*
 * LVGL 9.6 把 lv_obj_class_t 结构体移进了私有头，public 侧拿不到 ->name。
 * 这里用公开的 class 指针表反查，编译安全、无私有依赖。
 */
typedef struct {
    const lv_obj_class_t *cls;
    const char *name;
} cls_ent_t;

static const cls_ent_t s_classes[] = {
    {&lv_obj_class, "obj"},
#if LV_USE_BUTTON
    {&lv_button_class, "button"},
#endif
#if LV_USE_LABEL
    {&lv_label_class, "label"},
#endif
#if LV_USE_IMAGE
    {&lv_image_class, "image"},
#endif
#if LV_USE_LINE
    {&lv_line_class, "line"},
#endif
#if LV_USE_SLIDER
    {&lv_slider_class, "slider"},
#endif
#if LV_USE_BAR
    {&lv_bar_class, "bar"},
#endif
#if LV_USE_ARC
    {&lv_arc_class, "arc"},
#endif
#if LV_USE_SWITCH
    {&lv_switch_class, "switch"},
#endif
#if LV_USE_CHECKBOX
    {&lv_checkbox_class, "checkbox"},
#endif
#if LV_USE_DROPDOWN
    {&lv_dropdown_class, "dropdown"},
#endif
#if LV_USE_ROLLER
    {&lv_roller_class, "roller"},
#endif
#if LV_USE_TEXTAREA
    {&lv_textarea_class, "textarea"},
#endif
#if LV_USE_KEYBOARD
    {&lv_keyboard_class, "keyboard"},
#endif
#if LV_USE_CHART
    {&lv_chart_class, "chart"},
#endif
#if LV_USE_TABLE
    {&lv_table_class, "table"},
#endif
#if LV_USE_CANVAS
    {&lv_canvas_class, "canvas"},
#endif
#if LV_USE_LIST
    {&lv_list_class, "list"},
#endif
#if LV_USE_BUTTONMATRIX
    {&lv_buttonmatrix_class, "buttonmatrix"},
#endif
#if LV_USE_TABVIEW
    {&lv_tabview_class, "tabview"},
#endif
#if LV_USE_MENU
    {&lv_menu_class, "menu"},
#endif
#if LV_USE_MSGBOX
    {&lv_msgbox_class, "msgbox"},
#endif
#if LV_USE_SPINBOX
    {&lv_spinbox_class, "spinbox"},
#endif
#if LV_USE_SPINNER
    {&lv_spinner_class, "spinner"},
#endif
#if LV_USE_CALENDAR
    {&lv_calendar_class, "calendar"},
#endif
#if LV_USE_COLORWHEEL
    {&lv_colorwheel_class, "colorwheel"},
#endif
#if LV_USE_LED
    {&lv_led_class, "led"},
#endif
#if LV_USE_SCALE
    {&lv_scale_class, "scale"},
#endif
#if LV_USE_WIN
    {&lv_win_class, "win"},
#endif
};

const char *ag_class_name(const lv_obj_t *o)
{
    if (!o) {
        return "?";
    }
    const lv_obj_class_t *c = lv_obj_get_class(o);   /* 精确类，不含继承 */
    for (size_t i = 0; i < sizeof(s_classes) / sizeof(s_classes[0]); i++) {
        if (c == s_classes[i].cls) {
            return s_classes[i].name;
        }
    }
    return "?";
}

/* LV_USE_OBJ_NAME 关闭时 lv_obj_get_name/find_by_name 根本不存在，这里统一兜底 */
static const char *ag_obj_name(const lv_obj_t *o)
{
#if LV_USE_OBJ_NAME
    const char *n = lv_obj_get_name(o);
    return n ? n : "";
#else
    (void)o;
    return "";
#endif
}

/* ======================= path 解析 ======================= */

lv_obj_t *ag_obj_by_path(lv_obj_t *root, const char *path)
{
    if (!root || !path) {
        return NULL;
    }
    while (*path == ' ' || *path == '/') {
        path++;
    }
    if (strcmp(path, "#") == 0 || strcmp(path, "root") == 0 || path[0] == 0) {
        return root;
    }
    if (*path == '#') {
        path++;
        while (*path == '/') {
            path++;
        }
    }
    lv_obj_t *cur = root;
    while (*path && cur) {
        char *end = NULL;
        long idx = strtol(path, &end, 10);
        if (end == path || idx < 0) {
            return NULL;
        }
        if ((uint32_t)idx >= lv_obj_get_child_count(cur)) {
            return NULL;
        }
        cur = lv_obj_get_child(cur, (int32_t)idx);
        path = end;
        while (*path == '/') {
            path++;
        }
    }
    return cur;
}

/* ======================= 参数解析 ======================= */

static lv_obj_t *resolve(httpd_req_t *req, bool *by_name)
{
    char path[96] = "";
    char name[48] = "";
    ag_q_str(req, "path", path, sizeof(path));
    ag_q_str(req, "name", name, sizeof(name));

    lv_obj_t *o = NULL;
    if (path[0]) {
        o = ag_obj_by_path(g_ag.root, path);
        if (by_name) *by_name = false;
    } else if (name[0]) {
#if LV_USE_OBJ_NAME
        o = lv_obj_find_by_name(g_ag.root, name);
        if (!o) {
            o = lv_obj_find_by_name(NULL, name);   /* 退化为全树搜索 */
        }
#endif
        if (by_name) *by_name = true;
    }
    return o;
}

/* ======================= tree ======================= */

/* 单节点最坏长度（长 name/txt 转义后）约 300 字节；留 512 保证节点一旦开写必能收尾 */
#define NODE_RESERVE 512

static bool node_json(jb_t *j, lv_obj_t *o, const char *path, int depth)
{
    if (j->ovf || j->len + NODE_RESERVE > j->cap) {
        return false;
    }
    lv_area_t a;
    lv_obj_get_coords(o, &a);
    /* 只报显式命名；不再在 HTTP 任务里跑 lv_obj_get_name_resolved。
     * 后者会在深层/大量控件时吃栈并放大 tree 的递归开销，未命名控件用 path 定位即可。 */
    const char *name = ag_obj_name(o);

    jb_raw(j, "{\"path\":");
    jb_str(j, path);
    jb_raw(j, ",\"name\":");
    jb_str(j, name ? name : "");
    jb_raw(j, ",\"cls\":");
    jb_str(j, ag_class_name(o));
    jb_raw(j, ",\"x\":");
    jb_printf(j, "%d", (int)a.x1);
    jb_raw(j, ",\"y\":");
    jb_printf(j, "%d", (int)a.y1);
    jb_raw(j, ",\"w\":");
    jb_printf(j, "%d", (int)lv_area_get_width(&a));
    jb_raw(j, ",\"h\":");
    jb_printf(j, "%d", (int)lv_area_get_height(&a));
    jb_raw(j, ",\"hid\":");
    jb_printf(j, "%d", (int)lv_obj_has_flag(o, LV_OBJ_FLAG_HIDDEN));
    jb_raw(j, ",\"clk\":");
    jb_printf(j, "%d", (int)lv_obj_has_flag(o, LV_OBJ_FLAG_CLICKABLE));
    jb_raw(j, ",\"vis\":");
    jb_printf(j, "%d", (int)lv_obj_is_visible(o));

    char txt[64] = "";
    if (lv_obj_check_type(o, &lv_label_class)) {
        snprintf(txt, sizeof(txt), "%s", lv_label_get_text(o) ? lv_label_get_text(o) : "");
    } else if (lv_obj_check_type(o, &lv_textarea_class)) {
        snprintf(txt, sizeof(txt), "%s", lv_textarea_get_text(o) ? lv_textarea_get_text(o) : "");
    } else if (lv_obj_check_type(o, &lv_button_class)) {
        lv_obj_t *l = lv_obj_get_child(o, 0);
        if (l && lv_obj_check_type(l, &lv_label_class)) {
            snprintf(txt, sizeof(txt), "%s", lv_label_get_text(l) ? lv_label_get_text(l) : "");
        }
    }
    if (txt[0]) {
        jb_raw(j, ",\"txt\":");
        jb_str(j, txt);
    }
    if (lv_obj_check_type(o, &lv_slider_class)) {
        jb_raw(j, ",\"val\":");
        jb_printf(j, "%d", (int)lv_slider_get_value(o));
    } else if (lv_obj_check_type(o, &lv_bar_class)) {
        jb_raw(j, ",\"val\":");
        jb_printf(j, "%d", (int)lv_bar_get_value(o));
    } else if (lv_obj_check_type(o, &lv_arc_class)) {
        jb_raw(j, ",\"val\":");
        jb_printf(j, "%d", (int)lv_arc_get_value(o));
    } else if (lv_obj_check_type(o, &lv_dropdown_class)) {
        jb_raw(j, ",\"sel\":");
        jb_printf(j, "%d", (int)lv_dropdown_get_selected(o));
    }

    bool full = true;
    uint32_t n = lv_obj_get_child_count(o);
    if (n && depth < 8) {
        jb_raw(j, ",\"kids\":[");
        uint32_t emitted = 0;
        for (uint32_t i = 0; i < n; i++) {
            if (j->len + NODE_RESERVE > j->cap) {
                full = false;
                break;
            }
            char cp[96];
            snprintf(cp, sizeof(cp), "%s/%u", strcmp(path, "#") == 0 ? "#" : path, (unsigned)i);
            if (emitted++) {
                jb_raw(j, ",");
            }
            if (!node_json(j, lv_obj_get_child(o, (int32_t)i), cp, depth + 1)) {
                full = false;
                break;
            }
        }
        jb_raw(j, "]");
    }
    jb_raw(j, "}");
    return full;
}

esp_err_t ag_ui_tree(httpd_req_t *req)
{
    char *buf = heap_caps_malloc(49152, MALLOC_CAP_SPIRAM);
    if (!buf) {
        return ag_err(req, 500, "no mem for tree");
    }
    if (!ag_lock(1000)) {
        heap_caps_free(buf);
        return ag_err(req, 500, "lvgl lock timeout");
    }
    jb_t j;
    jb_init(&j, buf, 49152);
    jb_raw(&j, "{\"ok\":true,\"root\":");
    bool full = node_json(&j, g_ag.root, "#", 0);
    jb_raw(&j, full ? "}" : ",\"trunc\":1}");
    int depth_max = ag_ui_depth(g_ag.root, 0);
    ag_unlock();

    if (!full) {
        ESP_LOGW(TAG, "tree truncated at %u bytes", (unsigned)j.len);
    }
    ESP_LOGI(TAG, "tree %u bytes depth=%d", (unsigned)j.len, depth_max);
    esp_err_t r = ag_json_send(req, 200, buf);
    heap_caps_free(buf);
    return r;
}

int ag_ui_depth(lv_obj_t *o, int d)
{
    if (!o || d > 16) {
        return d;
    }
    int best = d;
    uint32_t n = lv_obj_get_child_count(o);
    for (uint32_t i = 0; i < n; i++) {
        int c = ag_ui_depth(lv_obj_get_child(o, (int32_t)i), d + 1);
        if (c > best) best = c;
    }
    return best;
}

/* ======================= hit ======================= */

static lv_obj_t *deepest_hit(lv_obj_t *o, lv_point_t p)
{
    lv_obj_t *cur = o;
    uint32_t n = lv_obj_get_child_count(o);
    for (uint32_t i = 0; i < n; i++) {
        lv_obj_t *c = lv_obj_get_child(o, (int32_t)i);
        if (!lv_obj_is_visible(c) || lv_obj_has_flag(c, LV_OBJ_FLAG_HIDDEN)) {
            continue;
        }
        if (lv_obj_hit_test(c, &p)) {
            lv_obj_t *d = deepest_hit(c, p);
            if (d) {
                cur = d;
            }
        }
    }
    return cur;
}

void ag_ui_hit(int x, int y, char *name, size_t n, int *cx, int *cy, int *cw, int *ch)
{
    if (name && n) name[0] = 0;
    if (cx) *cx = 0;
    if (cy) *cy = 0;
    if (cw) *cw = 0;
    if (ch) *ch = 0;
    lv_point_t p = {.x = x, .y = y};
    lv_obj_t *o = deepest_hit(g_ag.root, p);
    if (!o) {
        return;
    }
    lv_area_t a;
    lv_obj_get_coords(o, &a);
    if (name && n) {
        const char *nm = ag_obj_name(o);
        snprintf(name, n, "%s", nm[0] ? nm : ag_class_name(o));
    }
    if (cx) *cx = a.x1;
    if (cy) *cy = a.y1;
    if (cw) *cw = (int)lv_area_get_width(&a);
    if (ch) *ch = (int)lv_area_get_height(&a);
}

/* ======================= act ======================= */

static esp_err_t act_respond(httpd_req_t *req, const char *action, const char *path,
                             const char *name, lv_obj_t *o)
{
    char hit[48] = "";
    int cx = 0, cy = 0, cw = 0, ch = 0;
    if (o && ag_lock(500)) {
        lv_area_t a;
        lv_obj_get_coords(o, &a);
        const char *nm = ag_obj_name(o);
        snprintf(hit, sizeof(hit), "%s", nm[0] ? nm : ag_class_name(o));
        cx = a.x1;
        cy = a.y1;
        cw = (int)lv_area_get_width(&a);
        ch = (int)lv_area_get_height(&a);
        ag_unlock();
    }
    char buf[640];
    jb_t j;
    jb_init(&j, buf, sizeof(buf));
    jb_raw(&j, "{\"ok\":true,\"action\":");
    jb_str(&j, action);
    jb_raw(&j, ",\"path\":");
    jb_str(&j, path);
    jb_raw(&j, ",\"name\":");
    jb_str(&j, name);
    jb_raw(&j, ",\"hit\":{\"name\":");
    jb_str(&j, hit);
    jb_raw(&j, ",\"x\":");
    jb_printf(&j, "%d", cx);
    jb_raw(&j, ",\"y\":");
    jb_printf(&j, "%d", cy);
    jb_raw(&j, ",\"w\":");
    jb_printf(&j, "%d", cw);
    jb_raw(&j, ",\"h\":");
    jb_printf(&j, "%d", ch);
    jb_raw(&j, "}}");
    return ag_json_send(req, 200, buf);
}

esp_err_t ag_ui_act(httpd_req_t *req)
{
    if (!ag_write_guard(req)) {
        return ESP_OK;
    }

    char action[16] = "click";
    char path[96] = "";
    char name[48] = "";
    char text[160] = "";
    ag_q_str(req, "action", action, sizeof(action));
    ag_q_str(req, "path", path, sizeof(path));
    ag_q_str(req, "name", name, sizeof(name));
    ag_q_str(req, "text", text, sizeof(text));
    int value = ag_q_int(req, "value", 0);

    if (!path[0] && !name[0]) {
        return ag_err(req, 400, "path or name required");
    }

    bool by_name = false;
    lv_obj_t *o = NULL;
    if (!ag_lock(1000)) {
        return ag_err(req, 500, "lvgl lock timeout");
    }
    o = resolve(req, &by_name);
    ag_unlock();
    if (!o) {
        return ag_err(req, 404, "target not found");
    }

    if (strcmp(action, "click") == 0 || strcmp(action, "long") == 0) {
        if (!lv_obj_has_flag(o, LV_OBJ_FLAG_CLICKABLE)) {
            return ag_err(req, 400, "object is not CLICKABLE: %s", path[0] ? path : name);
        }
        if (g_ag.frozen) {
            return ag_err(req, 409, "screen frozen");
        }
        lv_area_t a;
        int cx, cy;
        if (!ag_lock(500)) {
            return ag_err(req, 500, "lock timeout");
        }
        lv_obj_get_coords(o, &a);
        cx = (a.x1 + a.x2) / 2;
        cy = (a.y1 + a.y2) / 2;
        ag_unlock();

        if (ag_touch_busy()) {
            return ag_err(req, 409, "touch busy");
        }
        int kind = strcmp(action, "long") == 0 ? 1 : 0;
        if (ag_touch_inject(kind, cx, cy, cx, cy, kind ? 650 : 40, 200) != 0) {
            return ag_err(req, 409, "inject rejected");
        }
        uint32_t t0 = ag_ms();
        while (ag_touch_busy() && ag_ms() - t0 < (uint32_t)(kind ? 2000 : 800)) {
            vTaskDelay(pdMS_TO_TICKS(10));
        }
        ag_events_push("act", action);
        return act_respond(req, action, path, name, o);
    }

    if (strcmp(action, "set_value") == 0) {
        if (!ag_lock(500)) {
            return ag_err(req, 500, "lock timeout");
        }
        if (lv_obj_check_type(o, &lv_slider_class)) {
            lv_slider_set_value(o, value, LV_ANIM_OFF);
        } else if (lv_obj_check_type(o, &lv_bar_class)) {
            lv_bar_set_value(o, value, LV_ANIM_OFF);
        } else if (lv_obj_check_type(o, &lv_arc_class)) {
            lv_arc_set_value(o, value);
        } else {
            ag_unlock();
            return ag_err(req, 400, "set_value: not slider/bar/arc");
        }
        ag_unlock();
        return act_respond(req, action, path, name, o);
    }

    if (strcmp(action, "set_text") == 0) {
        if (!text[0]) {
            return ag_err(req, 400, "text required");
        }
        if (!ag_lock(500)) {
            return ag_err(req, 500, "lock timeout");
        }
        if (lv_obj_check_type(o, &lv_textarea_class)) {
            lv_textarea_set_text(o, text);
        } else if (lv_obj_check_type(o, &lv_label_class)) {
            lv_label_set_text(o, text);
        } else {
            ag_unlock();
            return ag_err(req, 400, "set_text: not label/textarea");
        }
        ag_unlock();
        return act_respond(req, action, path, name, o);
    }

    if (strcmp(action, "press") == 0 || strcmp(action, "unpress") == 0) {
        if (!ag_lock(500)) {
            return ag_err(req, 500, "lock timeout");
        }
        if (action[0] == 'p') {
            lv_obj_add_state(o, LV_STATE_PRESSED);
        } else {
            lv_obj_remove_state(o, LV_STATE_PRESSED);
        }
        ag_unlock();
        return act_respond(req, action, path, name, o);
    }

    if (strcmp(action, "focus") == 0) {
        if (!ag_lock(500)) {
            return ag_err(req, 500, "lock timeout");
        }
        lv_group_t *g = lv_obj_get_group(o);
        if (g) {
            lv_group_focus_obj(o);
        }
        ag_unlock();
        return act_respond(req, action, path, name, o);
    }

    if (strcmp(action, "send") == 0) {
        if (!ag_lock(500)) {
            return ag_err(req, 500, "lock timeout");
        }
        lv_obj_send_event(o, (lv_event_code_t)value, NULL);
        ag_unlock();
        return act_respond(req, action, path, name, o);
    }

    return ag_err(req, 400, "unknown action: %s", action);
}

/* ======================= lint ======================= */

typedef struct {
    jb_t *j;
    lv_obj_t *root;
    int total;
    int named;
    int clickable;
    int zero;
    int offscreen;
    int covered;
    int unnamed_clickable;
} lint_ctx_t;

static bool is_ancestor(lv_obj_t *a, lv_obj_t *o)
{
    lv_obj_t *p = lv_obj_get_parent(o);
    while (p) {
        if (p == a) return true;
        p = lv_obj_get_parent(p);
    }
    return false;
}

static void lint_walk(lint_ctx_t *c, lv_obj_t *o)
{
    if (!o || c->j->ovf) {
        return;
    }
    c->total++;
    const char *name = ag_obj_name(o);
    if (name[0]) c->named++;

    lv_area_t a;
    lv_obj_get_coords(o, &a);
    int w = (int)lv_area_get_width(&a);
    int h = (int)lv_area_get_height(&a);
    bool clk = lv_obj_has_flag(o, LV_OBJ_FLAG_CLICKABLE);

    if (clk) {
        c->clickable++;
        if (!name || !name[0]) {
            c->unnamed_clickable++;
        }
    }
    if (clk && (w <= 0 || h <= 0)) {
        c->zero++;
    }
    if (clk && (a.x2 < 0 || a.y2 < 0 || a.x1 >= g_ag.w || a.y1 >= g_ag.h)) {
        c->offscreen++;
    }

    /* 被遮挡：中心点 hit 到别人 */
    if (clk && w > 0 && h > 0) {
        lv_point_t p = {.x = (a.x1 + a.x2) / 2, .y = (a.y1 + a.y2) / 2};
        lv_obj_t *hit = deepest_hit(c->root, p);
        if (hit && hit != o && !is_ancestor(o, hit)) {
            c->covered++;
        }
    }

    uint32_t n = lv_obj_get_child_count(o);
    for (uint32_t i = 0; i < n; i++) {
        lint_walk(c, lv_obj_get_child(o, (int32_t)i));
    }
}

esp_err_t ag_ui_lint(httpd_req_t *req)
{
    char *buf = heap_caps_malloc(4096, MALLOC_CAP_SPIRAM);
    if (!buf) {
        return ag_err(req, 500, "no mem");
    }
    if (!ag_lock(1000)) {
        heap_caps_free(buf);
        return ag_err(req, 500, "lock timeout");
    }
    jb_t j;
    jb_init(&j, buf, 4096);
    lint_ctx_t c = {.j = &j, .root = g_ag.root};
    lint_walk(&c, g_ag.root);

    jb_raw(&j, "{\"ok\":true,\"total\":");
    jb_printf(&j, "%d", c.total);
    jb_raw(&j, ",\"named\":");
    jb_printf(&j, "%d", c.named);
    jb_raw(&j, ",\"clickable\":");
    jb_printf(&j, "%d", c.clickable);
    jb_raw(&j, ",\"unnamed_clickable\":");
    jb_printf(&j, "%d", c.unnamed_clickable);
    jb_raw(&j, ",\"zero_size\":");
    jb_printf(&j, "%d", c.zero);
    jb_raw(&j, ",\"offscreen\":");
    jb_printf(&j, "%d", c.offscreen);
    jb_raw(&j, ",\"covered\":");
    jb_printf(&j, "%d", c.covered);
    jb_raw(&j, ",\"screen\":{\"w\":");
    jb_printf(&j, "%d", g_ag.w);
    jb_raw(&j, ",\"h\":");
    jb_printf(&j, "%d", g_ag.h);
    jb_raw(&j, "}}");
    ag_unlock();
    esp_err_t r = ag_json_send(req, 200, buf);
    heap_caps_free(buf);
    return r;
}

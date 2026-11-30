/*
 * agent_events.c — 结构化事件环 + 1 Hz 状态采样
 *
 * 事件是给 agent 的"时序线索"：跑完一步动作，拉 /api/events 就知道
 * 期间有没有切页、进相机、屏锁、堆水位跳变。
 */
#include "agent_internal.h"

#include <stdio.h>
#include <string.h>

#include "esp_heap_caps.h"
#include "freertos/FreeRTOS.h"

#define EV_MAX 48

typedef struct {
    uint32_t seq;
    uint32_t t_ms;
    char type[10];
    char detail[48];
} ev_t;

static ev_t s_ev[EV_MAX];
static int s_head;
static int s_count;
static uint32_t s_seq;
static portMUX_TYPE s_em = portMUX_INITIALIZER_UNLOCKED;

void ag_events_push(const char *type, const char *detail)
{
    portENTER_CRITICAL(&s_em);
    ev_t *e = &s_ev[s_head];
    e->seq = ++s_seq;
    e->t_ms = ag_ms();
    snprintf(e->type, sizeof(e->type), "%s", type ? type : "?");
    snprintf(e->detail, sizeof(e->detail), "%s", detail ? detail : "");
    s_head = (s_head + 1) % EV_MAX;
    if (s_count < EV_MAX) {
        s_count++;
    }
    portEXIT_CRITICAL(&s_em);
}

esp_err_t ag_events_send(httpd_req_t *req)
{
    unsigned since = (unsigned)ag_q_int(req, "since", 0);
    char *buf = heap_caps_malloc(8192, MALLOC_CAP_SPIRAM);
    if (!buf) {
        return ag_err(req, 500, "no mem");
    }
    ev_t snap[EV_MAX];
    int n = 0;
    portENTER_CRITICAL(&s_em);
    n = s_count;
    for (int i = 0; i < n; i++) {
        int idx = (s_head + EV_MAX - n + i) % EV_MAX;
        snap[i] = s_ev[idx];
    }
    portEXIT_CRITICAL(&s_em);

    jb_t j;
    jb_init(&j, buf, 8192);
    jb_raw(&j, "{\"ok\":true,\"events\":[");
    int emitted = 0;
    for (int i = 0; i < n && !j.ovf; i++) {
        if (since && snap[i].seq <= since) {
            continue;
        }
        if (emitted) {
            jb_raw(&j, ",");
        }
        jb_raw(&j, "{\"seq\":");
        jb_printf(&j, "%u", (unsigned)snap[i].seq);
        jb_raw(&j, ",\"t_ms\":");
        jb_printf(&j, "%u", (unsigned)snap[i].t_ms);
        jb_raw(&j, ",\"type\":");
        jb_str(&j, snap[i].type);
        jb_raw(&j, ",\"detail\":");
        jb_str(&j, snap[i].detail);
        jb_raw(&j, "}");
        emitted++;
    }
    jb_raw(&j, "],\"count\":");
    jb_printf(&j, "%d", emitted);
    jb_raw(&j, ",\"last_seq\":");
    jb_printf(&j, "%u", (unsigned)s_seq);
    jb_raw(&j, "}");
    esp_err_t r = ag_json_send(req, 200, buf);
    heap_caps_free(buf);
    return r;
}

/* ======================= 1 Hz 采样 ======================= */

typedef struct {
    bool root_locked;
    int tab;
    int heap_free;
    uint32_t flush_count;
    bool frozen;
} sample_t;

static sample_t s_prev;
static bool s_have_prev;

void ag_events_init(void)
{
    s_prev.root_locked = false;
    s_prev.tab = -9;
    s_prev.heap_free = 0;
    s_prev.frozen = false;
    s_have_prev = false;
    ag_events_push("boot", "agent_debug ready");
}

void ag_events_sample(void)
{
    agent_debug_app_state_t st = {0};
    if (g_ag.port.app_state) {
        g_ag.port.app_state(&st);
    }
    int heap = (int)heap_caps_get_free_size(MALLOC_CAP_INTERNAL);

    if (s_have_prev) {
        if (st.root_locked != s_prev.root_locked) {
            ag_events_push("root", st.root_locked ? "locked" : "unlocked");
        }
        if (st.tab != s_prev.tab) {
            char d[16];
            snprintf(d, sizeof(d), "%d", st.tab);
            ag_events_push("tab", d);
        }
        if (s_prev.heap_free && (heap - s_prev.heap_free) < -4096) {
            char d[32];
            snprintf(d, sizeof(d), "%d->%d", s_prev.heap_free, heap);
            ag_events_push("heap", d);
        }
        if (g_ag.frozen != s_prev.frozen) {
            ag_events_push("freeze", g_ag.frozen ? "on" : "off");
        }
    }
    s_prev.root_locked = st.root_locked;
    s_prev.tab = st.tab;
    s_prev.heap_free = heap;
    s_prev.frozen = g_ag.frozen;
    s_prev.flush_count = g_ag.flush_count;
    s_have_prev = true;
}

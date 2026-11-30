/*
 * agent_log.c — 16 KB 环形日志 + esp_log_set_vprintf 钩子
 *
 * 仍然把日志转发给原来的 vprintf（串口不丢），只是顺手抄一份进环形缓冲。
 */
#include "agent_internal.h"

#include <stdarg.h>
#include <stdio.h>
#include <string.h>

#include "esp_heap_caps.h"
#include "esp_log.h"
#include "freertos/FreeRTOS.h"

#define LOG_RING_CAP 16384
#define LOG_LINE_MAX 240

static char s_ring[LOG_RING_CAP];
static size_t s_head;     /* 写入位置 */
static size_t s_len;      /* 有效字节数 */
static portMUX_TYPE s_lm = portMUX_INITIALIZER_UNLOCKED;
static vprintf_like_t s_orig_vp;

static void ring_put(const char *s, size_t n)
{
    if (n == 0) {
        return;
    }
    portENTER_CRITICAL(&s_lm);
    for (size_t i = 0; i < n; i++) {
        s_ring[s_head] = s[i];
        s_head = (s_head + 1) % LOG_RING_CAP;
        if (s_len < LOG_RING_CAP) {
            s_len++;
        }
    }
    portEXIT_CRITICAL(&s_lm);
}

void ag_log_write(const char *line)
{
    if (!line) {
        return;
    }
    size_t n = strlen(line);
    if (n == 0) {
        return;
    }
    ring_put(line, n > LOG_LINE_MAX ? LOG_LINE_MAX : n);
    ring_put("\n", 1);
}

static int log_vp(const char *fmt, va_list ap)
{
    char tmp[LOG_LINE_MAX + 1];
    va_list cp;
    va_copy(cp, ap);
    int n = vsnprintf(tmp, sizeof(tmp), fmt, cp);
    va_end(cp);
    if (n > 0) {
        ag_log_write(tmp);
    }
    if (s_orig_vp) {
        return s_orig_vp(fmt, ap);
    }
    return n;
}

void ag_log_install(void)
{
    s_orig_vp = esp_log_set_vprintf(log_vp);
    ESP_LOGI("AGENT_LOG", "log hook installed, ring %d KB", LOG_RING_CAP / 1024);
}

/* 逻辑下标取字节 */
static char ring_at(size_t i)
{
    return s_ring[(s_head + LOG_RING_CAP - s_len + i) % LOG_RING_CAP];
}

esp_err_t ag_log_send(httpd_req_t *req)
{
    int want = ag_q_int(req, "lines", 80);
    if (want <= 0) want = 80;
    if (want > 400) want = 400;
    char grep[48] = "";
    ag_q_str(req, "grep", grep, sizeof(grep));

    char *buf = heap_caps_malloc(16384, MALLOC_CAP_SPIRAM);
    if (!buf) {
        return ag_err(req, 500, "no mem");
    }
    size_t n = 0;
    portENTER_CRITICAL(&s_lm);
    n = s_len;
    for (size_t i = 0; i < n; i++) {
        buf[i] = ring_at(i);
    }
    portEXIT_CRITICAL(&s_lm);

    /* 从尾部收集 want 条（可选 grep） */
    char *out = heap_caps_malloc(16384, MALLOC_CAP_SPIRAM);
    if (!out) {
        heap_caps_free(buf);
        return ag_err(req, 500, "no mem");
    }
    jb_t j;
    jb_init(&j, out, 16384);
    jb_raw(&j, "{\"ok\":true,\"lines\":[");
    int emitted = 0;
    size_t end = n;
    while (end > 0 && emitted < want && !j.ovf) {
        size_t start = end;
        while (start > 0 && buf[start - 1] != '\n') {
            start--;
        }
        size_t len = end - start;
        if (len > 0 && buf[start] != 0) {
            bool ok = true;
            if (grep[0]) {
                char line[LOG_LINE_MAX + 1];
                size_t cl = len < LOG_LINE_MAX ? len : LOG_LINE_MAX;
                memcpy(line, buf + start, cl);
                line[cl] = 0;
                ok = strstr(line, grep) != NULL;
            }
            if (ok) {
                char line[LOG_LINE_MAX + 1];
                size_t cl = len < LOG_LINE_MAX ? len : LOG_LINE_MAX;
                memcpy(line, buf + start, cl);
                line[cl] = 0;
                if (emitted) {
                    jb_raw(&j, ",");
                }
                jb_str(&j, line);
                emitted++;
            }
        }
        end = start;
        if (end > 0) {
            end--;   /* 跳过换行符 */
        }
    }
    jb_raw(&j, "],\"count\":");
    jb_printf(&j, "%d", emitted);
    jb_raw(&j, ",\"bytes\":");
    jb_printf(&j, "%u", (unsigned)n);
    jb_raw(&j, "}");
    if (j.ovf) {
        /* 单行最长 240 B，400 行可能撑爆 JSON；宁可返回"被截断"，也不发半截 JSON */
        jb_init(&j, out, 16384);
        jb_raw(&j, "{\"ok\":true,\"lines\":[],\"count\":0,\"trunc\":1}");
    }

    esp_err_t r = ag_json_send(req, 200, out);
    heap_caps_free(out);
    heap_caps_free(buf);
    return r;
}

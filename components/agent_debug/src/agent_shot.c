/*
 * agent_shot.c — framebuffer 抓图 / 原始帧 / 分区 hash / 冻结
 *
 * 本工程 LVGL 是 DIRECT + AVOID_TEAR：两块 RGB panel framebuffer 直接当
 * LVGL draw buffer，整帧刷新。所以在 flush 尾钩子里记住 px_map，就是
 * "正在扫描输出"的那一整块，持 disp_lock 期间内容稳定。
 */
#include "agent_internal.h"

#include <stdio.h>
#include <string.h>
#include <sys/types.h>

#include "esp_heap_caps.h"
#include "esp_log.h"
#include "esp_jpeg_enc.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"

static const char *TAG = "AGENT_SHOT";

static lv_display_flush_cb_t s_orig_flush;
static uint8_t *s_on_screen;
static lv_display_t *s_pending_disp;   /* freeze 时被扣住的那次 flush，resume 时放行 */
static bool s_frozen_snap;             /* freeze 时已把当前帧复制进 shot_buf */

static bool copy_frame(void);

/* ======================= flush 钩子 ======================= */

static void ag_flush(lv_display_t *d, const lv_area_t *area, uint8_t *px)
{
    int64_t t0 = esp_timer_get_time();
    if (lv_display_flush_is_last(d) && !g_ag.frozen) {
        /* 冻结期间不能更新：这一帧没有被 swap 到屏上，拍它会拍到"看不见的新画面" */
        s_on_screen = px;
    }
    g_ag.flush_count++;

    if (g_ag.frozen) {
        /* 关键：不能画，也不能 flush_ready。
         * 若这里放行，LVGL 会认为该缓冲已经上屏并继续渲染（double buffer 会轮到
         * 面板正在扫描的那块），抓图期间画面会被写花。扣住这次 flush，LVGL 的
         * flushing 标志一直为真，refr 自然停住；resume 时补一次 ready 即可。 */
        s_pending_disp = d;
    } else if (s_orig_flush) {
        s_orig_flush(d, area, px);
    }

    uint32_t us = (uint32_t)(esp_timer_get_time() - t0);
    g_ag.flush_last_us = us;
    if (us > g_ag.flush_max_us) {
        g_ag.flush_max_us = us;
    }
}

void ag_shot_install(lv_display_t *disp)
{
    if (!disp) {
        return;
    }
    s_orig_flush = lv_display_get_flush_cb(disp);
    lv_display_set_flush_cb(disp, ag_flush);
}


void ag_shot_freeze(bool on)
{
    g_ag.frozen = on;
    if (on) {
        /* 冻结瞬间把"当前正在扫描的帧"复制到 shot_buf。
         * 之后 LVGL 仍可能在 draw buffer 里画，但 hash/shot 只读这份快照，
         * 冻结期间的 hash 才会稳定。 */
        s_frozen_snap = copy_frame();
        if (!s_frozen_snap) {
            ESP_LOGW(TAG, "freeze: snapshot failed, hash may drift");
        }
    } else {
        s_frozen_snap = false;
    }
    if (!on) {
        /* 必须拿到锁才能补 ready；拿不到就一直重试，否则显示流水永久停在 flushing */
        bool locked = false;
        for (int i = 0; i < 10; i++) {
            if (ag_lock(20)) {
                locked = true;
                break;
            }
            vTaskDelay(pdMS_TO_TICKS(10));
        }
        if (!locked) {
            /* 不能把显示流水永久卡死：ready 只是清标志，不碰对象树，最后兜底裸调一次 */
            ESP_LOGW(TAG, "resume: lvgl lock timeout, release flush without lock");
            if (s_pending_disp) {
                lv_display_flush_ready(s_pending_disp);
                s_pending_disp = NULL;
            }
            return;
        }
        if (s_pending_disp) {
            lv_display_flush_ready(s_pending_disp);
            s_pending_disp = NULL;
        }
        lv_obj_invalidate(g_ag.root);
        ag_unlock();
    }
}

/* ======================= 取帧 ======================= */

static uint8_t *ensure_buf(void)
{
    if (g_ag.shot_buf) {
        return g_ag.shot_buf;
    }
    size_t sz = (size_t)g_ag.w * (size_t)g_ag.h * 2u;
    g_ag.shot_buf = heap_caps_malloc(sz, MALLOC_CAP_SPIRAM);
    if (!g_ag.shot_buf) {
        ESP_LOGE(TAG, "shot_buf alloc %u failed", (unsigned)sz);
        return NULL;
    }
    ESP_LOGI(TAG, "shot_buf %u KB in PSRAM", (unsigned)(sz / 1024));
    return g_ag.shot_buf;
}

static bool copy_frame(void)
{
    if (!ensure_buf()) {
        return false;
    }
    if (g_ag.frozen && s_frozen_snap) {
        return true;              /* 冻结期间只读冻结瞬间的快照 */
    }
    if (!ag_lock(2000)) {
        ESP_LOGW(TAG, "lock timeout");
        return false;
    }
    uint8_t *src = s_on_screen;
    void *fb0 = NULL;
    void *fb1 = NULL;
    if (!src && g_ag.port.fb_get) {
        if (g_ag.port.fb_get(&fb0, &fb1) == ESP_OK) {
            src = (uint8_t *)fb0;
        }
    }
    if (!src) {
        ag_unlock();
        ESP_LOGW(TAG, "no framebuffer");
        return false;
    }
    memcpy(g_ag.shot_buf, src, (size_t)g_ag.w * (size_t)g_ag.h * 2u);
    ag_unlock();
    return true;
}

/* ======================= BMP ======================= */

static void put_u16(uint8_t *p, uint16_t v) { memcpy(p, &v, 2); }
static void put_u32(uint8_t *p, uint32_t v) { memcpy(p, &v, 4); }

static esp_err_t send_bmp(httpd_req_t *req, int scale, int x0, int y0, int cw, int ch)
{
    int out_w = cw / scale;
    int out_h = ch / scale;
    if (out_w < 1) out_w = 1;
    if (out_h < 1) out_h = 1;
    int row = (out_w * 3 + 3) & ~3;
    uint32_t img_sz = (uint32_t)row * (uint32_t)out_h;

    uint8_t hdr[54];
    memset(hdr, 0, sizeof(hdr));
    hdr[0] = 'B';
    hdr[1] = 'M';
    put_u32(hdr + 2, 54 + img_sz);
    put_u32(hdr + 10, 54);
    put_u32(hdr + 14, 40);
    put_u32(hdr + 18, (uint32_t)out_w);
    put_u32(hdr + 22, (uint32_t)out_h);          /* 正数 = bottom-up，PIL/浏览器都认 */
    put_u16(hdr + 26, 1);
    put_u16(hdr + 28, 24);
    put_u32(hdr + 34, img_sz);

    httpd_resp_set_type(req, "image/bmp");
    httpd_resp_set_hdr(req, "Cache-Control", "no-store");
    if (httpd_resp_send_chunk(req, (const char *)hdr, sizeof(hdr)) != ESP_OK) {
        return ESP_FAIL;
    }

    const int rows_per = 16;
    uint8_t *blk = heap_caps_malloc((size_t)row * rows_per, MALLOC_CAP_SPIRAM);
    if (!blk) {
        httpd_resp_sendstr_chunk(req, "");
        return ESP_ERR_NO_MEM;
    }

    const uint16_t *fb = (const uint16_t *)g_ag.shot_buf;
    for (int by = 0; by < out_h; by += rows_per) {
        int n = out_h - by < rows_per ? out_h - by : rows_per;
        memset(blk, 0, (size_t)row * n);
        for (int r = 0; r < n; r++) {
            /* BMP 原点在左下：文件第一行对应图像最底行 */
            int oy = out_h - 1 - (by + r);
            int sy = y0 + oy * scale;
            uint8_t *dst = blk + (size_t)r * row;
            const uint16_t *src = fb + (size_t)sy * g_ag.w;
            for (int ox = 0; ox < out_w; ox++) {
                int sx = x0 + ox * scale;
                uint16_t v = src[sx];
                dst[ox * 3 + 0] = (uint8_t)((v & 0x1F) << 3);          /* B */
                dst[ox * 3 + 1] = (uint8_t)(((v >> 5) & 0x3F) << 2);   /* G */
                dst[ox * 3 + 2] = (uint8_t)(((v >> 11) & 0x1F) << 3);  /* R */
            }
        }
        if (httpd_resp_send_chunk(req, (const char *)blk, (ssize_t)row * n) != ESP_OK) {
            heap_caps_free(blk);
            return ESP_FAIL;
        }
    }
    heap_caps_free(blk);
    httpd_resp_send_chunk(req, NULL, 0);   /* 结束分块 */
    return ESP_OK;
}

/* ======================= JPEG ======================= */

static esp_err_t send_jpeg(httpd_req_t *req, int scale, int x0, int y0, int cw, int ch)
{
    int out_w = cw / scale;
    int out_h = ch / scale;
    if (out_w < 1) out_w = 1;
    if (out_h < 1) out_h = 1;
    /* 编码器要求 16 字节对齐输入 */
    uint16_t *in = heap_caps_aligned_alloc(16, (size_t)out_w * out_h * 2u, MALLOC_CAP_SPIRAM);
    uint8_t *out = heap_caps_malloc((size_t)out_w * out_h * 2u + 65536u, MALLOC_CAP_SPIRAM);
    if (!in || !out) {
        heap_caps_free(in);
        heap_caps_free(out);
        return ag_err(req, 500, "jpeg buffers no mem");
    }

    const uint16_t *fb = (const uint16_t *)g_ag.shot_buf;
    for (int oy = 0; oy < out_h; oy++) {
        int sy = y0 + oy * scale;
        const uint16_t *src = fb + (size_t)sy * g_ag.w;
        for (int ox = 0; ox < out_w; ox++) {
            in[(size_t)oy * out_w + ox] = src[x0 + ox * scale];
        }
    }

    jpeg_enc_config_t cfg = DEFAULT_JPEG_ENC_CONFIG();
    cfg.width = out_w;
    cfg.height = out_h;
    cfg.src_type = JPEG_PIXEL_FORMAT_RGB565_LE;
    cfg.quality = 60;
    cfg.task_enable = false;

    jpeg_enc_handle_t enc = NULL;
    jpeg_error_t e = jpeg_enc_open(&cfg, &enc);
    if (e != JPEG_ERR_OK) {
        heap_caps_free(in);
        heap_caps_free(out);
        return ag_err(req, 500, "jpeg_enc_open rc=%d", (int)e);
    }
    int out_size = 0;
    e = jpeg_enc_process(enc, (const uint8_t *)in, out_w * out_h * 2,
                         out, out_w * out_h * 2 + 65536, &out_size);
    jpeg_enc_close(enc);
    heap_caps_free(in);
    if (e != JPEG_ERR_OK || out_size <= 0) {
        heap_caps_free(out);
        return ag_err(req, 500, "jpeg encode rc=%d", (int)e);
    }

    httpd_resp_set_type(req, "image/jpeg");
    httpd_resp_set_hdr(req, "Cache-Control", "no-store");
    esp_err_t r = httpd_resp_send(req, (const char *)out, out_size);
    heap_caps_free(out);
    return r;
}

/* ======================= 端点 ======================= */

esp_err_t ag_shot_send(httpd_req_t *req)
{
    char fmt[8] = "bmp";
    ag_q_str(req, "fmt", fmt, sizeof(fmt));
    int scale = ag_q_int(req, "scale", 1);
    if (scale != 1 && scale != 2) {
        return ag_err(req, 400, "scale must be 1 or 2");
    }

    int x = ag_q_int(req, "x", 0);
    int y = ag_q_int(req, "y", 0);
    int w = ag_q_int(req, "w", g_ag.w);
    int h = ag_q_int(req, "h", g_ag.h);
    if (x < 0) x = 0;
    if (y < 0) y = 0;
    if (x >= g_ag.w || y >= g_ag.h) {
        return ag_err(req, 400, "crop origin out of range");
    }
    if (w <= 0 || w > g_ag.w - x) w = g_ag.w - x;
    if (h <= 0 || h > g_ag.h - y) h = g_ag.h - y;

    if (!ag_take_busy()) {
        return ag_err(req, 503, "busy");
    }
    bool ok = copy_frame();
    ag_release_busy();
    if (!ok) {
        return ag_err(req, 503, "framebuffer copy failed");
    }

    if (strcmp(fmt, "jpg") == 0 || strcmp(fmt, "jpeg") == 0) {
        return send_jpeg(req, scale, x, y, w, h);
    }
    if (strcmp(fmt, "bmp") != 0) {
        return ag_err(req, 400, "fmt must be bmp|jpg");
    }
    return send_bmp(req, scale, x, y, w, h);
}

esp_err_t ag_frame_send(httpd_req_t *req)
{
    int scale = ag_q_int(req, "scale", 1);
    if (scale != 1 && scale != 2) {
        return ag_err(req, 400, "scale must be 1 or 2");
    }
    if (!ag_take_busy()) {
        return ag_err(req, 503, "busy");
    }
    bool ok = copy_frame();
    ag_release_busy();
    if (!ok) {
        return ag_err(req, 503, "framebuffer copy failed");
    }

    uint8_t hdr[8];
    hdr[0] = 'R'; hdr[1] = 'G'; hdr[2] = '1'; hdr[3] = '6';
    put_u16(hdr + 4, (uint16_t)(g_ag.w / scale));
    put_u16(hdr + 6, (uint16_t)(g_ag.h / scale));

    httpd_resp_set_type(req, "application/octet-stream");
    httpd_resp_set_hdr(req, "Cache-Control", "no-store");
    if (httpd_resp_send_chunk(req, (const char *)hdr, sizeof(hdr)) != ESP_OK) {
        return ESP_FAIL;
    }

    if (scale == 1) {
        size_t total = (size_t)g_ag.w * g_ag.h * 2;
        size_t off = 0;
        while (off < total) {
            size_t n = total - off > 65536 ? 65536 : total - off;
            if (httpd_resp_send_chunk(req, (const char *)g_ag.shot_buf + off,
                                      (ssize_t)n) != ESP_OK) {
                return ESP_FAIL;
            }
            off += n;
        }
        httpd_resp_send_chunk(req, NULL, 0);
        return ESP_OK;
    }

    int ow = g_ag.w / 2;
    int oh = g_ag.h / 2;
    uint16_t *line = heap_caps_malloc((size_t)ow * 2, MALLOC_CAP_SPIRAM);
    if (!line) {
        return ESP_ERR_NO_MEM;
    }
    const uint16_t *fb = (const uint16_t *)g_ag.shot_buf;
    for (int y = 0; y < oh; y++) {
        const uint16_t *src = fb + (size_t)(y * 2) * g_ag.w;
        for (int x = 0; x < ow; x++) {
            line[x] = src[x * 2];
        }
        if (httpd_resp_send_chunk(req, (const char *)line, ow * 2) != ESP_OK) {
            heap_caps_free(line);
            return ESP_FAIL;
        }
    }
    heap_caps_free(line);
    httpd_resp_send_chunk(req, NULL, 0);
    return ESP_OK;
}

/* 8×6 分区 FNV-1a：廉价判断"画面变没变" */
esp_err_t ag_hash_send(httpd_req_t *req)
{
    const int gx = 8, gy = 6;
    if (!ag_take_busy()) {
        return ag_err(req, 503, "busy");
    }
    bool ok = copy_frame();
    ag_release_busy();
    if (!ok) {
        return ag_err(req, 503, "framebuffer copy failed");
    }

    const uint16_t *fb = (const uint16_t *)g_ag.shot_buf;
    char buf[1024];
    jb_t j;
    jb_init(&j, buf, sizeof(buf));
    jb_raw(&j, "{\"ok\":true,\"grid\":[");
    for (int ty = 0; ty < gy; ty++) {
        for (int tx = 0; tx < gx; tx++) {
            if (ty || tx) {
                jb_raw(&j, ",");
            }
            int x0 = tx * g_ag.w / gx;
            int x1 = (tx + 1) * g_ag.w / gx;
            int y0 = ty * g_ag.h / gy;
            int y1 = (ty + 1) * g_ag.h / gy;
            uint64_t h = 1469598103934665603ULL;
            for (int y = y0; y < y1; y += 4) {
                const uint16_t *row = fb + (size_t)y * g_ag.w;
                for (int x = x0; x < x1; x += 4) {
                    h ^= (uint64_t)row[x];
                    h *= 1099511628211ULL;
                }
            }
            jb_printf(&j, "\"%016llx\"", (unsigned long long)h);
        }
    }
    jb_raw(&j, "],\"w\":");
    jb_printf(&j, "%d", g_ag.w);
    jb_raw(&j, ",\"h\":");
    jb_printf(&j, "%d", g_ag.h);
    jb_raw(&j, "}");
    return ag_json_send(req, 200, buf);
}

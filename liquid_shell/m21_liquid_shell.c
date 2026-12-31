#define _GNU_SOURCE
#include <stdio.h>
#include <stdlib.h>
#include <stdint.h>
#include <stdbool.h>
#include <string.h>
#include <unistd.h>
#include <fcntl.h>
#include <errno.h>
#include <math.h>
#include <poll.h>
#include <signal.h>
#include <time.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <linux/input-event-codes.h>
#include <wayland-client.h>
#include <xkbcommon/xkbcommon.h>
#include "xdg-shell-client-protocol.h"
#include "wlr-layer-shell-unstable-v1-client-protocol.h"
#include "virtual-keyboard-unstable-v1-client-protocol.h"

#define WP_W 1280
#define WP_H 590

enum { SURF_BG = 0, SURF_LEFT, SURF_BOTTOM, SURF_TOP, SURF_KB, SURF_COUNT };
enum { IC_CHROME = 0, IC_FILES, IC_NOTES, IC_TERM, IC_APPS, IC_WIFI, IC_BT, IC_TORCH, IC_POWER, IC_KB, IC_HIDE };

typedef struct {
    int id;
    struct wl_surface *wl_surf;
    struct zwlr_layer_surface_v1 *layer_surf;
    struct wl_buffer *buf;
    uint32_t *px;
    int w, h;
    bool configured, dirty, shrunk;
    float anim, target;
} LayerWin;

typedef struct {
    struct wl_display *dpy;
    struct wl_registry *reg;
    struct wl_compositor *comp;
    struct wl_shm *shm;
    struct wl_seat *seat;
    struct wl_touch *touch;
    struct wl_pointer *pointer;
    struct zwlr_layer_shell_v1 *layer_shell;
    struct zwp_virtual_keyboard_manager_v1 *vk_mgr;
    struct zwp_virtual_keyboard_v1 *vk;
    LayerWin win[SURF_COUNT];
    uint8_t *wp_rgba;
    bool shift_on, ctrl_on, torch_on, wifi_on, bt_on;
    int active_desk, desk_count;
    uint64_t last_power_ms, last_tick_ms;
    /* Launch burst & key flash animations */
    int burst_surf, burst_x, burst_y;
    float burst_t;
    int flash_r, flash_c;
    float flash_t;
    /* Touch swipe tracking */
    struct wl_surface *t_surf;
    int t_x0, t_y0, t_x1, t_y1;
    bool t_active;
    struct wl_surface *ptr_surf;
    int ptr_x, ptr_y;
} App;

static App g;

static uint64_t now_ms(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000ULL + (uint64_t)ts.tv_nsec / 1000000ULL;
}

static inline float clampf(float v, float a, float b) { return v < a ? a : (v > b ? b : v); }

static inline uint32_t premul(uint8_t r, uint8_t g8, uint8_t b, uint8_t a) {
    return ((uint32_t)a << 24) | (((uint32_t)r * a / 255) << 16) | (((uint32_t)g8 * a / 255) << 8) | ((uint32_t)b * a / 255);
}

static inline void blend_px(uint32_t *dst, uint8_t r, uint8_t g8, uint8_t b, uint8_t a) {
    if (a == 0) return;
    if (a == 255) { *dst = 0xFF000000u | ((uint32_t)r << 16) | ((uint32_t)g8 << 8) | b; return; }
    uint32_t d = *dst;
    uint32_t da = (d >> 24) & 0xFF, dr = (d >> 16) & 0xFF, dg = (d >> 8) & 0xFF, db = d & 0xFF;
    uint32_t inv = 255 - a;
    uint32_t oa = a + (da * inv) / 255;
    uint32_t orr = (r * a + dr * inv) / 255;
    uint32_t ogg = (g8 * a + dg * inv) / 255;
    uint32_t obb = (b * a + db * inv) / 255;
    if (oa > 255) oa = 255;
    if (orr > oa) orr = oa;
    if (ogg > oa) ogg = oa;
    if (obb > oa) obb = oa;
    *dst = (oa << 24) | (orr << 16) | (ogg << 8) | obb;
}

static void draw_rrect(uint32_t *fb, int W, int H, int x, int y, int w, int h, int rad, uint8_t r, uint8_t g8, uint8_t b, uint8_t a) {
    if (a == 0 || w <= 0 || h <= 0) return;
    int x0 = x < 0 ? 0 : x, y0 = y < 0 ? 0 : y;
    int x1 = x + w > W ? W : x + w, y1 = y + h > H ? H : y + h;
    float fr = (float)rad;
    for (int py = y0; py < y1; py++) {
        for (int px = x0; px < x1; px++) {
            float dx = 0, dy = 0;
            if (px < x + rad) dx = (float)(x + rad - px);
            else if (px >= x + w - rad) dx = (float)(px - (x + w - rad - 1));
            if (py < y + rad) dy = (float)(y + rad - py);
            else if (py >= y + h - rad) dy = (float)(py - (y + h - rad - 1));
            float dist = sqrtf(dx * dx + dy * dy);
            if (dist <= fr) {
                float cov = (fr - dist) < 1.0f ? (fr - dist) : 1.0f;
                blend_px(&fb[py * W + px], r, g8, b, (uint8_t)(a * cov));
            }
        }
    }
}

/* Pure Clear 6452.png Apple Liquid Glass tile */
static void draw_glass_tile(uint32_t *fb, int W, int H, int x, int y, int w, int h, int rad, bool active, float alpha) {
    if (alpha <= 0.01f || w <= 0 || h <= 0) return;
    if (active) draw_rrect(fb, W, H, x, y, w, h, rad, 72, 200, 255, (uint8_t)(105 * alpha));
    else draw_rrect(fb, W, H, x, y, w, h, rad, 240, 248, 255, (uint8_t)(42 * alpha));
    draw_rrect(fb, W, H, x + 3, y + 2, w - 6, h * 36 / 100, rad > 3 ? rad - 3 : 2, 255, 255, 255, (uint8_t)(64 * alpha));
    int x0 = x < 0 ? 0 : x, y0 = y < 0 ? 0 : y;
    int x1 = x + w > W ? W : x + w, y1 = y + h > H ? H : y + h;
    float fr = (float)rad;
    for (int py = y0; py < y1; py++) {
        for (int px = x0; px < x1; px++) {
            float dx = 0, dy = 0;
            if (px < x + rad) dx = (float)(x + rad - px);
            else if (px >= x + w - rad) dx = (float)(px - (x + w - rad - 1));
            if (py < y + rad) dy = (float)(y + rad - py);
            else if (py >= y + h - rad) dy = (float)(py - (y + h - rad - 1));
            float dist = sqrtf(dx * dx + dy * dy);
            bool on_edge = (dist >= fr - 1.9f && dist <= fr) ||
                           ((dx == 0) && (py == y || py == y + 1 || py == y + h - 1)) ||
                           ((dy == 0) && (px == x || px == x + 1 || px == x + w - 1));
            if (on_edge) {
                if (py < y + h / 2) blend_px(&fb[py * W + px], 255, 255, 255, (uint8_t)(215 * alpha));
                else blend_px(&fb[py * W + px], 180, 228, 255, (uint8_t)(135 * alpha));
            }
        }
    }
}

static void draw_circle(uint32_t *fb, int W, int H, float cx, float cy, float rad, uint8_t r, uint8_t g8, uint8_t b, uint8_t a) {
    if (a == 0) return;
    int x0 = (int)(cx - rad - 1), y0 = (int)(cy - rad - 1);
    int x1 = (int)(cx + rad + 2), y1 = (int)(cy + rad + 2);
    if (x0 < 0) x0 = 0; if (y0 < 0) y0 = 0;
    if (x1 > W) x1 = W; if (y1 > H) y1 = H;
    for (int py = y0; py < y1; py++) {
        for (int px = x0; px < x1; px++) {
            float d = hypotf(px - cx, py - cy);
            if (d <= rad) {
                float cov = (rad - d) < 1.0f ? (rad - d) : 1.0f;
                blend_px(&fb[py * W + px], r, g8, b, (uint8_t)(a * cov));
            }
        }
    }
}

static void draw_ring(uint32_t *fb, int W, int H, float cx, float cy, float r_out, float r_in, uint8_t r, uint8_t g8, uint8_t b, uint8_t a) {
    if (a == 0) return;
    int x0 = (int)(cx - r_out - 1), y0 = (int)(cy - r_out - 1);
    int x1 = (int)(cx + r_out + 2), y1 = (int)(cy + r_out + 2);
    if (x0 < 0) x0 = 0; if (y0 < 0) y0 = 0;
    if (x1 > W) x1 = W; if (y1 > H) y1 = H;
    for (int py = y0; py < y1; py++) {
        for (int px = x0; px < x1; px++) {
            float d = hypotf(px - cx, py - cy);
            if (d <= r_out && d >= r_in) blend_px(&fb[py * W + px], r, g8, b, a);
        }
    }
}

static const uint8_t *glyph5x7(char c) {
    static const uint8_t sp[7] = {0,0,0,0,0,0,0};
    static const struct { char c; uint8_t r[7]; } t[] = {
        {'0',{0x0E,0x11,0x13,0x15,0x19,0x11,0x0E}}, {'1',{0x04,0x0C,0x04,0x04,0x04,0x04,0x0E}},
        {'2',{0x0E,0x11,0x01,0x06,0x08,0x10,0x1F}}, {'3',{0x1E,0x01,0x01,0x0E,0x01,0x01,0x1E}},
        {'4',{0x02,0x06,0x0A,0x12,0x1F,0x02,0x02}}, {'5',{0x1F,0x10,0x1E,0x01,0x01,0x11,0x0E}},
        {'6',{0x06,0x08,0x10,0x1E,0x11,0x11,0x0E}}, {'7',{0x1F,0x01,0x02,0x04,0x08,0x08,0x08}},
        {'8',{0x0E,0x11,0x11,0x0E,0x11,0x11,0x0E}}, {'9',{0x0E,0x11,0x11,0x0F,0x01,0x02,0x0C}},
        {'A',{0x0E,0x11,0x11,0x1F,0x11,0x11,0x11}}, {'B',{0x1E,0x11,0x11,0x1E,0x11,0x11,0x1E}},
        {'C',{0x0E,0x11,0x10,0x10,0x10,0x11,0x0E}}, {'D',{0x1E,0x11,0x11,0x11,0x11,0x11,0x1E}},
        {'E',{0x1F,0x10,0x10,0x1E,0x10,0x10,0x1F}}, {'F',{0x1F,0x10,0x10,0x1E,0x10,0x10,0x10}},
        {'G',{0x0E,0x11,0x10,0x17,0x11,0x11,0x0F}}, {'H',{0x11,0x11,0x11,0x1F,0x11,0x11,0x11}},
        {'I',{0x0E,0x04,0x04,0x04,0x04,0x04,0x0E}}, {'J',{0x07,0x02,0x02,0x02,0x12,0x12,0x0C}},
        {'K',{0x11,0x12,0x14,0x18,0x14,0x12,0x11}}, {'L',{0x10,0x10,0x10,0x10,0x10,0x10,0x1F}},
        {'M',{0x11,0x1B,0x15,0x15,0x11,0x11,0x11}}, {'N',{0x11,0x19,0x15,0x13,0x11,0x11,0x11}},
        {'O',{0x0E,0x11,0x11,0x11,0x11,0x11,0x0E}}, {'P',{0x1E,0x11,0x11,0x1E,0x10,0x10,0x10}},
        {'Q',{0x0E,0x11,0x11,0x11,0x15,0x12,0x0D}}, {'R',{0x1E,0x11,0x11,0x1E,0x14,0x12,0x11}},
        {'S',{0x0F,0x10,0x10,0x0E,0x01,0x01,0x1E}}, {'T',{0x1F,0x04,0x04,0x04,0x04,0x04,0x04}},
        {'U',{0x11,0x11,0x11,0x11,0x11,0x11,0x0E}}, {'V',{0x11,0x11,0x11,0x11,0x11,0x0A,0x04}},
        {'W',{0x11,0x11,0x11,0x15,0x15,0x1B,0x11}}, {'X',{0x11,0x11,0x0A,0x04,0x0A,0x11,0x11}},
        {'Y',{0x11,0x11,0x0A,0x04,0x04,0x04,0x04}}, {'Z',{0x1F,0x01,0x02,0x04,0x08,0x10,0x1F}},
        {'+',{0x00,0x04,0x04,0x1F,0x04,0x04,0x00}}, {'-',{0x00,0x00,0x00,0x1F,0x00,0x00,0x00}},
        {'=',{0x00,0x00,0x1F,0x00,0x1F,0x00,0x00}}, {'/',{0x01,0x02,0x02,0x04,0x08,0x08,0x10}},
        {'.',{0x00,0x00,0x00,0x00,0x00,0x0C,0x0C}}, {',',{0x00,0x00,0x00,0x00,0x04,0x04,0x08}},
        {'<',{0x02,0x04,0x08,0x10,0x08,0x04,0x02}}, {'>',{0x08,0x04,0x02,0x01,0x02,0x04,0x08}},
        {'^',{0x04,0x0A,0x11,0x00,0x00,0x00,0x00}}, {'v',{0x00,0x00,0x00,0x00,0x11,0x0A,0x04}},
        {'[',{0x0E,0x08,0x08,0x08,0x08,0x08,0x0E}}, {']',{0x0E,0x02,0x02,0x02,0x02,0x02,0x0E}},
        {';',{0x00,0x04,0x04,0x00,0x04,0x04,0x08}}, {'\'',{0x04,0x04,0x08,0x00,0x00,0x00,0x00}},
        {'*',{0x00,0x04,0x15,0x0E,0x15,0x04,0x00}}
    };
    if (c >= 'a' && c <= 'z') c -= 32;
    for (size_t i = 0; i < sizeof(t)/sizeof(t[0]); i++) if (t[i].c == c) return t[i].r;
    return sp;
}

static void draw_text_center(uint32_t *fb, int W, int H, int rx, int ry, int rw, int rh, const char *s, int sc, uint8_t r, uint8_t g8, uint8_t b, float alpha) {
    uint8_t a = (uint8_t)(245 * alpha);
    if (a == 0) return;
    int len = (int)strlen(s);
    int tw = len * 6 * sc - sc, th = 7 * sc;
    int sx = rx + (rw - tw) / 2, sy = ry + (rh - th) / 2;
    for (int i = 0; i < len; i++) {
        const uint8_t *bm = glyph5x7(s[i]);
        for (int row = 0; row < 7; row++)
            for (int col = 0; col < 5; col++)
                if (bm[row] & (1 << (4 - col)))
                    for (int dy = 0; dy < sc; dy++)
                        for (int dx = 0; dx < sc; dx++) {
                            int px = sx + i * 6 * sc + col * sc + dx;
                            int py = sy + row * sc + dy;
                            if (px >= 0 && px < W && py >= 0 && py < H)
                                blend_px(&fb[py * W + px], r, g8, b, a);
                        }
    }
}

static void draw_seg(uint32_t *fb, int W, int H, float x0, float y0, float x1, float y1, float th, uint8_t r, uint8_t g8, uint8_t b, uint8_t a) {
    float dx = x1 - x0, dy = y1 - y0, len = hypotf(dx, dy);
    int steps = (int)(len * 2.0f) + 1;
    for (int i = 0; i <= steps; i++) {
        float t = (float)i / (float)steps;
        draw_circle(fb, W, H, x0 + dx * t, y0 + dy * t, th * 0.5f, r, g8, b, a);
    }
}

static void draw_arc(uint32_t *fb, int W, int H, float cx, float cy, float ro, float ri, float a0, float a1, uint8_t r, uint8_t g8, uint8_t b, uint8_t a) {
    int x0 = (int)(cx - ro - 1), y0 = (int)(cy - ro - 1), x1 = (int)(cx + ro + 2), y1 = (int)(cy + ro + 2);
    if (x0 < 0) x0 = 0; if (y0 < 0) y0 = 0; if (x1 > W) x1 = W; if (y1 > H) y1 = H;
    for (int py = y0; py < y1; py++) {
        for (int px = x0; px < x1; px++) {
            float d = hypotf(px - cx, py - cy);
            if (d <= ro && d >= ri) {
                float ang = atan2f((float)py - cy, (float)px - cx);
                bool in = (a0 <= a1) ? (ang >= a0 && ang <= a1) : (ang >= a0 || ang <= a1);
                if (in) blend_px(&fb[py * W + px], r, g8, b, a);
            }
        }
    }
}

static void draw_icon(uint32_t *fb, int W, int H, int x, int y, int sz, int kind, float alpha) {
    if (alpha <= 0.01f) return;
    float cx = x + sz * 0.5f, cy = y + sz * 0.5f, r = sz * 0.33f;
    uint8_t a250 = (uint8_t)(250 * alpha);
    switch (kind) {
        case IC_CHROME:
            draw_arc(fb, W, H, cx, cy, r, r * 0.46f, -2.62f, -0.52f, 239, 68, 68, a250);
            draw_arc(fb, W, H, cx, cy, r, r * 0.46f, -0.52f, 1.57f, 250, 204, 21, a250);
            draw_arc(fb, W, H, cx, cy, r, r * 0.46f, 1.57f, -2.62f, 34, 197, 94, a250);
            draw_circle(fb, W, H, cx, cy, r * 0.48f, 255, 255, 255, a250);
            draw_circle(fb, W, H, cx, cy, r * 0.35f, 56, 189, 248, a250);
            break;
        case IC_FILES:
            draw_rrect(fb, W, H, (int)(cx - r), (int)(cy - r * 0.72f), (int)(r * 0.92f), (int)(r * 0.52f), 4, 245, 158, 11, a250);
            draw_rrect(fb, W, H, (int)(cx - r), (int)(cy - r * 0.42f), (int)(r * 2.0f), (int)(r * 1.38f), 7, 251, 191, 36, a250);
            draw_rrect(fb, W, H, (int)(cx - r * 0.86f), (int)(cy - r * 0.14f), (int)(r * 1.72f), 3, 1, 255, 255, 255, (uint8_t)(165 * alpha));
            break;
        case IC_NOTES:
            draw_rrect(fb, W, H, (int)(cx - r * 0.78f), (int)(cy - r * 0.95f), (int)(r * 1.56f), (int)(r * 1.9f), 7, 52, 211, 153, a250);
            for (int k = 0; k < 3; k++)
                draw_rrect(fb, W, H, (int)(cx - r * 0.48f), (int)(cy - r * 0.46f + k * r * 0.44f), (int)(r * 0.96f), 3, 1, 255, 255, 255, a250);
            break;
        case IC_TERM:
            draw_rrect(fb, W, H, (int)(cx - r), (int)(cy - r * 0.82f), (int)(r * 2.0f), (int)(r * 1.64f), 8, 15, 23, 42, (uint8_t)(215 * alpha));
            draw_seg(fb, W, H, cx - r * 0.52f, cy - r * 0.30f, cx - r * 0.10f, cy, 3.2f, 56, 239, 125, a250);
            draw_seg(fb, W, H, cx - r * 0.10f, cy, cx - r * 0.52f, cy + r * 0.30f, 3.2f, 56, 239, 125, a250);
            draw_seg(fb, W, H, cx + r * 0.08f, cy + r * 0.32f, cx + r * 0.56f, cy + r * 0.32f, 3.2f, 226, 232, 240, a250);
            break;
        case IC_APPS: {
            int s = (int)(r * 0.72f), gap = (int)(r * 0.24f);
            draw_rrect(fb, W, H, (int)(cx - s - gap/2), (int)(cy - s - gap/2), s, s, 5, 76, 201, 255, a250);
            draw_rrect(fb, W, H, (int)(cx + gap/2), (int)(cy - s - gap/2), s, s, 5, 167, 139, 250, a250);
            draw_rrect(fb, W, H, (int)(cx - s - gap/2), (int)(cy + gap/2), s, s, 5, 52, 211, 153, a250);
            draw_rrect(fb, W, H, (int)(cx + gap/2), (int)(cy + gap/2), s, s, 5, 251, 191, 36, a250);
            break;
        }
        case IC_WIFI: {
            uint8_t wr = g.wifi_on ? 56 : 160, wg = g.wifi_on ? 195 : 174, wb = g.wifi_on ? 255 : 192;
            draw_arc(fb, W, H, cx, cy + r * 0.52f, r * 1.10f, r * 0.88f, -2.36f, -0.78f, wr, wg, wb, a250);
            draw_arc(fb, W, H, cx, cy + r * 0.52f, r * 0.72f, r * 0.52f, -2.36f, -0.78f, wr, wg, wb, a250);
            draw_circle(fb, W, H, cx, cy + r * 0.45f, r * 0.22f, 255, 255, 255, a250);
            break;
        }
        case IC_BT:
            draw_circle(fb, W, H, cx, cy, r * 0.90f, g.bt_on ? 59 : 100, g.bt_on ? 130 : 116, g.bt_on ? 246 : 139, (uint8_t)(210 * alpha));
            draw_seg(fb, W, H, cx, cy - r * 0.56f, cx, cy + r * 0.56f, 2.8f, 255, 255, 255, a250);
            draw_seg(fb, W, H, cx, cy - r * 0.56f, cx + r * 0.36f, cy - r * 0.24f, 2.6f, 255, 255, 255, a250);
            draw_seg(fb, W, H, cx + r * 0.36f, cy - r * 0.24f, cx - r * 0.32f, cy + r * 0.26f, 2.6f, 255, 255, 255, a250);
            draw_seg(fb, W, H, cx, cy + r * 0.56f, cx + r * 0.36f, cy + r * 0.24f, 2.6f, 255, 255, 255, a250);
            draw_seg(fb, W, H, cx + r * 0.36f, cy + r * 0.24f, cx - r * 0.32f, cy - r * 0.26f, 2.6f, 255, 255, 255, a250);
            break;
        case IC_TORCH:
            if (g.torch_on) draw_circle(fb, W, H, cx, cy - r * 0.45f, r * 0.55f, 250, 204, 21, (uint8_t)(165 * alpha));
            draw_rrect(fb, W, H, (int)(cx - r * 0.26f), (int)(cy - r * 0.15f), (int)(r * 0.52f), (int)(r * 1.05f), 4, 226, 232, 240, a250);
            draw_rrect(fb, W, H, (int)(cx - r * 0.44f), (int)(cy - r * 0.55f), (int)(r * 0.88f), (int)(r * 0.44f), 4, g.torch_on ? 250 : 148, g.torch_on ? 204 : 163, g.torch_on ? 21 : 184, a250);
            break;
        case IC_POWER:
            draw_arc(fb, W, H, cx, cy + r * 0.06f, r * 0.85f, r * 0.58f, -1.05f, -2.09f, 248, 113, 113, a250);
            draw_rrect(fb, W, H, (int)(cx - 2), (int)(cy - r * 0.92f), 4, (int)(r * 0.85f), 2, 255, 255, 255, a250);
            break;
        case IC_KB:
            draw_rrect(fb, W, H, (int)(cx - r), (int)(cy - r * 0.66f), (int)(r * 2.0f), (int)(r * 1.32f), 6, 192, 132, 252, (uint8_t)(220 * alpha));
            for (int kr = 0; kr < 2; kr++)
                for (int kc = 0; kc < 4; kc++)
                    draw_rrect(fb, W, H, (int)(cx - r * 0.76f + kc * r * 0.40f), (int)(cy - r * 0.44f + kr * r * 0.34f), (int)(r * 0.28f), (int)(r * 0.22f), 2, 255, 255, 255, a250);
            draw_rrect(fb, W, H, (int)(cx - r * 0.52f), (int)(cy + r * 0.26f), (int)(r * 1.04f), (int)(r * 0.20f), 2, 255, 255, 255, a250);
            break;
        case IC_HIDE:
            draw_seg(fb, W, H, cx + r * 0.25f, cy - r * 0.45f, cx - r * 0.25f, cy, 3.0f, 240, 248, 255, a250);
            draw_seg(fb, W, H, cx - r * 0.25f, cy, cx + r * 0.25f, cy + r * 0.45f, 3.0f, 240, 248, 255, a250);
            break;
    }
}

static void launch_cmd(const char *cmd) {
    pid_t p = fork();
    if (p == 0) {
        setsid();
        execl("/bin/sh", "sh", "-c", cmd, (char *)NULL);
        _exit(127);
    }
}

static void trigger_burst(int surf_id, int cx, int cy) {
    g.burst_surf = surf_id;
    g.burst_x = cx;
    g.burst_y = cy;
    g.burst_t = 1.0f;
    g.win[surf_id].dirty = true;
}

static void toggle_torch(void) {
    g.torch_on = !g.torch_on;
    int fd = open("/sys/class/leds/torch_led/brightness", O_WRONLY);
    if (fd >= 0) { const char *v = g.torch_on ? "8" : "0"; if (write(fd, v, 1) < 0) {} close(fd); }
    g.win[SURF_BG].dirty = true;
    g.win[SURF_BOTTOM].dirty = true;
}

static void run_action(int kind, int surf_id, int cx, int cy) {
    trigger_burst(surf_id, cx, cy);
    switch (kind) {
        case IC_CHROME:
            launch_cmd("chromium --ozone-platform=wayland --force-device-scale-factor=1.5 --no-sandbox --disable-gpu-sandbox --disable-dev-shm-usage --user-data-dir=/root/.config/chromium >/tmp/chrome.log 2>&1");
            break;
        case IC_FILES:  launch_cmd("thunar >/tmp/thunar.log 2>&1"); break;
        case IC_NOTES:  launch_cmd("mousepad >/tmp/mousepad.log 2>&1"); break;
        case IC_TERM:   launch_cmd("foot >/tmp/foot.log 2>&1"); break;
        case IC_APPS:   launch_cmd("wofi --show drun >/tmp/wofi.log 2>&1"); break;
        case IC_WIFI:
            g.wifi_on = !g.wifi_on;
            launch_cmd("foot -e nmtui >/tmp/wifi.log 2>&1");
            g.win[SURF_BG].dirty = true; g.win[SURF_BOTTOM].dirty = true;
            break;
        case IC_BT:
            g.bt_on = !g.bt_on;
            launch_cmd(g.bt_on ? "rfkill unblock bluetooth 2>/dev/null || true" : "rfkill block bluetooth 2>/dev/null || true");
            g.win[SURF_BOTTOM].dirty = true;
            break;
        case IC_TORCH:  toggle_torch(); break;
        case IC_POWER: {
            uint64_t t = now_ms();
            if (t - g.last_power_ms < 2500) launch_cmd("systemctl poweroff");
            g.last_power_ms = t;
            break;
        }
    }
}

static void vk_send_key(uint32_t code, uint32_t mods) {
    if (!g.vk) return;
    uint32_t tm = (uint32_t)now_ms();
    if (mods) zwp_virtual_keyboard_v1_modifiers(g.vk, mods, 0, 0, 0);
    zwp_virtual_keyboard_v1_key(g.vk, tm, code, 1);
    zwp_virtual_keyboard_v1_key(g.vk, tm + 10, code, 0);
    if (mods) zwp_virtual_keyboard_v1_modifiers(g.vk, 0, 0, 0, 0);
    wl_display_flush(g.dpy);
}

static void switch_desktop(int d) {
    if (d < 1) d = g.desk_count;
    if (d > g.desk_count) d = 1;
    g.active_desk = d;
    uint32_t keys[4] = { KEY_1, KEY_2, KEY_3, KEY_4 };
    vk_send_key(keys[(d - 1) % 4], 64);
    g.win[SURF_TOP].dirty = true;
}

static void alloc_shm_buf(LayerWin *lw, int w, int h) {
    if (lw->buf && lw->w == w && lw->h == h) return;
    if (lw->buf) { wl_buffer_destroy(lw->buf); lw->buf = NULL; }
    if (lw->px) { munmap(lw->px, (size_t)lw->w * (size_t)lw->h * 4); lw->px = NULL; }
    if (w <= 0 || h <= 0) return;
    int stride = w * 4;
    size_t sz = (size_t)stride * (size_t)h;
    int fd = memfd_create("m21-shm", MFD_CLOEXEC);
    if (fd < 0) return;
    if (ftruncate(fd, (off_t)sz) < 0) { close(fd); return; }
    uint32_t *px = mmap(NULL, sz, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
    if (px == MAP_FAILED) { close(fd); return; }
    struct wl_shm_pool *pool = wl_shm_create_pool(g.shm, fd, (int)sz);
    lw->buf = wl_shm_pool_create_buffer(pool, 0, w, h, stride, WL_SHM_FORMAT_ARGB8888);
    wl_shm_pool_destroy(pool);
    close(fd);
    lw->px = px; lw->w = w; lw->h = h;
}

typedef struct { const char *lbl; uint32_t code; float w; int special; } KeyDef;
static const KeyDef kb_rows[5][14] = {
    { {"ESC",KEY_ESC,1.2f,0},{"1",KEY_1,1,0},{"2",KEY_2,1,0},{"3",KEY_3,1,0},{"4",KEY_4,1,0},{"5",KEY_5,1,0},{"6",KEY_6,1,0},{"7",KEY_7,1,0},{"8",KEY_8,1,0},{"9",KEY_9,1,0},{"0",KEY_0,1,0},{"-",KEY_MINUS,1,0},{"=",KEY_EQUAL,1,0},{"BK",KEY_BACKSPACE,1.6f,0} },
    { {"TAB",KEY_TAB,1.4f,0},{"Q",KEY_Q,1,0},{"W",KEY_W,1,0},{"E",KEY_E,1,0},{"R",KEY_R,1,0},{"T",KEY_T,1,0},{"Y",KEY_Y,1,0},{"U",KEY_U,1,0},{"I",KEY_I,1,0},{"O",KEY_O,1,0},{"P",KEY_P,1,0},{"[",KEY_LEFTBRACE,1,0},{"]",KEY_RIGHTBRACE,1,0},{"/",KEY_SLASH,1.4f,0} },
    { {"CTR",KEY_LEFTCTRL,1.6f,2},{"A",KEY_A,1,0},{"S",KEY_S,1,0},{"D",KEY_D,1,0},{"F",KEY_F,1,0},{"G",KEY_G,1,0},{"H",KEY_H,1,0},{"J",KEY_J,1,0},{"K",KEY_K,1,0},{"L",KEY_L,1,0},{";",KEY_SEMICOLON,1,0},{"'",KEY_APOSTROPHE,1,0},{"ENTER",KEY_ENTER,2.2f,0},{NULL,0,0,0} },
    { {"SHF",KEY_LEFTSHIFT,1.8f,1},{"Z",KEY_Z,1,0},{"X",KEY_X,1,0},{"C",KEY_C,1,0},{"V",KEY_V,1,0},{"B",KEY_B,1,0},{"N",KEY_N,1,0},{"M",KEY_M,1,0},{",",KEY_COMMA,1,0},{".",KEY_DOT,1,0},{"^",KEY_UP,1,0},{"HIDE",0,2.0f,5},{NULL,0,0,0},{NULL,0,0,0} },
    { {"CPY",0,1.8f,3},{"PST",0,1.8f,4},{"SPACE",KEY_SPACE,6.4f,0},{"<",KEY_LEFT,1.2f,0},{"v",KEY_DOWN,1.2f,0},{">",KEY_RIGHT,1.4f,0},{NULL,0,0,0},{NULL,0,0,0},{NULL,0,0,0},{NULL,0,0,0},{NULL,0,0,0},{NULL,0,0,0},{NULL,0,0,0},{NULL,0,0,0} }
};

static void render_burst(LayerWin *lw) {
    if (g.burst_t > 0.01f && g.burst_surf == lw->id) {
        float p = 1.0f - g.burst_t;
        float rad = 28.0f + p * 85.0f;
        draw_ring(lw->px, lw->w, lw->h, (float)g.burst_x, (float)g.burst_y, rad, rad - 8.0f, 125, 225, 255, (uint8_t)(210 * g.burst_t));
        draw_circle(lw->px, lw->w, lw->h, (float)g.burst_x, (float)g.burst_y, rad * 0.65f, 255, 255, 255, (uint8_t)(75 * g.burst_t));
    }
}

static void render_bg(LayerWin *lw) {
    int W = lw->w, H = lw->h;
    if (g.wp_rgba) {
        for (int y = 0; y < H; y++) {
            int sy = y * WP_H / H;
            for (int x = 0; x < W; x++) {
                int sx = x * WP_W / W;
                const uint8_t *p = &g.wp_rgba[(sy * WP_W + sx) * 4];
                lw->px[y * W + x] = 0xFF000000u | ((uint32_t)p[0] << 16) | ((uint32_t)p[1] << 8) | p[2];
            }
        }
    } else {
        for (int y = 0; y < H; y++) {
            uint8_t c = (uint8_t)(10 + y * 18 / H);
            for (int x = 0; x < W; x++) lw->px[y * W + x] = premul(c, c + 6, c + 16, 255);
        }
    }
    static const int sc_icons[8] = { IC_CHROME, IC_FILES, IC_NOTES, IC_TERM, IC_APPS, IC_WIFI, IC_TORCH, IC_POWER };
    for (int i = 0; i < 8; i++) {
        int col = i % 2, row = i / 2;
        int bx = 104 + col * 124, by = 78 + row * 132;
        bool act = (sc_icons[i] == IC_TORCH && g.torch_on) || (sc_icons[i] == IC_WIFI && g.wifi_on);
        draw_glass_tile(lw->px, W, H, bx, by, 104, 104, 26, act, 1.0f);
        draw_icon(lw->px, W, H, bx, by, 104, sc_icons[i], 1.0f);
    }
    render_burst(lw);
}

static void render_left(LayerWin *lw) {
    int W = lw->w, H = lw->h;
    memset(lw->px, 0, (size_t)W * (size_t)H * 4);
    if (lw->shrunk) {
        draw_glass_tile(lw->px, W, H, 2, H - 120, 18, 84, 9, false, 1.0f);
        draw_text_center(lw->px, W, H, 2, H - 120, 18, 84, ">", 1, 56, 189, 248, 1.0f);
        return;
    }
    float a = clampf(lw->anim, 0.0f, 1.0f);
    int ox = (int)(-(1.0f - a) * 80.0f);
    static const int top_ic[3] = { IC_CHROME, IC_FILES, IC_NOTES };
    static const int bot_ic[3] = { IC_TERM, IC_APPS, IC_HIDE };
    int top_y0 = 42, bot_y0 = H - 236;
    draw_glass_tile(lw->px, W, H, ox + 6, top_y0 - 8, 68, 3 * 64 + 12, 18, false, a);
    for (int i = 0; i < 3; i++) {
        draw_glass_tile(lw->px, W, H, ox + 11, top_y0 + i * 64, 58, 58, 15, false, a);
        draw_icon(lw->px, W, H, ox + 11, top_y0 + i * 64, 58, top_ic[i], a);
    }
    draw_glass_tile(lw->px, W, H, ox + 6, bot_y0 - 8, 68, 3 * 64 + 12, 18, false, a);
    for (int i = 0; i < 3; i++) {
        draw_glass_tile(lw->px, W, H, ox + 11, bot_y0 + i * 64, 58, 58, 15, false, a);
        draw_icon(lw->px, W, H, ox + 11, bot_y0 + i * 64, 58, bot_ic[i], a);
    }
    render_burst(lw);
}

static void render_bottom(LayerWin *lw) {
    int W = lw->w, H = lw->h;
    memset(lw->px, 0, (size_t)W * (size_t)H * 4);
    if (lw->shrunk) {
        draw_glass_tile(lw->px, W, H, (W - 124) / 2, 2, 124, 18, 9, false, 1.0f);
        draw_text_center(lw->px, W, H, (W - 124) / 2, 2, 124, 18, "^", 1, 56, 189, 248, 1.0f);
        return;
    }
    float a = clampf(lw->anim, 0.0f, 1.0f);
    int oy = (int)((1.0f - a) * 76.0f);
    static const int dock_ic[10] = { IC_CHROME, IC_FILES, IC_NOTES, IC_TERM, IC_APPS, IC_WIFI, IC_BT, IC_TORCH, IC_KB, IC_HIDE };
    for (int i = 0; i < 10; i++) {
        int bx = 8 + i * 68;
        bool act = (dock_ic[i] == IC_WIFI && g.wifi_on) || (dock_ic[i] == IC_BT && g.bt_on) ||
                   (dock_ic[i] == IC_TORCH && g.torch_on) || (dock_ic[i] == IC_KB && g.win[SURF_KB].target > 0.5f);
        draw_glass_tile(lw->px, W, H, bx, oy + 6, 62, 62, 18, act, a);
        if (dock_ic[i] == IC_HIDE) draw_text_center(lw->px, W, H, bx, oy + 6, 62, 62, "v", 2, 226, 232, 240, a);
        else draw_icon(lw->px, W, H, bx, oy + 6, 62, dock_ic[i], a);
    }
    render_burst(lw);
}

static void render_top(LayerWin *lw) {
    int W = lw->w, H = lw->h;
    memset(lw->px, 0, (size_t)W * (size_t)H * 4);
    if (lw->shrunk) {
        draw_glass_tile(lw->px, W, H, (W - 124) / 2, 2, 124, 18, 9, false, 1.0f);
        draw_text_center(lw->px, W, H, (W - 124) / 2, 2, 124, 18, "v", 1, 56, 189, 248, 1.0f);
        return;
    }
    float a = clampf(lw->anim, 0.0f, 1.0f);
    int oy = (int)(-(1.0f - a) * 68.0f);
    draw_glass_tile(lw->px, W, H, 2, oy + 2, W - 4, H - 4, 16, false, a * 0.85f);
    draw_glass_tile(lw->px, W, H, 10, oy + 12, 38, 44, 10, false, a);
    draw_text_center(lw->px, W, H, 10, oy + 12, 38, 44, "-", 2, 255, 255, 255, a);
    for (int i = 1; i <= 4; i++) {
        int cx = 56 + (i - 1) * 78;
        bool act = (g.active_desk == i);
        draw_glass_tile(lw->px, W, H, cx, oy + 8, 70, 52, 12, act, a);
        char buf[4];
        snprintf(buf, sizeof(buf), act ? "*%d" : "%d", i);
        draw_text_center(lw->px, W, H, cx, oy + 8, 70, 52, buf, 2, 255, 255, 255, a);
    }
    draw_glass_tile(lw->px, W, H, 370, oy + 12, 38, 44, 10, false, a);
    draw_text_center(lw->px, W, H, 370, oy + 12, 38, 44, "+", 2, 56, 189, 248, a);
    draw_glass_tile(lw->px, W, H, 414, oy + 12, 36, 44, 10, false, a);
    draw_text_center(lw->px, W, H, 414, oy + 12, 36, 44, "^", 2, 226, 232, 240, a);
}

static void render_kb(LayerWin *lw) {
    int W = lw->w, H = lw->h;
    memset(lw->px, 0, (size_t)W * (size_t)H * 4);
    if (lw->shrunk) {
        const char *lbl[4] = { "KB", "CP", "PS", "EN" };
        for (int i = 0; i < 4; i++) {
            draw_glass_tile(lw->px, W, H, 4, 6 + i * 58, 50, 50, 14, i == 0, 1.0f);
            draw_text_center(lw->px, W, H, 4, 6 + i * 58, 50, 50, lbl[i], 2, 255, 255, 255, 1.0f);
        }
        return;
    }
    float a = clampf(lw->anim, 0.0f, 1.0f);
    int oy = (int)((1.0f - a) * (float)H);
    draw_glass_tile(lw->px, W, H, 0, oy, W, H, 20, false, a);
    int pad = 8, rh = (H - pad * 6) / 5;
    for (int r = 0; r < 5; r++) {
        float total = 0; int cnt = 0;
        for (int c = 0; c < 14 && kb_rows[r][c].lbl; c++) { total += kb_rows[r][c].w; cnt++; }
        float avail = (float)(W - pad * (cnt + 1));
        float x = (float)pad;
        int y = oy + pad + r * (rh + pad);
        for (int c = 0; c < cnt; c++) {
            int kw = (int)(avail * kb_rows[r][c].w / total);
            bool act = (kb_rows[r][c].special == 1 && g.shift_on) ||
                       (kb_rows[r][c].special == 2 && g.ctrl_on) ||
                       (g.flash_t > 0.05f && g.flash_r == r && g.flash_c == c);
            draw_glass_tile(lw->px, W, H, (int)x, y, kw, rh, 11, act, a);
            draw_text_center(lw->px, W, H, (int)x, y, kw, rh, kb_rows[r][c].lbl, 2, 255, 255, 255, a);
            x += kw + pad;
        }
    }
}

static void redraw_win(LayerWin *lw) {
    if (!lw->configured || lw->w <= 0 || lw->h <= 0) return;
    alloc_shm_buf(lw, lw->w, lw->h);
    if (!lw->buf || !lw->px) return;
    switch (lw->id) {
        case SURF_BG:     render_bg(lw); break;
        case SURF_LEFT:   render_left(lw); break;
        case SURF_BOTTOM: render_bottom(lw); break;
        case SURF_TOP:    render_top(lw); break;
        case SURF_KB:     render_kb(lw); break;
    }
    wl_surface_attach(lw->wl_surf, lw->buf, 0, 0);
    wl_surface_damage_buffer(lw->wl_surf, 0, 0, lw->w, lw->h);
    wl_surface_commit(lw->wl_surf);
    lw->dirty = false;
}

static void apply_panel_size(int id, bool open_sz) {
    LayerWin *lw = &g.win[id];
    lw->shrunk = !open_sz;
    if (id == SURF_LEFT) {
        zwlr_layer_surface_v1_set_size(lw->layer_surf, open_sz ? 80 : 22, 0);
    } else if (id == SURF_BOTTOM) {
        zwlr_layer_surface_v1_set_size(lw->layer_surf, open_sz ? 690 : 140, open_sz ? 76 : 22);
    } else if (id == SURF_TOP) {
        zwlr_layer_surface_v1_set_size(lw->layer_surf, open_sz ? 460 : 140, open_sz ? 68 : 22);
    } else if (id == SURF_KB) {
        if (open_sz) {
            zwlr_layer_surface_v1_set_anchor(lw->layer_surf, ZWLR_LAYER_SURFACE_V1_ANCHOR_BOTTOM);
            zwlr_layer_surface_v1_set_margin(lw->layer_surf, 0, 0, 8, 0);
            zwlr_layer_surface_v1_set_size(lw->layer_surf, 1040, 290);
        } else {
            zwlr_layer_surface_v1_set_anchor(lw->layer_surf, ZWLR_LAYER_SURFACE_V1_ANCHOR_RIGHT);
            zwlr_layer_surface_v1_set_margin(lw->layer_surf, 0, 6, 0, 0);
            zwlr_layer_surface_v1_set_size(lw->layer_surf, 58, 240);
        }
    }
    wl_surface_commit(lw->wl_surf);
}

static void set_panel_open(int id, bool open) {
    LayerWin *lw = &g.win[id];
    lw->target = open ? 1.0f : 0.0f;
    if (open && lw->shrunk) {
        lw->anim = 0.02f;
        apply_panel_size(id, true);
    }
    lw->dirty = true;
    if (id == SURF_KB) g.win[SURF_BOTTOM].dirty = true;
}

static bool any_animating(void) {
    if (g.burst_t > 0.01f || g.flash_t > 0.01f) return true;
    for (int i = 1; i < SURF_COUNT; i++) {
        if (fabsf(g.win[i].anim - g.win[i].target) > 0.01f) return true;
    }
    return false;
}

static void step_animations(void) {
    uint64_t now = now_ms();
    float dt = (float)(now - g.last_tick_ms) / 1000.0f;
    if (dt < 0.001f) dt = 0.016f;
    if (dt > 0.05f) dt = 0.05f;
    g.last_tick_ms = now;
    float k = 1.0f - expf(-22.0f * dt);
    if (g.burst_t > 0.01f) {
        g.burst_t -= dt * 4.5f;
        if (g.burst_t < 0.0f) g.burst_t = 0.0f;
        if (g.burst_surf >= 0 && g.burst_surf < SURF_COUNT) g.win[g.burst_surf].dirty = true;
    }
    if (g.flash_t > 0.01f) {
        g.flash_t -= dt * 7.0f;
        if (g.flash_t < 0.0f) g.flash_t = 0.0f;
        g.win[SURF_KB].dirty = true;
    }
    for (int i = 1; i < SURF_COUNT; i++) {
        LayerWin *lw = &g.win[i];
        if (fabsf(lw->anim - lw->target) > 0.01f) {
            lw->anim += (lw->target - lw->anim) * k;
            if (fabsf(lw->anim - lw->target) <= 0.015f) {
                lw->anim = lw->target;
                if (lw->target < 0.5f && !lw->shrunk) apply_panel_size(i, false);
            }
            lw->dirty = true;
        }
    }
    for (int i = 0; i < SURF_COUNT; i++) if (g.win[i].dirty) redraw_win(&g.win[i]);
    wl_display_flush(g.dpy);
}

static void handle_tap(struct wl_surface *surf, int x, int y) {
    int id = -1;
    for (int i = 0; i < SURF_COUNT; i++) if (g.win[i].wl_surf == surf) id = i;
    if (id < 0) return;
    LayerWin *lw = &g.win[id];
    if (id == SURF_BG) {
        static const int sc_icons[8] = { IC_CHROME, IC_FILES, IC_NOTES, IC_TERM, IC_APPS, IC_WIFI, IC_TORCH, IC_POWER };
        for (int i = 0; i < 8; i++) {
            int col = i % 2, row = i / 2;
            int bx = 104 + col * 124, by = 78 + row * 132;
            if (x >= bx && x <= bx + 104 && y >= by && y <= by + 104) {
                run_action(sc_icons[i], SURF_BG, bx + 52, by + 52);
                return;
            }
        }
    } else if (id == SURF_LEFT) {
        if (lw->shrunk) { set_panel_open(SURF_LEFT, true); return; }
        static const int top_ic[3] = { IC_CHROME, IC_FILES, IC_NOTES };
        static const int bot_ic[3] = { IC_TERM, IC_APPS, IC_HIDE };
        int top_y0 = 42, bot_y0 = lw->h - 236;
        for (int i = 0; i < 3; i++) {
            if (y >= top_y0 + i * 64 && y <= top_y0 + i * 64 + 58) { run_action(top_ic[i], SURF_LEFT, 40, top_y0 + i * 64 + 29); return; }
            if (y >= bot_y0 + i * 64 && y <= bot_y0 + i * 64 + 58) {
                if (bot_ic[i] == IC_HIDE) set_panel_open(SURF_LEFT, false);
                else run_action(bot_ic[i], SURF_LEFT, 40, bot_y0 + i * 64 + 29);
                return;
            }
        }
    } else if (id == SURF_BOTTOM) {
        if (lw->shrunk) { set_panel_open(SURF_BOTTOM, true); return; }
        static const int dock_ic[10] = { IC_CHROME, IC_FILES, IC_NOTES, IC_TERM, IC_APPS, IC_WIFI, IC_BT, IC_TORCH, IC_KB, IC_HIDE };
        for (int i = 0; i < 10; i++) {
            int bx = 8 + i * 68;
            if (x >= bx && x <= bx + 62) {
                if (dock_ic[i] == IC_HIDE) set_panel_open(SURF_BOTTOM, false);
                else if (dock_ic[i] == IC_KB) set_panel_open(SURF_KB, g.win[SURF_KB].target < 0.5f);
                else run_action(dock_ic[i], SURF_BOTTOM, bx + 31, 37);
                return;
            }
        }
    } else if (id == SURF_TOP) {
        if (lw->shrunk) { set_panel_open(SURF_TOP, true); return; }
        if (x >= 10 && x <= 48) { switch_desktop(g.active_desk - 1); return; }
        for (int i = 1; i <= 4; i++) {
            int cx = 56 + (i - 1) * 78;
            if (x >= cx && x <= cx + 70) { switch_desktop(i); return; }
        }
        if (x >= 370 && x <= 408) { switch_desktop(g.active_desk + 1); return; }
        if (x >= 414 && x <= 452) { set_panel_open(SURF_TOP, false); return; }
    } else if (id == SURF_KB) {
        if (lw->shrunk) {
            int idx = (y - 6) / 58;
            if (idx == 0) set_panel_open(SURF_KB, true);
            else if (idx == 1) vk_send_key(KEY_C, 4);
            else if (idx == 2) vk_send_key(KEY_V, 4);
            else if (idx == 3) vk_send_key(KEY_ENTER, 0);
            return;
        }
        int pad = 8, rh = (lw->h - pad * 6) / 5;
        int r = (y - pad) / (rh + pad);
        if (r < 0 || r >= 5) return;
        float total = 0; int cnt = 0;
        for (int c = 0; c < 14 && kb_rows[r][c].lbl; c++) { total += kb_rows[r][c].w; cnt++; }
        float avail = (float)(lw->w - pad * (cnt + 1));
        float kx = (float)pad;
        for (int c = 0; c < cnt; c++) {
            int kw = (int)(avail * kb_rows[r][c].w / total);
            if (x >= (int)kx && x <= (int)kx + kw) {
                g.flash_r = r; g.flash_c = c; g.flash_t = 1.0f;
                int sp = kb_rows[r][c].special;
                if (sp == 1) { g.shift_on = !g.shift_on; lw->dirty = true; }
                else if (sp == 2) { g.ctrl_on = !g.ctrl_on; lw->dirty = true; }
                else if (sp == 3) vk_send_key(KEY_C, 4);
                else if (sp == 4) vk_send_key(KEY_V, 4);
                else if (sp == 5) set_panel_open(SURF_KB, false);
                else {
                    uint32_t mods = (g.shift_on ? 1 : 0) | (g.ctrl_on ? 4 : 0);
                    vk_send_key(kb_rows[r][c].code, mods);
                    if (g.shift_on || g.ctrl_on) { g.shift_on = false; g.ctrl_on = false; }
                    lw->dirty = true;
                }
                return;
            }
            kx += kw + pad;
        }
    }
}

static void handle_swipe_or_tap(struct wl_surface *s, int x0, int y0, int x1, int y1) {
    int dx = x1 - x0, dy = y1 - y0;
    int id = -1;
    for (int i = 0; i < SURF_COUNT; i++) if (g.win[i].wl_surf == s) id = i;
    if (id == SURF_LEFT && abs(dx) > 22) { set_panel_open(SURF_LEFT, dx > 0); return; }
    if (id == SURF_BOTTOM && abs(dy) > 22) { set_panel_open(SURF_BOTTOM, dy < 0); return; }
    if (id == SURF_TOP && abs(dy) > 22) { set_panel_open(SURF_TOP, dy > 0); return; }
    if (id == SURF_KB && !g.win[SURF_KB].shrunk && dy > 40) { set_panel_open(SURF_KB, false); return; }
    if (id == SURF_KB && g.win[SURF_KB].shrunk && dx < -20) { set_panel_open(SURF_KB, true); return; }
    handle_tap(s, x0, y0);
}

static void ls_configure(void *data, struct zwlr_layer_surface_v1 *ls, uint32_t serial, uint32_t w, uint32_t h) {
    LayerWin *lw = (LayerWin *)data;
    zwlr_layer_surface_v1_ack_configure(ls, serial);
    lw->w = (int)w; lw->h = (int)h;
    lw->configured = true;
    lw->dirty = true;
    redraw_win(lw);
}
static void ls_closed(void *data, struct zwlr_layer_surface_v1 *ls) { (void)data; (void)ls; }
static const struct zwlr_layer_surface_v1_listener ls_listener = { .configure = ls_configure, .closed = ls_closed };

static void touch_down(void *d, struct wl_touch *t, uint32_t ser, uint32_t tm, struct wl_surface *s, int32_t id, wl_fixed_t x, wl_fixed_t y) {
    (void)d;(void)t;(void)ser;(void)tm;(void)id;
    g.t_surf = s; g.t_x0 = g.t_x1 = wl_fixed_to_int(x); g.t_y0 = g.t_y1 = wl_fixed_to_int(y); g.t_active = true;
}
static void touch_motion(void *d, struct wl_touch *t, uint32_t tm, int32_t id, wl_fixed_t x, wl_fixed_t y) {
    (void)d;(void)t;(void)tm;(void)id;
    if (g.t_active) { g.t_x1 = wl_fixed_to_int(x); g.t_y1 = wl_fixed_to_int(y); }
}
static void touch_up(void *d, struct wl_touch *t, uint32_t ser, uint32_t tm, int32_t id) {
    (void)d;(void)t;(void)ser;(void)tm;(void)id;
    if (g.t_active && g.t_surf) { handle_swipe_or_tap(g.t_surf, g.t_x0, g.t_y0, g.t_x1, g.t_y1); g.t_active = false; }
}
static void touch_frame(void *d, struct wl_touch *t) { (void)d;(void)t; }
static void touch_cancel(void *d, struct wl_touch *t) { (void)d;(void)t; g.t_active = false; }
static const struct wl_touch_listener touch_listener = {
    .down = touch_down, .up = touch_up, .motion = touch_motion, .frame = touch_frame, .cancel = touch_cancel
};

static void ptr_enter(void *d, struct wl_pointer *p, uint32_t ser, struct wl_surface *s, wl_fixed_t x, wl_fixed_t y) {
    (void)d;(void)p;(void)ser; g.ptr_surf = s; g.ptr_x = wl_fixed_to_int(x); g.ptr_y = wl_fixed_to_int(y);
}
static void ptr_leave(void *d, struct wl_pointer *p, uint32_t ser, struct wl_surface *s) { (void)d;(void)p;(void)ser;(void)s; g.ptr_surf = NULL; }
static void ptr_motion(void *d, struct wl_pointer *p, uint32_t tm, wl_fixed_t x, wl_fixed_t y) { (void)d;(void)p;(void)tm; g.ptr_x = wl_fixed_to_int(x); g.ptr_y = wl_fixed_to_int(y); }
static void ptr_button(void *d, struct wl_pointer *p, uint32_t ser, uint32_t tm, uint32_t btn, uint32_t st) {
    (void)d;(void)p;(void)ser;(void)tm;
    if (btn == BTN_LEFT && st == WL_POINTER_BUTTON_STATE_PRESSED && g.ptr_surf) handle_tap(g.ptr_surf, g.ptr_x, g.ptr_y);
}
static void ptr_axis(void *d, struct wl_pointer *p, uint32_t tm, uint32_t ax, wl_fixed_t v) { (void)d;(void)p;(void)tm;(void)ax;(void)v; }
static void ptr_frame(void *d, struct wl_pointer *p) { (void)d;(void)p; }
static void ptr_axis_src(void *d, struct wl_pointer *p, uint32_t s) { (void)d;(void)p;(void)s; }
static void ptr_axis_stop(void *d, struct wl_pointer *p, uint32_t t, uint32_t a) { (void)d;(void)p;(void)t;(void)a; }
static void ptr_axis_disc(void *d, struct wl_pointer *p, uint32_t a, int32_t dsc) { (void)d;(void)p;(void)a;(void)dsc; }
static const struct wl_pointer_listener ptr_listener = {
    .enter = ptr_enter, .leave = ptr_leave, .motion = ptr_motion, .button = ptr_button, .axis = ptr_axis,
    .frame = ptr_frame, .axis_source = ptr_axis_src, .axis_stop = ptr_axis_stop, .axis_discrete = ptr_axis_disc
};

static void seat_caps(void *d, struct wl_seat *seat, uint32_t caps) {
    (void)d;
    if ((caps & WL_SEAT_CAPABILITY_TOUCH) && !g.touch) {
        g.touch = wl_seat_get_touch(seat);
        wl_touch_add_listener(g.touch, &touch_listener, NULL);
    }
    if ((caps & WL_SEAT_CAPABILITY_POINTER) && !g.pointer) {
        g.pointer = wl_seat_get_pointer(seat);
        wl_pointer_add_listener(g.pointer, &ptr_listener, NULL);
    }
}
static void seat_name(void *d, struct wl_seat *seat, const char *n) { (void)d;(void)seat;(void)n; }
static const struct wl_seat_listener seat_listener = { .capabilities = seat_caps, .name = seat_name };

static void reg_global(void *d, struct wl_registry *reg, uint32_t name, const char *iface, uint32_t ver) {
    (void)d; (void)ver;
    if (!strcmp(iface, wl_compositor_interface.name)) g.comp = wl_registry_bind(reg, name, &wl_compositor_interface, 4);
    else if (!strcmp(iface, wl_shm_interface.name)) g.shm = wl_registry_bind(reg, name, &wl_shm_interface, 1);
    else if (!strcmp(iface, wl_seat_interface.name)) {
        g.seat = wl_registry_bind(reg, name, &wl_seat_interface, 5);
        wl_seat_add_listener(g.seat, &seat_listener, NULL);
    } else if (!strcmp(iface, zwlr_layer_shell_v1_interface.name)) {
        g.layer_shell = wl_registry_bind(reg, name, &zwlr_layer_shell_v1_interface, 1);
    } else if (!strcmp(iface, zwp_virtual_keyboard_manager_v1_interface.name)) {
        g.vk_mgr = wl_registry_bind(reg, name, &zwp_virtual_keyboard_manager_v1_interface, 1);
    }
}
static void reg_remove(void *d, struct wl_registry *reg, uint32_t name) { (void)d;(void)reg;(void)name; }
static const struct wl_registry_listener reg_listener = { .global = reg_global, .global_remove = reg_remove };

static void init_vkb(void) {
    if (!g.vk_mgr || !g.seat) return;
    g.vk = zwp_virtual_keyboard_manager_v1_create_virtual_keyboard(g.vk_mgr, g.seat);
    struct xkb_context *ctx = xkb_context_new(XKB_CONTEXT_NO_FLAGS);
    struct xkb_keymap *km = xkb_keymap_new_from_names(ctx, NULL, XKB_KEYMAP_COMPILE_NO_FLAGS);
    char *str = xkb_keymap_get_as_string(km, XKB_KEYMAP_FORMAT_TEXT_V1);
    size_t len = strlen(str) + 1;
    int fd = memfd_create("m21-xkb", MFD_CLOEXEC);
    if (fd >= 0) {
        if (ftruncate(fd, (off_t)len) == 0 && write(fd, str, len) == (ssize_t)len) {
            lseek(fd, 0, SEEK_SET);
            zwp_virtual_keyboard_v1_keymap(g.vk, WL_KEYBOARD_KEYMAP_FORMAT_XKB_V1, fd, (uint32_t)len);
        }
        close(fd);
    }
    free(str); xkb_keymap_unref(km); xkb_context_unref(ctx);
}

static void create_layer(int id, uint32_t layer, uint32_t anchor, int w, int h, int32_t excl, int mt, int mr, int mb, int ml, bool start_open) {
    LayerWin *lw = &g.win[id];
    lw->id = id;
    lw->anim = start_open ? 0.05f : 0.0f;
    lw->target = start_open ? 1.0f : 0.0f;
    lw->shrunk = !start_open;
    lw->wl_surf = wl_compositor_create_surface(g.comp);
    lw->layer_surf = zwlr_layer_shell_v1_get_layer_surface(g.layer_shell, lw->wl_surf, NULL, layer, "m21-liquid-shell");
    zwlr_layer_surface_v1_set_anchor(lw->layer_surf, anchor);
    zwlr_layer_surface_v1_set_size(lw->layer_surf, (uint32_t)w, (uint32_t)h);
    zwlr_layer_surface_v1_set_exclusive_zone(lw->layer_surf, excl);
    zwlr_layer_surface_v1_set_margin(lw->layer_surf, mt, mr, mb, ml);
    zwlr_layer_surface_v1_set_keyboard_interactivity(lw->layer_surf, ZWLR_LAYER_SURFACE_V1_KEYBOARD_INTERACTIVITY_NONE);
    zwlr_layer_surface_v1_add_listener(lw->layer_surf, &ls_listener, lw);
    wl_surface_commit(lw->wl_surf);
}

int main(void) {
    signal(SIGCHLD, SIG_IGN);
    g.active_desk = 1; g.desk_count = 4; g.wifi_on = true;
    g.last_tick_ms = now_ms();

    FILE *f = fopen("/usr/share/m21-liquid-os/wallpaper.rgba", "rb");
    if (f) {
        g.wp_rgba = malloc(WP_W * WP_H * 4);
        if (g.wp_rgba && fread(g.wp_rgba, 1, WP_W * WP_H * 4, f) != WP_W * WP_H * 4) { free(g.wp_rgba); g.wp_rgba = NULL; }
        fclose(f);
    }

    g.dpy = wl_display_connect(NULL);
    if (!g.dpy) return 1;
    g.reg = wl_display_get_registry(g.dpy);
    wl_registry_add_listener(g.reg, &reg_listener, NULL);
    wl_display_roundtrip(g.dpy);
    wl_display_roundtrip(g.dpy);
    if (!g.comp || !g.shm || !g.layer_shell) return 1;

    init_vkb();

    create_layer(SURF_BG, ZWLR_LAYER_SHELL_V1_LAYER_BACKGROUND,
        ZWLR_LAYER_SURFACE_V1_ANCHOR_TOP | ZWLR_LAYER_SURFACE_V1_ANCHOR_BOTTOM |
        ZWLR_LAYER_SURFACE_V1_ANCHOR_LEFT | ZWLR_LAYER_SURFACE_V1_ANCHOR_RIGHT,
        0, 0, -1, 0, 0, 0, 0, true);
    create_layer(SURF_LEFT, ZWLR_LAYER_SHELL_V1_LAYER_TOP,
        ZWLR_LAYER_SURFACE_V1_ANCHOR_LEFT | ZWLR_LAYER_SURFACE_V1_ANCHOR_TOP | ZWLR_LAYER_SURFACE_V1_ANCHOR_BOTTOM,
        80, 0, 0, 0, 0, 0, 0, true);
    create_layer(SURF_BOTTOM, ZWLR_LAYER_SHELL_V1_LAYER_TOP,
        ZWLR_LAYER_SURFACE_V1_ANCHOR_BOTTOM, 690, 76, 0, 0, 0, 6, 0, true);
    create_layer(SURF_TOP, ZWLR_LAYER_SHELL_V1_LAYER_TOP,
        ZWLR_LAYER_SURFACE_V1_ANCHOR_TOP, 460, 68, 0, 6, 0, 0, 0, true);
    create_layer(SURF_KB, ZWLR_LAYER_SHELL_V1_LAYER_OVERLAY,
        ZWLR_LAYER_SURFACE_V1_ANCHOR_RIGHT, 58, 240, 0, 0, 6, 0, 0, false);

    while (1) {
        while (wl_display_prepare_read(g.dpy) != 0) wl_display_dispatch_pending(g.dpy);
        wl_display_flush(g.dpy);
        struct pollfd pfd = { .fd = wl_display_get_fd(g.dpy), .events = POLLIN };
        int ret = poll(&pfd, 1, any_animating() ? 16 : -1);
        if (ret > 0) {
            if (wl_display_read_events(g.dpy) < 0) break;
            wl_display_dispatch_pending(g.dpy);
        } else {
            wl_display_cancel_read(g.dpy);
        }
        step_animations();
    }
    return 0;
}

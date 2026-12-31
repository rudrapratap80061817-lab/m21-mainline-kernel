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
enum { IC_CHROME = 0, IC_FILES, IC_NOTES, IC_TERM, IC_APPS, IC_WIFI, IC_TORCH, IC_POWER, IC_KB, IC_HIDE, IC_SHOW };

typedef struct {
    int id;
    struct wl_surface *wl_surf;
    struct zwlr_layer_surface_v1 *layer_surf;
    struct wl_buffer *buf;
    uint32_t *px;
    int w, h, req_w, req_h;
    bool configured;
    bool dirty;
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
    bool left_open, bottom_open, top_open, kb_open;
    bool shift_on, ctrl_on, torch_on;
    int active_desk;
    uint64_t last_power_ms;
    struct wl_surface *ptr_surf;
    int ptr_x, ptr_y;
} App;

static App g;

static uint64_t now_ms(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000ULL + (uint64_t)ts.tv_nsec / 1000000ULL;
}

static inline uint32_t premul(uint8_t r, uint8_t g8, uint8_t b, uint8_t a) {
    uint32_t rr = (uint32_t)r * a / 255;
    uint32_t gg = (uint32_t)g8 * a / 255;
    uint32_t bb = (uint32_t)b * a / 255;
    return ((uint32_t)a << 24) | (rr << 16) | (gg << 8) | bb;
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

static void draw_glass_tile(uint32_t *fb, int W, int H, int x, int y, int w, int h, int rad, bool active) {
    if (active) draw_rrect(fb, W, H, x, y, w, h, rad, 56, 189, 248, 125);
    else draw_rrect(fb, W, H, x, y, w, h, rad, 20, 28, 46, 125);
    draw_rrect(fb, W, H, x + 2, y + 2, w - 4, h / 3, rad > 2 ? rad - 2 : 2, 255, 255, 255, 36);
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
            bool on_edge = (dist >= fr - 1.5f && dist <= fr) ||
                           ((dx == 0) && (py == y || py == y + h - 1)) ||
                           ((dy == 0) && (px == x || px == x + w - 1));
            if (on_edge) {
                uint8_t ba = (py < y + h / 2) ? 140 : 65;
                blend_px(&fb[py * W + px], 235, 248, 255, ba);
            }
        }
    }
}

static void draw_circle(uint32_t *fb, int W, int H, float cx, float cy, float rad, uint8_t r, uint8_t g8, uint8_t b, uint8_t a) {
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

/* Compact 5x7 pixel font for crisp keyboard & workspace labels */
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

static void draw_text_center(uint32_t *fb, int W, int H, int rx, int ry, int rw, int rh, const char *s, int sc, uint8_t r, uint8_t g8, uint8_t b) {
    int len = (int)strlen(s);
    int tw = len * 6 * sc - sc;
    int th = 7 * sc;
    int sx = rx + (rw - tw) / 2;
    int sy = ry + (rh - th) / 2;
    for (int i = 0; i < len; i++) {
        const uint8_t *bm = glyph5x7(s[i]);
        for (int row = 0; row < 7; row++) {
            for (int col = 0; col < 5; col++) {
                if (bm[row] & (1 << (4 - col))) {
                    for (int dy = 0; dy < sc; dy++)
                        for (int dx = 0; dx < sc; dx++) {
                            int px = sx + i * 6 * sc + col * sc + dx;
                            int py = sy + row * sc + dy;
                            if (px >= 0 && px < W && py >= 0 && py < H)
                                blend_px(&fb[py * W + px], r, g8, b, 245);
                        }
                }
            }
        }
    }
}

static void draw_icon(uint32_t *fb, int W, int H, int x, int y, int sz, int kind) {
    float cx = x + sz * 0.5f, cy = y + sz * 0.5f, r = sz * 0.30f;
    switch (kind) {
        case IC_CHROME:
            draw_ring(fb, W, H, cx, cy, r, r * 0.52f, 239, 68, 68, 245);
            draw_circle(fb, W, H, cx + r * 0.38f, cy + r * 0.25f, r * 0.42f, 250, 204, 21, 225);
            draw_circle(fb, W, H, cx - r * 0.38f, cy + r * 0.25f, r * 0.42f, 34, 197, 94, 225);
            draw_circle(fb, W, H, cx, cy, r * 0.50f, 255, 255, 255, 245);
            draw_circle(fb, W, H, cx, cy, r * 0.38f, 56, 189, 248, 255);
            break;
        case IC_FILES:
            draw_rrect(fb, W, H, (int)(cx - r), (int)(cy - r * 0.7f), (int)(r * 0.9f), (int)(r * 0.5f), 4, 245, 158, 11, 250);
            draw_rrect(fb, W, H, (int)(cx - r), (int)(cy - r * 0.4f), (int)(r * 2.0f), (int)(r * 1.35f), 6, 251, 191, 36, 250);
            draw_rrect(fb, W, H, (int)(cx - r * 0.85f), (int)(cy - r * 0.1f), (int)(r * 1.7f), (int)(r * 0.22f), 2, 255, 255, 255, 120);
            break;
        case IC_NOTES:
            draw_rrect(fb, W, H, (int)(cx - r * 0.78f), (int)(cy - r * 0.95f), (int)(r * 1.56f), (int)(r * 1.9f), 6, 52, 211, 153, 245);
            for (int k = 0; k < 3; k++)
                draw_rrect(fb, W, H, (int)(cx - r * 0.48f), (int)(cy - r * 0.45f + k * r * 0.42f), (int)(r * 0.96f), 3, 1, 255, 255, 255, 235);
            break;
        case IC_TERM:
            draw_rrect(fb, W, H, (int)(cx - r), (int)(cy - r * 0.82f), (int)(r * 2.0f), (int)(r * 1.64f), 7, 15, 23, 42, 245);
            draw_text_center(fb, W, H, x, y, sz, sz, ">", sz > 64 ? 3 : 2, 56, 239, 125);
            break;
        case IC_APPS: {
            int s = (int)(r * 0.72f), gap = (int)(r * 0.24f);
            draw_rrect(fb, W, H, (int)(cx - s - gap/2), (int)(cy - s - gap/2), s, s, 4, 76, 201, 255, 250);
            draw_rrect(fb, W, H, (int)(cx + gap/2), (int)(cy - s - gap/2), s, s, 4, 167, 139, 250, 250);
            draw_rrect(fb, W, H, (int)(cx - s - gap/2), (int)(cy + gap/2), s, s, 4, 52, 211, 153, 250);
            draw_rrect(fb, W, H, (int)(cx + gap/2), (int)(cy + gap/2), s, s, 4, 251, 191, 36, 250);
            break;
        }
        case IC_WIFI:
            draw_ring(fb, W, H, cx, cy + r * 0.35f, r * 0.95f, r * 0.74f, 56, 189, 248, 245);
            draw_ring(fb, W, H, cx, cy + r * 0.35f, r * 0.58f, r * 0.38f, 125, 211, 252, 245);
            draw_circle(fb, W, H, cx, cy + r * 0.35f, r * 0.22f, 255, 255, 255, 250);
            break;
        case IC_TORCH:
            draw_circle(fb, W, H, cx, cy, r * 0.82f, g.torch_on ? 250 : 148, g.torch_on ? 204 : 163, g.torch_on ? 21 : 184, 245);
            draw_circle(fb, W, H, cx, cy, r * 0.40f, 255, 255, 255, g.torch_on ? 250 : 140);
            break;
        case IC_POWER:
            draw_ring(fb, W, H, cx, cy, r * 0.85f, r * 0.56f, 248, 113, 113, 250);
            draw_rrect(fb, W, H, (int)(cx - 2), (int)(cy - r * 0.98f), 4, (int)(r * 0.95f), 2, 255, 255, 255, 250);
            break;
        case IC_KB:
            draw_rrect(fb, W, H, (int)(cx - r), (int)(cy - r * 0.65f), (int)(r * 2.0f), (int)(r * 1.3f), 5, 192, 132, 252, 240);
            draw_rrect(fb, W, H, (int)(cx - r * 0.55f), (int)(cy + r * 0.2f), (int)(r * 1.1f), 4, 2, 255, 255, 255, 240);
            break;
        case IC_HIDE:
            draw_text_center(fb, W, H, x, y, sz, sz, "<", 2, 226, 232, 240);
            break;
        case IC_SHOW:
            draw_text_center(fb, W, H, x, y, sz, sz, ">", 2, 56, 189, 248);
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

static void toggle_torch(void) {
    g.torch_on = !g.torch_on;
    int fd = open("/sys/class/leds/torch_led/brightness", O_WRONLY);
    if (fd >= 0) {
        const char *v = g.torch_on ? "8" : "0";
        if (write(fd, v, 1) < 0) {}
        close(fd);
    }
    g.win[SURF_BG].dirty = true;
    g.win[SURF_BOTTOM].dirty = true;
}

static void run_action(int kind) {
    switch (kind) {
        case IC_CHROME:
            launch_cmd("chromium --ozone-platform=wayland --force-device-scale-factor=1.5 --no-sandbox --disable-gpu-sandbox --disable-dev-shm-usage --user-data-dir=/root/.config/chromium >/tmp/chrome.log 2>&1");
            break;
        case IC_FILES:  launch_cmd("thunar >/tmp/thunar.log 2>&1"); break;
        case IC_NOTES:  launch_cmd("mousepad >/tmp/mousepad.log 2>&1"); break;
        case IC_TERM:   launch_cmd("foot >/tmp/foot.log 2>&1"); break;
        case IC_APPS:   launch_cmd("wofi --show drun >/tmp/wofi.log 2>&1"); break;
        case IC_WIFI:   launch_cmd("foot -e nmtui >/tmp/wifi.log 2>&1"); break;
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
    if (d < 1) d = 4;
    if (d > 4) d = 1;
    g.active_desk = d;
    uint32_t keys[4] = { KEY_1, KEY_2, KEY_3, KEY_4 };
    vk_send_key(keys[d - 1], 64); /* Mod4 / Super = bit 6 (64) */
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
    lw->px = px;
    lw->w = w;
    lw->h = h;
}

/* Keyboard layout */
typedef struct { const char *lbl; uint32_t code; float w; int special; } KeyDef;
/* special: 1=shift, 2=ctrl, 3=copy, 4=paste, 5=hide */
static const KeyDef kb_rows[5][14] = {
    { {"ESC",KEY_ESC,1.2f,0},{"1",KEY_1,1,0},{"2",KEY_2,1,0},{"3",KEY_3,1,0},{"4",KEY_4,1,0},{"5",KEY_5,1,0},{"6",KEY_6,1,0},{"7",KEY_7,1,0},{"8",KEY_8,1,0},{"9",KEY_9,1,0},{"0",KEY_0,1,0},{"-",KEY_MINUS,1,0},{"=",KEY_EQUAL,1,0},{"BK",KEY_BACKSPACE,1.6f,0} },
    { {"TAB",KEY_TAB,1.4f,0},{"Q",KEY_Q,1,0},{"W",KEY_W,1,0},{"E",KEY_E,1,0},{"R",KEY_R,1,0},{"T",KEY_T,1,0},{"Y",KEY_Y,1,0},{"U",KEY_U,1,0},{"I",KEY_I,1,0},{"O",KEY_O,1,0},{"P",KEY_P,1,0},{"[",KEY_LEFTBRACE,1,0},{"]",KEY_RIGHTBRACE,1,0},{"/",KEY_SLASH,1.4f,0} },
    { {"CTR",KEY_LEFTCTRL,1.6f,2},{"A",KEY_A,1,0},{"S",KEY_S,1,0},{"D",KEY_D,1,0},{"F",KEY_F,1,0},{"G",KEY_G,1,0},{"H",KEY_H,1,0},{"J",KEY_J,1,0},{"K",KEY_K,1,0},{"L",KEY_L,1,0},{";",KEY_SEMICOLON,1,0},{"'",KEY_APOSTROPHE,1,0},{"ENTER",KEY_ENTER,2.2f,0},{NULL,0,0,0} },
    { {"SHF",KEY_LEFTSHIFT,1.8f,1},{"Z",KEY_Z,1,0},{"X",KEY_X,1,0},{"C",KEY_C,1,0},{"V",KEY_V,1,0},{"B",KEY_B,1,0},{"N",KEY_N,1,0},{"M",KEY_M,1,0},{",",KEY_COMMA,1,0},{".",KEY_DOT,1,0},{"^",KEY_UP,1,0},{"HIDE",0,2.0f,5},{NULL,0,0,0},{NULL,0,0,0} },
    { {"CPY",0,1.8f,3},{"PST",0,1.8f,4},{"SPACE",KEY_SPACE,6.4f,0},{"<",KEY_LEFT,1.2f,0},{"v",KEY_DOWN,1.2f,0},{">",KEY_RIGHT,1.4f,0},{NULL,0,0,0},{NULL,0,0,0},{NULL,0,0,0},{NULL,0,0,0},{NULL,0,0,0},{NULL,0,0,0},{NULL,0,0,0},{NULL,0,0,0} }
};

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
        int bx = 92 + col * 116, by = 92 + row * 124;
        draw_glass_tile(lw->px, W, H, bx, by, 92, 92, 22, (sc_icons[i] == IC_TORCH && g.torch_on));
        draw_icon(lw->px, W, H, bx, by, 92, sc_icons[i]);
    }
}

static void render_left(LayerWin *lw) {
    int W = lw->w, H = lw->h;
    memset(lw->px, 0, (size_t)W * (size_t)H * 4);
    if (!g.left_open) {
        draw_glass_tile(lw->px, W, H, 2, H - 110, 16, 72, 8, false);
        draw_text_center(lw->px, W, H, 2, H - 110, 16, 72, ">", 1, 56, 189, 248);
        return;
    }
    static const int top_ic[3] = { IC_CHROME, IC_FILES, IC_NOTES };
    static const int bot_ic[3] = { IC_TERM, IC_APPS, IC_HIDE };
    int top_y0 = 46;
    int bot_y0 = H - 208;
    draw_glass_tile(lw->px, W, H, 6, top_y0 - 6, 56, 3 * 56 + 12, 16, false);
    for (int i = 0; i < 3; i++) {
        draw_glass_tile(lw->px, W, H, 10, top_y0 + i * 56, 48, 48, 13, false);
        draw_icon(lw->px, W, H, 10, top_y0 + i * 56, 48, top_ic[i]);
    }
    draw_glass_tile(lw->px, W, H, 6, bot_y0 - 6, 56, 3 * 56 + 12, 16, false);
    for (int i = 0; i < 3; i++) {
        draw_glass_tile(lw->px, W, H, 10, bot_y0 + i * 56, 48, 48, 13, false);
        draw_icon(lw->px, W, H, 10, bot_y0 + i * 56, 48, bot_ic[i]);
    }
}

static void render_bottom(LayerWin *lw) {
    int W = lw->w, H = lw->h;
    memset(lw->px, 0, (size_t)W * (size_t)H * 4);
    if (!g.bottom_open) {
        draw_glass_tile(lw->px, W, H, (W - 108) / 2, 2, 108, 16, 8, false);
        draw_text_center(lw->px, W, H, (W - 108) / 2, 2, 108, 16, "^", 1, 56, 189, 248);
        return;
    }
    static const int dock_ic[8] = { IC_CHROME, IC_FILES, IC_NOTES, IC_TERM, IC_APPS, IC_TORCH, IC_KB, IC_HIDE };
    for (int i = 0; i < 8; i++) {
        int bx = 8 + i * 62;
        bool act = (dock_ic[i] == IC_TORCH && g.torch_on) || (dock_ic[i] == IC_KB && g.kb_open);
        draw_glass_tile(lw->px, W, H, bx, 4, 54, 54, 15, act);
        if (dock_ic[i] == IC_HIDE) draw_text_center(lw->px, W, H, bx, 4, 54, 54, "v", 2, 226, 232, 240);
        else draw_icon(lw->px, W, H, bx, 4, 54, dock_ic[i]);
    }
}

static void render_top(LayerWin *lw) {
    int W = lw->w, H = lw->h;
    memset(lw->px, 0, (size_t)W * (size_t)H * 4);
    if (!g.top_open) {
        draw_glass_tile(lw->px, W, H, (W - 108) / 2, 2, 108, 16, 8, false);
        draw_text_center(lw->px, W, H, (W - 108) / 2, 2, 108, 16, "v", 1, 56, 189, 248);
        return;
    }
    const char *lbl[7] = { "-", "1", "2", "3", "4", "+", "^" };
    for (int i = 0; i < 7; i++) {
        int bx = 6 + i * 44;
        bool act = (i >= 1 && i <= 4 && g.active_desk == i);
        draw_glass_tile(lw->px, W, H, bx, 4, 38, 30, 10, act);
        draw_text_center(lw->px, W, H, bx, 4, 38, 30, lbl[i], 2, 255, 255, 255);
    }
}

static void render_kb(LayerWin *lw) {
    int W = lw->w, H = lw->h;
    memset(lw->px, 0, (size_t)W * (size_t)H * 4);
    if (!g.kb_open) {
        const char *lbl[4] = { "KB", "CP", "PS", "EN" };
        for (int i = 0; i < 4; i++) {
            draw_glass_tile(lw->px, W, H, 4, 6 + i * 52, 44, 44, 12, i == 0);
            draw_text_center(lw->px, W, H, 4, 6 + i * 52, 44, 44, lbl[i], 2, 255, 255, 255);
        }
        return;
    }
    draw_glass_tile(lw->px, W, H, 0, 0, W, H, 18, false);
    int pad = 8, rh = (H - pad * 6) / 5;
    for (int r = 0; r < 5; r++) {
        float total = 0;
        int cnt = 0;
        for (int c = 0; c < 14 && kb_rows[r][c].lbl; c++) { total += kb_rows[r][c].w; cnt++; }
        float avail = (float)(W - pad * (cnt + 1));
        float x = (float)pad;
        int y = pad + r * (rh + pad);
        for (int c = 0; c < cnt; c++) {
            int kw = (int)(avail * kb_rows[r][c].w / total);
            bool act = (kb_rows[r][c].special == 1 && g.shift_on) || (kb_rows[r][c].special == 2 && g.ctrl_on);
            draw_glass_tile(lw->px, W, H, (int)x, y, kw, rh, 10, act);
            draw_text_center(lw->px, W, H, (int)x, y, kw, rh, kb_rows[r][c].lbl, 2, 255, 255, 255);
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

static void reconfigure_panel(int id) {
    LayerWin *lw = &g.win[id];
    if (id == SURF_LEFT) {
        lw->req_w = g.left_open ? 68 : 20;
        lw->req_h = 0;
        zwlr_layer_surface_v1_set_size(lw->layer_surf, (uint32_t)lw->req_w, 0);
    } else if (id == SURF_BOTTOM) {
        lw->req_w = g.bottom_open ? 506 : 120;
        lw->req_h = g.bottom_open ? 64 : 20;
        zwlr_layer_surface_v1_set_size(lw->layer_surf, (uint32_t)lw->req_w, (uint32_t)lw->req_h);
    } else if (id == SURF_TOP) {
        lw->req_w = g.top_open ? 316 : 120;
        lw->req_h = g.top_open ? 38 : 20;
        zwlr_layer_surface_v1_set_size(lw->layer_surf, (uint32_t)lw->req_w, (uint32_t)lw->req_h);
    } else if (id == SURF_KB) {
        if (g.kb_open) {
            zwlr_layer_surface_v1_set_anchor(lw->layer_surf, ZWLR_LAYER_SURFACE_V1_ANCHOR_BOTTOM);
            zwlr_layer_surface_v1_set_margin(lw->layer_surf, 0, 0, 8, 0);
            zwlr_layer_surface_v1_set_size(lw->layer_surf, 960, 268);
        } else {
            zwlr_layer_surface_v1_set_anchor(lw->layer_surf, ZWLR_LAYER_SURFACE_V1_ANCHOR_RIGHT);
            zwlr_layer_surface_v1_set_margin(lw->layer_surf, 0, 6, 0, 0);
            zwlr_layer_surface_v1_set_size(lw->layer_surf, 52, 214);
        }
    }
    wl_surface_commit(lw->wl_surf);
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
            int bx = 92 + col * 116, by = 92 + row * 124;
            if (x >= bx && x <= bx + 92 && y >= by && y <= by + 92) { run_action(sc_icons[i]); return; }
        }
    } else if (id == SURF_LEFT) {
        if (!g.left_open) { g.left_open = true; reconfigure_panel(SURF_LEFT); return; }
        static const int top_ic[3] = { IC_CHROME, IC_FILES, IC_NOTES };
        static const int bot_ic[3] = { IC_TERM, IC_APPS, IC_HIDE };
        int top_y0 = 46, bot_y0 = lw->h - 208;
        for (int i = 0; i < 3; i++) {
            if (y >= top_y0 + i * 56 && y <= top_y0 + i * 56 + 48) { run_action(top_ic[i]); return; }
            if (y >= bot_y0 + i * 56 && y <= bot_y0 + i * 56 + 48) {
                if (bot_ic[i] == IC_HIDE) { g.left_open = false; reconfigure_panel(SURF_LEFT); }
                else run_action(bot_ic[i]);
                return;
            }
        }
    } else if (id == SURF_BOTTOM) {
        if (!g.bottom_open) { g.bottom_open = true; reconfigure_panel(SURF_BOTTOM); return; }
        static const int dock_ic[8] = { IC_CHROME, IC_FILES, IC_NOTES, IC_TERM, IC_APPS, IC_TORCH, IC_KB, IC_HIDE };
        for (int i = 0; i < 8; i++) {
            int bx = 8 + i * 62;
            if (x >= bx && x <= bx + 54) {
                if (dock_ic[i] == IC_HIDE) { g.bottom_open = false; reconfigure_panel(SURF_BOTTOM); }
                else if (dock_ic[i] == IC_KB) { g.kb_open = !g.kb_open; reconfigure_panel(SURF_KB); lw->dirty = true; }
                else run_action(dock_ic[i]);
                return;
            }
        }
    } else if (id == SURF_TOP) {
        if (!g.top_open) { g.top_open = true; reconfigure_panel(SURF_TOP); return; }
        for (int i = 0; i < 7; i++) {
            int bx = 6 + i * 44;
            if (x >= bx && x <= bx + 38) {
                if (i == 0) switch_desktop(g.active_desk - 1);
                else if (i >= 1 && i <= 4) switch_desktop(i);
                else if (i == 5) switch_desktop(g.active_desk + 1);
                else if (i == 6) { g.top_open = false; reconfigure_panel(SURF_TOP); }
                return;
            }
        }
    } else if (id == SURF_KB) {
        if (!g.kb_open) {
            int idx = (y - 6) / 52;
            if (idx == 0) { g.kb_open = true; reconfigure_panel(SURF_KB); g.win[SURF_BOTTOM].dirty = true; }
            else if (idx == 1) vk_send_key(KEY_C, 4); /* Ctrl+C */
            else if (idx == 2) vk_send_key(KEY_V, 4); /* Ctrl+V */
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
                int sp = kb_rows[r][c].special;
                if (sp == 1) { g.shift_on = !g.shift_on; lw->dirty = true; }
                else if (sp == 2) { g.ctrl_on = !g.ctrl_on; lw->dirty = true; }
                else if (sp == 3) vk_send_key(KEY_C, 4);
                else if (sp == 4) vk_send_key(KEY_V, 4);
                else if (sp == 5) { g.kb_open = false; reconfigure_panel(SURF_KB); g.win[SURF_BOTTOM].dirty = true; }
                else {
                    uint32_t mods = (g.shift_on ? 1 : 0) | (g.ctrl_on ? 4 : 0);
                    vk_send_key(kb_rows[r][c].code, mods);
                    if (g.shift_on || g.ctrl_on) { g.shift_on = false; g.ctrl_on = false; lw->dirty = true; }
                }
                return;
            }
            kx += kw + pad;
        }
    }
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
    (void)d; (void)t; (void)ser; (void)tm; (void)id;
    handle_tap(s, wl_fixed_to_int(x), wl_fixed_to_int(y));
}
static void touch_up(void *d, struct wl_touch *t, uint32_t ser, uint32_t tm, int32_t id) { (void)d;(void)t;(void)ser;(void)tm;(void)id; }
static void touch_motion(void *d, struct wl_touch *t, uint32_t tm, int32_t id, wl_fixed_t x, wl_fixed_t y) { (void)d;(void)t;(void)tm;(void)id;(void)x;(void)y; }
static void touch_frame(void *d, struct wl_touch *t) { (void)d;(void)t; }
static void touch_cancel(void *d, struct wl_touch *t) { (void)d;(void)t; }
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
    free(str);
    xkb_keymap_unref(km);
    xkb_context_unref(ctx);
}

static void create_layer(int id, uint32_t layer, uint32_t anchor, int w, int h, int32_t excl, int mt, int mr, int mb, int ml) {
    LayerWin *lw = &g.win[id];
    lw->id = id;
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
    g.left_open = true; g.bottom_open = true; g.top_open = true; g.kb_open = false;
    g.active_desk = 1;

    FILE *f = fopen("/usr/share/m21-liquid-os/wallpaper.rgba", "rb");
    if (f) {
        g.wp_rgba = malloc(WP_W * WP_H * 4);
        if (g.wp_rgba && fread(g.wp_rgba, 1, WP_W * WP_H * 4, f) != WP_W * WP_H * 4) { free(g.wp_rgba); g.wp_rgba = NULL; }
        fclose(f);
    }

    g.dpy = wl_display_connect(NULL);
    if (!g.dpy) { fprintf(stderr, "Cannot connect to Wayland display\n"); return 1; }
    g.reg = wl_display_get_registry(g.dpy);
    wl_registry_add_listener(g.reg, &reg_listener, NULL);
    wl_display_roundtrip(g.dpy);
    wl_display_roundtrip(g.dpy);
    if (!g.comp || !g.shm || !g.layer_shell) { fprintf(stderr, "Missing Wayland globals\n"); return 1; }

    init_vkb();

    create_layer(SURF_BG, ZWLR_LAYER_SHELL_V1_LAYER_BACKGROUND,
        ZWLR_LAYER_SURFACE_V1_ANCHOR_TOP | ZWLR_LAYER_SURFACE_V1_ANCHOR_BOTTOM |
        ZWLR_LAYER_SURFACE_V1_ANCHOR_LEFT | ZWLR_LAYER_SURFACE_V1_ANCHOR_RIGHT,
        0, 0, -1, 0, 0, 0, 0);
    create_layer(SURF_LEFT, ZWLR_LAYER_SHELL_V1_LAYER_TOP,
        ZWLR_LAYER_SURFACE_V1_ANCHOR_LEFT | ZWLR_LAYER_SURFACE_V1_ANCHOR_TOP | ZWLR_LAYER_SURFACE_V1_ANCHOR_BOTTOM,
        68, 0, 0, 0, 0, 0, 0);
    create_layer(SURF_BOTTOM, ZWLR_LAYER_SHELL_V1_LAYER_TOP,
        ZWLR_LAYER_SURFACE_V1_ANCHOR_BOTTOM, 506, 64, 0, 0, 0, 6, 0);
    create_layer(SURF_TOP, ZWLR_LAYER_SHELL_V1_LAYER_TOP,
        ZWLR_LAYER_SURFACE_V1_ANCHOR_TOP, 316, 38, 0, 6, 0, 0, 0);
    create_layer(SURF_KB, ZWLR_LAYER_SHELL_V1_LAYER_OVERLAY,
        ZWLR_LAYER_SURFACE_V1_ANCHOR_RIGHT, 52, 214, 0, 0, 6, 0, 0);

    while (wl_display_dispatch(g.dpy) != -1) {
        for (int i = 0; i < SURF_COUNT; i++) if (g.win[i].dirty) redraw_win(&g.win[i]);
        wl_display_flush(g.dpy);
    }
    return 0;
}

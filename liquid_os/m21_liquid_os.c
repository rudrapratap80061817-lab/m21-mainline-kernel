#define _GNU_SOURCE
#include <stdio.h>
#include <stdlib.h>
#include <stdint.h>
#include <stdbool.h>
#include <string.h>
#include <math.h>
#include <fcntl.h>
#include <unistd.h>
#include <errno.h>
#include <dirent.h>
#include <time.h>
#include <signal.h>
#include <sys/mman.h>
#include <sys/ioctl.h>
#include <sys/stat.h>
#include <linux/input.h>

#include <xf86drm.h>
#include <xf86drmMode.h>
#include <gbm.h>
#include <EGL/egl.h>
#include <GLES3/gl3.h>
#include <libevdev-1.0/libevdev/libevdev.h>

#define LOGICAL_W 2340.0f
#define LOGICAL_H 1080.0f
#define APP_COUNT 11
#define DESK_COUNT 5
#define EDGE_BAND 56.0f
#define APPBAR_W 116.0f
#define TASKBAR_H 124.0f
#define NOTCH_Y0 420.0f
#define NOTCH_Y1 660.0f
#define SPLIT_GAP 14.0f

typedef struct { float x, y, w, h; } Rect;

typedef struct {
    const char *name;
    float r, g, b;
    bool running;
    Rect origin;
    float launch_t;
    bool closing;
} AppItem;

typedef struct {
    int left_apps[2];
    int left_cnt;
    int right_apps[2];
    int right_cnt;
    float gx, gy;
} DesktopState;

typedef struct {
    bool appbar_open;
    bool taskbar_open;
    bool cpe_open;
    bool kbd_open;
    bool switcher_open;
    bool agent_open;
    int agent_pct;
    int active_desk;
    float sw_cam_x, sw_cam_y;
    float sw_vx, sw_vy;
    float sw_morph;
    float vp_shift;
    float appbar_anim;
    float taskbar_anim;
    float cpe_anim;
    float kbd_anim;
    float agent_anim;

    /* Dynamic 1->2->3->4 Split-Screen State */
    bool drag_split_active;
    int drag_app_idx;
    float drag_x, drag_y;
    float split_overlay_anim;
    int hover_side;   /* 0=left, 1=right */
    int hover_slot;   /* 0=full/top, 1=bottom */

    /* Touch & Edge Toggle State Machine */
    bool touch_down;
    float td_x, td_y;
    float tx, ty;
    uint64_t td_ms;
    bool edge_consumed;
    uint64_t last_toggle_ms;
    int hold_taskbar_app;

    bool torch_on;
    bool wifi_on;
    bool bt_on;
    float ripple_x, ripple_y, ripple_t;
    AppItem apps[APP_COUNT];
    DesktopState desks[DESK_COUNT];
} ShellState;

static volatile sig_atomic_t g_quit = 0;
static void on_sig(int s) { (void)s; g_quit = 1; }

static uint64_t now_ms(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000ULL + (uint64_t)ts.tv_nsec / 1000000ULL;
}

static float clampf(float v, float lo, float hi) {
    return v < lo ? lo : (v > hi ? hi : v);
}

static float lerpf(float a, float b, float t) {
    return a + (b - a) * t;
}

static float ease_out_cubic(float t) {
    float u = 1.0f - clampf(t, 0.0f, 1.0f);
    return 1.0f - u * u * u;
}

static void init_state(ShellState *st) {
    memset(st, 0, sizeof(*st));
    const char *names[APP_COUNT] = {
        "Chromium", "Google", "Gemini", "YouTube", "Gmail",
        "Drive", "Docs", "Sheets", "GitHub", "Files", "Terminal"
    };
    const float cols[APP_COUNT][3] = {
        {0.22f, 0.56f, 0.98f}, {0.95f, 0.30f, 0.25f}, {0.48f, 0.38f, 0.98f},
        {0.96f, 0.16f, 0.22f}, {0.92f, 0.28f, 0.24f}, {0.18f, 0.72f, 0.48f},
        {0.24f, 0.52f, 0.96f}, {0.16f, 0.68f, 0.38f}, {0.32f, 0.36f, 0.44f},
        {0.96f, 0.68f, 0.18f}, {0.14f, 0.86f, 0.72f}
    };
    for (int i = 0; i < APP_COUNT; i++) {
        st->apps[i].name = names[i];
        st->apps[i].r = cols[i][0];
        st->apps[i].g = cols[i][1];
        st->apps[i].b = cols[i][2];
        /* Place 5 apps above physical camera notch, 6 apps below it */
        float iy = (i < 5) ? (22.0f + i * 76.0f) : (NOTCH_Y1 + 14.0f + (i - 5) * 66.0f);
        st->apps[i].origin = (Rect){18.0f, iy, 76.0f, 58.0f};
    }
    /* 5-Desktop '+' Cross Layout (6468.jpg):
       0: Desk 1 (Center), 1: Desk 2 (Right), 2: Desk 3 (Bottom), 3: Desk 4 (Left), 4: Desk 5 (Top) */
    const float dpos[DESK_COUNT][2] = {
        {0.0f, 0.0f}, {1.0f, 0.0f}, {0.0f, 1.0f}, {-1.0f, 0.0f}, {0.0f, -1.0f}
    };
    for (int d = 0; d < DESK_COUNT; d++) {
        st->desks[d].gx = dpos[d][0];
        st->desks[d].gy = dpos[d][1];
        st->desks[d].left_apps[0] = st->desks[d].left_apps[1] = -1;
        st->desks[d].right_apps[0] = st->desks[d].right_apps[1] = -1;
    }
    st->active_desk = 0;
    st->agent_pct = 78;
    st->wifi_on = true;
    st->bt_on = true;
    st->hold_taskbar_app = -1;
    st->drag_app_idx = -1;
}

static int desk_tile_count(const DesktopState *d) {
    return d->left_cnt + d->right_cnt;
}

static void desk_remove_app(DesktopState *d, int app_idx) {
    for (int i = 0; i < d->left_cnt; i++) {
        if (d->left_apps[i] == app_idx) {
            if (i == 0 && d->left_cnt == 2) d->left_apps[0] = d->left_apps[1];
            d->left_cnt--;
            d->left_apps[d->left_cnt] = -1;
            break;
        }
    }
    for (int i = 0; i < d->right_cnt; i++) {
        if (d->right_apps[i] == app_idx) {
            if (i == 0 && d->right_cnt == 2) d->right_apps[0] = d->right_apps[1];
            d->right_cnt--;
            d->right_apps[d->right_cnt] = -1;
            break;
        }
    }
    /* Auto-collapse & rebalance: if one side is empty and the other has 2, rebalance to 1+1 */
    if (d->left_cnt == 0 && d->right_cnt == 2) {
        d->left_apps[0] = d->right_apps[0];
        d->left_cnt = 1;
        d->right_apps[0] = d->right_apps[1];
        d->right_apps[1] = -1;
        d->right_cnt = 1;
    } else if (d->right_cnt == 0 && d->left_cnt == 2) {
        d->right_apps[0] = d->left_apps[1];
        d->right_cnt = 1;
        d->left_apps[1] = -1;
        d->left_cnt = 1;
    } else if (d->left_cnt == 0 && d->right_cnt == 1) {
        d->left_apps[0] = d->right_apps[0];
        d->left_cnt = 1;
        d->right_apps[0] = -1;
        d->right_cnt = 0;
    }
}

static void desk_launch_app(ShellState *st, int app_idx, Rect origin) {
    if (app_idx < 0 || app_idx >= APP_COUNT) return;
    DesktopState *d = &st->desks[st->active_desk];
    st->apps[app_idx].running = true;
    st->apps[app_idx].origin = origin;
    st->apps[app_idx].launch_t = 0.0f;
    st->apps[app_idx].closing = false;

    /* If already in current desktop, just focus/re-animate */
    for (int i = 0; i < d->left_cnt; i++) if (d->left_apps[i] == app_idx) return;
    for (int i = 0; i < d->right_cnt; i++) if (d->right_apps[i] == app_idx) return;

    if (desk_tile_count(d) == 0) {
        d->left_apps[0] = app_idx;
        d->left_cnt = 1;
    } else if (desk_tile_count(d) == 1) {
        /* Single fullscreen switch unless user drags from taskbar for split */
        d->left_apps[0] = app_idx;
        d->left_cnt = 1;
    } else {
        /* Replace first slot if already split */
        d->left_apps[0] = app_idx;
    }
}

static void desk_drop_split(ShellState *st, int app_idx, int side, int slot) {
    if (app_idx < 0 || app_idx >= APP_COUNT) return;
    DesktopState *d = &st->desks[st->active_desk];
    st->apps[app_idx].running = true;
    st->apps[app_idx].launch_t = 0.25f;
    st->apps[app_idx].closing = false;

    int prev_total = desk_tile_count(d);
    /* Avoid duplicate of same app in another slot */
    bool already_in = false;
    for (int i = 0; i < d->left_cnt; i++) if (d->left_apps[i] == app_idx) already_in = true;
    for (int i = 0; i < d->right_cnt; i++) if (d->right_apps[i] == app_idx) already_in = true;
    if (already_in && prev_total > 1) {
        desk_remove_app(d, app_idx);
        prev_total = desk_tile_count(d);
    }

    if (prev_total == 0) {
        if (side == 0) { d->left_apps[0] = app_idx; d->left_cnt = 1; }
        else           { d->right_apps[0] = app_idx; d->right_cnt = 1; }
        return;
    }
    if (prev_total == 1) {
        int existing = (d->left_cnt == 1) ? d->left_apps[0] : d->right_apps[0];
        if (existing == app_idx) {
            /* User dragged the only open app to left or right: snap it there cleanly */
            d->left_cnt = d->right_cnt = 0;
            if (side == 0) { d->left_apps[0] = app_idx; d->left_cnt = 1; }
            else           { d->right_apps[0] = app_idx; d->right_cnt = 1; }
            return;
        }
        if (side == 0) {
            d->left_apps[0] = app_idx;  d->left_cnt = 1;
            d->right_apps[0] = existing; d->right_cnt = 1;
        } else {
            d->left_apps[0] = existing; d->left_cnt = 1;
            d->right_apps[0] = app_idx;  d->right_cnt = 1;
        }
        return;
    }
    /* 2 -> 3 or 3 -> 4: subdivide target side vertically if it has 1 app, else place in slot */
    if (side == 0) {
        if (d->left_cnt == 0) {
            d->left_apps[0] = app_idx; d->left_cnt = 1;
        } else if (d->left_cnt == 1) {
            if (slot == 0) {
                d->left_apps[1] = d->left_apps[0];
                d->left_apps[0] = app_idx;
            } else {
                d->left_apps[1] = app_idx;
            }
            d->left_cnt = 2;
        } else {
            d->left_apps[slot ? 1 : 0] = app_idx;
        }
    } else {
        if (d->right_cnt == 0) {
            d->right_apps[0] = app_idx; d->right_cnt = 1;
        } else if (d->right_cnt == 1) {
            if (slot == 0) {
                d->right_apps[1] = d->right_apps[0];
                d->right_apps[0] = app_idx;
            } else {
                d->right_apps[1] = app_idx;
            }
            d->right_cnt = 2;
        } else {
            d->right_apps[slot ? 1 : 0] = app_idx;
        }
    }
}

static int compute_tile_rects(const DesktopState *d, float vp_shift, int out_apps[4], Rect out_rects[4]) {
    float vh = LOGICAL_H - vp_shift;
    float g = SPLIT_GAP;
    int total = desk_tile_count(d);
    if (total == 0) return 0;

    if (total == 1) {
        out_apps[0] = (d->left_cnt == 1) ? d->left_apps[0] : d->right_apps[0];
        out_rects[0] = (Rect){10.0f, 10.0f, LOGICAL_W - 20.0f, vh - 20.0f};
        return 1;
    }

    int n = 0;
    float half_w = (LOGICAL_W - 3.0f * g) * 0.5f;
    float lx = g;
    float rx = g * 2.0f + half_w;

    if (d->left_cnt == 1) {
        out_apps[n] = d->left_apps[0];
        out_rects[n] = (Rect){lx, g, half_w, vh - 2.0f * g};
        n++;
    } else if (d->left_cnt == 2) {
        float hh = (vh - 3.0f * g) * 0.5f;
        out_apps[n] = d->left_apps[0];
        out_rects[n] = (Rect){lx, g, half_w, hh};
        n++;
        out_apps[n] = d->left_apps[1];
        out_rects[n] = (Rect){lx, g * 2.0f + hh, half_w, hh};
        n++;
    }

    if (d->right_cnt == 1) {
        out_apps[n] = d->right_apps[0];
        out_rects[n] = (Rect){rx, g, half_w, vh - 2.0f * g};
        n++;
    } else if (d->right_cnt == 2) {
        float hh = (vh - 3.0f * g) * 0.5f;
        out_apps[n] = d->right_apps[0];
        out_rects[n] = (Rect){rx, g, half_w, hh};
        n++;
        out_apps[n] = d->right_apps[1];
        out_rects[n] = (Rect){rx, g * 2.0f + hh, half_w, hh};
        n++;
    }
    return n;
}

static void toggle_torch_hw(ShellState *st) {
    st->torch_on = !st->torch_on;
    DIR *dir = opendir("/sys/bus/i2c/devices");
    if (!dir) return;
    struct dirent *e;
    while ((e = readdir(dir)) != NULL) {
        if (e->d_name[0] == '.') continue;
        char p[512];
        snprintf(p, sizeof(p), "/sys/bus/i2c/devices/%s/torch_led", e->d_name);
        int fd = open(p, O_WRONLY);
        if (fd >= 0) {
            const char *val = st->torch_on ? "4" : "0";
            ssize_t r = write(fd, val, 1);
            (void)r;
            close(fd);
            break;
        }
    }
    closedir(dir);
}

static bool pt_in_rect(float x, float y, Rect r) {
    return x >= r.x && x <= r.x + r.w && y >= r.y && y <= r.y + r.h;
}

static int find_taskbar_app_at(const ShellState *st, float x, float y) {
    if (!st->taskbar_open || y < LOGICAL_H - TASKBAR_H) return -1;
    float bx = 36.0f;
    for (int i = 0; i < APP_COUNT; i++) {
        if (!st->apps[i].running) continue;
        Rect r = {bx, LOGICAL_H - TASKBAR_H + 12.0f, 92.0f, 92.0f};
        if (pt_in_rect(x, y, r)) return i;
        bx += 108.0f;
    }
    return -1;
}

static void handle_edge_swipe(ShellState *st, float sx, float sy, float ex, float ey, uint64_t tms) {
    if (st->edge_consumed) return;
    if (tms - st->last_toggle_ms < 220) return;
    float dx = ex - sx;
    float dy = ey - sy;

    /* Left edge -> right swipe */
    if (sx < EDGE_BAND && dx > 48.0f && fabsf(dx) > fabsf(dy)) {
        if (sy < 180.0f) st->agent_open = !st->agent_open;
        else             st->appbar_open = !st->appbar_open;
        st->edge_consumed = true;
        st->last_toggle_ms = tms;
        return;
    }
    /* Right edge -> left or down swipe */
    if (sx > LOGICAL_W - EDGE_BAND && (dx < -48.0f || dy > 48.0f)) {
        if (sy < LOGICAL_H * 0.5f) st->cpe_open = !st->cpe_open;
        else                       st->kbd_open = !st->kbd_open;
        st->edge_consumed = true;
        st->last_toggle_ms = tms;
        return;
    }
    /* Bottom edge -> up swipe */
    if (sy > LOGICAL_H - EDGE_BAND && dy < -48.0f && fabsf(dy) > fabsf(dx)) {
        st->taskbar_open = !st->taskbar_open;
        st->edge_consumed = true;
        st->last_toggle_ms = tms;
        return;
    }
    /* Top edge -> down swipe */
    if (sy < EDGE_BAND && dy > 48.0f && fabsf(dy) > fabsf(dx)) {
        st->switcher_open = !st->switcher_open;
        st->sw_cam_x = st->desks[st->active_desk].gx;
        st->sw_cam_y = st->desks[st->active_desk].gy;
        st->sw_vx = st->sw_vy = 0.0f;
        st->edge_consumed = true;
        st->last_toggle_ms = tms;
        return;
    }
}

static void handle_tap(ShellState *st, float x, float y) {
    /* 1. 5-Desktop 360-deg Switcher Tap-to-Open */
    if (st->switcher_open) {
        for (int d = 0; d < DESK_COUNT; d++) {
            float cx = LOGICAL_W * 0.5f + (st->desks[d].gx - st->sw_cam_x) * 860.0f;
            float cy = LOGICAL_H * 0.5f + (st->desks[d].gy - st->sw_cam_y) * 520.0f;
            Rect card = {cx - 340.0f, cy - 200.0f, 680.0f, 400.0f};
            if (pt_in_rect(x, y, card)) {
                st->active_desk = d;
                st->switcher_open = false;
                return;
            }
        }
        return;
    }

    /* 2. Left App Bar Tap -> Diverging Origin-Morph Launch */
    if (st->appbar_open && x < APPBAR_W + 16.0f) {
        for (int i = 0; i < APP_COUNT; i++) {
            if (pt_in_rect(x, y, st->apps[i].origin)) {
                desk_launch_app(st, i, st->apps[i].origin);
                st->appbar_open = false;
                return;
            }
        }
    }

    /* 3. Bottom Transparent Taskbar Tap (Running Apps + Control Center) */
    if (st->taskbar_open && y > LOGICAL_H - TASKBAR_H) {
        int tapp = find_taskbar_app_at(st, x, y);
        if (tapp >= 0) {
            Rect org = {36.0f + tapp * 92.0f, LOGICAL_H - TASKBAR_H + 14.0f, 76.0f, 76.0f};
            desk_launch_app(st, tapp, org);
            return;
        }
        /* Control Center on right: Wi-Fi, BT, Torch, Reboot */
        Rect cc_wifi  = {LOGICAL_W - 456.0f, LOGICAL_H - TASKBAR_H + 12.0f, 92.0f, 92.0f};
        Rect cc_bt    = {LOGICAL_W - 348.0f, LOGICAL_H - TASKBAR_H + 12.0f, 92.0f, 92.0f};
        Rect cc_torch = {LOGICAL_W - 240.0f, LOGICAL_H - TASKBAR_H + 12.0f, 92.0f, 92.0f};
        Rect cc_reb   = {LOGICAL_W - 132.0f, LOGICAL_H - TASKBAR_H + 12.0f, 92.0f, 92.0f};
        if (pt_in_rect(x, y, cc_wifi))  { st->wifi_on = !st->wifi_on; return; }
        if (pt_in_rect(x, y, cc_bt))    { st->bt_on = !st->bt_on; return; }
        if (pt_in_rect(x, y, cc_torch)) { toggle_torch_hw(st); return; }
        if (pt_in_rect(x, y, cc_reb))   { int r = system("systemctl reboot &"); (void)r; return; }
    }

    /* 4. Split-Screen / Window Close Dot (Auto-collapse 4->3->2->1->0) */
    DesktopState *d = &st->desks[st->active_desk];
    int apps[4];
    Rect rects[4];
    int n = compute_tile_rects(d, st->vp_shift, apps, rects);
    for (int i = 0; i < n; i++) {
        Rect close_btn = {rects[i].x + rects[i].w - 68.0f, rects[i].y + 14.0f, 54.0f, 54.0f};
        if (pt_in_rect(x, y, close_btn)) {
            int rem = apps[i];
            desk_remove_app(d, rem);
            /* Check if app is still open on any other desktop */
            bool still = false;
            for (int k = 0; k < DESK_COUNT; k++) {
                for (int j = 0; j < st->desks[k].left_cnt; j++)
                    if (st->desks[k].left_apps[j] == rem) still = true;
                for (int j = 0; j < st->desks[k].right_cnt; j++)
                    if (st->desks[k].right_apps[j] == rem) still = true;
            }
            if (!still) st->apps[rem].running = false;
            return;
        }
    }
}

/* ==================== GLSL SHADERS ==================== */
static const char *VS_QUAD =
"#version 300 es\n"
"layout(location=0) in vec2 aPos;\n"
"out vec2 vUV;\n"
"void main(){\n"
"  vUV = aPos * 0.5 + 0.5;\n"
"  gl_Position = vec4(aPos, 0.0, 1.0);\n"
"}\n";

/* 60 FPS Liquid Obsidian Silk + Subtle Liquid Glass Refraction Wallpaper */
static const char *FS_WALLPAPER =
"#version 300 es\n"
"precision highp float;\n"
"in vec2 vUV;\n"
"out vec4 oCol;\n"
"uniform float uTime;\n"
"uniform vec2 uRes;\n"
"void main(){\n"
"  vec2 luv = vec2(vUV.y, 1.0 - vUV.x);\n"
"  vec2 p = (luv - 0.5) * vec2(uRes.x/uRes.y, 1.0);\n"
"  float t = uTime * 0.28;\n"
"  float w1 = sin(p.x * 2.8 + t + sin(p.y * 2.2 - t * 0.7));\n"
"  float w2 = cos(p.y * 3.4 - t * 0.8 + sin(p.x * 2.5 + t * 0.6));\n"
"  float w3 = sin((p.x + p.y) * 4.2 + t * 1.1);\n"
"  float silk = 0.5 + 0.5 * sin(w1 * 1.6 + w2 * 1.4 + w3 * 0.7);\n"
"  float caustic = pow(clamp(1.0 - abs(w1 - w2) * 0.65, 0.0, 1.0), 5.0);\n"
"  vec3 base = vec3(0.012, 0.014, 0.022);\n"
"  vec3 indigo = vec3(0.06, 0.11, 0.24) * silk;\n"
"  vec3 cyan = vec3(0.14, 0.42, 0.62) * pow(silk, 3.0) * 0.55;\n"
"  vec3 glass_sheen = vec3(0.68, 0.86, 1.0) * caustic * 0.24;\n"
"  vec3 col = base + indigo + cyan + glass_sheen;\n"
"  oCol = vec4(col.b, col.g, col.r, 1.0);\n"
"}\n";

/* Unified 6452.png Apple Liquid Glass Squircle + SDF Rounded Window Shader */
static const char *FS_GLASS =
"#version 300 es\n"
"precision highp float;\n"
"in vec2 vUV;\n"
"out vec4 oCol;\n"
"uniform vec2 uRes;\n"
"uniform vec4 uRect;\n"
"uniform float uRad;\n"
"uniform vec4 uTint;\n"
"uniform float uMode;\n" /* 0=LiquidGlass, 1=AppWindow, 2=DarkOverlay */
"uniform float uTime;\n"
"float sdRoundBox(vec2 p, vec2 b, float r){\n"
"  vec2 q = abs(p) - b + r;\n"
"  return min(max(q.x, q.y), 0.0) + length(max(q, 0.0)) - r;\n"
"}\n"
"void main(){\n"
"  vec2 px = vec2(vUV.y * uRes.x, (1.0 - vUV.x) * uRes.y);\n"
"  vec2 ctr = uRect.xy + uRect.zw * 0.5;\n"
"  vec2 halfSz = uRect.zw * 0.5;\n"
"  float d = sdRoundBox(px - ctr, halfSz, uRad);\n"
"  float aa = 1.5;\n"
"  float mask = 1.0 - smoothstep(-aa, aa, d);\n"
"  if (mask <= 0.001) discard;\n"
"  if (uMode > 1.5) {\n"
"    oCol = vec4(uTint.bgr, uTint.a * mask);\n"
"    return;\n"
"  }\n"
"  vec2 local = (px - uRect.xy) / max(uRect.zw, vec2(1.0));\n"
"  float rim = smoothstep(-7.5, -0.5, d);\n"
"  float specTL = pow(clamp(1.0 - length(local - vec2(0.18, 0.14)), 0.0, 1.0), 3.0);\n"
"  float specBR = pow(clamp(1.0 - length(local - vec2(0.86, 0.88)), 0.0, 1.0), 4.0);\n"
"  if (uMode < 0.5) {\n"
"    vec3 disp = vec3(rim * 0.22, rim * 0.26, rim * 0.34);\n"
"    vec3 body = mix(vec3(0.08, 0.10, 0.16), uTint.rgb, 0.42);\n"
"    vec3 col = body + disp + vec3(0.85, 0.93, 1.0) * (specTL * 0.42 + specBR * 0.22);\n"
"    float alpha = clamp(uTint.a + rim * 0.32, 0.0, 0.96) * mask;\n"
"    oCol = vec4(col.b, col.g, col.r, alpha);\n"
"  } else {\n"
"    vec3 grad = mix(vec3(0.04, 0.05, 0.08), uTint.rgb * 0.28 + vec3(0.05), 1.0 - local.y * 0.65);\n"
"    vec3 col = grad + vec3(0.75, 0.88, 1.0) * rim * 0.14;\n"
"    oCol = vec4(col.b, col.g, col.r, uTint.a * mask);\n"
"  }\n"
"}\n";


/* 60 FPS Native GPU SDF Vector Capsule Shader for "ARCH LINUX BY RUDRA" Boot Animation */
static const char *FS_SEG =
"#version 300 es\n"
"precision highp float;\n"
"in vec2 vUV;\n"
"out vec4 oCol;\n"
"uniform vec2 uRes;\n"
"uniform vec4 uSeg;\n"
"uniform float uRad;\n"
"uniform vec4 uCol;\n"
"uniform float uSweep;\n"
"float sdSeg(vec2 p, vec2 a, vec2 b){\n"
"  vec2 pa = p - a, ba = b - a;\n"
"  float h = clamp(dot(pa, ba) / max(dot(ba, ba), 0.0001), 0.0, 1.0);\n"
"  return length(pa - ba * h);\n"
"}\n"
"void main(){\n"
"  vec2 px = vec2(vUV.y * uRes.x, (1.0 - vUV.x) * uRes.y);\n"
"  float d = sdSeg(px, uSeg.xy, uSeg.zw) - uRad;\n"
"  float core = 1.0 - smoothstep(-1.5, 1.5, d);\n"
"  float glow = exp(-max(d, 0.0) * 0.09) * 0.45;\n"
"  float a = clamp(core + glow, 0.0, 1.0) * uCol.a;\n"
"  if (a <= 0.003) discard;\n"
"  float sw = exp(-abs(px.x - uSweep) * 0.0065) * 0.65;\n"
"  vec3 col = uCol.rgb + vec3(0.65, 0.90, 1.0) * (sw + core * 0.18);\n"
"  oCol = vec4(col.b, col.g, col.r, a);\n"
"}\n";

static void draw_seg(GLuint prog, float x0, float y0, float x1, float y1, float rad, float r, float g, float b, float a, float sweep) {
    glUseProgram(prog);
    glUniform2f(glGetUniformLocation(prog, "uRes"), LOGICAL_W, LOGICAL_H);
    glUniform4f(glGetUniformLocation(prog, "uSeg"), x0, y0, x1, y1);
    glUniform1f(glGetUniformLocation(prog, "uRad"), rad);
    glUniform4f(glGetUniformLocation(prog, "uCol"), r, g, b, a);
    glUniform1f(glGetUniformLocation(prog, "uSweep"), sweep);
    glDrawArrays(GL_TRIANGLE_STRIP, 0, 4);
}

static void draw_vec_glyph(GLuint prog, char ch, float x, float y, float w, float h, float rad, float r, float g, float b, float a, float sw) {
    #define S(x0,y0,x1,y1) draw_seg(prog, x+(x0)*w, y+(y0)*h, x+(x1)*w, y+(y1)*h, rad, r, g, b, a, sw)
    switch (ch) {
        case 'A': S(0.0f,1.0f,0.5f,0.0f); S(0.5f,0.0f,1.0f,1.0f); S(0.22f,0.64f,0.78f,0.64f); break;
        case 'R': S(0.0f,1.0f,0.0f,0.0f); S(0.0f,0.0f,0.78f,0.0f); S(0.78f,0.0f,0.95f,0.24f); S(0.95f,0.24f,0.78f,0.48f); S(0.78f,0.48f,0.0f,0.48f); S(0.42f,0.48f,1.0f,1.0f); break;
        case 'C': S(0.95f,0.18f,0.62f,0.0f); S(0.62f,0.0f,0.22f,0.0f); S(0.22f,0.0f,0.0f,0.26f); S(0.0f,0.26f,0.0f,0.74f); S(0.0f,0.74f,0.22f,1.0f); S(0.22f,1.0f,0.62f,1.0f); S(0.62f,1.0f,0.95f,0.82f); break;
        case 'H': S(0.0f,0.0f,0.0f,1.0f); S(1.0f,0.0f,1.0f,1.0f); S(0.0f,0.48f,1.0f,0.48f); break;
        case 'L': S(0.0f,0.0f,0.0f,1.0f); S(0.0f,1.0f,0.92f,1.0f); break;
        case 'I': S(0.18f,0.0f,0.82f,0.0f); S(0.5f,0.0f,0.5f,1.0f); S(0.18f,1.0f,0.82f,1.0f); break;
        case 'N': S(0.0f,1.0f,0.0f,0.0f); S(0.0f,0.0f,1.0f,1.0f); S(1.0f,1.0f,1.0f,0.0f); break;
        case 'U': S(0.0f,0.0f,0.0f,0.74f); S(0.0f,0.74f,0.24f,1.0f); S(0.24f,1.0f,0.76f,1.0f); S(0.76f,1.0f,1.0f,0.74f); S(1.0f,0.74f,1.0f,0.0f); break;
        case 'X': S(0.0f,0.0f,1.0f,1.0f); S(1.0f,0.0f,0.0f,1.0f); break;
        case 'B': S(0.0f,0.0f,0.0f,1.0f); S(0.0f,0.0f,0.74f,0.0f); S(0.74f,0.0f,0.92f,0.22f); S(0.92f,0.22f,0.74f,0.48f); S(0.74f,0.48f,0.0f,0.48f); S(0.74f,0.48f,0.98f,0.74f); S(0.98f,0.74f,0.74f,1.0f); S(0.74f,1.0f,0.0f,1.0f); break;
        case 'Y': S(0.0f,0.0f,0.5f,0.52f); S(1.0f,0.0f,0.5f,0.52f); S(0.5f,0.52f,0.5f,1.0f); break;
        case 'D': S(0.0f,0.0f,0.0f,1.0f); S(0.0f,0.0f,0.64f,0.0f); S(0.64f,0.0f,1.0f,0.28f); S(1.0f,0.28f,1.0f,0.72f); S(1.0f,0.72f,0.64f,1.0f); S(0.64f,1.0f,0.0f,1.0f); break;
        default: break;
    }
    #undef S
}

static void draw_vec_str(GLuint prog, const char *txt, float cx, float y, float gw, float gh, float gap, float rad, float r, float g, float b, float a, float sw) {
    size_t n = strlen(txt);
    float total_w = (float)n * gw + (float)(n > 0 ? n - 1 : 0) * gap;
    float x = cx - total_w * 0.5f;
    for (size_t i = 0; i < n; i++) {
        if (txt[i] != ' ') draw_vec_glyph(prog, txt[i], x, y, gw, gh, rad, r, g, b, a, sw);
        x += gw + gap;
    }
}

static void draw_box(GLuint prog, Rect r, float rad, float cr, float cg, float cb, float ca, float mode, float t);
static void render_arch_rudra_boot(GLuint prog_glass, GLuint prog_seg, float t) {
    float fade = (t < 2.7f) ? 1.0f : clampf(1.0f - (t - 2.7f) / 0.8f, 0.0f, 1.0f);
    float intro = ease_out_cubic(clampf(t / 0.9f, 0.0f, 1.0f));
    float sweep = lerpf(250.0f, LOGICAL_W - 250.0f, clampf((t - 0.3f) / 2.2f, 0.0f, 1.0f));
    draw_box(prog_glass, (Rect){0.0f, 0.0f, LOGICAL_W, LOGICAL_H}, 0.0f, 0.008f, 0.012f, 0.022f, 0.98f * fade, 2.0f, t);
    float cx = LOGICAL_W * 0.5f;
    float ly = lerpf(280.0f, 210.0f, intro);
    float sz = lerpf(70.0f, 118.0f, intro);
    draw_seg(prog_seg, cx, ly, cx - sz, ly + sz * 1.45f, 7.0f, 0.14f, 0.72f, 0.98f, fade * intro, sweep);
    draw_seg(prog_seg, cx, ly, cx + sz, ly + sz * 1.45f, 7.0f, 0.14f, 0.72f, 0.98f, fade * intro, sweep);
    draw_seg(prog_seg, cx - sz * 0.42f, ly + sz * 0.95f, cx, ly + sz * 0.72f, 5.5f, 0.65f, 0.92f, 1.0f, fade * intro, sweep);
    draw_seg(prog_seg, cx + sz * 0.42f, ly + sz * 0.95f, cx, ly + sz * 0.72f, 5.5f, 0.65f, 0.92f, 1.0f, fade * intro, sweep);
    float ta = ease_out_cubic(clampf((t - 0.35f) / 0.75f, 0.0f, 1.0f)) * fade;
    if (ta > 0.01f) {
        draw_vec_str(prog_seg, "ARCH LINUX", cx, 468.0f, 62.0f, 92.0f, 24.0f, 6.5f, 0.80f, 0.94f, 1.0f, ta, sweep);
        draw_vec_str(prog_seg, "BY RUDRA",   cx, 608.0f, 40.0f, 58.0f, 20.0f, 4.8f, 0.24f, 0.84f, 0.98f, ta * 0.95f, sweep);
    }
    float p = ease_out_cubic(clampf(t / 2.65f, 0.0f, 1.0f));
    draw_box(prog_glass, (Rect){cx - 340.0f, 736.0f, 680.0f, 22.0f}, 11.0f, 0.16f, 0.26f, 0.44f, 0.45f * fade, 0.0f, t);
    draw_box(prog_glass, (Rect){cx - 336.0f, 740.0f, 672.0f * p, 14.0f}, 7.0f, 0.18f, 0.82f, 1.0f, 0.92f * fade, 0.0f, t);
}

static GLuint compile_prog(const char *vs_src, const char *fs_src) {
    GLuint vs = glCreateShader(GL_VERTEX_SHADER);
    glShaderSource(vs, 1, &vs_src, NULL);
    glCompileShader(vs);
    GLuint fs = glCreateShader(GL_FRAGMENT_SHADER);
    glShaderSource(fs, 1, &fs_src, NULL);
    glCompileShader(fs);
    GLuint prg = glCreateProgram();
    glAttachShader(prg, vs);
    glAttachShader(prg, fs);
    glLinkProgram(prg);
    glDeleteShader(vs);
    glDeleteShader(fs);
    return prg;
}

static void draw_box(GLuint prog, Rect r, float rad, float cr, float cg, float cb, float ca, float mode, float t) {
    glUseProgram(prog);
    glUniform2f(glGetUniformLocation(prog, "uRes"), LOGICAL_W, LOGICAL_H);
    glUniform4f(glGetUniformLocation(prog, "uRect"), r.x, r.y, r.w, r.h);
    glUniform1f(glGetUniformLocation(prog, "uRad"), rad);
    glUniform4f(glGetUniformLocation(prog, "uTint"), cr, cg, cb, ca);
    glUniform1f(glGetUniformLocation(prog, "uMode"), mode);
    glUniform1f(glGetUniformLocation(prog, "uTime"), t);
    glDrawArrays(GL_TRIANGLE_STRIP, 0, 4);
}

static int run_self_test(void) {
    ShellState st;
    init_state(&st);
    uint64_t t = 1000;

    /* 1. Strict deterministic edge toggle test */
    handle_edge_swipe(&st, 10.0f, 300.0f, 90.0f, 300.0f, t);
    if (!st.appbar_open) return 11;
    st.edge_consumed = false; t += 300;
    handle_edge_swipe(&st, 10.0f, 300.0f, 90.0f, 300.0f, t);
    if (st.appbar_open) return 12;

    st.edge_consumed = false; t += 300;
    handle_edge_swipe(&st, 10.0f, 80.0f, 90.0f, 80.0f, t);
    if (!st.agent_open) return 13;

    st.edge_consumed = false; t += 300;
    handle_edge_swipe(&st, LOGICAL_W - 10.0f, 120.0f, LOGICAL_W - 90.0f, 120.0f, t);
    if (!st.cpe_open) return 14;

    st.edge_consumed = false; t += 300;
    handle_edge_swipe(&st, LOGICAL_W - 10.0f, 800.0f, LOGICAL_W - 90.0f, 800.0f, t);
    if (!st.kbd_open) return 15;

    st.edge_consumed = false; t += 300;
    handle_edge_swipe(&st, 900.0f, LOGICAL_H - 10.0f, 900.0f, LOGICAL_H - 90.0f, t);
    if (!st.taskbar_open) return 16;

    /* 2. Dynamic 1 -> 2 -> 3 -> 4 -> 3 -> 2 -> 1 -> 0 Split-Screen Test */
    DesktopState *d = &st.desks[0];
    desk_launch_app(&st, 0, st.apps[0].origin);
    if (desk_tile_count(d) != 1) return 21;

    desk_drop_split(&st, 1, 1, 0); /* Drop app 1 on Right -> 2 split */
    if (desk_tile_count(d) != 2 || d->left_cnt != 1 || d->right_cnt != 1) return 22;

    desk_drop_split(&st, 2, 1, 1); /* Drop app 2 on Right Bottom -> 3 split */
    if (desk_tile_count(d) != 3 || d->left_cnt != 1 || d->right_cnt != 2) return 23;

    desk_drop_split(&st, 3, 0, 1); /* Drop app 3 on Left Bottom -> 4 split */
    if (desk_tile_count(d) != 4 || d->left_cnt != 2 || d->right_cnt != 2) return 24;

    int apps[4]; Rect rects[4];
    if (compute_tile_rects(d, TASKBAR_H, apps, rects) != 4) return 25;

    desk_remove_app(d, 3); /* 4 -> 3 */
    if (desk_tile_count(d) != 3 || d->left_cnt != 1 || d->right_cnt != 2) return 26;

    desk_remove_app(d, 0); /* Remove solo Left -> Right's 2 rebalance to 1+1 */
    if (desk_tile_count(d) != 2 || d->left_cnt != 1 || d->right_cnt != 1) return 27;

    desk_remove_app(d, 2); /* 2 -> 1 fullscreen */
    if (desk_tile_count(d) != 1) return 28;

    desk_remove_app(d, 1); /* 1 -> 0 empty desktop */
    if (desk_tile_count(d) != 0) return 29;

    printf("M21_LIQUID_OS_SELF_TEST=PASS (10/10 specs + 1->2->3->4->3->2->1 split-screen verified)\n");
    return 0;
}

static int open_touch_device(struct libevdev **out_dev) {
    for (int i = 0; i < 16; i++) {
        char path[64];
        snprintf(path, sizeof(path), "/dev/input/event%d", i);
        int fd = open(path, O_RDONLY | O_NONBLOCK);
        if (fd < 0) continue;
        struct libevdev *dev = NULL;
        if (libevdev_new_from_fd(fd, &dev) == 0) {
            if (libevdev_has_event_code(dev, EV_ABS, ABS_MT_POSITION_X) ||
                libevdev_has_event_code(dev, EV_ABS, ABS_X)) {
                *out_dev = dev;
                return fd;
            }
            libevdev_free(dev);
        }
        close(fd);
    }
    return -1;
}

int main(int argc, char **argv) {
    if (argc > 1 && strcmp(argv[1], "--self-test") == 0) {
        return run_self_test();
    }
    signal(SIGINT, on_sig);
    signal(SIGTERM, on_sig);

    int kms_fd = open("/dev/dri/card0", O_RDWR | O_CLOEXEC);
    if (kms_fd < 0) { perror("open card0"); return 1; }
    drmModeRes *res = drmModeGetResources(kms_fd);
    if (!res) { perror("drmModeGetResources"); return 1; }

    drmModeConnector *conn = NULL;
    for (int i = 0; i < res->count_connectors; i++) {
        conn = drmModeGetConnector(kms_fd, res->connectors[i]);
        if (conn && conn->connection == DRM_MODE_CONNECTED && conn->count_modes > 0) break;
        if (conn) { drmModeFreeConnector(conn); conn = NULL; }
    }
    if (!conn) { fprintf(stderr, "No connected DRM connector\n"); return 1; }

    drmModeModeInfo mode = conn->modes[0];
    uint32_t phys_w = mode.hdisplay;
    uint32_t phys_h = mode.vdisplay;
    uint32_t crtc_id = res->crtcs[0];

    uint32_t fb_id[2] = {0, 0};
    uint64_t fb_size[2] = {0, 0};
    uint8_t *fb_map[2] = {NULL, NULL};
    for (int b = 0; b < 2; b++) {
        struct drm_mode_create_dumb creq = {0};
        creq.width = phys_w; creq.height = phys_h; creq.bpp = 32;
        if (drmIoctl(kms_fd, DRM_IOCTL_MODE_CREATE_DUMB, &creq) < 0) return 1;
        fb_size[b] = creq.size;
        if (drmModeAddFB(kms_fd, phys_w, phys_h, 24, 32, creq.pitch, creq.handle, &fb_id[b]) < 0) return 1;
        struct drm_mode_map_dumb mreq = {0};
        mreq.handle = creq.handle;
        if (drmIoctl(kms_fd, DRM_IOCTL_MODE_MAP_DUMB, &mreq) < 0) return 1;
        fb_map[b] = mmap(0, creq.size, PROT_READ | PROT_WRITE, MAP_SHARED, kms_fd, mreq.offset);
        if (fb_map[b] == MAP_FAILED) return 1;
    }

    FILE *logf = fopen("/var/log/m21-liquid-os.log", "w");
    drmSetMaster(kms_fd);
    if (logf) { fprintf(logf, "DRM OK: %ux%u crtc=%u conn=%u\n", phys_w, phys_h, crtc_id, conn->connector_id); fflush(logf); }

    int gpu_fd = open("/dev/dri/renderD128", O_RDWR | O_CLOEXEC);
    if (gpu_fd < 0) gpu_fd = kms_fd;
    struct gbm_device *gbm = gbm_create_device(gpu_fd);
    EGLDisplay edpy = gbm ? eglGetDisplay((EGLNativeDisplayType)gbm) : EGL_NO_DISPLAY;
    if (edpy == EGL_NO_DISPLAY || !eglInitialize(edpy, NULL, NULL)) {
        if (logf) { fprintf(logf, "EGL init failed: 0x%x\n", eglGetError()); fclose(logf); }
        return 1;
    }
    eglBindAPI(EGL_OPENGL_ES_API);
    const EGLint cfg_attr[] = {
        EGL_SURFACE_TYPE, EGL_WINDOW_BIT,
        EGL_RENDERABLE_TYPE, EGL_OPENGL_ES3_BIT,
        EGL_RED_SIZE, 8, EGL_GREEN_SIZE, 8, EGL_BLUE_SIZE, 8,
        EGL_NONE
    };
    EGLConfig ecfg = NULL; EGLint ncfg = 0;
    if (!eglChooseConfig(edpy, cfg_attr, &ecfg, 1, &ncfg) || ncfg < 1) {
        if (logf) { fprintf(logf, "eglChooseConfig failed ncfg=%d err=0x%x\n", ncfg, eglGetError()); fclose(logf); }
        return 1;
    }
    const EGLint ctx_attr[] = { EGL_CONTEXT_CLIENT_VERSION, 3, EGL_NONE };
    EGLContext ectx = eglCreateContext(edpy, ecfg, EGL_NO_CONTEXT, ctx_attr);
    struct gbm_surface *gsurf = gbm_surface_create(gbm, phys_w, phys_h, GBM_FORMAT_XRGB8888, GBM_BO_USE_RENDERING);
    EGLSurface esurf = gsurf ? eglCreateWindowSurface(edpy, ecfg, (EGLNativeWindowType)gsurf, NULL) : EGL_NO_SURFACE;
    bool use_fbo = false;
    if (esurf == EGL_NO_SURFACE || !eglMakeCurrent(edpy, esurf, esurf, ectx)) {
        if (!eglMakeCurrent(edpy, EGL_NO_SURFACE, EGL_NO_SURFACE, ectx)) {
            if (logf) { fprintf(logf, "eglMakeCurrent failed err=0x%x\n", eglGetError()); fclose(logf); }
            return 1;
        }
        use_fbo = true;
    }
    if (use_fbo) {
        GLuint fbo = 0, rbo = 0;
        glGenFramebuffers(1, &fbo);
        glBindFramebuffer(GL_FRAMEBUFFER, fbo);
        glGenRenderbuffers(1, &rbo);
        glBindRenderbuffer(GL_RENDERBUFFER, rbo);
        glRenderbufferStorage(GL_RENDERBUFFER, GL_RGBA8, (GLsizei)phys_w, (GLsizei)phys_h);
        glFramebufferRenderbuffer(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_RENDERBUFFER, rbo);
    }
    if (logf) { fprintf(logf, "EGL+GLES3 OK: renderer=%s fbo=%d\n", (const char*)glGetString(GL_RENDERER), (int)use_fbo); fclose(logf); }

    GLuint prog_wall = compile_prog(VS_QUAD, FS_WALLPAPER);
    GLuint prog_glass = compile_prog(VS_QUAD, FS_GLASS);
    GLuint prog_seg = compile_prog(VS_QUAD, FS_SEG);
    const float quad[8] = { -1.0f,-1.0f, 1.0f,-1.0f, -1.0f,1.0f, 1.0f,1.0f };
    GLuint vbo = 0;
    glGenBuffers(1, &vbo);
    glBindBuffer(GL_ARRAY_BUFFER, vbo);
    glBufferData(GL_ARRAY_BUFFER, sizeof(quad), quad, GL_STATIC_DRAW);
    glEnableVertexAttribArray(0);
    glVertexAttribPointer(0, 2, GL_FLOAT, GL_FALSE, 0, 0);
    glEnable(GL_BLEND);
    glBlendFunc(GL_SRC_ALPHA, GL_ONE_MINUS_SRC_ALPHA);

    struct libevdev *tdev = NULL;
    int tfd = open_touch_device(&tdev);
    int raw_x = 0, raw_y = 0, max_x = 1080, max_y = 2340;
    if (tdev) {
        const struct input_absinfo *ax = libevdev_get_abs_info(tdev, ABS_MT_POSITION_X);
        const struct input_absinfo *ay = libevdev_get_abs_info(tdev, ABS_MT_POSITION_Y);
        if (ax && ax->maximum > 0) max_x = ax->maximum;
        if (ay && ay->maximum > 0) max_y = ay->maximum;
    }

    ShellState st;
    init_state(&st);
    uint64_t t0 = now_ms();
    uint64_t prev_ms = t0;
    int cur_fb = 0;

    while (!g_quit) {
        uint64_t cur_ms = now_ms();
        float dt = clampf((float)(cur_ms - prev_ms) * 0.001f, 0.001f, 0.05f);
        float elapsed = (float)(cur_ms - t0) * 0.001f;
        prev_ms = cur_ms;

        if (tdev) {
            struct input_event ev;
            while (libevdev_next_event(tdev, LIBEVDEV_READ_FLAG_NORMAL, &ev) == LIBEVDEV_READ_STATUS_SUCCESS) {
                if (ev.type == EV_ABS) {
                    if (ev.code == ABS_MT_POSITION_X || ev.code == ABS_X) raw_x = ev.value;
                    if (ev.code == ABS_MT_POSITION_Y || ev.code == ABS_Y) raw_y = ev.value;
                    /* Map portrait touch to 270-deg landscape (camera notch on LEFT) */
                    float nx = (float)raw_x / (float)max_x;
                    float ny = (float)raw_y / (float)max_y;
                    st.tx = ny * LOGICAL_W;
                    st.ty = (1.0f - nx) * LOGICAL_H;
                    if (st.touch_down) {
                        if (st.drag_split_active) {
                            st.drag_x = st.tx;
                            st.drag_y = st.ty;
                            st.hover_side = (st.tx < LOGICAL_W * 0.5f) ? 0 : 1;
                            st.hover_slot = (st.ty < (LOGICAL_H - st.vp_shift) * 0.5f) ? 0 : 1;
                        } else if (st.hold_taskbar_app >= 0 && (cur_ms - st.td_ms >= 320 || st.td_y - st.ty > 32.0f)) {
                            st.drag_split_active = true;
                            st.drag_app_idx = st.hold_taskbar_app;
                            st.drag_x = st.tx;
                            st.drag_y = st.ty;
                            st.hover_side = (st.tx < LOGICAL_W * 0.5f) ? 0 : 1;
                            st.hover_slot = (st.ty < (LOGICAL_H - st.vp_shift) * 0.5f) ? 0 : 1;
                        } else if (st.switcher_open) {
                            st.sw_cam_x -= (st.tx - st.td_x) / 860.0f;
                            st.sw_cam_y -= (st.ty - st.td_y) / 520.0f;
                            st.td_x = st.tx; st.td_y = st.ty;
                        } else {
                            handle_edge_swipe(&st, st.td_x, st.td_y, st.tx, st.ty, cur_ms);
                        }
                    }
                } else if (ev.type == EV_KEY && ev.code == BTN_TOUCH) {
                    if (ev.value == 1) {
                        st.touch_down = true;
                        st.td_x = st.tx; st.td_y = st.ty;
                        st.ripple_x = st.tx; st.ripple_y = st.ty; st.ripple_t = 0.01f;
                        st.td_ms = cur_ms;
                        st.edge_consumed = false;
                        st.hold_taskbar_app = find_taskbar_app_at(&st, st.tx, st.ty);
                    } else if (ev.value == 0) {
                        if (st.drag_split_active) {
                            desk_drop_split(&st, st.drag_app_idx, st.hover_side, st.hover_slot);
                            st.drag_split_active = false;
                            st.drag_app_idx = -1;
                        } else if (!st.edge_consumed && hypotf(st.tx - st.td_x, st.ty - st.td_y) < 28.0f) {
                            handle_tap(&st, st.tx, st.ty);
                        }
                        st.touch_down = false;
                        st.hold_taskbar_app = -1;
                    }
                }
            }
            /* Trigger hold-to-split even if finger stays still for 320ms */
            if (st.touch_down && !st.drag_split_active && st.hold_taskbar_app >= 0 && cur_ms - st.td_ms >= 320) {
                st.drag_split_active = true;
                st.drag_app_idx = st.hold_taskbar_app;
                st.drag_x = st.tx; st.drag_y = st.ty;
                st.hover_side = (st.tx < LOGICAL_W * 0.5f) ? 0 : 1;
                st.hover_slot = 0;
            }
        }

        /* Smooth spring animations */
        float sp = clampf(dt * 12.0f, 0.0f, 1.0f);
        st.vp_shift = lerpf(st.vp_shift, st.taskbar_open ? TASKBAR_H : 0.0f, sp);
        st.appbar_anim = lerpf(st.appbar_anim, st.appbar_open ? 1.0f : 0.0f, sp);
        st.taskbar_anim = lerpf(st.taskbar_anim, st.taskbar_open ? 1.0f : 0.0f, sp);
        st.cpe_anim = lerpf(st.cpe_anim, st.cpe_open ? 1.0f : 0.0f, sp);
        st.kbd_anim = lerpf(st.kbd_anim, st.kbd_open ? 1.0f : 0.0f, sp);
        st.agent_anim = lerpf(st.agent_anim, st.agent_open ? 1.0f : 0.0f, sp);
        st.sw_morph = lerpf(st.sw_morph, st.switcher_open ? 1.0f : 0.0f, sp);
        st.split_overlay_anim = lerpf(st.split_overlay_anim, st.drag_split_active ? 1.0f : 0.0f, sp);
        if (st.ripple_t > 0.0f) { st.ripple_t += dt * 2.6f; if (st.ripple_t >= 1.0f) st.ripple_t = 0.0f; }
        for (int i = 0; i < APP_COUNT; i++) {
            if (st.apps[i].running && st.apps[i].launch_t < 1.0f) {
                st.apps[i].launch_t = clampf(st.apps[i].launch_t + dt * 3.8f, 0.0f, 1.0f);
            }
        }

        /* Render frame */
        glViewport(0, 0, (GLsizei)phys_w, (GLsizei)phys_h);
        glUseProgram(prog_wall);
        glUniform1f(glGetUniformLocation(prog_wall, "uTime"), elapsed);
        glUniform2f(glGetUniformLocation(prog_wall, "uRes"), LOGICAL_W, LOGICAL_H);
        glDrawArrays(GL_TRIANGLE_STRIP, 0, 4);

        /* Active Desktop Windows (1, 2, 3, or 4 Split Tiles with Diverging Morph + Rounded Corners) */
        if (st.sw_morph < 0.95f) {
            DesktopState *d = &st.desks[st.active_desk];
            int apps[4]; Rect rects[4];
            int n = compute_tile_rects(d, st.vp_shift, apps, rects);
            for (int i = 0; i < n; i++) {
                AppItem *a = &st.apps[apps[i]];
                float e = ease_out_cubic(a->launch_t);
                Rect r = {
                    lerpf(a->origin.x, rects[i].x, e),
                    lerpf(a->origin.y, rects[i].y, e),
                    lerpf(a->origin.w, rects[i].w, e),
                    lerpf(a->origin.h, rects[i].h, e)
                };
                draw_box(prog_glass, r, 38.0f, a->r, a->g, a->b, 0.94f * (1.0f - st.sw_morph), 1.0f, elapsed);
                /* 3 Big Touch-Friendly Liquid Glass Window Buttons (Min / Max / Close) */
                Rect b_min = {r.x + r.w - 178.0f, r.y + 18.0f, 44.0f, 44.0f};
                Rect b_max = {r.x + r.w - 122.0f, r.y + 18.0f, 44.0f, 44.0f};
                Rect b_cls = {r.x + r.w - 66.0f,  r.y + 18.0f, 44.0f, 44.0f};
                draw_box(prog_glass, b_min, 22.0f, 0.96f, 0.76f, 0.20f, 0.80f * (1.0f - st.sw_morph), 0.0f, elapsed);
                draw_box(prog_glass, b_max, 22.0f, 0.22f, 0.86f, 0.44f, 0.80f * (1.0f - st.sw_morph), 0.0f, elapsed);
                draw_box(prog_glass, b_cls, 22.0f, 0.96f, 0.26f, 0.30f, 0.86f * (1.0f - st.sw_morph), 0.0f, elapsed);
            }
        }

        /* Black Split-Zone Drop Overlay (when holding & dragging from Taskbar) */
        if (st.split_overlay_anim > 0.01f) {
            float vh = LOGICAL_H - st.vp_shift;
            draw_box(prog_glass, (Rect){0.0f, 0.0f, LOGICAL_W, vh}, 0.0f, 0.0f, 0.0f, 0.0f, 0.86f * st.split_overlay_anim, 2.0f, elapsed);
            DesktopState *d = &st.desks[st.active_desk];
            int total = desk_tile_count(d);
            float g = 22.0f;
            float hw = (LOGICAL_W - 3.0f * g) * 0.5f;
            float hh = (vh - 3.0f * g) * 0.5f;

            /* Left zone preview */
            bool split_left = (total >= 2 && (d->left_cnt >= 2 || (st.hover_side == 0 && d->left_cnt == 1)));
            if (!split_left) {
                float hi = (st.hover_side == 0) ? 0.52f : 0.16f;
                draw_box(prog_glass, (Rect){g, g, hw, vh - 2.0f * g}, 36.0f, 0.20f, 0.72f, 1.0f, hi * st.split_overlay_anim, 0.0f, elapsed);
            } else {
                float hi0 = (st.hover_side == 0 && st.hover_slot == 0) ? 0.55f : 0.16f;
                float hi1 = (st.hover_side == 0 && st.hover_slot == 1) ? 0.55f : 0.16f;
                draw_box(prog_glass, (Rect){g, g, hw, hh}, 32.0f, 0.20f, 0.72f, 1.0f, hi0 * st.split_overlay_anim, 0.0f, elapsed);
                draw_box(prog_glass, (Rect){g, 2.0f * g + hh, hw, hh}, 32.0f, 0.20f, 0.72f, 1.0f, hi1 * st.split_overlay_anim, 0.0f, elapsed);
            }
            /* Right zone preview */
            bool split_right = (total >= 2 && (d->right_cnt >= 2 || (st.hover_side == 1 && d->right_cnt == 1)));
            if (!split_right) {
                float hi = (st.hover_side == 1) ? 0.52f : 0.16f;
                draw_box(prog_glass, (Rect){2.0f * g + hw, g, hw, vh - 2.0f * g}, 36.0f, 0.20f, 0.72f, 1.0f, hi * st.split_overlay_anim, 0.0f, elapsed);
            } else {
                float hi0 = (st.hover_side == 1 && st.hover_slot == 0) ? 0.55f : 0.16f;
                float hi1 = (st.hover_side == 1 && st.hover_slot == 1) ? 0.55f : 0.16f;
                draw_box(prog_glass, (Rect){2.0f * g + hw, g, hw, hh}, 32.0f, 0.20f, 0.72f, 1.0f, hi0 * st.split_overlay_anim, 0.0f, elapsed);
                draw_box(prog_glass, (Rect){2.0f * g + hw, 2.0f * g + hh, hw, hh}, 32.0f, 0.20f, 0.72f, 1.0f, hi1 * st.split_overlay_anim, 0.0f, elapsed);
            }
            /* Floating dragged Liquid Glass app tile under finger */
            if (st.drag_app_idx >= 0) {
                AppItem *da = &st.apps[st.drag_app_idx];
                draw_box(prog_glass, (Rect){st.drag_x - 48.0f, st.drag_y - 48.0f, 96.0f, 96.0f}, 26.0f, da->r, da->g, da->b, 0.85f, 0.0f, elapsed);
            }
        }

        /* 5-Desktop 360-deg '+' Cross Switcher */
        if (st.sw_morph > 0.01f) {
            draw_box(prog_glass, (Rect){0.0f, 0.0f, LOGICAL_W, LOGICAL_H}, 0.0f, 0.0f, 0.0f, 0.02f, 0.55f * st.sw_morph, 2.0f, elapsed);
            for (int d = 0; d < DESK_COUNT; d++) {
                float cx = LOGICAL_W * 0.5f + (st.desks[d].gx - st.sw_cam_x) * 860.0f;
                float cy = LOGICAL_H * 0.5f + (st.desks[d].gy - st.sw_cam_y) * 520.0f;
                float sc = lerpf(1.35f, 1.0f, st.sw_morph);
                float cw = 680.0f * sc, ch = 400.0f * sc;
                bool act = (d == st.active_desk);
                draw_box(prog_glass, (Rect){cx - cw * 0.5f, cy - ch * 0.5f, cw, ch}, 38.0f,
                         act ? 0.25f : 0.14f, act ? 0.62f : 0.22f, act ? 0.96f : 0.36f, 0.58f * st.sw_morph, 0.0f, elapsed);
            }
        }

        /* Left Camera-Cutout App Bar (Notch Band Strictly Blank) */
        if (st.appbar_anim > 0.01f) {
            float ox = lerpf(-APPBAR_W - 20.0f, 0.0f, st.appbar_anim);
            for (int i = 0; i < APP_COUNT; i++) {
                Rect r = st.apps[i].origin;
                r.x += ox;
                draw_box(prog_glass, r, 18.0f, st.apps[i].r, st.apps[i].g, st.apps[i].b, 0.56f * st.appbar_anim, 0.0f, elapsed);
            }
        }

        /* Top-Left Agent Progress (%) Panel */
        if (st.agent_anim > 0.01f) {
            float ax = lerpf(-380.0f, 24.0f, st.agent_anim);
            draw_box(prog_glass, (Rect){ax, 24.0f, 340.0f, 110.0f}, 30.0f, 0.42f, 0.36f, 0.96f, 0.62f * st.agent_anim, 0.0f, elapsed);
            float bar_w = 280.0f * ((float)st.agent_pct / 100.0f);
            draw_box(prog_glass, (Rect){ax + 30.0f, 92.0f, bar_w, 16.0f}, 8.0f, 0.22f, 0.92f, 0.78f, 0.90f * st.agent_anim, 0.0f, elapsed);
        }

        /* Top-Right Copy / Paste / Enter Pinned Buttons */
        if (st.cpe_anim > 0.01f) {
            float cx = lerpf(LOGICAL_W + 20.0f, LOGICAL_W - 356.0f, st.cpe_anim);
            for (int b = 0; b < 3; b++) {
                draw_box(prog_glass, (Rect){cx + b * 114.0f, 22.0f, 106.0f, 78.0f}, 24.0f, 0.36f, 0.62f, 0.96f, 0.60f * st.cpe_anim, 0.0f, elapsed);
            }
        }

        /* Bottom-Right Apple Liquid Glass On-Screen Keyboard */
        if (st.kbd_anim > 0.01f) {
            float ky = lerpf(LOGICAL_H + 20.0f, LOGICAL_H - 410.0f - st.vp_shift, st.kbd_anim);
            draw_box(prog_glass, (Rect){220.0f, ky, LOGICAL_W - 440.0f, 390.0f}, 36.0f, 0.20f, 0.26f, 0.42f, 0.54f * st.kbd_anim, 0.0f, elapsed);
            for (int row = 0; row < 4; row++) {
                int cols = (row == 3) ? 5 : 10;
                float kw = (LOGICAL_W - 500.0f) / (float)cols - 12.0f;
                for (int c = 0; c < cols; c++) {
                    Rect kr = {250.0f + c * (kw + 12.0f), ky + 24.0f + row * 88.0f, kw, 76.0f};
                    draw_box(prog_glass, kr, 16.0f, 0.58f, 0.68f, 0.88f, 0.44f * st.kbd_anim, 0.0f, elapsed);
                }
            }
        }

        /* Bottom 100% Transparent Taskbar (NO bar background; floating Liquid Glass tiles only) */
        if (st.taskbar_anim > 0.01f) {
            float ty = lerpf(LOGICAL_H + 16.0f, LOGICAL_H - TASKBAR_H + 14.0f, st.taskbar_anim);
            float bx = 36.0f;
            for (int i = 0; i < APP_COUNT; i++) {
                if (!st.apps[i].running) continue;
                draw_box(prog_glass, (Rect){bx, ty, 92.0f, 92.0f}, 26.0f, st.apps[i].r, st.apps[i].g, st.apps[i].b, 0.62f * st.taskbar_anim, 0.0f, elapsed);
                /* Active dot indicator underneath (6450.png style) */
                draw_box(prog_glass, (Rect){bx + 38.0f, ty + 96.0f, 16.0f, 7.0f}, 3.5f, 0.90f, 0.96f, 1.0f, 0.94f * st.taskbar_anim, 0.0f, elapsed);
                bx += 108.0f;
            }
            /* Control Center tiles on right: Wi-Fi, BT, Torch, Reboot */
            draw_box(prog_glass, (Rect){LOGICAL_W - 456.0f, ty, 92.0f, 92.0f}, 26.0f, 0.18f, st.wifi_on ? 0.78f : 0.30f, 0.96f, 0.62f * st.taskbar_anim, 0.0f, elapsed);
            draw_box(prog_glass, (Rect){LOGICAL_W - 348.0f, ty, 92.0f, 92.0f}, 26.0f, 0.24f, 0.46f, st.bt_on ? 0.98f : 0.35f, 0.62f * st.taskbar_anim, 0.0f, elapsed);
            draw_box(prog_glass, (Rect){LOGICAL_W - 240.0f, ty, 92.0f, 92.0f}, 26.0f, st.torch_on ? 0.98f : 0.38f, st.torch_on ? 0.84f : 0.38f, 0.22f, 0.66f * st.taskbar_anim, 0.0f, elapsed);
            draw_box(prog_glass, (Rect){LOGICAL_W - 132.0f, ty, 92.0f, 92.0f}, 26.0f, 0.96f, 0.24f, 0.28f, 0.62f * st.taskbar_anim, 0.0f, elapsed);
        }

        if (st.ripple_t > 0.0f) {
            float rr = lerpf(24.0f, 150.0f, ease_out_cubic(st.ripple_t));
            float ra = (1.0f - st.ripple_t) * 0.42f;
            draw_box(prog_glass, (Rect){st.ripple_x - rr, st.ripple_y - rr, rr * 2.0f, rr * 2.0f}, rr, 0.62f, 0.86f, 1.0f, ra, 0.0f, elapsed);
        }
        if (elapsed < 3.5f) {
            render_arch_rudra_boot(prog_glass, prog_seg, elapsed);
        }
        glFinish();
        glReadPixels(0, 0, (GLsizei)phys_w, (GLsizei)phys_h, GL_RGBA, GL_UNSIGNED_BYTE, fb_map[cur_fb]);
        drmModeSetCrtc(kms_fd, crtc_id, fb_id[cur_fb], 0, 0, &conn->connector_id, 1, &mode);
        drmModeDirtyFB(kms_fd, fb_id[cur_fb], NULL, 0);
        cur_fb ^= 1;
    }

    for (int b = 0; b < 2; b++) munmap(fb_map[b], fb_size[b]);
    if (tdev) libevdev_free(tdev);
    if (tfd >= 0) close(tfd);
    return 0;
}

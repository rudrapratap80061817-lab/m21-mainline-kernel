#define _GNU_SOURCE
#include <ctype.h>
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <math.h>
#include <pty.h>
#include <signal.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <sys/reboot.h>
#include <time.h>
#include <unistd.h>

#include <xf86drm.h>
#include <xf86drmMode.h>
#include <gbm.h>
#include <EGL/egl.h>
#include <GLES3/gl3.h>
#include <libevdev-1.0/libevdev/libevdev.h>
#include <linux/uinput.h>

#define LOGICAL_W 2340.0f
#define LOGICAL_H 1080.0f
#define PHYS_W    1080.0f
#define PHYS_H    2340.0f
#define VID_W     1280
#define VID_H     590

#define NOTCH_Y0  415.0f
#define NOTCH_Y1  665.0f
#define EDGE_BAND 76.0f
#define APPBAR_W  120.0f
#define TASKBAR_H 124.0f
#define SPLIT_GAP 16.0f

#define APP_COUNT  8
#define MAX_DESKS  16
#define TERM_LINES 16
#define TERM_COLS  72

typedef struct { float x, y, w, h; } Rect;

enum {
    APP_TERM = 0,
    APP_FILES,
    APP_BROWSER,
    APP_SYSMON,
    APP_CALC,
    APP_NOTES,
    APP_SETTINGS,
    APP_CLOCK
};

typedef struct {
    const char *name;
    int icon_id;
    float r, g, b;
    bool running;
    bool immersive_fs;
    float launch_t;
    Rect origin;
} AppItem;

typedef struct {
    int gx, gy;
    int left_apps[2];
    int left_cnt;
    int right_apps[2];
    int right_cnt;
} DesktopState;

typedef struct {
    AppItem apps[APP_COUNT];
    DesktopState desks[MAX_DESKS];
    int desk_count;
    int active_desk;

    bool appbar_open, taskbar_open, cpe_open, kbd_open, agent_open, switcher_open;
    float appbar_anim, taskbar_anim, cpe_anim, kbd_anim, agent_anim, sw_morph;
    float vp_shift, appbar_scroll;
    float sw_cam_x, sw_cam_y;

    bool touch_down, edge_consumed, sw_dragged;
    float tx, ty, td_x, td_y, sw_last_x, sw_last_y;
    uint64_t td_ms, last_toggle_ms;

    int hold_taskbar_app, drag_app_idx, hover_side, hover_slot;
    bool drag_split_active;
    float drag_x, drag_y, split_overlay_anim;

    float cur_x, cur_y;
    bool cur_vis;

    bool wifi_on, bt_on, torch_on;
    int agent_pct;
    int focused_app;

    /* Real Terminal PTY */
    int pty_fd;
    pid_t pty_pid;
    char term_buf[TERM_LINES][TERM_COLS + 1];
    int term_row, term_col;

    /* Real Files Browser */
    char cur_dir[256];
    char file_names[20][64];
    bool file_is_dir[20];
    int file_count;

    /* Real Calculator */
    double calc_acc, calc_cur;
    char calc_op;
    bool calc_new;
    char calc_disp[32];

    /* Real Notes */
    char note_buf[512];

    /* Live System Stats */
    int sys_cpu_pct, sys_mem_used, sys_mem_tot, sys_temp_c, sys_batt_pct;
    uint64_t last_stat_ms;
    unsigned long long prev_idle, prev_total;
    int win_drag_app;
    bool win_drag_fs_mode;
    uint64_t last_input_ms;
    char pending_real_cmd[512];
} ShellState;
static struct zwp_virtual_keyboard_v1 *g_wlvk = NULL;
static bool g_hud_dirty = true;
static ShellState *g_st_ptr = NULL;
static void wl_vk_combo(uint32_t mods, uint32_t keycode);
static void wl_goto_desktop(int d);
static void wl_vk_send_char(char ch);
static bool wl_toggle_or_focus_app(int app_idx);
static void wl_snap_app(int app_idx, int side);


static volatile sig_atomic_t g_quit = 0;
static void on_sig(int s) { (void)s; g_quit = 1; }

static uint64_t now_ms(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000ULL + (uint64_t)ts.tv_nsec / 1000000ULL;
}
static float clampf(float v, float a, float b) { return v < a ? a : (v > b ? b : v); }
static float lerpf(float a, float b, float t) { return a + (b - a) * t; }
static float ease_out_cubic(float t) { float u = 1.0f - clampf(t, 0.0f, 1.0f); return 1.0f - u * u * u; }

/* ==================== STATIC WALLPAPER (0% CPU, 0 HEAT) ==================== */
static void load_static_wallpaper(uint8_t *buf) {
    FILE *f = fopen("/usr/share/m21-liquid-os/wallpaper.rgba", "rb");
    if (f) {
        size_t got = fread(buf, 1, (size_t)VID_W * (size_t)VID_H * 4ULL, f);
        fclose(f);
        if (got == (size_t)VID_W * (size_t)VID_H * 4ULL) return;
    }
    for (int y = 0; y < VID_H; y++) {
        float v = (float)y / (float)VID_H;
        for (int x = 0; x < VID_W; x++) {
            float u = (float)x / (float)VID_W;
            float d = hypotf((u - 0.5f) * 1.4f, v - 0.45f);
            float glow = expf(-d * 2.8f);
            size_t idx = ((size_t)y * VID_W + (size_t)x) * 4ULL;
            buf[idx + 0] = (uint8_t)clampf((0.03f + glow * 0.14f) * 255.0f, 0.0f, 255.0f);
            buf[idx + 1] = (uint8_t)clampf((0.05f + glow * 0.24f) * 255.0f, 0.0f, 255.0f);
            buf[idx + 2] = (uint8_t)clampf((0.10f + glow * 0.44f) * 255.0f, 0.0f, 255.0f);
            buf[idx + 3] = 255;
        }
    }
}

/* ==================== REAL ARCH TERMINAL PTY ==================== */
static void term_put_char(ShellState *st, char c) {
    if (c == '\r') { st->term_col = 0; return; }
    if (c == '\n') {
        if (st->term_row < TERM_LINES - 1) st->term_row++;
        else {
            memmove(st->term_buf[0], st->term_buf[1], sizeof(st->term_buf[0]) * (TERM_LINES - 1));
            memset(st->term_buf[TERM_LINES - 1], 0, sizeof(st->term_buf[0]));
        }
        st->term_col = 0;
        return;
    }
    if (c == '\b' || c == 127) {
        if (st->term_col > 0) st->term_buf[st->term_row][--st->term_col] = '\0';
        return;
    }
    if (c >= 32 && c < 127) {
        if (st->term_col >= TERM_COLS) term_put_char(st, '\n');
        st->term_buf[st->term_row][st->term_col++] = c;
        st->term_buf[st->term_row][st->term_col] = '\0';
    }
}

static void term_init(ShellState *st) {
    st->pty_fd = -1;
    st->pty_pid = -1;
    memset(st->term_buf, 0, sizeof(st->term_buf));
    snprintf(st->term_buf[0], TERM_COLS, "ARCH LINUX M21 - EXYNOS 9611");
    st->term_row = 1; st->term_col = 0;
    struct winsize ws = { .ws_row = TERM_LINES, .ws_col = TERM_COLS };
    pid_t pid = forkpty(&st->pty_fd, NULL, NULL, &ws);
    if (pid == 0) {
        setenv("TERM", "dumb", 1);
        setenv("PS1", "rudra@m21$ ", 1);
        execl("/bin/bash", "bash", "--norc", "-i", NULL);
        _exit(127);
    } else if (pid > 0) {
        st->pty_pid = pid;
        int fl = fcntl(st->pty_fd, F_GETFL, 0);
        if (fl >= 0) fcntl(st->pty_fd, F_SETFL, fl | O_NONBLOCK);
    }
}

static void term_poll(ShellState *st) {
    if (st->pty_fd < 0) return;
    char buf[512];
    ssize_t n;
    while ((n = read(st->pty_fd, buf, sizeof(buf))) > 0) {
        for (ssize_t i = 0; i < n; i++) {
            if (buf[i] == '\x1b') {
                while (i + 1 < n && !isalpha((unsigned char)buf[i + 1])) i++;
                if (i + 1 < n) i++;
                continue;
            }
            term_put_char(st, buf[i]);
        }
    }
}

static void term_send(ShellState *st, const char *s) {
    if (st->pty_fd >= 0 && s && s[0]) {
        ssize_t r = write(st->pty_fd, s, strlen(s));
        (void)r;
    }
}

/* ==================== REAL FILES / NOTES / STATS ==================== */
static void files_reload(ShellState *st) {
    st->file_count = 0;
    DIR *d = opendir(st->cur_dir);
    if (!d) return;
    if (strcmp(st->cur_dir, "/") != 0) {
        snprintf(st->file_names[st->file_count], 64, "..");
        st->file_is_dir[st->file_count++] = true;
    }
    struct dirent *e;
    while ((e = readdir(d)) != NULL && st->file_count < 18) {
        if (e->d_name[0] == '.') continue;
        char full[600];
        snprintf(full, sizeof(full), "%s/%s", st->cur_dir, e->d_name);
        struct stat sb;
        bool isd = (stat(full, &sb) == 0 && S_ISDIR(sb.st_mode));
        snprintf(st->file_names[st->file_count], 64, "%.58s", e->d_name);
        st->file_is_dir[st->file_count++] = isd;
    }
    closedir(d);
}

static void notes_load(ShellState *st) {
    FILE *f = fopen("/root/notes.txt", "r");
    if (f) {
        size_t n = fread(st->note_buf, 1, sizeof(st->note_buf) - 1, f);
        st->note_buf[n] = '\0';
        fclose(f);
    } else {
        snprintf(st->note_buf, sizeof(st->note_buf), "M21 NOTES - TAP KEYBOARD TO TYPE");
    }
}

static void notes_save(const ShellState *st) {
    FILE *f = fopen("/root/notes.txt", "w");
    if (f) { fputs(st->note_buf, f); fclose(f); }
}

static void update_sys_stats(ShellState *st, uint64_t ms) {
    if (ms - st->last_stat_ms < 1000) return;
    st->last_stat_ms = ms;

    FILE *f = fopen("/proc/stat", "r");
    if (f) {
        unsigned long long u=0, n=0, s=0, id=0, io=0, irq=0, sirq=0;
        if (fscanf(f, "cpu %llu %llu %llu %llu %llu %llu %llu", &u,&n,&s,&id,&io,&irq,&sirq) >= 4) {
            unsigned long long tot = u+n+s+id+io+irq+sirq;
            unsigned long long dt = tot - st->prev_total;
            unsigned long long di = id - st->prev_idle;
            if (dt > 0) st->sys_cpu_pct = (int)((100ULL * (dt - di)) / dt);
            st->prev_total = tot; st->prev_idle = id;
        }
        fclose(f);
    }
    f = fopen("/proc/meminfo", "r");
    if (f) {
        long tot = 0, avail = 0; char k[64]; long v;
        while (fscanf(f, "%63s %ld kB", k, &v) == 2) {
            if (strcmp(k, "MemTotal:") == 0) tot = v;
            else if (strcmp(k, "MemAvailable:") == 0) avail = v;
        }
        fclose(f);
        st->sys_mem_tot = (int)(tot / 1024);
        st->sys_mem_used = (int)((tot - avail) / 1024);
    }
    f = fopen("/sys/class/thermal/thermal_zone0/temp", "r");
    if (f) { int t = 0; if (fscanf(f, "%d", &t) == 1) st->sys_temp_c = t > 1000 ? t / 1000 : t; fclose(f); }
    f = fopen("/sys/class/power_supply/battery/capacity", "r");
    if (!f) f = fopen("/sys/class/power_supply/BAT0/capacity", "r");
    if (f) { int b = 0; if (fscanf(f, "%d", &b) == 1) st->sys_batt_pct = b; fclose(f); }
}

static void calc_press(ShellState *st, char k) {
    if (k == 'C') {
        st->calc_acc = 0; st->calc_cur = 0; st->calc_op = 0; st->calc_new = true;
        snprintf(st->calc_disp, sizeof(st->calc_disp), "0");
        return;
    }
    if (k >= '0' && k <= '9') {
        if (st->calc_new) { st->calc_cur = (double)(k - '0'); st->calc_new = false; }
        else st->calc_cur = st->calc_cur * 10.0 + (double)(k - '0');
        snprintf(st->calc_disp, sizeof(st->calc_disp), "%.6g", st->calc_cur);
        return;
    }
    if (st->calc_op && !st->calc_new) {
        if (st->calc_op == '+') st->calc_acc += st->calc_cur;
        else if (st->calc_op == '-') st->calc_acc -= st->calc_cur;
        else if (st->calc_op == '*') st->calc_acc *= st->calc_cur;
        else if (st->calc_op == '/' && st->calc_cur != 0.0) st->calc_acc /= st->calc_cur;
    } else if (!st->calc_op) {
        st->calc_acc = st->calc_cur;
    }
    st->calc_new = true;
    if (k == '=') { st->calc_op = 0; st->calc_cur = st->calc_acc; }
    else st->calc_op = k;
    snprintf(st->calc_disp, sizeof(st->calc_disp), "%.6g", st->calc_acc);
}

/* ==================== LAYOUT & DESKTOP STATE ==================== */
static void init_state(ShellState *st) {
    memset(st, 0, sizeof(*st));
    const char *names[APP_COUNT] = {
        "KONSOLE", "DOLPHIN", "BROWSER", "MONITOR", "KATE", "MEDIA", "SETTINGS", "APPS"
    };
    const float cols[APP_COUNT][3] = {
        {0.20f, 0.92f, 0.48f}, {1.00f, 0.78f, 0.22f}, {0.26f, 0.64f, 1.00f}, {0.18f, 0.90f, 0.96f},
        {1.00f, 0.56f, 0.18f}, {0.98f, 0.88f, 0.30f}, {0.74f, 0.82f, 0.94f}, {0.96f, 0.42f, 0.64f}
    };
    for (int i = 0; i < APP_COUNT; i++) {
        st->apps[i].name = names[i];
        st->apps[i].icon_id = i;
        st->apps[i].r = cols[i][0]; st->apps[i].g = cols[i][1]; st->apps[i].b = cols[i][2];
        st->apps[i].origin = (Rect){14.0f, 24.0f + i * 112.0f, 92.0f, 92.0f};
    }
    const int init_gx[5] = { 0,  1,  0, -1,  0 };
    const int init_gy[5] = { 0,  0,  1,  0, -1 };
    st->desk_count = 5;
    for (int d = 0; d < 5; d++) { st->desks[d].gx = init_gx[d]; st->desks[d].gy = init_gy[d]; }
    st->active_desk = 0;
    st->hold_taskbar_app = -1;
    st->drag_app_idx = -1;
    st->win_drag_app = -1;
    st->last_input_ms = now_ms();
    st->wifi_on = true;
    st->agent_pct = 100;
    st->focused_app = APP_TERM;
    st->calc_new = true;
    snprintf(st->calc_disp, sizeof(st->calc_disp), "0");
    snprintf(st->cur_dir, sizeof(st->cur_dir), "/root");
    files_reload(st);
    notes_load(st);
    term_init(st);
}

static Rect get_desk_shortcut_rect(int i) {
    int col = i / 4;
    int row = i % 4;
    return (Rect){ 136.0f + col * 176.0f, 152.0f + row * 194.0f, 132.0f, 132.0f };
}

static Rect get_appbar_icon_rect(int idx, float scroll) {
    float y = 24.0f + idx * 108.0f - scroll;
    return (Rect){14.0f, y, 92.0f, 92.0f};
}

static void clamp_switcher_camera(ShellState *st) {
    int min_x = 0, max_x = 0, min_y = 0, max_y = 0;
    for (int d = 0; d < st->desk_count; d++) {
        if (st->desks[d].gx < min_x) min_x = st->desks[d].gx;
        if (st->desks[d].gx > max_x) max_x = st->desks[d].gx;
        if (st->desks[d].gy < min_y) min_y = st->desks[d].gy;
        if (st->desks[d].gy > max_y) max_y = st->desks[d].gy;
    }
    st->sw_cam_x = clampf(st->sw_cam_x, (float)min_x, (float)max_x);
    st->sw_cam_y = clampf(st->sw_cam_y, (float)min_y, (float)max_y);
}

static void add_new_desktop(ShellState *st) {
    if (st->desk_count >= MAX_DESKS) return;
    static const int slots[16][2] = {
        {0,0}, {1,0}, {0,1}, {-1,0}, {0,-1},
        {1,-1}, {1,1}, {-1,1}, {-1,-1},
        {2,0}, {-2,0}, {0,2}, {0,-2},
        {2,-1}, {2,1}, {-2,-1}
    };
    int gx = 0, gy = 0;
    for (int sl = 0; sl < 16; sl++) {
        bool used = false;
        for (int d = 0; d < st->desk_count; d++) {
            if (st->desks[d].gx == slots[sl][0] && st->desks[d].gy == slots[sl][1]) { used = true; break; }
        }
        if (!used) { gx = slots[sl][0]; gy = slots[sl][1]; break; }
    }
    int ni = st->desk_count;
    st->desks[ni].gx = gx;
    st->desks[ni].gy = gy;
    st->desks[ni].left_cnt = 0;
    st->desks[ni].right_cnt = 0;
    st->desk_count++;
    st->sw_cam_x = (float)gx;
    st->sw_cam_y = (float)gy;
    clamp_switcher_camera(st);
}

static void delete_active_desktop(ShellState *st) {
    if (st->desk_count <= 1) return;
    int idx = st->active_desk;
    for (int i = idx; i < st->desk_count - 1; i++) st->desks[i] = st->desks[i + 1];
    st->desk_count--;
    if (st->active_desk >= st->desk_count) st->active_desk = st->desk_count - 1;
    st->sw_cam_x = (float)st->desks[st->active_desk].gx;
    st->sw_cam_y = (float)st->desks[st->active_desk].gy;
    clamp_switcher_camera(st);
}

static int desk_tile_count(const DesktopState *d) { return d->left_cnt + d->right_cnt; }

static void desk_remove_app(DesktopState *d, int app_idx) {
    for (int i = 0; i < d->left_cnt; i++) {
        if (d->left_apps[i] == app_idx) {
            for (int j = i; j < d->left_cnt - 1; j++) d->left_apps[j] = d->left_apps[j + 1];
            d->left_cnt--; break;
        }
    }
    for (int i = 0; i < d->right_cnt; i++) {
        if (d->right_apps[i] == app_idx) {
            for (int j = i; j < d->right_cnt - 1; j++) d->right_apps[j] = d->right_apps[j + 1];
            d->right_cnt--; break;
        }
    }
}

static void desk_launch_app(ShellState *st, int app_idx, Rect origin) {
    if (app_idx < 0 || app_idx >= APP_COUNT) return;
    st->apps[app_idx].running = true;
    st->apps[app_idx].origin = origin;
    st->apps[app_idx].launch_t = 0.0f;
    st->focused_app = app_idx;
    st->apps[app_idx].immersive_fs = false;
    if (getenv("WAYLAND_DISPLAY")) {
        if (!wl_toggle_or_focus_app(app_idx)) {
            snprintf(st->pending_real_cmd, sizeof(st->pending_real_cmd), "/usr/local/bin/m21-run-app %d", app_idx);
        }
        g_hud_dirty = true;
        return;
    }
    if (app_idx == APP_FILES) files_reload(st);
    if (getenv("WAYLAND_DISPLAY") != NULL) {
        if (app_idx == APP_BROWSER) { snprintf(st->pending_real_cmd, sizeof(st->pending_real_cmd), "/usr/local/bin/m21-run-app browser"); return; }
        if (app_idx == APP_FILES)   { snprintf(st->pending_real_cmd, sizeof(st->pending_real_cmd), "/usr/local/bin/m21-run-app files"); return; }
        if (app_idx == APP_NOTES)   { snprintf(st->pending_real_cmd, sizeof(st->pending_real_cmd), "/usr/local/bin/m21-run-app notes"); return; }
        if (app_idx == APP_TERM)    { snprintf(st->pending_real_cmd, sizeof(st->pending_real_cmd), "/usr/local/bin/m21-run-app term"); return; }
    }
    DesktopState *d = &st->desks[st->active_desk];
    desk_remove_app(d, app_idx);
    if (desk_tile_count(d) == 0) { d->left_apps[0] = app_idx; d->left_cnt = 1; }
    else { d->left_cnt = 1; d->left_apps[0] = app_idx; d->right_cnt = 0; }
}

static void desk_drop_split(ShellState *st, int app_idx, int side, int slot) {
    if (app_idx < 0 || app_idx >= APP_COUNT) return;
    st->apps[app_idx].running = true;
    st->apps[app_idx].launch_t = 1.0f;
    st->focused_app = app_idx;
    DesktopState *d = &st->desks[st->active_desk];
    desk_remove_app(d, app_idx);
    int total = desk_tile_count(d);
    if (total == 0) {
        if (side == 0) { d->left_apps[0] = app_idx; d->left_cnt = 1; }
        else           { d->right_apps[0] = app_idx; d->right_cnt = 1; }
        return;
    }
    if (total == 1) {
        int existing = (d->left_cnt == 1) ? d->left_apps[0] : d->right_apps[0];
        if (side == 0) { d->left_apps[0] = app_idx; d->left_cnt = 1; d->right_apps[0] = existing; d->right_cnt = 1; }
        else           { d->left_apps[0] = existing; d->left_cnt = 1; d->right_apps[0] = app_idx; d->right_cnt = 1; }
        return;
    }
    if (side == 0) {
        if (d->left_cnt == 0) { d->left_apps[0] = app_idx; d->left_cnt = 1; }
        else if (d->left_cnt == 1) {
            if (slot == 0) { d->left_apps[1] = d->left_apps[0]; d->left_apps[0] = app_idx; }
            else           { d->left_apps[1] = app_idx; }
            d->left_cnt = 2;
        } else { d->left_apps[slot ? 1 : 0] = app_idx; }
    } else {
        if (d->right_cnt == 0) { d->right_apps[0] = app_idx; d->right_cnt = 1; }
        else if (d->right_cnt == 1) {
            if (slot == 0) { d->right_apps[1] = d->right_apps[0]; d->right_apps[0] = app_idx; }
            else           { d->right_apps[1] = app_idx; }
            d->right_cnt = 2;
        } else { d->right_apps[slot ? 1 : 0] = app_idx; }
    }
}

static int compute_tile_rects(const DesktopState *d, float vp_shift, int out_apps[4], Rect out_rects[4]) {
    float vh = LOGICAL_H - vp_shift, g = SPLIT_GAP;
    int total = desk_tile_count(d);
    if (total == 0) return 0;
    if (total == 1) {
        out_apps[0] = (d->left_cnt == 1) ? d->left_apps[0] : d->right_apps[0];
        out_rects[0] = (Rect){12.0f, 12.0f, LOGICAL_W - 24.0f, vh - 24.0f};
        return 1;
    }
    int n = 0;
    float hw = (LOGICAL_W - 3.0f * g) * 0.5f, lx = g, rx = g * 2.0f + hw;
    if (d->left_cnt == 1) {
        out_apps[n] = d->left_apps[0]; out_rects[n] = (Rect){lx, g, hw, vh - 2.0f * g}; n++;
    } else if (d->left_cnt == 2) {
        float hh = (vh - 3.0f * g) * 0.5f;
        out_apps[n] = d->left_apps[0]; out_rects[n] = (Rect){lx, g, hw, hh}; n++;
        out_apps[n] = d->left_apps[1]; out_rects[n] = (Rect){lx, g * 2.0f + hh, hw, hh}; n++;
    }
    if (d->right_cnt == 1) {
        out_apps[n] = d->right_apps[0]; out_rects[n] = (Rect){rx, g, hw, vh - 2.0f * g}; n++;
    } else if (d->right_cnt == 2) {
        float hh = (vh - 3.0f * g) * 0.5f;
        out_apps[n] = d->right_apps[0]; out_rects[n] = (Rect){rx, g, hw, hh}; n++;
        out_apps[n] = d->right_apps[1]; out_rects[n] = (Rect){rx, g * 2.0f + hh, hw, hh}; n++;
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
        char p[512]; snprintf(p, sizeof(p), "/sys/bus/i2c/devices/%s/torch_led", e->d_name);
        int fd = open(p, O_WRONLY);
        if (fd >= 0) {
            const char *val = st->torch_on ? "4" : "0";
            ssize_t r = write(fd, val, 1); (void)r;
            close(fd); break;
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
    if (st->edge_consumed || tms - st->last_toggle_ms < 220) return;
    float dx = ex - sx, dy = ey - sy;
    if (sx < EDGE_BAND && dx > 48.0f && fabsf(dx) > fabsf(dy)) {
        if (sy < 180.0f) st->agent_open = !st->agent_open;
        else { st->appbar_open = !st->appbar_open; if (st->appbar_open) st->taskbar_open = false; }
        st->edge_consumed = true; st->last_toggle_ms = tms; return;
    }
    if (sx > LOGICAL_W - EDGE_BAND && (dx < -48.0f || dy > 48.0f)) {
        if (sy < LOGICAL_H * 0.5f) st->cpe_open = !st->cpe_open;
        else                       st->kbd_open = !st->kbd_open;
        st->edge_consumed = true; st->last_toggle_ms = tms; return;
    }
    if (sy > LOGICAL_H - EDGE_BAND && dy < -48.0f && fabsf(dy) > fabsf(dx)) {
        st->taskbar_open = !st->taskbar_open;
        if (st->taskbar_open) st->appbar_open = false;
        st->edge_consumed = true; st->last_toggle_ms = tms; return;
    }
    if (sy < EDGE_BAND && dy > 48.0f && fabsf(dy) > fabsf(dx)) {
        st->switcher_open = !st->switcher_open;
        st->sw_cam_x = (float)st->desks[st->active_desk].gx;
        st->sw_cam_y = (float)st->desks[st->active_desk].gy;
        clamp_switcher_camera(st);
        st->edge_consumed = true; st->last_toggle_ms = tms; return;
    }
}

/* ==================== KEYBOARD DEFINITIONS ==================== */
static const int KBD_COLS[5] = { 14, 14, 13, 12, 7 };
static const char *KBD_LBL[5][14] = {
    {"ESC","1","2","3","4","5","6","7","8","9","0","-","=","BK"},
    {"TAB","Q","W","E","R","T","Y","U","I","O","P","[","]","\\"},
    {"CAP","A","S","D","F","G","H","J","K","L",";","'","ENT",""},
    {"SHF","Z","X","C","V","B","N","M",",",".","/","^","",""},
    {"CTR","ALT","SUP","SPACE","<","V",">","","","","","","",""}
};
static const char *KBD_LBL_SHF[5][14] = {
    {"~","!","@","#","$","%","^","&","*","(",")","_","+","BK"},
    {"TAB","Q","W","E","R","T","Y","U","I","O","P","{","}","|"},
    {"CAP","A","S","D","F","G","H","J","K","L",":","\"","ENT",""},
    {"SHF","Z","X","C","V","B","N","M","<",">","?","^","",""},
    {"CTR","ALT","SUP","SPACE","<","V",">","","","","","","",""}
};
static const uint32_t KBD_KC[5][14] = {
    {1,2,3,4,5,6,7,8,9,10,11,12,13,14},
    {15,16,17,18,19,20,21,22,23,24,25,26,27,43},
    {0,30,31,32,33,34,35,36,37,38,39,40,28,0},
    {0,44,45,46,47,48,49,50,51,52,53,103,0,0},
    {0,0,125,57,105,108,106,0,0,0,0,0,0,0}
};
static const char KBD_CHAR[5][14] = {
    {27,'1','2','3','4','5','6','7','8','9','0','-','=',127},
    {'\t','q','w','e','r','t','y','u','i','o','p','[',']','\\'},
    {0,'a','s','d','f','g','h','j','k','l',';','\'','\n',0},
    {0,'z','x','c','v','b','n','m',',','.','/',0,0,0},
    {0,0,0,' ',0,0,0,0,0,0,0,0,0,0}
};
static bool g_kbd_shift = false, g_kbd_caps = false, g_kbd_ctrl = false, g_kbd_alt = false;
static int g_kbd_fl_r = -1, g_kbd_fl_c = -1;
static uint64_t g_kbd_fl_ms = 0;
static uint32_t g_kbd_hold_kc = 0;
static uint64_t g_kbd_hold_ms = 0, g_kbd_rep_ms = 0;

static void send_key_to_focused(ShellState *st, char ch) {
    if (g_uinput_fd >= 0 || g_wlvk) { wl_vk_send_char(ch); return; }
    if (ch == 0) return;
    if (st->focused_app == APP_NOTES) {
        size_t len = strlen(st->note_buf);
        if (ch == 127) { if (len > 0) st->note_buf[len - 1] = '\0'; }
        else if (len + 2 < sizeof(st->note_buf)) { st->note_buf[len] = ch; st->note_buf[len + 1] = '\0'; }
        notes_save(st);
        return;
    }
    char out[2] = { ch, '\0' };
    term_send(st, out);
}

static void handle_kbd_tap(ShellState *st, float x, float y) {
    float kh = 600.0f;
    float ky = LOGICAL_H - kh - st->vp_shift;
    if (y < ky || y > ky + kh) return;
    for (int row = 0; row < 5; row++) {
        int cols = KBD_COLS[row];
        float gap = 14.0f;
        float kw = (LOGICAL_W - 48.0f - gap * (float)(cols - 1)) / (float)cols;
        float kh_key = 102.0f;
        float ry = ky + 16.0f + row * 114.0f;
        if (y >= ry - 4.0f && y <= ry + kh_key + 4.0f) {
            int c = (int)((x - 24.0f) / (kw + gap));
            if (c < 0 || c >= cols) return;
            g_kbd_fl_r = row; g_kbd_fl_c = c; g_kbd_fl_ms = now_ms(); g_hud_dirty = true;
            if (row == 2 && c == 0) { g_kbd_caps = !g_kbd_caps; return; }
            if (row == 3 && c == 0) { g_kbd_shift = !g_kbd_shift; return; }
            if (row == 4 && c == 0) { g_kbd_ctrl = !g_kbd_ctrl; return; }
            if (row == 4 && c == 1) { g_kbd_alt = !g_kbd_alt; return; }
            uint32_t kc = (row == 0 && c == 0 && g_kbd_shift) ? 41u : KBD_KC[row][c];
            bool is_ltr = (row == 1 && c >= 1 && c <= 10) || (row == 2 && c >= 1 && c <= 9) || (row == 3 && c >= 1 && c <= 7);
            bool eff_shf = is_ltr ? (g_kbd_shift ^ g_kbd_caps) : g_kbd_shift;
            uint32_t mod = (eff_shf ? 1u : 0u) | (g_kbd_ctrl ? 4u : 0u) | (g_kbd_alt ? 8u : 0u);
            if ((g_uinput_fd >= 0 || g_wlvk) && kc) wl_vk_combo(mod, kc);
            else if (KBD_CHAR[row][c]) send_key_to_focused(st, KBD_CHAR[row][c]);
            if (kc == 14 || kc == 111 || kc == 57 || kc == 103 || kc == 105 || kc == 106 || kc == 108) {
                g_kbd_hold_kc = kc; g_kbd_hold_ms = now_ms(); g_kbd_rep_ms = g_kbd_hold_ms;
            } else {
                g_kbd_hold_kc = 0;
            }
            g_kbd_shift = false; g_kbd_ctrl = false; g_kbd_alt = false;
            return;
        }
    }
}

static void handle_app_content_tap(ShellState *st, int app_id, Rect r, float x, float y) {
    st->focused_app = app_id;
    if (app_id == APP_CALC) {
        const char keys[16] = {
            '7','8','9','/', '4','5','6','*', '1','2','3','-', 'C','0','=','+'
        };
        float bx0 = r.x + 60.0f, by0 = r.y + 210.0f;
        float bw = (r.w - 120.0f - 36.0f) * 0.25f;
        float bh = (r.h - 250.0f - 36.0f) * 0.25f;
        for (int i = 0; i < 16; i++) {
            int rr = i / 4, cc = i % 4;
            Rect kr = {bx0 + cc * (bw + 12.0f), by0 + rr * (bh + 12.0f), bw, bh};
            if (pt_in_rect(x, y, kr)) { calc_press(st, keys[i]); return; }
        }
    } else if (app_id == APP_FILES) {
        for (int i = 0; i < st->file_count; i++) {
            Rect row = {r.x + 36.0f, r.y + 130.0f + i * 52.0f, r.w - 72.0f, 44.0f};
            if (row.y + row.h > r.y + r.h - 16.0f) break;
            if (pt_in_rect(x, y, row) && st->file_is_dir[i]) {
                if (strcmp(st->file_names[i], "..") == 0) {
                    char *sl = strrchr(st->cur_dir, '/');
                    if (sl && sl != st->cur_dir) *sl = '\0';
                    else snprintf(st->cur_dir, sizeof(st->cur_dir), "/");
                } else {
                    char nxt[600];
                    if (strcmp(st->cur_dir, "/") == 0) snprintf(nxt, sizeof(nxt), "/%s", st->file_names[i]);
                    else snprintf(nxt, sizeof(nxt), "%s/%s", st->cur_dir, st->file_names[i]);
                    snprintf(st->cur_dir, sizeof(st->cur_dir), "%.255s", nxt);
                }
                files_reload(st);
                return;
            }
        }
    } else if (app_id == APP_SETTINGS) {
        Rect b_wifi  = {r.x + 48.0f, r.y + 140.0f, 420.0f, 84.0f};
        Rect b_torch = {r.x + 48.0f, r.y + 244.0f, 420.0f, 84.0f};
        Rect b_pwroff= {r.x + 48.0f, r.y + 348.0f, 420.0f, 84.0f};
        Rect b_reb   = {r.x + 48.0f, r.y + 452.0f, 420.0f, 84.0f};
        if (pt_in_rect(x, y, b_wifi))   { st->wifi_on = !st->wifi_on; int rc = system(st->wifi_on ? "nmcli radio wifi on &" : "nmcli radio wifi off &"); (void)rc; return; }
        if (pt_in_rect(x, y, b_torch))  { toggle_torch_hw(st); return; }
        if (pt_in_rect(x, y, b_pwroff)) { int rc = system("systemctl poweroff &"); (void)rc; return; }
        if (pt_in_rect(x, y, b_reb))    { int rc = system("systemctl reboot &"); (void)rc; return; }
    }
}

static void handle_tap(ShellState *st, float x, float y) {
    if (st->switcher_open) {
        Rect minus_btn = {LOGICAL_W - 224.0f, 34.0f, 88.0f, 88.0f};
        if (pt_in_rect(x, y, minus_btn)) { delete_active_desktop(st); wl_goto_desktop(st->active_desk); return; }
        Rect plus_btn = {LOGICAL_W - 122.0f, 34.0f, 88.0f, 88.0f};
        if (pt_in_rect(x, y, plus_btn)) { add_new_desktop(st); return; }
        for (int d = 0; d < st->desk_count; d++) {
            float cx = LOGICAL_W * 0.5f + ((float)st->desks[d].gx - st->sw_cam_x) * 840.0f;
            float cy = LOGICAL_H * 0.5f + ((float)st->desks[d].gy - st->sw_cam_y) * 510.0f;
            Rect card = {cx - 340.0f, cy - 200.0f, 680.0f, 400.0f};
            if (pt_in_rect(x, y, card)) { st->active_desk = d; st->switcher_open = false; wl_goto_desktop(d); return; }
        }
        return;
    }
    if (st->kbd_open && y >= LOGICAL_H - 600.0f - st->vp_shift && y < LOGICAL_H - st->vp_shift) {
        handle_kbd_tap(st, x, y);
        return;
    }
    if (st->agent_open) {
        if (x >= 16.0f && x <= 148.0f && y >= 16.0f && y <= 148.0f) {
            snprintf(st->pending_real_cmd, sizeof(st->pending_real_cmd), "/usr/local/bin/m21-run-app agent");
        }
        st->agent_open = false;
        g_hud_dirty = true;
        return;
    }
    if (st->cpe_open && y >= 20.0f && y <= 104.0f && x >= LOGICAL_W - 360.0f) {
        if (g_uinput_fd >= 0 || g_wlvk) {
            if (x < LOGICAL_W - 242.0f) wl_vk_combo(4, 46);
            else if (x < LOGICAL_W - 128.0f) wl_vk_combo(4, 47);
            else wl_vk_combo(0, 28);
        } else if (x >= LOGICAL_W - 130.0f) {
            send_key_to_focused(st, '\n');
        }
        return;
    }
    if (st->appbar_open && x < APPBAR_W + 16.0f && !(y >= NOTCH_Y0 && y <= NOTCH_Y1)) {
        float vy = (y > NOTCH_Y1) ? (y - (NOTCH_Y1 - NOTCH_Y0)) : y;
        for (int i = 0; i < APP_COUNT; i++) {
            Rect r = get_appbar_icon_rect(i, st->appbar_scroll);
            if (pt_in_rect(x, vy, r)) {
                snprintf(st->pending_real_cmd, sizeof(st->pending_real_cmd), "/usr/local/bin/m21-run-app %s", (i == 7) ? "apps" : (i == 6) ? "settings" : (i == 5) ? "vlc" : (i == 4) ? "kate" : (i == 3) ? "monitor" : (i == 2) ? "browser" : (i == 1) ? "dolphin" : "konsole");
                st->appbar_open = false;
                g_hud_dirty = true;
                return;
            }
        }
    }
    if (st->taskbar_open && y > LOGICAL_H - TASKBAR_H) {
        int tapp = find_taskbar_app_at(st, x, y);
        if (tapp >= 0) {
            if (getenv("WAYLAND_DISPLAY")) {
                if (!wl_toggle_or_focus_app(tapp)) {
                    Rect org = {36.0f + tapp * 108.0f, LOGICAL_H - TASKBAR_H + 12.0f, 92.0f, 92.0f};
                    desk_launch_app(st, tapp, org);
                }
            } else {
                Rect org = {36.0f + tapp * 108.0f, LOGICAL_H - TASKBAR_H + 12.0f, 92.0f, 92.0f};
                desk_launch_app(st, tapp, org);
            }
            return;
        }
        Rect cc_bri   = {LOGICAL_W - 780.0f, LOGICAL_H - TASKBAR_H + 12.0f, 92.0f, 92.0f};
        Rect cc_vol   = {LOGICAL_W - 672.0f, LOGICAL_H - TASKBAR_H + 12.0f, 92.0f, 92.0f};
        Rect cc_disp  = {LOGICAL_W - 564.0f, LOGICAL_H - TASKBAR_H + 12.0f, 92.0f, 92.0f};
        Rect cc_wifi  = {LOGICAL_W - 456.0f, LOGICAL_H - TASKBAR_H + 12.0f, 92.0f, 92.0f};
        Rect cc_bt    = {LOGICAL_W - 348.0f, LOGICAL_H - TASKBAR_H + 12.0f, 92.0f, 92.0f};
        Rect cc_torch = {LOGICAL_W - 240.0f, LOGICAL_H - TASKBAR_H + 12.0f, 92.0f, 92.0f};
        Rect cc_pwr   = {LOGICAL_W - 132.0f, LOGICAL_H - TASKBAR_H + 12.0f, 92.0f, 92.0f};
        if (pt_in_rect(x, y, cc_bri))   { snprintf(st->pending_real_cmd, sizeof(st->pending_real_cmd), "/usr/local/bin/m21-run-app bri"); st->taskbar_open = false; g_hud_dirty = true; return; }
        if (pt_in_rect(x, y, cc_vol))   { snprintf(st->pending_real_cmd, sizeof(st->pending_real_cmd), "/usr/local/bin/m21-run-app audio"); st->taskbar_open = false; g_hud_dirty = true; return; }
        if (pt_in_rect(x, y, cc_disp))  { snprintf(st->pending_real_cmd, sizeof(st->pending_real_cmd), "/usr/local/bin/m21-run-app display"); st->taskbar_open = false; g_hud_dirty = true; return; }
        if (pt_in_rect(x, y, cc_wifi))  { snprintf(st->pending_real_cmd, sizeof(st->pending_real_cmd), "/usr/local/bin/m21-run-app wifi"); st->taskbar_open = false; g_hud_dirty = true; return; }
        if (pt_in_rect(x, y, cc_bt))    { snprintf(st->pending_real_cmd, sizeof(st->pending_real_cmd), "/usr/local/bin/m21-run-app bt"); st->taskbar_open = false; g_hud_dirty = true; return; }
        if (pt_in_rect(x, y, cc_torch)) { toggle_torch_hw(st); return; }
        if (pt_in_rect(x, y, cc_pwr))   { int r = system("systemctl poweroff &"); (void)r; return; }
    }
    if (getenv("WAYLAND_DISPLAY")) return;
    DesktopState *d = &st->desks[st->active_desk];
    int apps[4]; Rect rects[4];
    int n = compute_tile_rects(d, st->vp_shift, apps, rects);
    for (int i = 0; i < n; i++) {
        Rect close_btn = {rects[i].x + rects[i].w - 68.0f, rects[i].y + 14.0f, 54.0f, 54.0f};
        if (!st->apps[apps[i]].immersive_fs && pt_in_rect(x, y, close_btn)) {
            int rem = apps[i];
            desk_remove_app(d, rem);
            bool still = false;
            for (int k = 0; k < st->desk_count; k++) {
                for (int j = 0; j < st->desks[k].left_cnt; j++) if (st->desks[k].left_apps[j] == rem) still = true;
                for (int j = 0; j < st->desks[k].right_cnt; j++) if (st->desks[k].right_apps[j] == rem) still = true;
            }
            if (!still) st->apps[rem].running = false;
            return;
        }
        if (pt_in_rect(x, y, rects[i])) {
            handle_app_content_tap(st, apps[i], rects[i], x, y);
            return;
        }
    }
    if (n == 0) {
        for (int i = 0; i < APP_COUNT; i++) {
            Rect sr = get_desk_shortcut_rect(i);
            if (pt_in_rect(x, y, sr)) {
                desk_launch_app(st, i, sr);
                return;
            }
        }
    }
}

/* ==================== GLSL SHADERS + SCISSOR BOOST ==================== */
static float g_clip_y0 = 0.0f, g_clip_y1 = LOGICAL_H;
static void set_logical_scissor(float rx, float ry, float rw, float rh, float pad) {
    float cy0 = ry - pad, cy1 = ry + rh + pad;
    if (cy0 < g_clip_y0) cy0 = g_clip_y0;
    if (cy1 > g_clip_y1) cy1 = g_clip_y1;
    if (cy1 <= cy0) { glEnable(GL_SCISSOR_TEST); glScissor(0, 0, 0, 0); return; }
    int sx = (int)floorf(PHYS_W - cy1);
    int sy = (int)floorf(rx - pad);
    int ex = (int)ceilf(PHYS_W - cy0);
    int ey = (int)ceilf(rx + rw + pad);
    if (sx < 0) sx = 0;
    if (sy < 0) sy = 0;
    if (ex > (int)PHYS_W) ex = (int)PHYS_W;
    if (ey > (int)PHYS_H) ey = (int)PHYS_H;
    int sw = ex - sx, sh = ey - sy;
    if (sw < 0) sw = 0;
    if (sh < 0) sh = 0;
    glEnable(GL_SCISSOR_TEST);
    glScissor(sx, sy, sw, sh);
}

static const char *VS_QUAD =
"#version 300 es\n"
"layout(location=0) in vec2 aPos;\n"
"out vec2 vUV;\n"
"void main(){\n"
"  vUV = aPos * 0.5 + 0.5;\n"
"  gl_Position = vec4(aPos, 0.0, 1.0);\n"
"}\n";

static const char *FS_WALLPAPER =
"#version 300 es\n"
"precision highp float;\n"
"in vec2 vUV;\n"
"out vec4 oCol;\n"
"uniform sampler2D uBgTex;\n"
"void main(){\n"
"  vec2 luv = vec2(vUV.y, 1.0 - vUV.x);\n"
"  vec3 col = texture(uBgTex, luv).rgb;\n"
"  oCol = vec4(col.b, col.g, col.r, 1.0);\n"
"}\n";

static const char *FS_GLASS =
"#version 300 es\n"
"precision highp float;\n"
"in vec2 vUV;\n"
"out vec4 oCol;\n"
"uniform sampler2D uBgTex;\n"
"uniform vec2 uRes;\n"
"uniform vec4 uRect;\n"
"uniform float uRad;\n"
"uniform vec4 uTint;\n"
"uniform float uMode;\n"
"float sdRoundBox(vec2 p, vec2 b, float r){\n"
"  vec2 q = abs(p) - b + r;\n"
"  return min(max(q.x, q.y), 0.0) + length(max(q, 0.0)) - r;\n"
"}\n"
"void main(){\n"
"  vec2 luv = vec2(vUV.y, 1.0 - vUV.x);\n"
"  vec2 px = luv * uRes;\n"
"  vec2 ctr = uRect.xy + uRect.zw * 0.5;\n"
"  vec2 halfSz = uRect.zw * 0.5;\n"
"  float d = sdRoundBox(px - ctr, halfSz, uRad);\n"
"  float mask = 1.0 - smoothstep(-1.5, 1.5, d);\n"
"  if (mask <= 0.001) discard;\n"
"  if (uMode > 1.5) { oCol = vec4(uTint.bgr, uTint.a * mask); return; }\n"
"  vec2 local = (px - uRect.xy) / max(uRect.zw, vec2(1.0));\n"
"  float rim = smoothstep(-11.0, -0.5, d);\n"
"  float sharpRim = smoothstep(-2.4, -0.2, d);\n"
"  vec2 dir = normalize(px - ctr + vec2(0.0001));\n"
"  if (uMode < 0.5) {\n"
"    vec2 ruv = clamp(luv - dir * rim * 0.018, vec2(0.002), vec2(0.998));\n"
"    vec2 s = vec2(0.0038, 0.0075);\n"
"    vec3 blur = (texture(uBgTex, ruv + vec2(-s.x,-s.y)).rgb + texture(uBgTex, ruv + vec2(s.x,-s.y)).rgb +\n"
"                 texture(uBgTex, ruv + vec2(-s.x, s.y)).rgb + texture(uBgTex, ruv + vec2(s.x, s.y)).rgb +\n"
"                 texture(uBgTex, ruv).rgb * 2.0) / 6.0;\n"
"    float rCh = texture(uBgTex, clamp(ruv + dir * rim * 0.004, 0.002, 0.998)).r;\n"
"    float bCh = texture(uBgTex, clamp(ruv - dir * rim * 0.004, 0.002, 0.998)).b;\n"
"    vec3 refr = mix(blur, vec3(rCh, blur.g, bCh), rim * 0.55);\n"
"    float specTL = pow(clamp(1.0 - length(local - vec2(0.16, 0.14)), 0.0, 1.0), 3.0);\n"
"    vec3 col = refr * 1.05 + vec3(1.0) * (sharpRim * 0.42 + rim * 0.09 + specTL * 0.22);\n"
"    oCol = vec4(col.b, col.g, col.r, uTint.a * mask);\n"
"  } else {\n"
"    vec3 bg = texture(uBgTex, luv).rgb * 0.14 + vec3(0.05, 0.06, 0.09);\n"
"    vec3 col = bg + vec3(0.95) * sharpRim * 0.22;\n"
"    oCol = vec4(col.b, col.g, col.r, uTint.a * mask);\n"
"  }\n"
"}\n";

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
"  float core = 1.0 - smoothstep(-1.4, 1.4, d);\n"
"  if (core <= 0.003) discard;\n"
"  float sw = (uSweep > 0.0) ? exp(-abs(px.x - uSweep) * 0.0065) * 0.55 : 0.0;\n"
"  vec3 col = uCol.rgb + vec3(0.85, 0.94, 1.0) * sw;\n"
"  oCol = vec4(col.b, col.g, col.r, core * uCol.a);\n"
"}\n";

static GLuint compile_prog(const char *vs_src, const char *fs_src) {
    GLuint vs = glCreateShader(GL_VERTEX_SHADER); glShaderSource(vs, 1, &vs_src, NULL); glCompileShader(vs);
    GLuint fs = glCreateShader(GL_FRAGMENT_SHADER); glShaderSource(fs, 1, &fs_src, NULL); glCompileShader(fs);
    GLuint prg = glCreateProgram(); glAttachShader(prg, vs); glAttachShader(prg, fs); glLinkProgram(prg);
    glDeleteShader(vs); glDeleteShader(fs); return prg;
}

static void draw_box(GLuint prog, Rect r, float rad, float cr, float cg, float cb, float ca, float mode) {
    set_logical_scissor(r.x, r.y, r.w, r.h, 6.0f);
    glUseProgram(prog);
    glUniform1i(glGetUniformLocation(prog, "uBgTex"), 0);
    glUniform2f(glGetUniformLocation(prog, "uRes"), LOGICAL_W, LOGICAL_H);
    glUniform4f(glGetUniformLocation(prog, "uRect"), r.x, r.y, r.w, r.h);
    glUniform1f(glGetUniformLocation(prog, "uRad"), rad);
    glUniform4f(glGetUniformLocation(prog, "uTint"), cr, cg, cb, ca);
    glUniform1f(glGetUniformLocation(prog, "uMode"), mode);
    glDrawArrays(GL_TRIANGLE_STRIP, 0, 4);
    glDisable(GL_SCISSOR_TEST);
}

static void draw_seg(GLuint prog, float x0, float y0, float x1, float y1, float rad, float r, float g, float b, float a, float sweep) {
    float minx = x0 < x1 ? x0 : x1, maxx = x0 > x1 ? x0 : x1;
    float miny = y0 < y1 ? y0 : y1, maxy = y0 > y1 ? y0 : y1;
    set_logical_scissor(minx, miny, maxx - minx, maxy - miny, rad + 4.0f);
    glUseProgram(prog);
    glUniform2f(glGetUniformLocation(prog, "uRes"), LOGICAL_W, LOGICAL_H);
    glUniform4f(glGetUniformLocation(prog, "uSeg"), x0, y0, x1, y1);
    glUniform1f(glGetUniformLocation(prog, "uRad"), rad);
    glUniform4f(glGetUniformLocation(prog, "uCol"), r, g, b, a);
    glUniform1f(glGetUniformLocation(prog, "uSweep"), sweep);
    glDrawArrays(GL_TRIANGLE_STRIP, 0, 4);
    glDisable(GL_SCISSOR_TEST);
}

static void draw_arc(GLuint prog, float cx, float cy, float radius, float a0, float a1, int segs, float thick, float r, float g, float b, float a) {
    for (int i = 0; i < segs; i++) {
        float t0 = lerpf(a0, a1, (float)i / (float)segs);
        float t1 = lerpf(a0, a1, (float)(i + 1) / (float)segs);
        draw_seg(prog, cx + cosf(t0) * radius, cy + sinf(t0) * radius,
                       cx + cosf(t1) * radius, cy + sinf(t1) * radius, thick, r, g, b, a, -1.0f);
    }
}

/* ==================== REAL GRAPHICAL VECTOR ICONS ==================== */
static void draw_app_icon(GLuint prog_seg, GLuint prog_glass, int icon_id, Rect r, float alpha) {
    float x = r.x + r.w * 0.20f, y = r.y + r.h * 0.20f, w = r.w * 0.60f, h = r.h * 0.60f;
    float cx = r.x + r.w * 0.5f, cy = r.y + r.h * 0.5f;
    #define IS(x0,y0,x1,y1,th,rr,gg,bb) draw_seg(prog_seg, x+(x0)*w, y+(y0)*h, x+(x1)*w, y+(y1)*h, th, rr, gg, bb, alpha, -1.0f)
    switch (icon_id) {
        case APP_TERM: /* Terminal >_ box */
            draw_box(prog_glass, (Rect){x, y+h*0.08f, w, h*0.84f}, 10.0f, 0.08f, 0.14f, 0.12f, 0.90f * alpha, 2.0f);
            IS(0.18f,0.32f, 0.44f,0.50f, 3.2f, 0.20f,0.95f,0.48f);
            IS(0.44f,0.50f, 0.18f,0.68f, 3.2f, 0.20f,0.95f,0.48f);
            IS(0.52f,0.68f, 0.80f,0.68f, 3.2f, 0.20f,0.95f,0.48f);
            break;
        case APP_FILES: /* Classic Gold Folder */
            draw_box(prog_glass, (Rect){x, y+h*0.14f, w*0.44f, h*0.22f}, 6.0f, 0.96f, 0.72f, 0.16f, 0.95f * alpha, 2.0f);
            draw_box(prog_glass, (Rect){x, y+h*0.26f, w, h*0.62f}, 10.0f, 1.00f, 0.80f, 0.24f, 0.96f * alpha, 2.0f);
            break;
        case APP_BROWSER: /* 4-color Chrome Wheel */
            draw_arc(prog_seg, cx, cy, w*0.40f, -2.5f, -0.4f, 6, 6.5f, 0.94f, 0.26f, 0.22f, alpha);
            draw_arc(prog_seg, cx, cy, w*0.40f, -0.4f,  1.7f, 6, 6.5f, 0.98f, 0.78f, 0.14f, alpha);
            draw_arc(prog_seg, cx, cy, w*0.40f,  1.7f,  3.8f, 6, 6.5f, 0.20f, 0.76f, 0.36f, alpha);
            draw_box(prog_glass, (Rect){cx-w*0.18f, cy-h*0.18f, w*0.36f, h*0.36f}, w*0.18f, 0.22f, 0.56f, 0.98f, alpha, 2.0f);
            break;
        case APP_SYSMON: /* Pulse ECG Monitor */
            IS(0.05f,0.56f, 0.28f,0.56f, 3.2f, 0.18f,0.92f,0.98f);
            IS(0.28f,0.56f, 0.40f,0.18f, 3.2f, 0.18f,0.92f,0.98f);
            IS(0.40f,0.18f, 0.56f,0.84f, 3.2f, 0.22f,0.96f,0.62f);
            IS(0.56f,0.84f, 0.68f,0.40f, 3.2f, 0.22f,0.96f,0.62f);
            IS(0.68f,0.40f, 0.76f,0.56f, 3.2f, 0.18f,0.92f,0.98f);
            IS(0.76f,0.56f, 0.95f,0.56f, 3.2f, 0.18f,0.92f,0.98f);
            break;
        case APP_CALC: /* Kate Code Editor </> */
            draw_box(prog_glass, (Rect){x+w*0.04f, y+h*0.08f, w*0.92f, h*0.84f}, 10.0f, 0.10f, 0.16f, 0.28f, 0.94f * alpha, 2.0f);
            IS(0.32f,0.32f, 0.14f,0.50f, 3.0f, 0.26f,0.84f,1.00f);
            IS(0.14f,0.50f, 0.32f,0.68f, 3.0f, 0.26f,0.84f,1.00f);
            IS(0.56f,0.28f, 0.44f,0.72f, 3.0f, 0.98f,0.76f,0.24f);
            IS(0.68f,0.32f, 0.86f,0.50f, 3.0f, 0.26f,0.84f,1.00f);
            IS(0.86f,0.50f, 0.68f,0.68f, 3.0f, 0.26f,0.84f,1.00f);
            break;
        case APP_NOTES: /* VLC Traffic Cone */
            draw_box(prog_glass, (Rect){x+w*0.08f, y+h*0.76f, w*0.84f, h*0.16f}, 5.0f, 0.98f, 0.46f, 0.08f, 0.96f * alpha, 2.0f);
            IS(0.50f,0.12f, 0.20f,0.76f, 4.2f, 0.98f,0.46f,0.08f);
            IS(0.50f,0.12f, 0.80f,0.76f, 4.2f, 0.98f,0.46f,0.08f);
            IS(0.39f,0.34f, 0.61f,0.34f, 5.0f, 0.98f,0.98f,1.00f);
            IS(0.30f,0.56f, 0.70f,0.56f, 5.0f, 0.98f,0.98f,1.00f);
            break;
        case APP_SETTINGS: /* Gear Cogwheel */
            draw_arc(prog_seg, cx, cy, w*0.26f, 0.0f, 6.283f, 10, 4.2f, 0.78f, 0.86f, 0.98f, alpha);
            for (int t = 0; t < 8; t++) {
                float a = (float)t * 0.7854f;
                draw_seg(prog_seg, cx+cosf(a)*w*0.30f, cy+sinf(a)*h*0.30f,
                                   cx+cosf(a)*w*0.44f, cy+sinf(a)*h*0.44f, 3.8f, 0.78f,0.86f,0.98f, alpha, -1.0f);
            }
            break;
        case APP_CLOCK: /* 3x3 All Apps Grid */
            for (int gy = 0; gy < 3; gy++) {
                for (int gx = 0; gx < 3; gx++) {
                    float dx = x + w * (0.14f + gx * 0.28f);
                    float dy = y + h * (0.14f + gy * 0.28f);
                    draw_box(prog_glass, (Rect){dx, dy, w*0.18f, h*0.18f}, w*0.06f, 0.88f, 0.94f, 1.00f, 0.96f * alpha, 2.0f);
                }
            }
            break;
    }
    #undef IS
}

static void draw_ctrl_icon(GLuint prog_seg, GLuint prog_glass, int kind, Rect r, float cr, float cg, float cb, float alpha) {
    float x = r.x + r.w * 0.22f, y = r.y + r.h * 0.22f, w = r.w * 0.56f, h = r.h * 0.56f;
    float cx = r.x + r.w * 0.5f, cy = r.y + r.h * 0.5f;
    #define CS(x0,y0,x1,y1,th) draw_seg(prog_seg, x+(x0)*w, y+(y0)*h, x+(x1)*w, y+(y1)*h, th, cr, cg, cb, alpha, -1.0f)
    if (kind == 0) { /* Wi-Fi Arcs */
        draw_arc(prog_seg, cx, y+h*0.80f, w*0.48f, -2.35f, -0.78f, 6, 3.2f, cr, cg, cb, alpha);
        draw_arc(prog_seg, cx, y+h*0.80f, w*0.30f, -2.35f, -0.78f, 5, 3.2f, cr, cg, cb, alpha);
        draw_box(prog_glass, (Rect){cx-4.5f, y+h*0.74f, 9.0f, 9.0f}, 4.5f, cr, cg, cb, alpha, 2.0f);
    } else if (kind == 1) { /* Bluetooth Rune */
        CS(0.50f,0.08f, 0.50f,0.92f, 3.0f);
        CS(0.50f,0.08f, 0.78f,0.32f, 3.0f); CS(0.78f,0.32f, 0.24f,0.72f, 3.0f);
        CS(0.50f,0.92f, 0.78f,0.68f, 3.0f); CS(0.78f,0.68f, 0.24f,0.28f, 3.0f);
    } else if (kind == 2) { /* Torch Bulb + Rays */
        draw_arc(prog_seg, cx, y+h*0.42f, w*0.24f, 0.0f, 6.283f, 8, 3.0f, cr, cg, cb, alpha);
        CS(0.36f,0.72f, 0.64f,0.72f, 3.0f); CS(0.42f,0.86f, 0.58f,0.86f, 3.0f);
        CS(0.50f,0.04f, 0.50f,0.12f, 2.6f); CS(0.14f,0.22f, 0.22f,0.28f, 2.6f); CS(0.86f,0.22f, 0.78f,0.28f, 2.6f);
    } else if (kind == 3) { /* Power Icon */
        draw_arc(prog_seg, cx, cy+2.0f, w*0.38f, -1.05f, 4.18f, 10, 3.4f, cr, cg, cb, alpha);
        CS(0.50f,0.06f, 0.50f,0.52f, 3.4f);
    } else if (kind == 4) { /* Copy Icon (2 sheets) */
        CS(0.14f,0.26f, 0.64f,0.26f, 2.6f); CS(0.64f,0.26f, 0.64f,0.88f, 2.6f);
        CS(0.64f,0.88f, 0.14f,0.88f, 2.6f); CS(0.14f,0.88f, 0.14f,0.26f, 2.6f);
        CS(0.34f,0.10f, 0.84f,0.10f, 2.6f); CS(0.84f,0.10f, 0.84f,0.72f, 2.6f);
    } else if (kind == 5) { /* Paste Clipboard */
        CS(0.32f,0.12f, 0.68f,0.12f, 3.2f);
        CS(0.18f,0.22f, 0.82f,0.22f, 2.6f); CS(0.82f,0.22f, 0.82f,0.90f, 2.6f);
        CS(0.82f,0.90f, 0.18f,0.90f, 2.6f); CS(0.18f,0.90f, 0.18f,0.22f, 2.6f);
        CS(0.32f,0.48f, 0.68f,0.48f, 2.2f); CS(0.32f,0.68f, 0.68f,0.68f, 2.2f);
    } else if (kind == 6) { /* Enter Return Arrow */
        CS(0.80f,0.22f, 0.80f,0.62f, 3.2f);
        CS(0.80f,0.62f, 0.22f,0.62f, 3.2f);
        CS(0.22f,0.62f, 0.42f,0.42f, 3.2f);
        CS(0.22f,0.62f, 0.42f,0.82f, 3.2f);
    }
    #undef CS
}

/* ==================== VECTOR TEXT (A-Z, 0-9, SYMBOLS) ==================== */
static void draw_vec_glyph(GLuint prog, char ch, float x, float y, float w, float h, float rad, float r, float g, float b, float a, float sw) {
    #define S(x0,y0,x1,y1) draw_seg(prog, x+(x0)*w, y+(y0)*h, x+(x1)*w, y+(y1)*h, rad, r, g, b, a, sw)
    if (ch >= 'a' && ch <= 'z') ch = (char)(ch - 32);
    switch (ch) {
        case 'A': S(0,1,0.5f,0); S(0.5f,0,1,1); S(0.22f,0.64f,0.78f,0.64f); break;
        case 'B': S(0,0,0,1); S(0,0,0.74f,0); S(0.74f,0,0.92f,0.24f); S(0.92f,0.24f,0.74f,0.48f); S(0.74f,0.48f,0,0.48f); S(0.74f,0.48f,0.96f,0.74f); S(0.96f,0.74f,0.74f,1); S(0.74f,1,0,1); break;
        case 'C': S(0.95f,0.18f,0.6f,0); S(0.6f,0,0.2f,0); S(0.2f,0,0,0.26f); S(0,0.26f,0,0.74f); S(0,0.74f,0.2f,1); S(0.2f,1,0.6f,1); S(0.6f,1,0.95f,0.82f); break;
        case 'D': S(0,0,0,1); S(0,0,0.64f,0); S(0.64f,0,1,0.28f); S(1,0.28f,1,0.72f); S(1,0.72f,0.64f,1); S(0.64f,1,0,1); break;
        case 'E': S(0,0,0,1); S(0,0,0.95f,0); S(0,0.48f,0.76f,0.48f); S(0,1,0.95f,1); break;
        case 'F': S(0,0,0,1); S(0,0,0.95f,0); S(0,0.48f,0.72f,0.48f); break;
        case 'G': S(0.95f,0.18f,0.55f,0); S(0.55f,0,0,0.25f); S(0,0.25f,0,0.75f); S(0,0.75f,0.55f,1); S(0.55f,1,0.95f,0.75f); S(0.95f,0.75f,0.95f,0.5f); S(0.95f,0.5f,0.5f,0.5f); break;
        case 'H': S(0,0,0,1); S(1,0,1,1); S(0,0.48f,1,0.48f); break;
        case 'I': S(0.18f,0,0.82f,0); S(0.5f,0,0.5f,1); S(0.18f,1,0.82f,1); break;
        case 'J': S(0.2f,0,0.95f,0); S(0.7f,0,0.7f,0.8f); S(0.7f,0.8f,0.4f,1); S(0.4f,1,0.05f,0.8f); break;
        case 'K': S(0,0,0,1); S(0.95f,0,0,0.52f); S(0.2f,0.42f,0.95f,1); break;
        case 'L': S(0,0,0,1); S(0,1,0.92f,1); break;
        case 'M': S(0,1,0,0); S(0,0,0.5f,0.55f); S(0.5f,0.55f,1,0); S(1,0,1,1); break;
        case 'N': S(0,1,0,0); S(0,0,1,1); S(1,1,1,0); break;
        case 'O': case '0': S(0.22f,0,0.78f,0); S(0.78f,0,1,0.28f); S(1,0.28f,1,0.72f); S(1,0.72f,0.78f,1); S(0.78f,1,0.22f,1); S(0.22f,1,0,0.72f); S(0,0.72f,0,0.28f); S(0,0.28f,0.22f,0); break;
        case 'P': S(0,1,0,0); S(0,0,0.78f,0); S(0.78f,0,0.95f,0.24f); S(0.95f,0.24f,0.78f,0.5f); S(0.78f,0.5f,0,0.5f); break;
        case 'Q': S(0.22f,0,0.78f,0); S(0.78f,0,1,0.28f); S(1,0.28f,1,0.72f); S(1,0.72f,0.78f,1); S(0.78f,1,0.22f,1); S(0.22f,1,0,0.72f); S(0,0.72f,0,0.28f); S(0,0.28f,0.22f,0); S(0.58f,0.68f,1,1); break;
        case 'R': S(0,1,0,0); S(0,0,0.78f,0); S(0.78f,0,0.95f,0.24f); S(0.95f,0.24f,0.78f,0.48f); S(0.78f,0.48f,0,0.48f); S(0.42f,0.48f,1,1); break;
        case 'S': S(0.95f,0.15f,0.2f,0); S(0.2f,0,0.05f,0.28f); S(0.05f,0.28f,0.95f,0.68f); S(0.95f,0.68f,0.75f,1); S(0.75f,1,0.05f,0.86f); break;
        case 'T': S(0,0,1,0); S(0.5f,0,0.5f,1); break;
        case 'U': S(0,0,0,0.74f); S(0,0.74f,0.24f,1); S(0.24f,1,0.76f,1); S(0.76f,1,1,0.74f); S(1,0.74f,1,0); break;
        case 'V': S(0,0,0.5f,1); S(0.5f,1,1,0); break;
        case 'W': S(0,0,0.25f,1); S(0.25f,1,0.5f,0.4f); S(0.5f,0.4f,0.75f,1); S(0.75f,1,1,0); break;
        case 'X': S(0,0,1,1); S(1,0,0,1); break;
        case 'Y': S(0,0,0.5f,0.52f); S(1,0,0.5f,0.52f); S(0.5f,0.52f,0.5f,1); break;
        case 'Z': S(0,0,1,0); S(1,0,0,1); S(0,1,1,1); break;
        case '1': S(0.25f,0.22f,0.55f,0); S(0.55f,0,0.55f,1); S(0.2f,1,0.9f,1); break;
        case '2': S(0.05f,0.22f,0.5f,0); S(0.5f,0,0.95f,0.22f); S(0.95f,0.22f,0.05f,1); S(0.05f,1,0.95f,1); break;
        case '3': S(0.05f,0.12f,0.85f,0); S(0.85f,0,0.95f,0.3f); S(0.95f,0.3f,0.35f,0.48f); S(0.35f,0.48f,0.95f,0.72f); S(0.95f,0.72f,0.75f,1); S(0.75f,1,0.05f,0.88f); break;
        case '4': S(0.75f,1,0.75f,0); S(0.75f,0,0.05f,0.65f); S(0.05f,0.65f,0.95f,0.65f); break;
        case '5': S(0.95f,0,0.1f,0); S(0.1f,0,0.1f,0.45f); S(0.1f,0.45f,0.85f,0.48f); S(0.85f,0.48f,0.95f,0.75f); S(0.95f,0.75f,0.65f,1); S(0.65f,1,0.05f,0.88f); break;
        case '6': S(0.85f,0.05f,0.2f,0); S(0.2f,0,0.05f,0.45f); S(0.05f,0.45f,0.05f,0.8f); S(0.05f,0.8f,0.5f,1); S(0.5f,1,0.95f,0.75f); S(0.95f,0.75f,0.85f,0.48f); S(0.85f,0.48f,0.05f,0.48f); break;
        case '7': S(0.05f,0,0.95f,0); S(0.95f,0,0.35f,1); break;
        case '8': S(0.2f,0,0.8f,0); S(0.8f,0,0.95f,0.24f); S(0.95f,0.24f,0.05f,0.74f); S(0.05f,0.74f,0.2f,1); S(0.2f,1,0.8f,1); S(0.8f,1,0.95f,0.74f); S(0.95f,0.74f,0.05f,0.24f); S(0.05f,0.24f,0.2f,0); break;
        case '9': S(0.95f,0.5f,0.15f,0.5f); S(0.15f,0.5f,0.05f,0.25f); S(0.05f,0.25f,0.35f,0); S(0.35f,0,0.85f,0); S(0.85f,0,0.95f,0.3f); S(0.95f,0.3f,0.95f,0.8f); S(0.95f,0.8f,0.3f,1); break;
        case '+': S(0.5f,0.12f,0.5f,0.88f); S(0.12f,0.5f,0.88f,0.5f); break;
        case '-': S(0.12f,0.5f,0.88f,0.5f); break;
        case '*': S(0.15f,0.2f,0.85f,0.8f); S(0.85f,0.2f,0.15f,0.8f); S(0.5f,0.1f,0.5f,0.9f); break;
        case '/': S(0.85f,0,0.15f,1); break;
        case '=': S(0.12f,0.35f,0.88f,0.35f); S(0.12f,0.65f,0.88f,0.65f); break;
        case '.': S(0.45f,0.90f,0.55f,0.90f); break;
        case ',': S(0.55f,0.82f,0.35f,1.0f); break;
        case ':': S(0.48f,0.28f,0.52f,0.28f); S(0.48f,0.74f,0.52f,0.74f); break;
        case ';': S(0.48f,0.28f,0.52f,0.28f); S(0.52f,0.72f,0.35f,0.95f); break;
        case '<': S(0.85f,0.15f,0.15f,0.5f); S(0.15f,0.5f,0.85f,0.85f); break;
        case '>': S(0.15f,0.15f,0.85f,0.5f); S(0.85f,0.5f,0.15f,0.85f); break;
        case '^': S(0.15f,0.65f,0.5f,0.2f); S(0.5f,0.2f,0.85f,0.65f); break;
        case '[': S(0.7f,0,0.25f,0); S(0.25f,0,0.25f,1); S(0.25f,1,0.7f,1); break;
        case ']': S(0.3f,0,0.75f,0); S(0.75f,0,0.75f,1); S(0.75f,1,0.3f,1); break;
        case '$': S(0.85f,0.15f,0.15f,0.15f); S(0.15f,0.15f,0.15f,0.48f); S(0.15f,0.48f,0.85f,0.52f); S(0.85f,0.52f,0.85f,0.85f); S(0.85f,0.85f,0.15f,0.85f); S(0.5f,0,0.5f,1); break;
        case '%': S(0.85f,0.1f,0.15f,0.9f); S(0.2f,0.2f,0.3f,0.2f); S(0.7f,0.8f,0.8f,0.8f); break;
        case '_': S(0.1f,0.95f,0.9f,0.95f); break;
        case '\'': case '`': S(0.5f,0.05f,0.4f,0.3f); break;
        case '"': S(0.32f,0.05f,0.32f,0.32f); S(0.68f,0.05f,0.68f,0.32f); break;
        case '!': S(0.5f,0.05f,0.5f,0.68f); S(0.5f,0.88f,0.5f,0.95f); break;
        case '@': S(0.76f,0.68f,0.36f,0.68f); S(0.36f,0.68f,0.28f,0.42f); S(0.28f,0.42f,0.62f,0.32f); S(0.62f,0.32f,0.74f,0.68f); S(0.74f,0.68f,0.95f,0.60f); S(0.95f,0.60f,0.95f,0.22f); S(0.95f,0.22f,0.68f,0.02f); S(0.68f,0.02f,0.26f,0.02f); S(0.26f,0.02f,0.05f,0.28f); S(0.05f,0.28f,0.05f,0.74f); S(0.05f,0.74f,0.30f,0.98f); S(0.30f,0.98f,0.82f,0.98f); break;
        case '#': S(0.32f,0.05f,0.24f,0.95f); S(0.76f,0.05f,0.68f,0.95f); S(0.08f,0.34f,0.92f,0.34f); S(0.08f,0.66f,0.92f,0.66f); break;
        case '&': S(0.88f,0.95f,0.18f,0.24f); S(0.18f,0.24f,0.46f,0.04f); S(0.46f,0.04f,0.70f,0.22f); S(0.70f,0.22f,0.12f,0.70f); S(0.12f,0.70f,0.38f,0.96f); S(0.38f,0.96f,0.88f,0.52f); break;
        case '(': S(0.72f,0.04f,0.34f,0.32f); S(0.34f,0.32f,0.34f,0.68f); S(0.34f,0.68f,0.72f,0.96f); break;
        case ')': S(0.28f,0.04f,0.66f,0.32f); S(0.66f,0.32f,0.66f,0.68f); S(0.66f,0.68f,0.28f,0.96f); break;
        case '?': S(0.16f,0.24f,0.44f,0.04f); S(0.44f,0.04f,0.84f,0.18f); S(0.84f,0.18f,0.50f,0.54f); S(0.50f,0.54f,0.50f,0.70f); S(0.50f,0.88f,0.50f,0.96f); break;
        case '~': S(0.08f,0.56f,0.34f,0.38f); S(0.34f,0.38f,0.66f,0.62f); S(0.66f,0.62f,0.92f,0.44f); break;
        case '{': S(0.74f,0.04f,0.44f,0.16f); S(0.44f,0.16f,0.44f,0.42f); S(0.44f,0.42f,0.20f,0.50f); S(0.20f,0.50f,0.44f,0.58f); S(0.44f,0.58f,0.44f,0.84f); S(0.44f,0.84f,0.74f,0.96f); break;
        case '}': S(0.26f,0.04f,0.56f,0.16f); S(0.56f,0.16f,0.56f,0.42f); S(0.56f,0.42f,0.80f,0.50f); S(0.80f,0.50f,0.56f,0.58f); S(0.56f,0.58f,0.56f,0.84f); S(0.56f,0.84f,0.26f,0.96f); break;
        case '|': S(0.50f,0.04f,0.50f,0.96f); break;
        case '\\': S(0.15f,0.05f,0.85f,0.95f); break;
        default: break;
    }
    #undef S
}

static void draw_vec_str_left(GLuint prog, const char *txt, float x, float y, float gw, float gh, float gap, float rad, float r, float g, float b, float a) {
    for (size_t i = 0; txt[i] != '\0'; i++) {
        if (txt[i] != ' ') draw_vec_glyph(prog, txt[i], x, y, gw, gh, rad, r, g, b, a, -1.0f);
        x += gw + gap;
    }
}

static void draw_vec_str_center(GLuint prog, const char *txt, float cx, float y, float gw, float gh, float gap, float rad, float r, float g, float b, float a, float sw) {
    size_t n = strlen(txt);
    float total_w = (float)n * gw + (float)(n > 0 ? n - 1 : 0) * gap;
    float x = cx - total_w * 0.5f;
    for (size_t i = 0; i < n; i++) {
        if (txt[i] != ' ') draw_vec_glyph(prog, txt[i], x, y, gw, gh, rad, r, g, b, a, sw);
        x += gw + gap;
    }
}

/* ==================== RENDER REAL APP CONTENTS ==================== */
static void render_app_window(ShellState *st, GLuint prog_glass, GLuint prog_seg, int app_id, Rect r, float alpha) {
    bool imm = st->apps[app_id].immersive_fs;
    if (imm) r = (Rect){0.0f, 0.0f, LOGICAL_W, LOGICAL_H - st->vp_shift};
    draw_box(prog_glass, r, imm ? 0.0f : 38.0f, 1.0f, 1.0f, 1.0f, 0.94f * alpha, 1.0f);
    if (!imm) {
        draw_vec_str_left(prog_seg, st->apps[app_id].name, r.x + 36.0f, r.y + 26.0f, 16.0f, 24.0f, 6.0f, 2.2f, 0.92f, 0.96f, 1.0f, alpha);
        draw_box(prog_glass, (Rect){r.x + r.w - 178.0f, r.y + 18.0f, 44.0f, 44.0f}, 22.0f, 1.0f, 1.0f, 1.0f, 0.95f * alpha, 0.0f);
        draw_box(prog_glass, (Rect){r.x + r.w - 122.0f, r.y + 18.0f, 44.0f, 44.0f}, 22.0f, 1.0f, 1.0f, 1.0f, 0.95f * alpha, 0.0f);
        draw_box(prog_glass, (Rect){r.x + r.w - 66.0f,  r.y + 18.0f, 44.0f, 44.0f}, 22.0f, 1.0f, 1.0f, 1.0f, 0.95f * alpha, 0.0f);
        draw_seg(prog_seg, r.x + r.w - 166.0f, r.y + 40.0f, r.x + r.w - 146.0f, r.y + 40.0f, 3.0f, 0.95f, 0.78f, 0.22f, alpha, -1.0f);
        draw_seg(prog_seg, r.x + r.w - 108.0f, r.y + 32.0f, r.x + r.w - 92.0f,  r.y + 48.0f, 3.0f, 0.24f, 0.88f, 0.44f, alpha, -1.0f);
        draw_seg(prog_seg, r.x + r.w - 54.0f,  r.y + 30.0f, r.x + r.w - 34.0f,  r.y + 50.0f, 3.0f, 0.96f, 0.28f, 0.30f, alpha, -1.0f);
        draw_seg(prog_seg, r.x + r.w - 34.0f,  r.y + 30.0f, r.x + r.w - 54.0f,  r.y + 50.0f, 3.0f, 0.96f, 0.28f, 0.30f, alpha, -1.0f);
    }

    if (alpha < 0.75f) return;

    if (app_id == APP_TERM) {
        for (int row = 0; row < TERM_LINES; row++) {
            if (st->term_buf[row][0] == '\0') continue;
            float ty = r.y + 92.0f + row * 44.0f;
            if (ty + 28.0f > r.y + r.h - 16.0f) break;
            draw_vec_str_left(prog_seg, st->term_buf[row], r.x + 36.0f, ty, 14.0f, 22.0f, 5.0f, 1.9f, 0.82f, 0.98f, 0.88f, alpha);
        }
    } else if (app_id == APP_FILES) {
        draw_vec_str_left(prog_seg, st->cur_dir, r.x + 36.0f, r.y + 84.0f, 14.0f, 20.0f, 5.0f, 1.8f, 1.0f, 0.82f, 0.32f, alpha);
        for (int i = 0; i < st->file_count; i++) {
            float ry = r.y + 130.0f + i * 52.0f;
            if (ry + 44.0f > r.y + r.h - 16.0f) break;
            draw_box(prog_glass, (Rect){r.x + 36.0f, ry, r.w - 72.0f, 44.0f}, 12.0f, 1.0f, 1.0f, 1.0f, 0.35f * alpha, 0.0f);
            float cr = st->file_is_dir[i] ? 1.0f : 0.86f;
            float cg = st->file_is_dir[i] ? 0.82f : 0.94f;
            float cb = st->file_is_dir[i] ? 0.30f : 1.0f;
            draw_vec_str_left(prog_seg, st->file_names[i], r.x + 56.0f, ry + 11.0f, 14.0f, 20.0f, 5.0f, 1.8f, cr, cg, cb, alpha);
        }
    } else if (app_id == APP_SYSMON) {
        char ln[4][64];
        snprintf(ln[0], 64, "CPU LOAD: %d%%", st->sys_cpu_pct);
        snprintf(ln[1], 64, "RAM USED: %d / %d MB", st->sys_mem_used, st->sys_mem_tot);
        snprintf(ln[2], 64, "SOC TEMP: %d C", st->sys_temp_c);
        snprintf(ln[3], 64, "BATTERY : %d%%", st->sys_batt_pct);
        for (int i = 0; i < 4; i++) {
            draw_vec_str_left(prog_seg, ln[i], r.x + 48.0f, r.y + 120.0f + i * 76.0f, 20.0f, 30.0f, 7.0f, 2.6f, 0.28f, 0.92f, 1.0f, alpha);
        }
    } else if (app_id == APP_CALC) {
        draw_box(prog_glass, (Rect){r.x + 60.0f, r.y + 100.0f, r.w - 120.0f, 88.0f}, 20.0f, 0.08f, 0.10f, 0.14f, 0.88f * alpha, 2.0f);
        draw_vec_str_left(prog_seg, st->calc_disp, r.x + 92.0f, r.y + 124.0f, 24.0f, 38.0f, 8.0f, 3.0f, 0.98f, 0.98f, 1.0f, alpha);
        const char keys[16] = { '7','8','9','/', '4','5','6','*', '1','2','3','-', 'C','0','=','+' };
        float bx0 = r.x + 60.0f, by0 = r.y + 210.0f;
        float bw = (r.w - 120.0f - 36.0f) * 0.25f;
        float bh = (r.h - 250.0f - 36.0f) * 0.25f;
        for (int i = 0; i < 16; i++) {
            int rr = i / 4, cc = i % 4;
            Rect kr = {bx0 + cc * (bw + 12.0f), by0 + rr * (bh + 12.0f), bw, bh};
            draw_box(prog_glass, kr, 18.0f, 1.0f, 1.0f, 1.0f, 0.85f * alpha, 0.0f);
            bool isop = (cc == 3 || keys[i] == '=' || keys[i] == 'C');
            draw_vec_glyph(prog_seg, keys[i], kr.x + kr.w*0.5f - 12.0f, kr.y + kr.h*0.5f - 18.0f, 24.0f, 36.0f, 3.0f,
                           isop ? 1.0f : 0.96f, isop ? 0.62f : 0.98f, isop ? 0.18f : 1.0f, alpha, -1.0f);
        }
    } else if (app_id == APP_NOTES) {
        draw_vec_str_left(prog_seg, st->note_buf, r.x + 44.0f, r.y + 110.0f, 16.0f, 26.0f, 6.0f, 2.2f, 0.98f, 0.94f, 0.72f, alpha);
    } else if (app_id == APP_SETTINGS) {
        const char *lbl[4] = {
            st->wifi_on ? "WIFI: ON" : "WIFI: OFF",
            st->torch_on ? "TORCH: ON" : "TORCH: OFF",
            "POWER OFF NOW",
            "REBOOT SYSTEM"
        };
        for (int i = 0; i < 4; i++) {
            Rect br = {r.x + 48.0f, r.y + 140.0f + i * 104.0f, 420.0f, 84.0f};
            draw_box(prog_glass, br, 22.0f, 1.0f, 1.0f, 1.0f, 0.90f * alpha, 0.0f);
            draw_vec_str_left(prog_seg, lbl[i], br.x + 32.0f, br.y + 28.0f, 16.0f, 26.0f, 6.0f, 2.2f, 0.96f, 0.98f, 1.0f, alpha);
        }
    } else if (app_id == APP_CLOCK) {
        time_t now = time(NULL);
        struct tm *lt = localtime(&now);
        char tstr[32], dstr[32];
        snprintf(tstr, sizeof(tstr), "%02d:%02d:%02d", lt ? lt->tm_hour : 0, lt ? lt->tm_min : 0, lt ? lt->tm_sec : 0);
        snprintf(dstr, sizeof(dstr), "%04d-%02d-%02d", lt ? lt->tm_year + 1900 : 2026, lt ? lt->tm_mon + 1 : 1, lt ? lt->tm_mday : 1);
        draw_vec_str_center(prog_seg, tstr, r.x + r.w * 0.5f, r.y + r.h * 0.36f, 64.0f, 96.0f, 20.0f, 6.5f, 0.96f, 0.98f, 1.0f, alpha, -1.0f);
        draw_vec_str_center(prog_seg, dstr, r.x + r.w * 0.5f, r.y + r.h * 0.62f, 28.0f, 42.0f, 12.0f, 3.2f, 0.32f, 0.88f, 1.0f, alpha, -1.0f);
    } else if (app_id == APP_BROWSER) {
        draw_vec_str_left(prog_seg, "M21 CHROMIUM WEB BROWSER", r.x + 48.0f, r.y + 130.0f, 20.0f, 30.0f, 7.0f, 2.5f, 0.34f, 0.72f, 1.0f, alpha);
        draw_vec_str_left(prog_seg, "OPEN TERMINAL AND RUN: CHROMIUM", r.x + 48.0f, r.y + 200.0f, 16.0f, 24.0f, 6.0f, 2.0f, 0.88f, 0.94f, 1.0f, alpha);
    }
}

static void render_arch_rudra_boot(GLuint prog_glass, GLuint prog_seg, float t) {
    float fade = (t < 2.25f) ? 1.0f : clampf(1.0f - (t - 2.25f) / 0.65f, 0.0f, 1.0f);
    float intro = ease_out_cubic(clampf(t / 0.80f, 0.0f, 1.0f));
    float sweep = lerpf(250.0f, LOGICAL_W - 250.0f, clampf((t - 0.25f) / 1.9f, 0.0f, 1.0f));
    draw_box(prog_glass, (Rect){0.0f, 0.0f, LOGICAL_W, LOGICAL_H}, 0.0f, 0.005f, 0.008f, 0.015f, 0.98f * fade, 2.0f);
    float cx = LOGICAL_W * 0.5f, ly = lerpf(290.0f, 230.0f, intro), sz = lerpf(75.0f, 122.0f, intro);
    draw_seg(prog_seg, cx, ly, cx - sz, ly + sz * 1.45f, 7.0f, 0.14f, 0.72f, 0.98f, fade * intro, sweep);
    draw_seg(prog_seg, cx, ly, cx + sz, ly + sz * 1.45f, 7.0f, 0.14f, 0.72f, 0.98f, fade * intro, sweep);
    draw_seg(prog_seg, cx - sz * 0.42f, ly + sz * 0.95f, cx, ly + sz * 0.72f, 5.5f, 0.80f, 0.94f, 1.0f, fade * intro, sweep);
    draw_seg(prog_seg, cx + sz * 0.42f, ly + sz * 0.95f, cx, ly + sz * 0.72f, 5.5f, 0.80f, 0.94f, 1.0f, fade * intro, sweep);
    float ta = ease_out_cubic(clampf((t - 0.25f) / 0.65f, 0.0f, 1.0f)) * fade;
    if (ta > 0.01f) {
        draw_vec_str_center(prog_seg, "ARCH LINUX", cx, 495.0f, 64.0f, 94.0f, 24.0f, 6.5f, 0.92f, 0.96f, 1.0f, ta, sweep);
        draw_vec_str_center(prog_seg, "BY RUDRA",   cx, 638.0f, 40.0f, 58.0f, 20.0f, 4.8f, 0.24f, 0.84f, 0.98f, ta * 0.95f, sweep);
    }
}

static int run_self_test(void) {
    ShellState st; init_state(&st); g_st_ptr = &st; uint64_t t = 1000;
    handle_edge_swipe(&st, 10.0f, 300.0f, 90.0f, 300.0f, t); if (!st.appbar_open) return 11;
    st.edge_consumed = false; t += 300;
    handle_edge_swipe(&st, 10.0f, 300.0f, 90.0f, 300.0f, t); if (st.appbar_open) return 12;
    st.edge_consumed = false; t += 300;
    handle_edge_swipe(&st, 900.0f, 10.0f, 900.0f, 90.0f, t); if (!st.switcher_open) return 13;
    st.sw_cam_x = 99.0f; clamp_switcher_camera(&st); if (st.sw_cam_x != 1.0f) return 14;
    handle_tap(&st, LOGICAL_W - 80.0f, 70.0f); if (st.desk_count != 6) return 15;
    st.switcher_open = false;
    DesktopState *d = &st.desks[0];
    desk_launch_app(&st, 0, st.apps[0].origin); if (desk_tile_count(d) != 1) return 21;
    desk_drop_split(&st, 1, 1, 0); if (desk_tile_count(d) != 2) return 22;
    desk_drop_split(&st, 2, 1, 1); if (desk_tile_count(d) != 3) return 23;
    desk_drop_split(&st, 3, 0, 1); if (desk_tile_count(d) != 4) return 24;
    desk_remove_app(d, 3); desk_remove_app(d, 0); desk_remove_app(d, 2); desk_remove_app(d, 1);
    if (desk_tile_count(d) != 0) return 28;
    calc_press(&st, '7'); calc_press(&st, '+'); calc_press(&st, '5'); calc_press(&st, '=');
    if (strcmp(st.calc_disp, "12") != 0) return 29;
    printf("M21_LIQUID_OS_V3_SELF_TEST=PASS\n");
    return 0;
}

static int open_touch_device(struct libevdev **out_dev) {
    for (int i = 0; i < 16; i++) {
        char path[64]; snprintf(path, sizeof(path), "/dev/input/event%d", i);
        int fd = open(path, O_RDONLY | O_NONBLOCK);
        if (fd < 0) continue;
        struct libevdev *dev = NULL;
        if (libevdev_new_from_fd(fd, &dev) == 0) {
            if (libevdev_has_event_code(dev, EV_ABS, ABS_MT_POSITION_X) ||
                libevdev_has_event_code(dev, EV_ABS, ABS_X)) {
                *out_dev = dev; return fd;
            }
            libevdev_free(dev);
        }
        close(fd);
    }
    return -1;
}

static int open_power_device(struct libevdev **out_dev) {
    for (int i = 0; i < 16; i++) {
        char path[64]; snprintf(path, sizeof(path), "/dev/input/event%d", i);
        int fd = open(path, O_RDONLY | O_NONBLOCK);
        if (fd < 0) continue;
        struct libevdev *dev = NULL;
        if (libevdev_new_from_fd(fd, &dev) == 0) {
            if (libevdev_has_event_code(dev, EV_KEY, 194) ||
                libevdev_has_event_code(dev, EV_KEY, KEY_POWER)) {
                *out_dev = dev; return fd;
            }
            libevdev_free(dev);
        }
        close(fd);
    }
    return -1;
}

#define M21_WAYLAND_BACKEND 1
#include <poll.h>
#include <sys/mman.h>
#include <wayland-client.h>
#include "xdg-shell-client-protocol.h"
#include "wlr-layer-shell-unstable-v1-client-protocol.h"
#include "wlr-foreign-toplevel-management-unstable-v1-client-protocol.h"
#include "virtual-keyboard-unstable-v1-client-protocol.h"
#include <poll.h>

typedef struct { struct input_event ev; } WlEv;
static WlEv g_wlev[256];
static int g_wlev_r = 0, g_wlev_w = 0;
static void wlev_push(uint16_t type, uint16_t code, int32_t val) {
    int nxt = (g_wlev_w + 1) & 255;
    if (nxt == g_wlev_r) return;
    g_wlev[g_wlev_w].ev.type = type;
    g_wlev[g_wlev_w].ev.code = code;
    g_wlev[g_wlev_w].ev.value = val;
    g_wlev_w = nxt;
}
static bool wlev_pop(struct input_event *out) {
    if (g_wlev_r == g_wlev_w) return false;
    *out = g_wlev[g_wlev_r].ev;
    g_wlev_r = (g_wlev_r + 1) & 255;
    return true;
}

static struct wl_display *g_wldpy = NULL;
static struct wl_compositor *g_wlcomp = NULL;
static struct wl_shm *g_wlshm = NULL;
static struct wl_seat *g_wlseat = NULL;
static struct wl_touch *g_wltouch = NULL;
static struct wl_pointer *g_wlptr = NULL;
static struct zwlr_layer_shell_v1 *g_wlls = NULL;
static struct wl_surface *g_wlsurf = NULL;
static struct zwlr_layer_surface_v1 *g_wllsurf = NULL;
static struct wl_buffer *g_wlbuf[2] = {NULL, NULL};
static int g_wl_w = 2340, g_wl_h = 1080;
static bool g_wl_cfg = false;
static double g_wl_px = 0, g_wl_py = 0;
static struct wl_surface *g_hudsurf = NULL;
static struct zwlr_layer_surface_v1 *g_hudlsurf = NULL;
static struct wl_buffer *g_hudbuf[2] = {NULL, NULL};
static uint8_t *g_hudmap[2] = {NULL, NULL};
static bool g_bg_drawn = false;
static uint32_t g_last_input_region_hash = 0xFFFFFFFFu;

static struct zwp_virtual_keyboard_manager_v1 *g_vk_mgr = NULL;
static struct zwlr_foreign_toplevel_manager_v1 *g_ft_mgr = NULL;

typedef struct {
    struct zwlr_foreign_toplevel_handle_v1 *h;
    int app_idx;
    int desk_idx;
    bool minimized;
    bool user_min;
    bool activated;
    bool active;
} TopWin;
static TopWin g_tops[32];

static const char *G_XKB_KEYMAP =
"xkb_keymap {\n"
" xkb_keycodes \"evdev\" { minimum = 8; maximum = 255;\n"
"  <ESC> = 9; <AE01> = 10; <AE02> = 11; <AE03> = 12; <AE04> = 13;\n"
"  <AE05> = 14; <AE06> = 15; <AE07> = 16; <AE08> = 17; <AE09> = 18; <AE10> = 19;\n"
"  <AE11> = 20; <AE12> = 21; <BKSP> = 22; <TAB> = 23;\n"
"  <AD01> = 24; <AD02> = 25; <AD03> = 26; <AD04> = 27; <AD05> = 28;\n"
"  <AD06> = 29; <AD07> = 30; <AD08> = 31; <AD09> = 32; <AD10> = 33;\n"
"  <AD11> = 34; <AD12> = 35; <RTRN> = 36; <LCTL> = 37;\n"
"  <AC01> = 38; <AC02> = 39; <AC03> = 40; <AC04> = 41; <AC05> = 42;\n"
"  <AC06> = 43; <AC07> = 44; <AC08> = 45; <AC09> = 46; <AC10> = 47; <AC11> = 48; <TLDE> = 49;\n"
"  <LFSH> = 50; <BKSL> = 51; <AB01> = 52; <AB02> = 53; <AB03> = 54; <AB04> = 55;\n"
"  <AB05> = 56; <AB06> = 57; <AB07> = 58; <AB08> = 59; <AB09> = 60; <AB10> = 61;\n"
"  <LALT> = 64; <SPCE> = 65; <DELE> = 119; <LWIN> = 133; <UP> = 111; <LEFT> = 113; <RGHT> = 114; <DOWN> = 116;\n"
"  <FK01> = 67; <FK02> = 68; <FK03> = 69; <FK04> = 70; <FK05> = 71; <FK06> = 72; <FK07> = 73; <FK08> = 74; <FK09> = 75; <FK10> = 76; <FK11> = 95; <FK12> = 96;\n"
" };\n"
" xkb_types \"complete\" { virtual_modifiers Super;\n"
"  type \"ONE_LEVEL\" { modifiers = none; level_name[Level1] = \"Any\"; };\n"
"  type \"TWO_LEVEL\" { modifiers = Shift; map[Shift] = Level2; level_name[Level1] = \"Base\"; level_name[Level2] = \"Shift\"; };\n"
" };\n"
" xkb_compatibility \"complete\" { interpret Any+AnyOf(all) { action = SetMods(modifiers=modMapMods); }; };\n"
" xkb_symbols \"pc+us\" {\n"
"  key <ESC> { [ Escape ] }; key <BKSP> { [ BackSpace ] }; key <TAB> { [ Tab ] }; key <RTRN> { [ Return ] }; key <SPCE> { [ space ] };\n"
"  key <LCTL> { [ Control_L ] }; key <LFSH> { [ Shift_L ] }; key <LALT> { [ Alt_L ] }; key <LWIN> { [ Super_L ] }; key <DELE> { [ Delete ] };\n"
"  key <FK01> { [ F1 ] }; key <FK02> { [ F2 ] }; key <FK03> { [ F3 ] }; key <FK04> { [ F4 ] }; key <FK05> { [ F5 ] }; key <FK06> { [ F6 ] };\n"
"  key <FK07> { [ F7 ] }; key <FK08> { [ F8 ] }; key <FK09> { [ F9 ] }; key <FK10> { [ F10 ] }; key <FK11> { [ F11 ] }; key <FK12> { [ F12 ] };\n"
"  key <UP> { [ Up ] }; key <DOWN> { [ Down ] }; key <LEFT> { [ Left ] }; key <RGHT> { [ Right ] };\n"
"  key <AE01> { [ 1, exclam ] }; key <AE02> { [ 2, at ] }; key <AE03> { [ 3, numbersign ] }; key <AE04> { [ 4, dollar ] };\n"
"  key <AE05> { [ 5, percent ] }; key <AE06> { [ 6, asciicircum ] }; key <AE07> { [ 7, ampersand ] }; key <AE08> { [ 8, asterisk ] };\n"
"  key <AE09> { [ 9, parenleft ] }; key <AE10> { [ 0, parenright ] }; key <AE11> { [ minus, underscore ] }; key <AE12> { [ equal, plus ] };\n"
"  key <AD01> { [ q, Q ] }; key <AD02> { [ w, W ] }; key <AD03> { [ e, E ] }; key <AD04> { [ r, R ] }; key <AD05> { [ t, T ] };\n"
"  key <AD06> { [ y, Y ] }; key <AD07> { [ u, U ] }; key <AD08> { [ i, I ] }; key <AD09> { [ o, O ] }; key <AD10> { [ p, P ] };\n"
"  key <AD11> { [ bracketleft, braceleft ] }; key <AD12> { [ bracketright, braceright ] }; key <BKSL> { [ backslash, bar ] };\n"
"  key <AC01> { [ a, A ] }; key <AC02> { [ s, S ] }; key <AC03> { [ d, D ] }; key <AC04> { [ f, F ] }; key <AC05> { [ g, G ] };\n"
"  key <AC06> { [ h, H ] }; key <AC07> { [ j, J ] }; key <AC08> { [ k, K ] }; key <AC09> { [ l, L ] };\n"
"  key <AC10> { [ semicolon, colon ] }; key <AC11> { [ apostrophe, quotedbl ] }; key <TLDE> { [ grave, asciitilde ] };\n"
"  key <AB01> { [ z, Z ] }; key <AB02> { [ x, X ] }; key <AB03> { [ c, C ] }; key <AB04> { [ v, V ] }; key <AB05> { [ b, B ] };\n"
"  key <AB06> { [ n, N ] }; key <AB07> { [ m, M ] }; key <AB08> { [ comma, less ] }; key <AB09> { [ period, greater ] }; key <AB10> { [ slash, question ] };\n"
"  modifier_map Shift { <LFSH> }; modifier_map Control { <LCTL> }; modifier_map Mod1 { <LALT> }; modifier_map Mod4 { <LWIN> };\n"
" };\n"
"};\n";

static int g_uinput_fd = -1;

static void uinput_emit(uint16_t type, uint16_t code, int32_t val) {
    if (g_uinput_fd < 0) return;
    struct input_event ie;
    memset(&ie, 0, sizeof(ie));
    ie.type = type;
    ie.code = code;
    ie.value = val;
    ssize_t _r = write(g_uinput_fd, &ie, sizeof(ie));
    (void)_r;
}

static void uinput_kbd_init(void) {
    if (g_uinput_fd >= 0) return;
    int fd = open("/dev/uinput", O_WRONLY | O_NONBLOCK);
    if (fd < 0) {
        int _m = system("modprobe uinput >/dev/null 2>&1");
        (void)_m;
        usleep(50000);
        fd = open("/dev/uinput", O_WRONLY | O_NONBLOCK);
    }
    if (fd < 0) return;
    ioctl(fd, UI_SET_EVBIT, EV_KEY);
    ioctl(fd, UI_SET_EVBIT, EV_SYN);
    for (int k = 1; k <= 127; k++) ioctl(fd, UI_SET_KEYBIT, k);
    struct uinput_setup us;
    memset(&us, 0, sizeof(us));
    us.id.bustype = BUS_USB;
    us.id.vendor  = 0x1234;
    us.id.product = 0x5678;
    us.id.version = 1;
    snprintf(us.name, UINPUT_MAX_NAME_SIZE, "M21 Hardware Keyboard");
    if (ioctl(fd, UI_DEV_SETUP, &us) < 0 || ioctl(fd, UI_DEV_CREATE) < 0) {
        close(fd);
        return;
    }
    g_uinput_fd = fd;
    usleep(120000);
}

static void wl_vk_init_keymap(void) {
    if (!g_wlvk) return;
    size_t len = strlen(G_XKB_KEYMAP) + 1;
    int fd = memfd_create("m21-xkb", MFD_CLOEXEC);
    if (fd < 0) return;
    if (write(fd, G_XKB_KEYMAP, len) == (ssize_t)len) {
        lseek(fd, 0, SEEK_SET);
        zwp_virtual_keyboard_v1_keymap(g_wlvk, WL_KEYBOARD_KEYMAP_FORMAT_XKB_V1, fd, (uint32_t)len);
    }
    close(fd);
}

static void wl_vk_combo(uint32_t mods, uint32_t keycode) {
    if (g_uinput_fd >= 0) {
        if (mods & 1)  uinput_emit(EV_KEY, 42, 1);
        if (mods & 4)  uinput_emit(EV_KEY, 29, 1);
        if (mods & 8)  uinput_emit(EV_KEY, 56, 1);
        if (mods & 64) uinput_emit(EV_KEY, 125, 1);
        if (mods) { uinput_emit(EV_SYN, SYN_REPORT, 0); usleep(5000); }
        uinput_emit(EV_KEY, (uint16_t)keycode, 1);
        uinput_emit(EV_SYN, SYN_REPORT, 0);
        usleep(8000);
        uinput_emit(EV_KEY, (uint16_t)keycode, 0);
        uinput_emit(EV_SYN, SYN_REPORT, 0);
        if (mods) {
            usleep(5000);
            if (mods & 64) uinput_emit(EV_KEY, 125, 0);
            if (mods & 8)  uinput_emit(EV_KEY, 56, 0);
            if (mods & 4)  uinput_emit(EV_KEY, 29, 0);
            if (mods & 1)  uinput_emit(EV_KEY, 42, 0);
            uinput_emit(EV_SYN, SYN_REPORT, 0);
        }
        return;
    }
    if (!g_wlvk || !g_wldpy) return;
    uint32_t ts = (uint32_t)now_ms();
    if (mods) {
        if (mods & 1) zwp_virtual_keyboard_v1_key(g_wlvk, ts, 42, WL_KEYBOARD_KEY_STATE_PRESSED);
        if (mods & 4) zwp_virtual_keyboard_v1_key(g_wlvk, ts, 29, WL_KEYBOARD_KEY_STATE_PRESSED);
        if (mods & 8) zwp_virtual_keyboard_v1_key(g_wlvk, ts, 56, WL_KEYBOARD_KEY_STATE_PRESSED);
        if (mods & 64) zwp_virtual_keyboard_v1_key(g_wlvk, ts, 125, WL_KEYBOARD_KEY_STATE_PRESSED);
        zwp_virtual_keyboard_v1_modifiers(g_wlvk, mods, 0, 0, 0);
        wl_display_flush(g_wldpy);
        usleep(3000);
    }
    ts = (uint32_t)now_ms();
    zwp_virtual_keyboard_v1_key(g_wlvk, ts, keycode, WL_KEYBOARD_KEY_STATE_PRESSED);
    wl_display_flush(g_wldpy); usleep(8000);
    ts = (uint32_t)now_ms();
    zwp_virtual_keyboard_v1_key(g_wlvk, ts, keycode, WL_KEYBOARD_KEY_STATE_RELEASED);
    wl_display_flush(g_wldpy);
    if (mods) {
        usleep(3000);
        ts = (uint32_t)now_ms();
        zwp_virtual_keyboard_v1_modifiers(g_wlvk, 0, 0, 0, 0);
        if (mods & 64) zwp_virtual_keyboard_v1_key(g_wlvk, ts, 125, WL_KEYBOARD_KEY_STATE_RELEASED);
        if (mods & 8) zwp_virtual_keyboard_v1_key(g_wlvk, ts, 56, WL_KEYBOARD_KEY_STATE_RELEASED);
        if (mods & 4) zwp_virtual_keyboard_v1_key(g_wlvk, ts, 29, WL_KEYBOARD_KEY_STATE_RELEASED);
        if (mods & 1) zwp_virtual_keyboard_v1_key(g_wlvk, ts, 42, WL_KEYBOARD_KEY_STATE_RELEASED);
        wl_display_flush(g_wldpy);
    }
}

static void sync_running_apps(void);

static void wl_goto_desktop(int d) {
    if (d < 0) d = 0;
    if (d > 7) d = 7;
    wl_vk_combo(64, (uint32_t)(2 + d));
    for (int i = 0; i < 32; i++) {
        if (!g_tops[i].active || !g_tops[i].h) continue;
        if (g_tops[i].desk_idx != d) {
            if (!g_tops[i].minimized) zwlr_foreign_toplevel_handle_v1_set_minimized(g_tops[i].h);
        } else if (!g_tops[i].user_min) {
            if (g_tops[i].minimized) zwlr_foreign_toplevel_handle_v1_unset_minimized(g_tops[i].h);
            if (g_wlseat) zwlr_foreign_toplevel_handle_v1_activate(g_tops[i].h, g_wlseat);
        }
    }
    if (g_wldpy) wl_display_flush(g_wldpy);
    sync_running_apps();
    g_hud_dirty = true;
}

static void wl_vk_send_char(char ch) {
    if (g_uinput_fd < 0 && !g_wlvk) return;
    uint32_t mod = 0, kc = 0;
    if (ch >= 'A' && ch <= 'Z') { mod = 1; ch = (char)(ch - 'A' + 'a'); }
    static const char *row1 = "1234567890-=";
    static const char *row1s = "!@#$%^&*()_+";
    static const char *row2 = "qwertyuiop[]";
    static const char *row3 = "asdfghjkl;'`";
    static const char *row4 = "zxcvbnm,./";
    static const char *row4s = "ZXCVBNM<>?";
    if (ch == '\n' || ch == '\r') kc = 28;
    else if (ch == '\b' || ch == 127) kc = 14;
    else if (ch == '\t') kc = 15;
    else if (ch == ' ') kc = 57;
    else if (ch == 27) kc = 1;
    else if (ch == '\\') kc = 43;
    else if (ch == '|') { mod = 1; kc = 43; }
    else if (ch == '{') { mod = 1; kc = 26; }
    else if (ch == '}') { mod = 1; kc = 27; }
    else if (ch == ':') { mod = 1; kc = 39; }
    else if (ch == '"') { mod = 1; kc = 40; }
    else if (ch == '~') { mod = 1; kc = 41; }
    else {
        const char *p;
        if ((p = strchr(row1, ch))) kc = (uint32_t)(2 + (p - row1));
        else if ((p = strchr(row1s, ch))) { mod = 1; kc = (uint32_t)(2 + (p - row1s)); }
        else if ((p = strchr(row2, ch))) kc = (uint32_t)(16 + (p - row2));
        else if ((p = strchr(row3, ch))) kc = (uint32_t)(30 + (p - row3));
        else if ((p = strchr(row4, ch))) kc = (uint32_t)(44 + (p - row4));
        else if ((p = strchr(row4s, ch))) { mod = 1; kc = (uint32_t)(44 + (p - row4s)); }
    }
    if (kc) wl_vk_combo(mod, kc);
}

static int map_appid_to_idx(const char *aid) {
    if (!aid) return -1;
    if (strstr(aid, "foot")) return 0;
    if (strstr(aid, "konsole") || strstr(aid, "Konsole")) return 0;
    if (strstr(aid, "dolphin") || strstr(aid, "Dolphin") || strstr(aid, "thunar")) return 1;
    if (strstr(aid, "chrom") || strstr(aid, "Chrom")) return 2;
    if (strstr(aid, "systemmonitor") || strstr(aid, "lxtask")) return 3;
    if (strstr(aid, "kate") || strstr(aid, "Kate") || strstr(aid, "kwrite")) return 4;
    if (strstr(aid, "vlc") || strstr(aid, "mpv") || strstr(aid, "gwenview") || strstr(aid, "okular")) return 5;
    if (strstr(aid, "systemsettings") || strstr(aid, "nm-connection") || strstr(aid, "blueman") || strstr(aid, "pavucontrol") || strstr(aid, "wdisplays")) return 6;
    if (strstr(aid, "wofi") || strstr(aid, "discover") || strstr(aid, "ark") || strstr(aid, "spectacle") || strstr(aid, "partition") || strstr(aid, "kinfocenter")) return 7;
    return -1;
}

static void sync_running_apps(void) {
    if (!g_st_ptr) return;
    bool seen_desk[APP_COUNT] = {0};
    for (int i = 0; i < 32; i++) {
        if (g_tops[i].active && g_tops[i].app_idx >= 0 && g_tops[i].app_idx < APP_COUNT && g_tops[i].desk_idx == g_st_ptr->active_desk)
            seen_desk[g_tops[i].app_idx] = true;
    }
    for (int a = 0; a < APP_COUNT; a++) g_st_ptr->apps[a].running = seen_desk[a];
    for (int d = 0; d < g_st_ptr->desk_count; d++) {
        g_st_ptr->desks[d].left_cnt = 0;
        g_st_ptr->desks[d].right_cnt = 0;
        for (int i = 0; i < 32; i++) {
            if (g_tops[i].active && g_tops[i].desk_idx == d && g_tops[i].app_idx >= 0 && g_tops[i].app_idx < APP_COUNT) {
                DesktopState *dk = &g_st_ptr->desks[d];
                bool has = false;
                for (int j = 0; j < dk->left_cnt; j++) if (dk->left_apps[j] == g_tops[i].app_idx) has = true;
                if (!has && dk->left_cnt < 4) dk->left_apps[dk->left_cnt++] = g_tops[i].app_idx;
            }
        }
    }
    g_hud_dirty = true;
}

static void ft_title(void *d, struct zwlr_foreign_toplevel_handle_v1 *h, const char *t) { (void)d;(void)h;(void)t; }
static void ft_appid(void *d, struct zwlr_foreign_toplevel_handle_v1 *h, const char *aid) {
    (void)h; TopWin *tw = (TopWin*)d;
    int idx = map_appid_to_idx(aid);
    if (idx >= 0) { tw->app_idx = idx; sync_running_apps(); }
}
static void ft_out_enter(void *d, struct zwlr_foreign_toplevel_handle_v1 *h, struct wl_output *o) { (void)d;(void)h;(void)o; }
static void ft_out_leave(void *d, struct zwlr_foreign_toplevel_handle_v1 *h, struct wl_output *o) { (void)d;(void)h;(void)o; }
static void ft_state(void *d, struct zwlr_foreign_toplevel_handle_v1 *h, struct wl_array *st) {
    (void)h; TopWin *tw = (TopWin*)d;
    tw->minimized = false; tw->activated = false;
    uint32_t *v;
    wl_array_for_each(v, st) {
        if (*v == ZWLR_FOREIGN_TOPLEVEL_HANDLE_V1_STATE_MINIMIZED) tw->minimized = true;
        if (*v == ZWLR_FOREIGN_TOPLEVEL_HANDLE_V1_STATE_ACTIVATED) tw->activated = true;
    }
    g_hud_dirty = true;
}
static void ft_done(void *d, struct zwlr_foreign_toplevel_handle_v1 *h) { (void)d;(void)h; sync_running_apps(); }
static void ft_closed(void *d, struct zwlr_foreign_toplevel_handle_v1 *h) {
    TopWin *tw = (TopWin*)d;
    tw->active = false; tw->h = NULL; tw->app_idx = -1;
    zwlr_foreign_toplevel_handle_v1_destroy(h);
    sync_running_apps();
}
static void ft_parent(void *d, struct zwlr_foreign_toplevel_handle_v1 *h, struct zwlr_foreign_toplevel_handle_v1 *p) { (void)d;(void)h;(void)p; }
static const struct zwlr_foreign_toplevel_handle_v1_listener g_fth_l = {
    ft_title, ft_appid, ft_out_enter, ft_out_leave, ft_state, ft_done, ft_closed, ft_parent
};
static void ftm_toplevel(void *d, struct zwlr_foreign_toplevel_manager_v1 *m, struct zwlr_foreign_toplevel_handle_v1 *h) {
    (void)d;(void)m;
    for (int i = 0; i < 32; i++) {
        if (!g_tops[i].active) {
            memset(&g_tops[i], 0, sizeof(TopWin));
            g_tops[i].h = h; g_tops[i].app_idx = -1;
            g_tops[i].desk_idx = g_st_ptr ? g_st_ptr->active_desk : 0;
            g_tops[i].active = true;
            zwlr_foreign_toplevel_handle_v1_add_listener(h, &g_fth_l, &g_tops[i]);
            return;
        }
    }
}
static void ftm_finished(void *d, struct zwlr_foreign_toplevel_manager_v1 *m) { (void)d;(void)m; }
static const struct zwlr_foreign_toplevel_manager_v1_listener g_ftm_l = { ftm_toplevel, ftm_finished };

static bool wl_toggle_or_focus_app(int app_idx) {
    if (!g_wldpy || !g_wlseat) return false;
    for (int i = 0; i < 32; i++) {
        if (g_tops[i].active && g_tops[i].app_idx == app_idx && g_tops[i].h && (!g_st_ptr || g_tops[i].desk_idx == g_st_ptr->active_desk)) {
            if (g_tops[i].minimized) {
                g_tops[i].user_min = false;
                zwlr_foreign_toplevel_handle_v1_unset_minimized(g_tops[i].h);
                zwlr_foreign_toplevel_handle_v1_activate(g_tops[i].h, g_wlseat);
            } else if (g_tops[i].activated) {
                g_tops[i].user_min = true;
                zwlr_foreign_toplevel_handle_v1_set_minimized(g_tops[i].h);
            } else {
                g_tops[i].user_min = false;
                zwlr_foreign_toplevel_handle_v1_activate(g_tops[i].h, g_wlseat);
            }
            wl_display_flush(g_wldpy);
            g_hud_dirty = true;
            return true;
        }
    }
    return false;
}


static void wl_snap_app(int app_idx, int side) {
    if (!g_wldpy || !g_wlseat) return;
    for (int i = 0; i < 32; i++) {
        if (g_tops[i].active && g_tops[i].app_idx == app_idx && g_tops[i].h && (!g_st_ptr || g_tops[i].desk_idx == g_st_ptr->active_desk)) {
            g_tops[i].user_min = false;
            if (g_tops[i].minimized) zwlr_foreign_toplevel_handle_v1_unset_minimized(g_tops[i].h);
            zwlr_foreign_toplevel_handle_v1_activate(g_tops[i].h, g_wlseat);
            wl_display_flush(g_wldpy);
            usleep(65000);
            wl_vk_combo(64, side == 0 ? 105u : 106u);
            g_hud_dirty = true;
            return;
        }
    }
}

static void wl_update_hud_input_region(ShellState *st, bool booting) {
    if (!g_wlcomp || !g_hudsurf) return;
    uint32_t h = (booting ? 1u : 0u) | (st->switcher_open ? 2u : 0u) | (st->kbd_open ? 4u : 0u) |
                 (st->cpe_open ? 8u : 0u) | (st->appbar_open ? 16u : 0u) | (st->taskbar_open ? 32u : 0u) |
                 (st->agent_open ? 64u : 0u) | (st->drag_split_active ? 128u : 0u) | ((uint32_t)g_wl_w << 8);
    if (h == g_last_input_region_hash) return;
    g_last_input_region_hash = h;
    struct wl_region *reg = wl_compositor_create_region(g_wlcomp);
    if (booting || st->switcher_open || st->drag_split_active) {
        wl_region_add(reg, 0, 0, g_wl_w, g_wl_h);
    } else {
        wl_region_add(reg, 0, 60, 24, g_wl_h - 120);
        wl_region_add(reg, g_wl_w - 44, 60, 44, g_wl_h - 120);
        wl_region_add(reg, 0, g_wl_h - 24, g_wl_w, 24);
        wl_region_add(reg, g_wl_w / 2 - 220, 0, 440, 20);
        if (st->agent_open) wl_region_add(reg, 0, 0, 160, 160);
        if (st->taskbar_open) wl_region_add(reg, 0, g_wl_h - (int)TASKBAR_H - 8, g_wl_w, (int)TASKBAR_H + 8);
        if (st->kbd_open) wl_region_add(reg, 0, g_wl_h - 610, g_wl_w, 610);
        if (st->cpe_open) wl_region_add(reg, g_wl_w - 370, 0, 370, 120);
        if (st->appbar_open) wl_region_add(reg, 0, 0, (int)APPBAR_W + 24, g_wl_h);
    }
    wl_surface_set_input_region(g_hudsurf, reg);
    wl_region_destroy(reg);
}


static void wl_push_xy(double x, double y) {
    int ry = (int)((x / (double)(g_wl_w > 0 ? g_wl_w : 2340)) * 2340.0);
    int rx = (int)((1.0 - y / (double)(g_wl_h > 0 ? g_wl_h : 1080)) * 1080.0);
    if (ry < 0) ry = 0; if (ry > 2340) ry = 2340;
    if (rx < 0) rx = 0; if (rx > 1080) rx = 1080;
    wlev_push(EV_ABS, ABS_MT_POSITION_Y, ry);
    wlev_push(EV_ABS, ABS_MT_POSITION_X, rx);
}
static void wlt_down(void *d, struct wl_touch *t, uint32_t s, uint32_t tm, struct wl_surface *sf, int32_t id, wl_fixed_t x, wl_fixed_t y) {
    (void)d;(void)t;(void)s;(void)tm;(void)sf;(void)id;
    wl_push_xy(wl_fixed_to_double(x), wl_fixed_to_double(y));
    g_hud_dirty = true; wlev_push(EV_KEY, BTN_TOUCH, 1);
}
static void wlt_up(void *d, struct wl_touch *t, uint32_t s, uint32_t tm, int32_t id) {
    (void)d;(void)t;(void)s;(void)tm;(void)id;
    g_hud_dirty = true; wlev_push(EV_KEY, BTN_TOUCH, 0);
}
static void wlt_motion(void *d, struct wl_touch *t, uint32_t tm, int32_t id, wl_fixed_t x, wl_fixed_t y) {
    (void)d;(void)t;(void)tm;(void)id;
    wl_push_xy(wl_fixed_to_double(x), wl_fixed_to_double(y));
}
static void wlt_frame(void *d, struct wl_touch *t) { (void)d;(void)t; }
static void wlt_cancel(void *d, struct wl_touch *t) { (void)d;(void)t; g_hud_dirty = true; wlev_push(EV_KEY, BTN_TOUCH, 0); }
static const struct wl_touch_listener g_wlt_l = { wlt_down, wlt_up, wlt_motion, wlt_frame, wlt_cancel };

static void wlp_enter(void *d, struct wl_pointer *p, uint32_t s, struct wl_surface *sf, wl_fixed_t x, wl_fixed_t y) {
    (void)d;(void)p;(void)s;(void)sf; g_wl_px = wl_fixed_to_double(x); g_wl_py = wl_fixed_to_double(y);
}
static void wlp_leave(void *d, struct wl_pointer *p, uint32_t s, struct wl_surface *sf) { (void)d;(void)p;(void)s;(void)sf; }
static void wlp_motion(void *d, struct wl_pointer *p, uint32_t tm, wl_fixed_t x, wl_fixed_t y) {
    (void)d;(void)p;(void)tm; g_wl_px = wl_fixed_to_double(x); g_wl_py = wl_fixed_to_double(y); wl_push_xy(g_wl_px, g_wl_py);
}
static void wlp_button(void *d, struct wl_pointer *p, uint32_t s, uint32_t tm, uint32_t btn, uint32_t st) {
    (void)d;(void)p;(void)s;(void)tm;
    if (btn == BTN_LEFT) { wl_push_xy(g_wl_px, g_wl_py); wlev_push(EV_KEY, BTN_TOUCH, st == WL_POINTER_BUTTON_STATE_PRESSED ? 1 : 0); }
}
static void wlp_axis(void *d, struct wl_pointer *p, uint32_t tm, uint32_t ax, wl_fixed_t v) { (void)d;(void)p;(void)tm;(void)ax;(void)v; }
static void wlp_frame(void *d, struct wl_pointer *p) { (void)d;(void)p; }
static void wlp_asrc(void *d, struct wl_pointer *p, uint32_t s) { (void)d;(void)p;(void)s; }
static void wlp_astop(void *d, struct wl_pointer *p, uint32_t t, uint32_t a) { (void)d;(void)p;(void)t;(void)a; }
static void wlp_adisc(void *d, struct wl_pointer *p, uint32_t a, int32_t ds) { (void)d;(void)p;(void)a;(void)ds; }
static const struct wl_pointer_listener g_wlp_l = { wlp_enter, wlp_leave, wlp_motion, wlp_button, wlp_axis, wlp_frame, wlp_asrc, wlp_astop, wlp_adisc };

static void wls_caps(void *d, struct wl_seat *seat, uint32_t caps) {
    (void)d;
    if ((caps & WL_SEAT_CAPABILITY_TOUCH) && !g_wltouch) { g_wltouch = wl_seat_get_touch(seat); wl_touch_add_listener(g_wltouch, &g_wlt_l, NULL); }
    if ((caps & WL_SEAT_CAPABILITY_POINTER) && !g_wlptr) { g_wlptr = wl_seat_get_pointer(seat); wl_pointer_add_listener(g_wlptr, &g_wlp_l, NULL); }
}
static void wls_name(void *d, struct wl_seat *seat, const char *n) { (void)d;(void)seat;(void)n; }
static const struct wl_seat_listener g_wls_l = { wls_caps, wls_name };

static void wlr_glob(void *d, struct wl_registry *r, uint32_t name, const char *iface, uint32_t ver) {
    (void)d;(void)ver;
    if (!strcmp(iface, wl_compositor_interface.name)) g_wlcomp = wl_registry_bind(r, name, &wl_compositor_interface, 4);
    else if (!strcmp(iface, wl_shm_interface.name)) g_wlshm = wl_registry_bind(r, name, &wl_shm_interface, 1);
    else if (!strcmp(iface, wl_seat_interface.name)) { g_wlseat = wl_registry_bind(r, name, &wl_seat_interface, 5); wl_seat_add_listener(g_wlseat, &g_wls_l, NULL); }
    else if (!strcmp(iface, zwlr_layer_shell_v1_interface.name)) g_wlls = wl_registry_bind(r, name, &zwlr_layer_shell_v1_interface, 1);
    else if (!strcmp(iface, zwlr_foreign_toplevel_manager_v1_interface.name)) { g_ft_mgr = wl_registry_bind(r, name, &zwlr_foreign_toplevel_manager_v1_interface, ver < 3 ? ver : 3); zwlr_foreign_toplevel_manager_v1_add_listener(g_ft_mgr, &g_ftm_l, NULL); }
    else if (!strcmp(iface, zwp_virtual_keyboard_manager_v1_interface.name)) g_vk_mgr = wl_registry_bind(r, name, &zwp_virtual_keyboard_manager_v1_interface, 1);
}
static void wlr_rem(void *d, struct wl_registry *r, uint32_t name) { (void)d;(void)r;(void)name; }
static const struct wl_registry_listener g_wlr_l = { wlr_glob, wlr_rem };

static void wlls_cfg(void *d, struct zwlr_layer_surface_v1 *ls, uint32_t ser, uint32_t w, uint32_t h) {
    (void)d; zwlr_layer_surface_v1_ack_configure(ls, ser);
    if (w > 0) g_wl_w = (int)w; if (h > 0) g_wl_h = (int)h; g_wl_cfg = true; g_bg_drawn = false; g_hud_dirty = true; g_last_input_region_hash = 0xFFFFFFFFu;
}
static void wlls_cls(void *d, struct zwlr_layer_surface_v1 *ls) { (void)d;(void)ls; g_quit = 1; }
static const struct zwlr_layer_surface_v1_listener g_wlls_l = { wlls_cfg, wlls_cls };

static bool wl_init_backend(uint32_t pw, uint32_t ph, uint8_t *fb_map[2], uint64_t fb_size[2]) {
    g_wldpy = wl_display_connect(NULL);
    if (!g_wldpy) return false;
    struct wl_registry *reg = wl_display_get_registry(g_wldpy);
    wl_registry_add_listener(reg, &g_wlr_l, NULL);
    wl_display_roundtrip(g_wldpy);
    wl_display_roundtrip(g_wldpy);
    if (!g_wlcomp || !g_wlshm || !g_wlls) return false;
    g_wlsurf = wl_compositor_create_surface(g_wlcomp);
    g_wllsurf = zwlr_layer_shell_v1_get_layer_surface(g_wlls, g_wlsurf, NULL, ZWLR_LAYER_SHELL_V1_LAYER_BACKGROUND, "m21-liquid-os");
    zwlr_layer_surface_v1_set_anchor(g_wllsurf, ZWLR_LAYER_SURFACE_V1_ANCHOR_TOP | ZWLR_LAYER_SURFACE_V1_ANCHOR_BOTTOM | ZWLR_LAYER_SURFACE_V1_ANCHOR_LEFT | ZWLR_LAYER_SURFACE_V1_ANCHOR_RIGHT);
    zwlr_layer_surface_v1_set_exclusive_zone(g_wllsurf, -1);
    zwlr_layer_surface_v1_set_keyboard_interactivity(g_wllsurf, ZWLR_LAYER_SURFACE_V1_KEYBOARD_INTERACTIVITY_NONE);
    zwlr_layer_surface_v1_add_listener(g_wllsurf, &g_wlls_l, NULL);
    wl_surface_commit(g_wlsurf);
    g_hudsurf = wl_compositor_create_surface(g_wlcomp);
    g_hudlsurf = zwlr_layer_shell_v1_get_layer_surface(g_wlls, g_hudsurf, NULL, ZWLR_LAYER_SHELL_V1_LAYER_OVERLAY, "m21-liquid-hud");
    zwlr_layer_surface_v1_set_anchor(g_hudlsurf, ZWLR_LAYER_SURFACE_V1_ANCHOR_TOP | ZWLR_LAYER_SURFACE_V1_ANCHOR_BOTTOM | ZWLR_LAYER_SURFACE_V1_ANCHOR_LEFT | ZWLR_LAYER_SURFACE_V1_ANCHOR_RIGHT);
    zwlr_layer_surface_v1_set_exclusive_zone(g_hudlsurf, -1);
    zwlr_layer_surface_v1_set_keyboard_interactivity(g_hudlsurf, ZWLR_LAYER_SURFACE_V1_KEYBOARD_INTERACTIVITY_NONE);
    zwlr_layer_surface_v1_add_listener(g_hudlsurf, &g_wlls_l, NULL);
    wl_surface_commit(g_hudsurf);
    uinput_kbd_init();
    if (g_vk_mgr && g_wlseat) { g_wlvk = zwp_virtual_keyboard_manager_v1_create_virtual_keyboard(g_vk_mgr, g_wlseat); wl_vk_init_keymap(); }
    wl_display_roundtrip(g_wldpy);
    for (int b = 0; b < 2; b++) {
        size_t sz = (size_t)pw * (size_t)ph * 4;
        int fd = memfd_create("m21-los-shm", MFD_CLOEXEC);
        if (fd < 0 || ftruncate(fd, (off_t)sz) < 0) return false;
        fb_map[b] = mmap(NULL, sz, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
        if (fb_map[b] == MAP_FAILED) return false;
        fb_size[b] = sz;
        struct wl_shm_pool *pool = wl_shm_create_pool(g_wlshm, fd, (int)sz);
        g_wlbuf[b] = wl_shm_pool_create_buffer(pool, 0, (int)pw, (int)ph, (int)(pw * 4), WL_SHM_FORMAT_XRGB8888);
        int hfd = memfd_create("m21-los-hud", MFD_CLOEXEC);
        if (hfd < 0 || ftruncate(hfd, (off_t)sz) < 0) return false;
        g_hudmap[b] = mmap(NULL, sz, PROT_READ | PROT_WRITE, MAP_SHARED, hfd, 0);
        if (g_hudmap[b] == MAP_FAILED) return false;
        struct wl_shm_pool *hp = wl_shm_create_pool(g_wlshm, hfd, (int32_t)sz);
        g_hudbuf[b] = wl_shm_pool_create_buffer(hp, 0, (int32_t)pw, (int32_t)ph, (int32_t)(pw * 4), WL_SHM_FORMAT_ARGB8888);
        wl_shm_pool_destroy(hp); close(hfd);
        wl_shm_pool_destroy(pool);
        close(fd);
    }
    return true;
}

int main(int argc, char **argv) {
    if (argc > 1 && strcmp(argv[1], "--self-test") == 0) return run_self_test();
    signal(SIGINT, on_sig); signal(SIGTERM, on_sig);

    bool wl_mode = (getenv("WAYLAND_DISPLAY") != NULL);
    int kms_fd = -1;
    drmModeRes *res = NULL;
    drmModeConnector *conn = NULL;
    drmModeModeInfo mode; memset(&mode, 0, sizeof(mode));
    uint32_t phys_w = 1080, phys_h = 2340, crtc_id = 0;
    uint32_t fb_id[2] = {0, 0}; uint64_t fb_size[2] = {0, 0}; uint8_t *fb_map[2] = {NULL, NULL};
    if (wl_mode) {
        signal(SIGCHLD, SIG_IGN);
        if (!wl_init_backend(phys_w, phys_h, fb_map, fb_size)) return 1;
    } else {
        kms_fd = open("/dev/dri/card0", O_RDWR | O_CLOEXEC);
        if (kms_fd < 0) return 1;
        drmSetMaster(kms_fd);
        res = drmModeGetResources(kms_fd);
        if (!res) return 1;
        for (int i = 0; i < res->count_connectors; i++) {
            conn = drmModeGetConnector(kms_fd, res->connectors[i]);
            if (conn && conn->connection == DRM_MODE_CONNECTED && conn->count_modes > 0) break;
            if (conn) { drmModeFreeConnector(conn); conn = NULL; }
        }
        if (!conn) return 1;
        mode = conn->modes[0];
        phys_w = mode.hdisplay; phys_h = mode.vdisplay; crtc_id = res->crtcs[0];
        for (int b = 0; b < 2; b++) {
            struct drm_mode_create_dumb creq = {0};
            creq.width = phys_w; creq.height = phys_h; creq.bpp = 32;
            if (drmIoctl(kms_fd, DRM_IOCTL_MODE_CREATE_DUMB, &creq) < 0) return 1;
            fb_size[b] = creq.size;
            if (drmModeAddFB(kms_fd, phys_w, phys_h, 24, 32, creq.pitch, creq.handle, &fb_id[b]) < 0) return 1;
            struct drm_mode_map_dumb mreq = {0}; mreq.handle = creq.handle;
            if (drmIoctl(kms_fd, DRM_IOCTL_MODE_MAP_DUMB, &mreq) < 0) return 1;
            fb_map[b] = mmap(0, creq.size, PROT_READ | PROT_WRITE, MAP_SHARED, kms_fd, mreq.offset);
            if (fb_map[b] == MAP_FAILED) return 1;
        }
    }

    int gpu_fd = open("/dev/dri/renderD128", O_RDWR | O_CLOEXEC);
    if (gpu_fd < 0) gpu_fd = kms_fd;
    struct gbm_device *gbm = gbm_create_device(gpu_fd);
    EGLDisplay edpy = gbm ? eglGetDisplay((EGLNativeDisplayType)gbm) : EGL_NO_DISPLAY;
    if (edpy == EGL_NO_DISPLAY || !eglInitialize(edpy, NULL, NULL)) return 1;
    eglBindAPI(EGL_OPENGL_ES_API);
    const EGLint cfg_attr[] = {
        EGL_SURFACE_TYPE, EGL_WINDOW_BIT, EGL_RENDERABLE_TYPE, EGL_OPENGL_ES3_BIT,
        EGL_RED_SIZE, 8, EGL_GREEN_SIZE, 8, EGL_BLUE_SIZE, 8, EGL_NONE
    };
    EGLConfig ecfg = NULL; EGLint ncfg = 0;
    if (!eglChooseConfig(edpy, cfg_attr, &ecfg, 1, &ncfg) || ncfg < 1) return 1;
    const EGLint ctx_attr[] = { EGL_CONTEXT_CLIENT_VERSION, 3, EGL_NONE };
    EGLContext ectx = eglCreateContext(edpy, ecfg, EGL_NO_CONTEXT, ctx_attr);
    struct gbm_surface *gsurf = gbm_surface_create(gbm, phys_w, phys_h, GBM_FORMAT_XRGB8888, GBM_BO_USE_RENDERING);
    EGLSurface esurf = gsurf ? eglCreateWindowSurface(edpy, ecfg, (EGLNativeWindowType)gsurf, NULL) : EGL_NO_SURFACE;
    if (esurf == EGL_NO_SURFACE || !eglMakeCurrent(edpy, esurf, esurf, ectx)) {
        if (!eglMakeCurrent(edpy, EGL_NO_SURFACE, EGL_NO_SURFACE, ectx)) return 1;
        GLuint fbo = 0, rbo = 0;
        glGenFramebuffers(1, &fbo); glBindFramebuffer(GL_FRAMEBUFFER, fbo);
        glGenRenderbuffers(1, &rbo); glBindRenderbuffer(GL_RENDERBUFFER, rbo);
        glRenderbufferStorage(GL_RENDERBUFFER, GL_RGBA8, (GLsizei)phys_w, (GLsizei)phys_h);
        glFramebufferRenderbuffer(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_RENDERBUFFER, rbo);
    }

    uint8_t *wp = calloc((size_t)VID_W * (size_t)VID_H * 4ULL, 1);
    load_static_wallpaper(wp);
    GLuint tex_bg = 0;
    glGenTextures(1, &tex_bg);
    glActiveTexture(GL_TEXTURE0);
    glBindTexture(GL_TEXTURE_2D, tex_bg);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_LINEAR);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
    glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA, VID_W, VID_H, 0, GL_RGBA, GL_UNSIGNED_BYTE, wp);
    free(wp);

    GLuint prog_wall = compile_prog(VS_QUAD, FS_WALLPAPER);
    GLuint prog_glass = compile_prog(VS_QUAD, FS_GLASS);
    GLuint prog_seg = compile_prog(VS_QUAD, FS_SEG);

    const float quad[8] = { -1.0f,-1.0f, 1.0f,-1.0f, -1.0f,1.0f, 1.0f,1.0f };
    GLuint vbo = 0; glGenBuffers(1, &vbo); glBindBuffer(GL_ARRAY_BUFFER, vbo);
    glBufferData(GL_ARRAY_BUFFER, sizeof(quad), quad, GL_STATIC_DRAW);
    glEnableVertexAttribArray(0); glVertexAttribPointer(0, 2, GL_FLOAT, GL_FALSE, 0, 0);
    glEnable(GL_BLEND); glBlendFunc(GL_SRC_ALPHA, GL_ONE_MINUS_SRC_ALPHA);

    struct libevdev *tdev = NULL;
    int tfd = wl_mode ? -1 : open_touch_device(&tdev);
    struct libevdev *pdev = NULL;
    int pfd = open_power_device(&pdev);
    bool pwr_held = false;
    uint64_t pwr_down_ms = 0;
    int raw_x = 0, raw_y = 0, max_x = 1080, max_y = 2340;
    if (tdev) {
        const struct input_absinfo *ax = libevdev_get_abs_info(tdev, ABS_MT_POSITION_X);
        const struct input_absinfo *ay = libevdev_get_abs_info(tdev, ABS_MT_POSITION_Y);
        if (ax && ax->maximum > 0) max_x = ax->maximum;
        if (ay && ay->maximum > 0) max_y = ay->maximum;
    }

    ShellState st; init_state(&st); g_st_ptr = &st;
    uint64_t t0 = now_ms(), prev_ms = t0;
    int cur_fb = 0;

    while (!g_quit) {
        uint64_t frame_start = now_ms();
        float dt = clampf((float)(frame_start - prev_ms) * 0.001f, 0.001f, 0.05f);
        float elapsed = (float)(frame_start - t0) * 0.001f;
        prev_ms = frame_start;

        if (st.pending_real_cmd[0]) {
            if (wl_mode) {
                pid_t cp = fork();
                if (cp == 0) { setsid(); execl("/bin/sh", "sh", "-c", st.pending_real_cmd, (char *)NULL); _exit(127); }
            } else {
                drmDropMaster(kms_fd);
                int rc = system(st.pending_real_cmd);
                (void)rc;
                drmSetMaster(kms_fd);
            }
            st.pending_real_cmd[0] = '\0';
            st.last_input_ms = now_ms();
        }
        term_poll(&st);
        update_sys_stats(&st, frame_start);

        if (pdev) {
            struct input_event pev;
            while (libevdev_next_event(pdev, LIBEVDEV_READ_FLAG_NORMAL, &pev) == LIBEVDEV_READ_STATUS_SUCCESS) {
                if (pev.type == EV_KEY && (pev.code == 194 || pev.code == KEY_POWER)) {
                    if (pev.value == 1) { pwr_held = true; pwr_down_ms = frame_start; }
                    else if (pev.value == 0) { pwr_held = false; }
                }
            }
            if (pwr_held && (frame_start - pwr_down_ms) >= 4800) {
                pwr_held = false;
                sync();
                int rc = system("systemctl poweroff");
                (void)rc;
                reboot(RB_POWER_OFF);
                g_quit = 1;
            }
        }

        if (wl_mode && g_wldpy) {
            wl_display_dispatch_pending(g_wldpy);
            wl_display_flush(g_wldpy);
            struct pollfd pfd = { .fd = wl_display_get_fd(g_wldpy), .events = POLLIN };
            if (poll(&pfd, 1, 0) > 0) wl_display_dispatch(g_wldpy);
        }
        if (tdev || wl_mode) {
            struct input_event ev;
            while (wl_mode ? wlev_pop(&ev) : (libevdev_next_event(tdev, LIBEVDEV_READ_FLAG_NORMAL, &ev) == LIBEVDEV_READ_STATUS_SUCCESS)) {
                if (ev.type == EV_ABS) {
                    if (ev.code == ABS_MT_POSITION_X || ev.code == ABS_X) raw_x = ev.value;
                    if (ev.code == ABS_MT_POSITION_Y || ev.code == ABS_Y) raw_y = ev.value;
                    st.tx = ((float)raw_y / (float)max_y) * LOGICAL_W;
                    st.ty = (1.0f - (float)raw_x / (float)max_x) * LOGICAL_H;
                    st.cur_x = st.tx; st.cur_y = st.ty; st.cur_vis = true; st.last_input_ms = frame_start;
                    if (st.touch_down) {
                        if (st.win_drag_app >= 0) {
                            if (!st.win_drag_fs_mode && st.ty < 56.0f && (st.td_y - st.ty) > 22.0f) {
                                int aidx = st.win_drag_app;
                                st.apps[aidx].immersive_fs = true;
                                DesktopState *dd = &st.desks[st.active_desk];
                                dd->left_apps[0] = aidx; dd->left_cnt = 1; dd->right_cnt = 0;
                                st.edge_consumed = true; st.win_drag_app = -1;
                            } else if (st.win_drag_fs_mode && (st.ty - st.td_y) > 68.0f) {
                                int aidx = st.win_drag_app;
                                st.apps[aidx].immersive_fs = false;
                                desk_remove_app(&st.desks[st.active_desk], aidx);
                                st.edge_consumed = true; st.win_drag_app = -1;
                            }
                        } else if (st.drag_split_active) {
                            st.drag_x = st.tx; st.drag_y = st.ty;
                            st.hover_side = (st.tx < LOGICAL_W * 0.5f) ? 0 : 1;
                            st.hover_slot = (st.ty < (LOGICAL_H - st.vp_shift) * 0.5f) ? 0 : 1;
                        } else if (st.hold_taskbar_app >= 0 && (frame_start - st.td_ms >= 320 || st.td_y - st.ty > 32.0f)) {
                            st.drag_split_active = true; st.drag_app_idx = st.hold_taskbar_app;
                            st.drag_x = st.tx; st.drag_y = st.ty;
                            st.hover_side = (st.tx < LOGICAL_W * 0.5f) ? 0 : 1;
                            st.hover_slot = (st.ty < (LOGICAL_H - st.vp_shift) * 0.5f) ? 0 : 1;
                        } else if (st.switcher_open) {
                            if (hypotf(st.tx - st.td_x, st.ty - st.td_y) > 18.0f) st.sw_dragged = true;
                            st.sw_cam_x -= (st.tx - st.sw_last_x) / 840.0f;
                            st.sw_cam_y -= (st.ty - st.sw_last_y) / 510.0f;
                            clamp_switcher_camera(&st);
                            st.sw_last_x = st.tx; st.sw_last_y = st.ty;
                        } else if (st.appbar_open && st.td_x < APPBAR_W + 16.0f && fabsf(st.ty - st.td_y) > 18.0f) {
                            st.appbar_scroll = clampf(st.appbar_scroll - (st.ty - st.sw_last_y), 0.0f, 400.0f);
                            st.sw_last_y = st.ty;
                            st.edge_consumed = true;
                        } else {
                            handle_edge_swipe(&st, st.td_x, st.td_y, st.tx, st.ty, frame_start);
                        }
                    }
                } else if (ev.type == EV_KEY && ev.code == BTN_TOUCH) {
                    if (ev.value == 1) {
                        st.touch_down = true;
                        st.td_x = st.sw_last_x = st.tx;
                        st.td_y = st.sw_last_y = st.ty;
                        st.td_ms = frame_start;
                        st.edge_consumed = false;
                        st.sw_dragged = false;
                        st.last_input_ms = frame_start;
                        st.hold_taskbar_app = find_taskbar_app_at(&st, st.tx, st.ty);
                        st.win_drag_app = -1; st.win_drag_fs_mode = false;
                        if (st.kbd_open && !st.switcher_open && st.tx >= 44.0f && st.tx <= LOGICAL_W - 44.0f && st.ty >= LOGICAL_H - 600.0f - st.vp_shift && st.ty < LOGICAL_H - 24.0f - st.vp_shift) {
                            handle_kbd_tap(&st, st.tx, st.ty);
                            st.edge_consumed = true;
                        }
                        if (!st.switcher_open && !st.kbd_open && st.hold_taskbar_app < 0) {
                            int wapps[4]; Rect wrects[4];
                            int wn = compute_tile_rects(&st.desks[st.active_desk], st.vp_shift, wapps, wrects);
                            for (int wi = 0; wi < wn; wi++) {
                                if (st.apps[wapps[wi]].immersive_fs && st.ty < 84.0f) {
                                    st.win_drag_app = wapps[wi]; st.win_drag_fs_mode = true; break;
                                } else if (!st.apps[wapps[wi]].immersive_fs && st.tx >= wrects[wi].x && st.tx <= wrects[wi].x + wrects[wi].w - 190.0f && st.ty >= wrects[wi].y && st.ty <= wrects[wi].y + 84.0f) {
                                    st.win_drag_app = wapps[wi]; st.win_drag_fs_mode = false; break;
                                }
                            }
                        }
                    } else if (ev.value == 0) {
                        if (st.drag_split_active) {
                            desk_drop_split(&st, st.drag_app_idx, st.hover_side, st.hover_slot); if (wl_mode) wl_snap_app(st.drag_app_idx, st.hover_side);
                            st.drag_split_active = false; st.drag_app_idx = -1;
                        } else if (!st.edge_consumed && !st.sw_dragged && hypotf(st.tx - st.td_x, st.ty - st.td_y) < 26.0f) {
                            handle_tap(&st, st.tx, st.ty);
                        }
                        st.touch_down = false; st.hold_taskbar_app = -1; st.win_drag_app = -1; g_kbd_hold_kc = 0; st.last_input_ms = frame_start;
                    }
                }
            }
            if (st.touch_down && st.kbd_open && g_kbd_hold_kc && frame_start >= g_kbd_hold_ms + 300 && frame_start >= g_kbd_rep_ms + 42) {
                if (g_uinput_fd >= 0 || g_wlvk) wl_vk_combo(0, g_kbd_hold_kc);
                g_kbd_rep_ms = frame_start; g_kbd_fl_ms = frame_start; g_hud_dirty = true;
            }
            if (st.touch_down && !st.drag_split_active && st.hold_taskbar_app >= 0 && frame_start - st.td_ms >= 320) {
                st.drag_split_active = true; st.drag_app_idx = st.hold_taskbar_app;
                st.drag_x = st.tx; st.drag_y = st.ty;
                st.hover_side = (st.tx < LOGICAL_W * 0.5f) ? 0 : 1; st.hover_slot = 0;
            }
        }

        float sp = clampf(dt * 22.0f, 0.0f, 1.0f);
        st.vp_shift = lerpf(st.vp_shift, st.taskbar_open ? TASKBAR_H : 0.0f, sp);
        st.appbar_anim = lerpf(st.appbar_anim, st.appbar_open ? 1.0f : 0.0f, sp);
        st.taskbar_anim = lerpf(st.taskbar_anim, st.taskbar_open ? 1.0f : 0.0f, sp);
        st.cpe_anim = lerpf(st.cpe_anim, st.cpe_open ? 1.0f : 0.0f, sp);
        st.kbd_anim = lerpf(st.kbd_anim, st.kbd_open ? 1.0f : 0.0f, sp);
        st.agent_anim = lerpf(st.agent_anim, st.agent_open ? 1.0f : 0.0f, sp);
        st.sw_morph = lerpf(st.sw_morph, st.switcher_open ? 1.0f : 0.0f, sp);
        st.split_overlay_anim = lerpf(st.split_overlay_anim, st.drag_split_active ? 1.0f : 0.0f, sp);
        for (int i = 0; i < APP_COUNT; i++) {
            if (st.apps[i].running && st.apps[i].launch_t < 1.0f)
                st.apps[i].launch_t = clampf(st.apps[i].launch_t + dt * 6.5f, 0.0f, 1.0f);
        }

        glDisable(GL_SCISSOR_TEST);
        glViewport(0, 0, (GLsizei)phys_w, (GLsizei)phys_h);
        glUseProgram(prog_wall);
        glUniform1i(glGetUniformLocation(prog_wall, "uBgTex"), 0);
        glDrawArrays(GL_TRIANGLE_STRIP, 0, 4);

        if (st.sw_morph < 0.95f) {
            DesktopState *d = &st.desks[st.active_desk];
            int apps[4]; Rect rects[4];
            int n = compute_tile_rects(d, st.vp_shift, apps, rects);
            if (n == 0) {
                float da = 1.0f - st.sw_morph;
                (void)da; /* clean wallpaper: no desktop shortcuts */
            }
            for (int i = 0; i < n; i++) {
                AppItem *a = &st.apps[apps[i]];
                float e = ease_out_cubic(a->launch_t);
                Rect r = {
                    lerpf(a->origin.x, rects[i].x, e), lerpf(a->origin.y, rects[i].y, e),
                    lerpf(a->origin.w, rects[i].w, e), lerpf(a->origin.h, rects[i].h, e)
                };
                if (!wl_mode) render_app_window(&st, prog_glass, prog_seg, apps[i], r, (1.0f - st.sw_morph) * (0.2f + 0.8f * e));
            }
        }

        if (wl_mode) {
            if (!g_bg_drawn) {
                glReadPixels(0, 0, (GLsizei)phys_w, (GLsizei)phys_h, GL_RGBA, GL_UNSIGNED_BYTE, fb_map[cur_fb]);
                wl_surface_set_buffer_transform(g_wlsurf, WL_OUTPUT_TRANSFORM_270);
                wl_surface_set_buffer_scale(g_wlsurf, 1);
                wl_surface_attach(g_wlsurf, g_wlbuf[cur_fb], 0, 0);
                wl_surface_damage_buffer(g_wlsurf, 0, 0, (int32_t)phys_w, (int32_t)phys_h);
                wl_surface_commit(g_wlsurf);
                g_bg_drawn = true;
            }
            bool anim_busy = (elapsed < 3.0f) || st.touch_down ||
                (fabsf(st.appbar_anim - (st.appbar_open ? 1.0f : 0.0f)) > 0.005f) ||
                (fabsf(st.taskbar_anim - (st.taskbar_open ? 1.0f : 0.0f)) > 0.005f) ||
                (fabsf(st.cpe_anim - (st.cpe_open ? 1.0f : 0.0f)) > 0.005f) ||
                (fabsf(st.kbd_anim - (st.kbd_open ? 1.0f : 0.0f)) > 0.005f) ||
                (fabsf(st.agent_anim - (st.agent_open ? 1.0f : 0.0f)) > 0.005f) ||
                (fabsf(st.sw_morph - (st.switcher_open ? 1.0f : 0.0f)) > 0.005f) ||
                (fabsf(st.split_overlay_anim - (st.drag_split_active ? 1.0f : 0.0f)) > 0.005f);
            wl_update_hud_input_region(&st, elapsed < 2.95f);
            if (!anim_busy && !g_hud_dirty) {
                wl_display_flush(g_wldpy);
                struct pollfd pfd = { wl_display_get_fd(g_wldpy), POLLIN, 0 };
                poll(&pfd, 1, 25);
                continue;
            }
            g_hud_dirty = false;
            glBlendFuncSeparate(GL_SRC_ALPHA, GL_ONE_MINUS_SRC_ALPHA, GL_ONE, GL_ONE_MINUS_SRC_ALPHA);
            glClearColor(0.0f, 0.0f, 0.0f, 0.0f);
            glClear(GL_COLOR_BUFFER_BIT);
        }
        if (st.split_overlay_anim > 0.01f) {
            float vh = LOGICAL_H - st.vp_shift;
            draw_box(prog_glass, (Rect){0.0f, 0.0f, LOGICAL_W, vh}, 0.0f, 0.0f, 0.0f, 0.0f, 0.86f * st.split_overlay_anim, 2.0f);
            DesktopState *d = &st.desks[st.active_desk];
            int total = desk_tile_count(d);
            float g = 22.0f, hw = (LOGICAL_W - 3.0f * g) * 0.5f, hh = (vh - 3.0f * g) * 0.5f;
            bool split_left = (total >= 2 && (d->left_cnt >= 2 || (st.hover_side == 0 && d->left_cnt == 1)));
            if (!split_left) {
                draw_box(prog_glass, (Rect){g, g, hw, vh - 2.0f * g}, 36.0f, 1.0f, 1.0f, 1.0f, (st.hover_side == 0 ? 0.95f : 0.45f) * st.split_overlay_anim, 0.0f);
            } else {
                draw_box(prog_glass, (Rect){g, g, hw, hh}, 32.0f, 1.0f, 1.0f, 1.0f, (st.hover_side == 0 && st.hover_slot == 0 ? 0.95f : 0.45f) * st.split_overlay_anim, 0.0f);
                draw_box(prog_glass, (Rect){g, 2.0f * g + hh, hw, hh}, 32.0f, 1.0f, 1.0f, 1.0f, (st.hover_side == 0 && st.hover_slot == 1 ? 0.95f : 0.45f) * st.split_overlay_anim, 0.0f);
            }
            bool split_right = (total >= 2 && (d->right_cnt >= 2 || (st.hover_side == 1 && d->right_cnt == 1)));
            if (!split_right) {
                draw_box(prog_glass, (Rect){2.0f * g + hw, g, hw, vh - 2.0f * g}, 36.0f, 1.0f, 1.0f, 1.0f, (st.hover_side == 1 ? 0.95f : 0.45f) * st.split_overlay_anim, 0.0f);
            } else {
                draw_box(prog_glass, (Rect){2.0f * g + hw, g, hw, hh}, 32.0f, 1.0f, 1.0f, 1.0f, (st.hover_side == 1 && st.hover_slot == 0 ? 0.95f : 0.45f) * st.split_overlay_anim, 0.0f);
                draw_box(prog_glass, (Rect){2.0f * g + hw, 2.0f * g + hh, hw, hh}, 32.0f, 1.0f, 1.0f, 1.0f, (st.hover_side == 1 && st.hover_slot == 1 ? 0.95f : 0.45f) * st.split_overlay_anim, 0.0f);
            }
            if (st.drag_app_idx >= 0) {
                Rect dr = {st.drag_x - 48.0f, st.drag_y - 48.0f, 96.0f, 96.0f};
                draw_box(prog_glass, dr, 26.0f, 1.0f, 1.0f, 1.0f, 0.96f, 0.0f);
                draw_app_icon(prog_seg, prog_glass, st.drag_app_idx, dr, 1.0f);
            }
        }

        if (st.sw_morph > 0.01f) {
            draw_box(prog_glass, (Rect){0.0f, 0.0f, LOGICAL_W, LOGICAL_H}, 0.0f, 0.0f, 0.0f, 0.0f, 0.48f * st.sw_morph, 2.0f);
            static const char *anames[8] = {"TERM","FILES","CHROME","MON","WIFI","BT","AUDIO","APPS"};
            for (int d = 0; d < st.desk_count; d++) {
                float cx = LOGICAL_W * 0.5f + ((float)st.desks[d].gx - st.sw_cam_x) * 840.0f;
                float cy = LOGICAL_H * 0.5f + ((float)st.desks[d].gy - st.sw_cam_y) * 510.0f;
                float sc = lerpf(1.25f, 1.0f, st.sw_morph);
                float cw = 680.0f * sc, ch = 400.0f * sc;
                Rect cr = {cx - cw * 0.5f, cy - ch * 0.5f, cw, ch};
                bool is_act = (d == st.active_desk);
                draw_box(prog_glass, cr, 38.0f, is_act ? 0.85f : 1.0f, is_act ? 0.96f : 1.0f, 1.0f, (is_act ? 1.0f : 0.90f) * st.sw_morph, 0.0f);
                char dlbl[24]; snprintf(dlbl, sizeof(dlbl), is_act ? "DESK %d *" : "DESK %d", d + 1);
                draw_vec_str_center(prog_seg, dlbl, cx, cr.y + 18.0f, 14.0f, 22.0f, 6.0f, 2.6f, is_act ? 0.45f : 0.94f, is_act ? 0.92f : 0.98f, 1.0f, st.sw_morph, -1.0f);
                int wapps[4]; Rect wrects[4];
                int wn = compute_tile_rects(&st.desks[d], 0.0f, wapps, wrects);
                if (wn > 0) {
                    float px = cr.x + 18.0f, py = cr.y + 52.0f, pw = cr.w - 36.0f, ph = cr.h - 68.0f;
                    float sx = pw / LOGICAL_W, sy = ph / LOGICAL_H;
                    for (int wi = 0; wi < wn; wi++) {
                        Rect mr = { px + wrects[wi].x * sx, py + wrects[wi].y * sy, wrects[wi].w * sx, wrects[wi].h * sy };
                        draw_box(prog_glass, mr, 16.0f, 0.08f, 0.12f, 0.18f, 0.90f * st.sw_morph, 0.0f);
                        float isz = fminf(mr.w, mr.h) * 0.46f;
                        if (isz > 96.0f) isz = 96.0f;
                        if (isz < 42.0f) isz = 42.0f;
                        Rect ir = { mr.x + (mr.w - isz) * 0.5f, mr.y + (mr.h - isz) * 0.5f - 14.0f, isz, isz };
                        draw_app_icon(prog_seg, prog_glass, wapps[wi], ir, st.sw_morph);
                        draw_vec_str_center(prog_seg, anames[wapps[wi] % 8], mr.x + mr.w * 0.5f, ir.y + ir.h + 8.0f, 11.0f, 16.0f, 4.0f, 2.2f, 0.95f, 0.98f, 1.0f, st.sw_morph, -1.0f);
                    }
                } else {
                    /* clean wallpaper card, no EMPTY text */
                }
            }
            Rect mb = {LOGICAL_W - 224.0f, 34.0f, 88.0f, 88.0f};
            draw_box(prog_glass, mb, 26.0f, 1.0f, 1.0f, 1.0f, 0.98f * st.sw_morph, 0.0f);
            draw_vec_glyph(prog_seg, '-', mb.x + 22.0f, mb.y + 22.0f, 44.0f, 44.0f, 4.5f, 0.98f, 0.36f, 0.36f, st.sw_morph, -1.0f);
            Rect pb = {LOGICAL_W - 122.0f, 34.0f, 88.0f, 88.0f};
            draw_box(prog_glass, pb, 26.0f, 1.0f, 1.0f, 1.0f, 0.98f * st.sw_morph, 0.0f);
            draw_vec_glyph(prog_seg, '+', pb.x + 22.0f, pb.y + 22.0f, 44.0f, 44.0f, 4.5f, 0.96f, 0.98f, 1.0f, st.sw_morph, -1.0f);
        }

        if (st.appbar_anim > 0.01f) {
            float ox = lerpf(-APPBAR_W - 24.0f, 0.0f, st.appbar_anim);
            const float bands[2][2] = { {0.0f, NOTCH_Y0}, {NOTCH_Y1, LOGICAL_H} };
            const float yoff[2] = { 0.0f, NOTCH_Y1 - NOTCH_Y0 };
            for (int b = 0; b < 2; b++) {
                g_clip_y0 = bands[b][0]; g_clip_y1 = bands[b][1];
                for (int i = 0; i < APP_COUNT; i++) {
                    Rect r = get_appbar_icon_rect(i, st.appbar_scroll);
                    r.y += yoff[b];
                    if (r.y + r.h < g_clip_y0 || r.y > g_clip_y1) continue;
                    r.x += ox;
                    draw_box(prog_glass, r, 26.0f, 1.0f, 1.0f, 1.0f, 0.98f * st.appbar_anim, 0.0f);
                    draw_app_icon(prog_seg, prog_glass, i, r, st.appbar_anim);
                }
            }
            g_clip_y0 = 0.0f; g_clip_y1 = LOGICAL_H;
        }

        if (st.agent_anim > 0.01f) {
            float ax = lerpf(-140.0f, 24.0f, st.agent_anim);
            draw_box(prog_glass, (Rect){ax, 24.0f, 110.0f, 110.0f}, 30.0f, 1.0f, 1.0f, 1.0f, 0.98f * st.agent_anim, 0.0f);
            draw_vec_glyph(prog_seg, '+', ax + 28.0f, 52.0f, 54.0f, 54.0f, 5.0f, 0.96f, 0.98f, 1.0f, st.agent_anim, -1.0f);
            if (0) {
            float bar_w = 280.0f * ((float)st.agent_pct / 100.0f);
            draw_box(prog_glass, (Rect){ax + 30.0f, 92.0f, bar_w, 12.0f}, 6.0f, 0.24f, 0.88f, 1.0f, 0.92f * st.agent_anim, 2.0f); }
        }

        if (st.cpe_anim > 0.01f) {
            float cx = lerpf(LOGICAL_W + 20.0f, LOGICAL_W - 356.0f, st.cpe_anim);
            for (int b = 0; b < 3; b++) {
                Rect r = {cx + b * 114.0f, 22.0f, 106.0f, 78.0f};
                draw_box(prog_glass, r, 24.0f, 1.0f, 1.0f, 1.0f, 0.98f * st.cpe_anim, 0.0f);
                draw_ctrl_icon(prog_seg, prog_glass, 4 + b, r, 0.96f, 0.98f, 1.0f, st.cpe_anim);
            }
        }

        if (st.kbd_anim > 0.01f) {
            float kh = 600.0f;
            float ky = lerpf(LOGICAL_H + 20.0f, LOGICAL_H - kh - st.vp_shift, st.kbd_anim);
            draw_box(prog_glass, (Rect){10.0f, ky, LOGICAL_W - 20.0f, kh - 8.0f}, 34.0f, 1.0f, 1.0f, 1.0f, 0.96f * st.kbd_anim, 0.0f);
            float fl_a = 0.0f;
            if (g_kbd_fl_r >= 0 && frame_start >= g_kbd_fl_ms && (frame_start - g_kbd_fl_ms) < 200) {
                fl_a = 1.0f - (float)(frame_start - g_kbd_fl_ms) / 200.0f;
                g_hud_dirty = true;
            }
            for (int row = 0; row < 5; row++) {
                int cols = KBD_COLS[row];
                float gap = 14.0f;
                float kw = (LOGICAL_W - 48.0f - gap * (float)(cols - 1)) / (float)cols;
                float kh_key = 102.0f;
                float ry = ky + 16.0f + row * 114.0f;
                for (int c = 0; c < cols; c++) {
                    Rect kr = {24.0f + c * (kw + gap), ry, kw, kh_key};
                    bool mod_on = (row == 2 && c == 0 && g_kbd_caps) || (row == 3 && c == 0 && g_kbd_shift) || (row == 4 && c == 0 && g_kbd_ctrl) || (row == 4 && c == 1 && g_kbd_alt);
                    float glow = (row == g_kbd_fl_r && c == g_kbd_fl_c) ? fl_a : 0.0f;
                    if (mod_on && glow < 0.85f) glow = 0.85f;
                    draw_box(prog_glass, kr, 18.0f, 1.0f, 1.0f, 1.0f, (glow > 0.05f ? 0.99f : 0.92f) * st.kbd_anim, 0.0f);
                    if (glow > 0.02f) {
                        float ga = glow * st.kbd_anim;
                        float gr = mod_on ? 0.28f : 0.40f, gg = mod_on ? 0.92f : 0.94f, gb = 1.00f;
                        draw_seg(prog_seg, kr.x + 8.0f, kr.y + 2.0f, kr.x + kr.w - 8.0f, kr.y + 2.0f, 4.0f, gr, gg, gb, ga, -1.0f);
                        draw_seg(prog_seg, kr.x + 8.0f, kr.y + kr.h - 2.0f, kr.x + kr.w - 8.0f, kr.y + kr.h - 2.0f, 4.0f, gr, gg, gb, ga, -1.0f);
                        draw_seg(prog_seg, kr.x + 2.0f, kr.y + 8.0f, kr.x + 2.0f, kr.y + kr.h - 8.0f, 4.0f, gr, gg, gb, ga, -1.0f);
                        draw_seg(prog_seg, kr.x + kr.w - 2.0f, kr.y + 8.0f, kr.x + kr.w - 2.0f, kr.y + kr.h - 8.0f, 4.0f, gr, gg, gb, ga, -1.0f);
                    }
                    const char *lbl = g_kbd_shift ? KBD_LBL_SHF[row][c] : KBD_LBL[row][c];
                    if (lbl && lbl[0]) {
                        float gw = (strlen(lbl) > 1) ? 16.0f : 24.0f;
                        float gh = (strlen(lbl) > 1) ? 26.0f : 34.0f;
                        draw_vec_str_center(prog_seg, lbl, kr.x + kr.w * 0.5f, kr.y + (kr.h - gh) * 0.5f,
                                            gw, gh, 5.0f, 2.4f, 0.96f, 0.98f, 1.0f, st.kbd_anim, -1.0f);
                    }
                }
            }
        }

        if (st.taskbar_anim > 0.01f) {
            float ty = lerpf(LOGICAL_H + 16.0f, LOGICAL_H - TASKBAR_H + 12.0f, st.taskbar_anim);
            float bx = 36.0f;
            for (int i = 0; i < APP_COUNT; i++) {
                if (!st.apps[i].running) continue;
                Rect r = {bx, ty, 92.0f, 92.0f};
                draw_box(prog_glass, r, 26.0f, 1.0f, 1.0f, 1.0f, 0.98f * st.taskbar_anim, 0.0f);
                draw_app_icon(prog_seg, prog_glass, i, r, st.taskbar_anim);
                draw_box(prog_glass, (Rect){bx + 38.0f, ty + 96.0f, 16.0f, 6.0f}, 3.0f, 0.95f, 0.97f, 1.0f, 0.95f * st.taskbar_anim, 2.0f);
                bx += 108.0f;
            }
            const float ccx[4] = { LOGICAL_W - 456.0f, LOGICAL_W - 348.0f, LOGICAL_W - 240.0f, LOGICAL_W - 132.0f };
            const float ccc[4][3] = {
                {0.25f, st.wifi_on ? 0.90f : 0.45f, 1.0f},
                {0.35f, 0.62f, st.bt_on ? 1.0f : 0.45f},
                {st.torch_on ? 1.0f : 0.72f, st.torch_on ? 0.86f : 0.72f, 0.30f},
                {0.98f, 0.30f, 0.34f}
            };
            const float ex_x[3] = { LOGICAL_W - 780.0f, LOGICAL_W - 672.0f, LOGICAL_W - 564.0f };
            const float ex_c[3][3] = { {1.00f, 0.86f, 0.28f}, {0.26f, 0.92f, 0.84f}, {0.66f, 0.62f, 1.00f} };
            for (int e = 0; e < 3; e++) {
                Rect er = {ex_x[e], ty, 92.0f, 92.0f};
                float ecx = er.x + er.w * 0.5f, ecy = er.y + er.h * 0.5f;
                float cr = ex_c[e][0], cg = ex_c[e][1], cb = ex_c[e][2], ta = st.taskbar_anim;
                draw_box(prog_glass, er, 26.0f, 1.0f, 1.0f, 1.0f, 0.98f * ta, 0.0f);
                if (e == 0) {
                    draw_arc(prog_seg, ecx, ecy, 11.0f, 0.0f, 6.283f, 10, 3.0f, cr, cg, cb, ta);
                    for (int ry = 0; ry < 8; ry++) {
                        float ra = (float)ry * 0.7854f;
                        draw_seg(prog_seg, ecx + cosf(ra)*17.0f, ecy + sinf(ra)*17.0f, ecx + cosf(ra)*24.0f, ecy + sinf(ra)*24.0f, 2.8f, cr, cg, cb, ta, -1.0f);
                    }
                } else if (e == 1) {
                    draw_box(prog_glass, (Rect){ecx - 22.0f, ecy - 8.0f, 10.0f, 16.0f}, 3.0f, cr, cg, cb, ta, 2.0f);
                    draw_seg(prog_seg, ecx - 12.0f, ecy - 8.0f, ecx + 1.0f, ecy - 18.0f, 3.0f, cr, cg, cb, ta, -1.0f);
                    draw_seg(prog_seg, ecx - 12.0f, ecy + 8.0f, ecx + 1.0f, ecy + 18.0f, 3.0f, cr, cg, cb, ta, -1.0f);
                    draw_seg(prog_seg, ecx + 1.0f, ecy - 18.0f, ecx + 1.0f, ecy + 18.0f, 3.0f, cr, cg, cb, ta, -1.0f);
                    draw_arc(prog_seg, ecx + 3.0f, ecy, 11.0f, -0.85f, 0.85f, 5, 3.0f, cr, cg, cb, ta);
                    draw_arc(prog_seg, ecx + 3.0f, ecy, 19.0f, -0.85f, 0.85f, 6, 3.0f, cr, cg, cb, ta);
                } else {
                    draw_seg(prog_seg, ecx - 22.0f, ecy - 17.0f, ecx + 22.0f, ecy - 17.0f, 3.0f, cr, cg, cb, ta, -1.0f);
                    draw_seg(prog_seg, ecx + 22.0f, ecy - 17.0f, ecx + 22.0f, ecy + 10.0f, 3.0f, cr, cg, cb, ta, -1.0f);
                    draw_seg(prog_seg, ecx + 22.0f, ecy + 10.0f, ecx - 22.0f, ecy + 10.0f, 3.0f, cr, cg, cb, ta, -1.0f);
                    draw_seg(prog_seg, ecx - 22.0f, ecy + 10.0f, ecx - 22.0f, ecy - 17.0f, 3.0f, cr, cg, cb, ta, -1.0f);
                    draw_seg(prog_seg, ecx, ecy + 10.0f, ecx, ecy + 19.0f, 3.0f, cr, cg, cb, ta, -1.0f);
                    draw_seg(prog_seg, ecx - 12.0f, ecy + 19.0f, ecx + 12.0f, ecy + 19.0f, 3.2f, cr, cg, cb, ta, -1.0f);
                }
            }
            for (int k = 0; k < 4; k++) {
                Rect r = {ccx[k], ty, 92.0f, 92.0f};
                draw_box(prog_glass, r, 26.0f, 1.0f, 1.0f, 1.0f, 0.98f * st.taskbar_anim, 0.0f);
                draw_ctrl_icon(prog_seg, prog_glass, k, r, ccc[k][0], ccc[k][1], ccc[k][2], st.taskbar_anim);
            }
        }

        if (0 && st.cur_vis) {
            draw_box(prog_glass, (Rect){st.cur_x - 16.0f, st.cur_y - 16.0f, 32.0f, 32.0f}, 16.0f, 1.0f, 1.0f, 1.0f, 0.98f, 0.0f);
        }
        if (pwr_held && (frame_start - pwr_down_ms) >= 250) {
            float prog = clampf((float)(frame_start - pwr_down_ms) / 4800.0f, 0.0f, 1.0f);
            int rem = 5 - (int)((frame_start - pwr_down_ms) / 1000);
            if (rem < 1) rem = 1;
            char plbl[32]; snprintf(plbl, sizeof(plbl), "POWER OFF IN %d", rem);
            Rect pr = {LOGICAL_W * 0.5f - 260.0f, 36.0f, 520.0f, 108.0f};
            draw_box(prog_glass, pr, 28.0f, 1.0f, 1.0f, 1.0f, 0.96f, 0.0f);
            draw_vec_str_center(prog_seg, plbl, LOGICAL_W * 0.5f, 56.0f, 18.0f, 28.0f, 6.0f, 2.4f, 0.98f, 0.34f, 0.34f, 1.0f, -1.0f);
            draw_box(prog_glass, (Rect){pr.x + 36.0f, pr.y + 78.0f, (pr.w - 72.0f) * prog, 12.0f}, 6.0f, 0.98f, 0.28f, 0.30f, 0.95f, 2.0f);
        }
        if (elapsed < 2.9f) render_arch_rudra_boot(prog_glass, prog_seg, elapsed);

        glFinish();
        if (!wl_mode) glReadPixels(0, 0, (GLsizei)phys_w, (GLsizei)phys_h, GL_RGBA, GL_UNSIGNED_BYTE, fb_map[cur_fb]);
        if (wl_mode) {
            glReadPixels(0, 0, (GLsizei)phys_w, (GLsizei)phys_h, GL_RGBA, GL_UNSIGNED_BYTE, g_hudmap[cur_fb]);
            wl_surface_set_buffer_transform(g_hudsurf, WL_OUTPUT_TRANSFORM_270);
            wl_surface_set_buffer_scale(g_hudsurf, 1);
            wl_surface_attach(g_hudsurf, g_hudbuf[cur_fb], 0, 0);
            wl_surface_damage_buffer(g_hudsurf, 0, 0, (int32_t)phys_w, (int32_t)phys_h);
            wl_surface_commit(g_hudsurf);
            wl_display_flush(g_wldpy);
        } else {
            drmModeSetCrtc(kms_fd, crtc_id, fb_id[cur_fb], 0, 0, &conn->connector_id, 1, &mode);
            drmModeDirtyFB(kms_fd, fb_id[cur_fb], NULL, 0);
        }
        cur_fb ^= 1;

        uint64_t spent = now_ms() - frame_start;
        bool hot = st.touch_down || elapsed < 3.0f || pwr_held || (frame_start - st.last_input_ms < 1500);
        uint64_t target = hot ? 14 : 45;
        if (spent < target) usleep((useconds_t)((target - spent) * 1000));
    }

    for (int b = 0; b < 2; b++) munmap(fb_map[b], fb_size[b]);
    if (tdev) libevdev_free(tdev);
    if (tfd >= 0) close(tfd);
    if (pdev) libevdev_free(pdev);
    if (pfd >= 0) close(pfd);
    return 0;
}

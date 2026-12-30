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
#include <pthread.h>
#include <pty.h>
#include <sys/mman.h>
#include <sys/ioctl.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <linux/input.h>

#include <xf86drm.h>
#include <xf86drmMode.h>
#include <gbm.h>
#include <EGL/egl.h>
#include <GLES3/gl3.h>
#include <libevdev-1.0/libevdev/libevdev.h>

#define LOGICAL_W 2340.0f
#define LOGICAL_H 1080.0f
#define VID_W 1280
#define VID_H 590
#define APP_COUNT 11
#define MAX_DESKS 16
#define EDGE_BAND 56.0f
#define APPBAR_W 124.0f
#define TASKBAR_H 124.0f
#define NOTCH_Y0 415.0f
#define NOTCH_Y1 665.0f
#define SPLIT_GAP 14.0f
#define TERM_LINES 14
#define TERM_COLS 64

typedef struct { float x, y, w, h; } Rect;

typedef struct {
    const char *name;
    const char *url;
    char tag;
    float r, g, b;
    bool running;
    Rect origin;
    float launch_t;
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

    int desk_count;
    int active_desk;
    float sw_cam_x, sw_cam_y;
    float sw_last_x, sw_last_y;
    bool sw_dragged;
    float sw_morph;
    float appbar_scroll;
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
    int hover_side;
    int hover_slot;

    /* Touch & Clean Small Cursor */
    bool touch_down;
    float td_x, td_y;
    float tx, ty;
    float cur_x, cur_y;
    bool cur_vis;
    uint64_t td_ms;
    bool edge_consumed;
    uint64_t last_toggle_ms;
    int hold_taskbar_app;

    /* Real Arch Linux PTY Terminal State */
    int pty_fd;
    pid_t pty_pid;
    char term_buf[TERM_LINES][TERM_COLS + 1];
    int term_row;
    int term_col;

    bool torch_on;
    bool wifi_on;
    bool bt_on;
    AppItem apps[APP_COUNT];
    DesktopState desks[MAX_DESKS];
} ShellState;

static volatile sig_atomic_t g_quit = 0;
static void on_sig(int s) { (void)s; g_quit = 1; }

/* 60 FPS Live Video Wallpaper Double Buffer */
static uint8_t *g_vid_buf = NULL;
static bool g_vid_dirty = false;
static pthread_mutex_t g_vid_mtx = PTHREAD_MUTEX_INITIALIZER;

static void *video_wallpaper_thread(void *arg) {
    (void)arg;
    const size_t fsz = (size_t)VID_W * (size_t)VID_H * 4ULL;
    uint8_t *tmp = malloc(fsz);
    if (!tmp) return NULL;

    FILE *rf = fopen("/usr/share/m21-liquid-os/wallpaper.rgba", "rb");
    if (rf) {
        if (fread(tmp, 1, fsz, rf) == fsz) {
            pthread_mutex_lock(&g_vid_mtx);
            memcpy(g_vid_buf, tmp, fsz);
            g_vid_dirty = true;
            pthread_mutex_unlock(&g_vid_mtx);
        }
        fclose(rf);
    }

    while (!g_quit) {
        if (access("/usr/share/m21-liquid-os/wallpaper.mp4", R_OK) != 0) {
            usleep(500000);
            continue;
        }
        FILE *fp = popen("ffmpeg -loglevel quiet -re -stream_loop -1 -i /usr/share/m21-liquid-os/wallpaper.mp4 -f rawvideo -pix_fmt rgba -s 1280x590 -", "r");
        if (!fp) { usleep(1000000); continue; }
        while (!g_quit) {
            size_t got = 0;
            while (got < fsz && !g_quit) {
                size_t n = fread(tmp + got, 1, fsz - got, fp);
                if (n == 0) break;
                got += n;
            }
            if (got != fsz) break;
            pthread_mutex_lock(&g_vid_mtx);
            memcpy(g_vid_buf, tmp, fsz);
            g_vid_dirty = true;
            pthread_mutex_unlock(&g_vid_mtx);
        }
        pclose(fp);
        usleep(200000);
    }
    free(tmp);
    return NULL;
}

static uint64_t now_ms(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000ULL + (uint64_t)ts.tv_nsec / 1000000ULL;
}

static float clampf(float v, float lo, float hi) { return v < lo ? lo : (v > hi ? hi : v); }
static float lerpf(float a, float b, float t) { return a + (b - a) * t; }
static float ease_out_cubic(float t) { float u = 1.0f - clampf(t, 0.0f, 1.0f); return 1.0f - u * u * u; }

static void term_spawn(ShellState *st) {
    if (st->pty_fd >= 0) return;
    int master = -1;
    pid_t pid = forkpty(&master, NULL, NULL, NULL);
    if (pid == 0) {
        setenv("TERM", "dumb", 1);
        execl("/bin/bash", "bash", "-l", (char *)NULL);
        _exit(127);
    } else if (pid > 0) {
        fcntl(master, F_SETFL, O_NONBLOCK);
        st->pty_fd = master;
        st->pty_pid = pid;
        const char *init_cmd = "uname -r && df -h / | tail -n 1\n";
        ssize_t r = write(master, init_cmd, strlen(init_cmd));
        (void)r;
    }
}

static void term_poll(ShellState *st) {
    if (st->pty_fd < 0) return;
    char buf[512];
    ssize_t n = read(st->pty_fd, buf, sizeof(buf));
    if (n <= 0) return;
    for (ssize_t i = 0; i < n; i++) {
        char c = buf[i];
        if (c == '\r') { st->term_col = 0; continue; }
        if (c == '\n') {
            if (st->term_row < TERM_LINES - 1) st->term_row++;
            else {
                memmove(st->term_buf[0], st->term_buf[1], (size_t)(TERM_LINES - 1) * (TERM_COLS + 1));
                memset(st->term_buf[TERM_LINES - 1], 0, TERM_COLS + 1);
            }
            st->term_col = 0;
            continue;
        }
        if (c >= 32 && c <= 126) {
            if (st->term_col >= TERM_COLS) {
                if (st->term_row < TERM_LINES - 1) st->term_row++;
                else {
                    memmove(st->term_buf[0], st->term_buf[1], (size_t)(TERM_LINES - 1) * (TERM_COLS + 1));
                    memset(st->term_buf[TERM_LINES - 1], 0, TERM_COLS + 1);
                }
                st->term_col = 0;
            }
            st->term_buf[st->term_row][st->term_col++] = c;
            st->term_buf[st->term_row][st->term_col] = '\0';
        }
    }
}

static void term_send(ShellState *st, const char *s) {
    if (st->pty_fd < 0) term_spawn(st);
    if (st->pty_fd >= 0) {
        ssize_t r = write(st->pty_fd, s, strlen(s));
        (void)r;
    }
}

static Rect get_appbar_icon_rect(int idx, float scroll_y) {
    float y = (idx < 3) ? (26.0f + idx * 108.0f) : (NOTCH_Y1 + 18.0f + (idx - 3) * 108.0f - scroll_y);
    return (Rect){16.0f, y, 92.0f, 92.0f};
}

static void init_state(ShellState *st) {
    memset(st, 0, sizeof(*st));
    st->pty_fd = -1;
    const char *names[APP_COUNT] = {
        "Chromium", "Google", "Gemini", "YouTube", "Gmail",
        "Drive", "Docs", "Sheets", "GitHub", "Files", "Terminal"
    };
    const char *urls[APP_COUNT] = {
        "https://google.com", "https://google.com", "https://gemini.google.com",
        "https://youtube.com", "https://mail.google.com", "https://drive.google.com",
        "https://docs.google.com", "https://sheets.google.com", "https://github.com",
        NULL, NULL
    };
    const char tags[APP_COUNT] = { 'C','G','A','Y','M','D','D','S','H','F','T' };
    const float cols[APP_COUNT][3] = {
        {0.24f, 0.58f, 0.98f}, {0.95f, 0.30f, 0.25f}, {0.52f, 0.42f, 0.98f},
        {0.96f, 0.16f, 0.22f}, {0.92f, 0.28f, 0.24f}, {0.18f, 0.76f, 0.48f},
        {0.26f, 0.54f, 0.96f}, {0.16f, 0.72f, 0.40f}, {0.82f, 0.86f, 0.92f},
        {0.96f, 0.72f, 0.20f}, {0.18f, 0.88f, 0.74f}
    };
    for (int i = 0; i < APP_COUNT; i++) {
        st->apps[i].name = names[i];
        st->apps[i].url = urls[i];
        st->apps[i].tag = tags[i];
        st->apps[i].r = cols[i][0];
        st->apps[i].g = cols[i][1];
        st->apps[i].b = cols[i][2];
        st->apps[i].origin = get_appbar_icon_rect(i, 0.0f);
    }
    const float dpos[5][2] = { {0.0f,0.0f}, {1.0f,0.0f}, {0.0f,1.0f}, {-1.0f,0.0f}, {0.0f,-1.0f} };
    st->desk_count = 5;
    for (int d = 0; d < MAX_DESKS; d++) {
        st->desks[d].left_apps[0] = st->desks[d].left_apps[1] = -1;
        st->desks[d].right_apps[0] = st->desks[d].right_apps[1] = -1;
        if (d < 5) { st->desks[d].gx = dpos[d][0]; st->desks[d].gy = dpos[d][1]; }
    }
    st->active_desk = 0;
    st->agent_pct = 82;
    st->wifi_on = true;
    st->bt_on = true;
    st->hold_taskbar_app = -1;
    st->drag_app_idx = -1;
    st->cur_x = LOGICAL_W * 0.5f;
    st->cur_y = LOGICAL_H * 0.5f;
}

static void clamp_switcher_camera(ShellState *st) {
    float min_x = 0.0f, max_x = 0.0f, min_y = 0.0f, max_y = 0.0f;
    for (int d = 0; d < st->desk_count; d++) {
        if (st->desks[d].gx < min_x) min_x = st->desks[d].gx;
        if (st->desks[d].gx > max_x) max_x = st->desks[d].gx;
        if (st->desks[d].gy < min_y) min_y = st->desks[d].gy;
        if (st->desks[d].gy > max_y) max_y = st->desks[d].gy;
    }
    st->sw_cam_x = clampf(st->sw_cam_x, min_x, max_x);
    st->sw_cam_y = clampf(st->sw_cam_y, min_y, max_y);
}

static void add_new_desktop(ShellState *st) {
    if (st->desk_count >= MAX_DESKS) return;
    const float extra[11][2] = {
        {1.0f,-1.0f}, {1.0f,1.0f}, {-1.0f,1.0f}, {-1.0f,-1.0f},
        {2.0f,0.0f}, {-2.0f,0.0f}, {0.0f,2.0f}, {0.0f,-2.0f},
        {2.0f,-1.0f}, {2.0f,1.0f}, {-2.0f,1.0f}
    };
    int idx = st->desk_count, e = idx - 5;
    st->desks[idx].gx = extra[e][0];
    st->desks[idx].gy = extra[e][1];
    st->desks[idx].left_cnt = st->desks[idx].right_cnt = 0;
    st->desks[idx].left_apps[0] = st->desks[idx].left_apps[1] = -1;
    st->desks[idx].right_apps[0] = st->desks[idx].right_apps[1] = -1;
    st->desk_count++;
    st->sw_cam_x = st->desks[idx].gx;
    st->sw_cam_y = st->desks[idx].gy;
    clamp_switcher_camera(st);
}

static int desk_tile_count(const DesktopState *d) { return d->left_cnt + d->right_cnt; }

static void desk_remove_app(DesktopState *d, int app_idx) {
    for (int i = 0; i < d->left_cnt; i++) {
        if (d->left_apps[i] == app_idx) {
            if (i == 0 && d->left_cnt == 2) d->left_apps[0] = d->left_apps[1];
            d->left_cnt--; d->left_apps[d->left_cnt] = -1; break;
        }
    }
    for (int i = 0; i < d->right_cnt; i++) {
        if (d->right_apps[i] == app_idx) {
            if (i == 0 && d->right_cnt == 2) d->right_apps[0] = d->right_apps[1];
            d->right_cnt--; d->right_apps[d->right_cnt] = -1; break;
        }
    }
    if (d->left_cnt == 0 && d->right_cnt == 2) {
        d->left_apps[0] = d->right_apps[0]; d->left_cnt = 1;
        d->right_apps[0] = d->right_apps[1]; d->right_apps[1] = -1; d->right_cnt = 1;
    } else if (d->right_cnt == 0 && d->left_cnt == 2) {
        d->right_apps[0] = d->left_apps[1]; d->right_cnt = 1;
        d->left_apps[1] = -1; d->left_cnt = 1;
    } else if (d->left_cnt == 0 && d->right_cnt == 1) {
        d->left_apps[0] = d->right_apps[0]; d->left_cnt = 1;
        d->right_apps[0] = -1; d->right_cnt = 0;
    }
}

static void desk_launch_app(ShellState *st, int app_idx, Rect origin) {
    if (app_idx < 0 || app_idx >= APP_COUNT) return;
    DesktopState *d = &st->desks[st->active_desk];
    st->apps[app_idx].running = true;
    st->apps[app_idx].origin = origin;
    st->apps[app_idx].launch_t = 0.0f;
    if (app_idx == 10) term_spawn(st); /* Real Arch Linux bash PTY */
    else if (app_idx == 9) term_send(st, "ls -lh /home\n"); /* Real Files view */
    for (int i = 0; i < d->left_cnt; i++) if (d->left_apps[i] == app_idx) return;
    for (int i = 0; i < d->right_cnt; i++) if (d->right_apps[i] == app_idx) return;
    if (desk_tile_count(d) <= 1) { d->left_apps[0] = app_idx; d->left_cnt = 1; d->right_cnt = 0; }
    else { d->left_apps[0] = app_idx; }
}

static void desk_drop_split(ShellState *st, int app_idx, int side, int slot) {
    if (app_idx < 0 || app_idx >= APP_COUNT) return;
    DesktopState *d = &st->desks[st->active_desk];
    st->apps[app_idx].running = true;
    st->apps[app_idx].launch_t = 0.25f;
    int prev_total = desk_tile_count(d);
    bool already_in = false;
    for (int i = 0; i < d->left_cnt; i++) if (d->left_apps[i] == app_idx) already_in = true;
    for (int i = 0; i < d->right_cnt; i++) if (d->right_apps[i] == app_idx) already_in = true;
    if (already_in && prev_total > 1) { desk_remove_app(d, app_idx); prev_total = desk_tile_count(d); }

    if (prev_total == 0) {
        if (side == 0) { d->left_apps[0] = app_idx; d->left_cnt = 1; }
        else           { d->right_apps[0] = app_idx; d->right_cnt = 1; }
        return;
    }
    if (prev_total == 1) {
        int existing = (d->left_cnt == 1) ? d->left_apps[0] : d->right_apps[0];
        if (existing == app_idx) {
            d->left_cnt = d->right_cnt = 0;
            if (side == 0) { d->left_apps[0] = app_idx; d->left_cnt = 1; }
            else           { d->right_apps[0] = app_idx; d->right_cnt = 1; }
            return;
        }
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
    float half_w = (LOGICAL_W - 3.0f * g) * 0.5f, lx = g, rx = g * 2.0f + half_w;
    if (d->left_cnt == 1) {
        out_apps[n] = d->left_apps[0]; out_rects[n] = (Rect){lx, g, half_w, vh - 2.0f * g}; n++;
    } else if (d->left_cnt == 2) {
        float hh = (vh - 3.0f * g) * 0.5f;
        out_apps[n] = d->left_apps[0]; out_rects[n] = (Rect){lx, g, half_w, hh}; n++;
        out_apps[n] = d->left_apps[1]; out_rects[n] = (Rect){lx, g * 2.0f + hh, half_w, hh}; n++;
    }
    if (d->right_cnt == 1) {
        out_apps[n] = d->right_apps[0]; out_rects[n] = (Rect){rx, g, half_w, vh - 2.0f * g}; n++;
    } else if (d->right_cnt == 2) {
        float hh = (vh - 3.0f * g) * 0.5f;
        out_apps[n] = d->right_apps[0]; out_rects[n] = (Rect){rx, g, half_w, hh}; n++;
        out_apps[n] = d->right_apps[1]; out_rects[n] = (Rect){rx, g * 2.0f + hh, half_w, hh}; n++;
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
    if (st->edge_consumed) return;
    if (tms - st->last_toggle_ms < 220) return;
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
        st->sw_cam_x = st->desks[st->active_desk].gx;
        st->sw_cam_y = st->desks[st->active_desk].gy;
        clamp_switcher_camera(st);
        st->edge_consumed = true; st->last_toggle_ms = tms; return;
    }
}

static void handle_kbd_tap(ShellState *st, float x, float y) {
    float kh = 520.0f;
    float ky = LOGICAL_H - kh - st->vp_shift;
    if (y < ky || y > ky + kh) return;
    static const char *rows[6] = {
        "\x1b" "1234567890-=\x7f",
        "`1234567890-=\x7f",
        "\tqwertyuiop[]\\",
        "asdfghjkl;'\n\n",
        "zxcvbnm,./\n\n",
        "         "
    };
    const int row_cols[6] = { 14, 14, 14, 13, 12, 9 };
    for (int row = 0; row < 6; row++) {
        int cols = row_cols[row];
        float gap = 10.0f;
        float kw = (LOGICAL_W - 64.0f - gap * (float)(cols - 1)) / (float)cols;
        float kh_key = (row == 0) ? 58.0f : 72.0f;
        float ry = ky + 18.0f + (row == 0 ? 0.0f : (68.0f + (row - 1) * 84.0f));
        if (y >= ry && y <= ry + kh_key) {
            int c = (int)((x - 32.0f) / (kw + gap));
            if (c >= 0 && c < cols) {
                char out[2] = { rows[row][c], '\0' };
                if (row == 5 && c == 4) out[0] = ' ';
                term_send(st, out);
            }
            return;
        }
    }
}

static void handle_tap(ShellState *st, float x, float y) {
    if (st->switcher_open) {
        Rect plus_btn = {LOGICAL_W - 122.0f, 34.0f, 88.0f, 88.0f};
        if (pt_in_rect(x, y, plus_btn)) { add_new_desktop(st); return; }
        for (int d = 0; d < st->desk_count; d++) {
            float cx = LOGICAL_W * 0.5f + (st->desks[d].gx - st->sw_cam_x) * 840.0f;
            float cy = LOGICAL_H * 0.5f + (st->desks[d].gy - st->sw_cam_y) * 510.0f;
            Rect card = {cx - 340.0f, cy - 200.0f, 680.0f, 400.0f};
            if (pt_in_rect(x, y, card)) { st->active_desk = d; st->switcher_open = false; return; }
        }
        return;
    }
    if (st->kbd_open && y >= LOGICAL_H - 520.0f - st->vp_shift && y < LOGICAL_H - st->vp_shift) {
        handle_kbd_tap(st, x, y);
        return;
    }
    if (st->cpe_open && y >= 20.0f && y <= 104.0f && x >= LOGICAL_W - 360.0f) {
        if (x >= LOGICAL_W - 130.0f) term_send(st, "\n"); /* Enter key */
        return;
    }
    if (st->appbar_open && x < APPBAR_W + 16.0f) {
        for (int i = 0; i < APP_COUNT; i++) {
            Rect r = get_appbar_icon_rect(i, st->appbar_scroll);
            if (r.y + r.h > 0.0f && r.y < LOGICAL_H && pt_in_rect(x, y, r)) {
                desk_launch_app(st, i, r);
                st->appbar_open = false;
                return;
            }
        }
    }
    if (st->taskbar_open && y > LOGICAL_H - TASKBAR_H) {
        int tapp = find_taskbar_app_at(st, x, y);
        if (tapp >= 0) {
            Rect org = {36.0f + tapp * 108.0f, LOGICAL_H - TASKBAR_H + 12.0f, 92.0f, 92.0f};
            desk_launch_app(st, tapp, org);
            return;
        }
        Rect cc_wifi  = {LOGICAL_W - 456.0f, LOGICAL_H - TASKBAR_H + 12.0f, 92.0f, 92.0f};
        Rect cc_bt    = {LOGICAL_W - 348.0f, LOGICAL_H - TASKBAR_H + 12.0f, 92.0f, 92.0f};
        Rect cc_torch = {LOGICAL_W - 240.0f, LOGICAL_H - TASKBAR_H + 12.0f, 92.0f, 92.0f};
        Rect cc_reb   = {LOGICAL_W - 132.0f, LOGICAL_H - TASKBAR_H + 12.0f, 92.0f, 92.0f};
        if (pt_in_rect(x, y, cc_wifi))  { st->wifi_on = !st->wifi_on; int r = system(st->wifi_on ? "nmcli radio wifi on &" : "nmcli radio wifi off &"); (void)r; return; }
        if (pt_in_rect(x, y, cc_bt))    { st->bt_on = !st->bt_on; return; }
        if (pt_in_rect(x, y, cc_torch)) { toggle_torch_hw(st); return; }
        if (pt_in_rect(x, y, cc_reb))   { int r = system("systemctl reboot &"); (void)r; return; }
    }
    DesktopState *d = &st->desks[st->active_desk];
    int apps[4]; Rect rects[4];
    int n = compute_tile_rects(d, st->vp_shift, apps, rects);
    for (int i = 0; i < n; i++) {
        Rect close_btn = {rects[i].x + rects[i].w - 68.0f, rects[i].y + 14.0f, 54.0f, 54.0f};
        if (pt_in_rect(x, y, close_btn)) {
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
"  float sharpRim = smoothstep(-2.6, -0.3, d);\n"
"  vec2 dir = normalize(px - ctr + vec2(0.0001));\n"
"  if (uMode < 0.5) {\n"
"    vec2 ruv = clamp(luv - dir * rim * 0.018, vec2(0.002), vec2(0.998));\n"
"    vec2 s = vec2(0.0038, 0.0075);\n"
"    vec3 blur = (texture(uBgTex, ruv + vec2(-s.x,-s.y)).rgb + texture(uBgTex, ruv + vec2(0.0,-s.y)).rgb +\n"
"                 texture(uBgTex, ruv + vec2( s.x,-s.y)).rgb + texture(uBgTex, ruv + vec2(-s.x,0.0)).rgb +\n"
"                 texture(uBgTex, ruv).rgb * 2.0 + texture(uBgTex, ruv + vec2(s.x,0.0)).rgb +\n"
"                 texture(uBgTex, ruv + vec2(-s.x, s.y)).rgb + texture(uBgTex, ruv + vec2(0.0, s.y)).rgb +\n"
"                 texture(uBgTex, ruv + vec2( s.x, s.y)).rgb) / 10.0;\n"
"    float rCh = texture(uBgTex, clamp(ruv + dir * rim * 0.004, 0.002, 0.998)).r;\n"
"    float bCh = texture(uBgTex, clamp(ruv - dir * rim * 0.004, 0.002, 0.998)).b;\n"
"    vec3 refr = mix(blur, vec3(rCh, blur.g, bCh), rim * 0.55);\n"
"    float specTL = pow(clamp(1.0 - length(local - vec2(0.16, 0.14)), 0.0, 1.0), 3.0);\n"
"    float specBR = pow(clamp(1.0 - length(local - vec2(0.86, 0.88)), 0.0, 1.0), 4.0);\n"
"    vec3 col = refr * 1.06 + vec3(1.0) * (sharpRim * 0.42 + rim * 0.10 + specTL * 0.24 + specBR * 0.14);\n"
"    oCol = vec4(col.b, col.g, col.r, uTint.a * mask);\n"
"  } else {\n"
"    vec3 bg = texture(uBgTex, luv).rgb * 0.14 + vec3(0.05, 0.06, 0.08);\n"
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
"  float core = 1.0 - smoothstep(-1.5, 1.5, d);\n"
"  float glow = exp(-max(d, 0.0) * 0.12) * 0.28;\n"
"  float a = clamp(core + glow, 0.0, 1.0) * uCol.a;\n"
"  if (a <= 0.003) discard;\n"
"  float sw = (uSweep > 0.0) ? exp(-abs(px.x - uSweep) * 0.0065) * 0.55 : 0.0;\n"
"  vec3 col = uCol.rgb + vec3(0.85, 0.94, 1.0) * sw;\n"
"  oCol = vec4(col.b, col.g, col.r, a);\n"
"}\n";

static GLuint compile_prog(const char *vs_src, const char *fs_src) {
    GLuint vs = glCreateShader(GL_VERTEX_SHADER); glShaderSource(vs, 1, &vs_src, NULL); glCompileShader(vs);
    GLuint fs = glCreateShader(GL_FRAGMENT_SHADER); glShaderSource(fs, 1, &fs_src, NULL); glCompileShader(fs);
    GLuint prg = glCreateProgram(); glAttachShader(prg, vs); glAttachShader(prg, fs); glLinkProgram(prg);
    glDeleteShader(vs); glDeleteShader(fs); return prg;
}

static void draw_box(GLuint prog, Rect r, float rad, float cr, float cg, float cb, float ca, float mode) {
    glUseProgram(prog);
    glUniform1i(glGetUniformLocation(prog, "uBgTex"), 0);
    glUniform2f(glGetUniformLocation(prog, "uRes"), LOGICAL_W, LOGICAL_H);
    glUniform4f(glGetUniformLocation(prog, "uRect"), r.x, r.y, r.w, r.h);
    glUniform1f(glGetUniformLocation(prog, "uRad"), rad);
    glUniform4f(glGetUniformLocation(prog, "uTint"), cr, cg, cb, ca);
    glUniform1f(glGetUniformLocation(prog, "uMode"), mode);
    glDrawArrays(GL_TRIANGLE_STRIP, 0, 4);
}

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
    if (ch >= 'a' && ch <= 'z') ch = (char)(ch - 32);
    switch (ch) {
        case 'A': S(0,1,0.5f,0); S(0.5f,0,1,1); S(0.22f,0.64f,0.78f,0.64f); break;
        case 'B': S(0,0,0,1); S(0,0,0.74f,0); S(0.74f,0,0.92f,0.22f); S(0.92f,0.22f,0.74f,0.48f); S(0.74f,0.48f,0,0.48f); S(0.74f,0.48f,0.98f,0.74f); S(0.98f,0.74f,0.74f,1); S(0.74f,1,0,1); break;
        case 'C': S(0.95f,0.18f,0.62f,0); S(0.62f,0,0.22f,0); S(0.22f,0,0,0.26f); S(0,0.26f,0,0.74f); S(0,0.74f,0.22f,1); S(0.22f,1,0.62f,1); S(0.62f,1,0.95f,0.82f); break;
        case 'D': S(0,0,0,1); S(0,0,0.64f,0); S(0.64f,0,1,0.28f); S(1,0.28f,1,0.72f); S(1,0.72f,0.64f,1); S(0.64f,1,0,1); break;
        case 'E': S(0,0,0,1); S(0,0,0.95f,0); S(0,0.48f,0.76f,0.48f); S(0,1,0.95f,1); break;
        case 'F': S(0,0,0,1); S(0,0,0.95f,0); S(0,0.48f,0.72f,0.48f); break;
        case 'G': S(0.95f,0.18f,0.55f,0); S(0.55f,0,0,0.25f); S(0,0.25f,0,0.75f); S(0,0.75f,0.55f,1); S(0.55f,1,0.95f,0.75f); S(0.95f,0.75f,0.95f,0.5f); S(0.95f,0.5f,0.5f,0.5f); break;
        case 'H': S(0,0,0,1); S(1,0,1,1); S(0,0.48f,1,0.48f); break;
        case 'I': S(0.18f,0,0.82f,0); S(0.5f,0,0.5f,1); S(0.18f,1,0.82f,1); break;
        case 'L': S(0,0,0,1); S(0,1,0.92f,1); break;
        case 'M': S(0,1,0,0); S(0,0,0.5f,0.55f); S(0.5f,0.55f,1,0); S(1,0,1,1); break;
        case 'N': S(0,1,0,0); S(0,0,1,1); S(1,1,1,0); break;
        case 'O': S(0.25f,0,0.75f,0); S(0.75f,0,1,0.3f); S(1,0.3f,1,0.7f); S(1,0.7f,0.75f,1); S(0.75f,1,0.25f,1); S(0.25f,1,0,0.7f); S(0,0.7f,0,0.3f); S(0,0.3f,0.25f,0); break;
        case 'P': S(0,1,0,0); S(0,0,0.78f,0); S(0.78f,0,0.95f,0.24f); S(0.95f,0.24f,0.78f,0.5f); S(0.78f,0.5f,0,0.5f); break;
        case 'R': S(0,1,0,0); S(0,0,0.78f,0); S(0.78f,0,0.95f,0.24f); S(0.95f,0.24f,0.78f,0.48f); S(0.78f,0.48f,0,0.48f); S(0.42f,0.48f,1,1); break;
        case 'S': S(0.95f,0.15f,0.2f,0); S(0.2f,0,0.05f,0.28f); S(0.05f,0.28f,0.95f,0.68f); S(0.95f,0.68f,0.75f,1); S(0.75f,1,0.05f,0.86f); break;
        case 'T': S(0,0,1,0); S(0.5f,0,0.5f,1); break;
        case 'U': S(0,0,0,0.74f); S(0,0.74f,0.24f,1); S(0.24f,1,0.76f,1); S(0.76f,1,1,0.74f); S(1,0.74f,1,0); break;
        case 'V': S(0,0,0.5f,1); S(0.5f,1,1,0); break;
        case 'W': S(0,0,0.25f,1); S(0.25f,1,0.5f,0.4f); S(0.5f,0.4f,0.75f,1); S(0.75f,1,1,0); break;
        case 'X': S(0,0,1,1); S(1,0,0,1); break;
        case 'Y': S(0,0,0.5f,0.52f); S(1,0,0.5f,0.52f); S(0.5f,0.52f,0.5f,1); break;
        case '+': S(0.5f,0.12f,0.5f,0.88f); S(0.12f,0.5f,0.88f,0.5f); break;
        case '-': S(0.15f,0.5f,0.85f,0.5f); break;
        case '/': S(0.85f,0,0.15f,1); break;
        case '.': S(0.45f,0.92f,0.55f,0.92f); break;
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

static void render_arch_rudra_boot(GLuint prog_glass, GLuint prog_seg, float t) {
    float fade = (t < 2.35f) ? 1.0f : clampf(1.0f - (t - 2.35f) / 0.65f, 0.0f, 1.0f);
    float intro = ease_out_cubic(clampf(t / 0.85f, 0.0f, 1.0f));
    float sweep = lerpf(250.0f, LOGICAL_W - 250.0f, clampf((t - 0.25f) / 2.0f, 0.0f, 1.0f));
    draw_box(prog_glass, (Rect){0.0f, 0.0f, LOGICAL_W, LOGICAL_H}, 0.0f, 0.005f, 0.008f, 0.015f, 0.98f * fade, 2.0f);
    float cx = LOGICAL_W * 0.5f;
    float ly = lerpf(290.0f, 230.0f, intro);
    float sz = lerpf(75.0f, 122.0f, intro);
    draw_seg(prog_seg, cx, ly, cx - sz, ly + sz * 1.45f, 7.0f, 0.14f, 0.72f, 0.98f, fade * intro, sweep);
    draw_seg(prog_seg, cx, ly, cx + sz, ly + sz * 1.45f, 7.0f, 0.14f, 0.72f, 0.98f, fade * intro, sweep);
    draw_seg(prog_seg, cx - sz * 0.42f, ly + sz * 0.95f, cx, ly + sz * 0.72f, 5.5f, 0.80f, 0.94f, 1.0f, fade * intro, sweep);
    draw_seg(prog_seg, cx + sz * 0.42f, ly + sz * 0.95f, cx, ly + sz * 0.72f, 5.5f, 0.80f, 0.94f, 1.0f, fade * intro, sweep);
    float ta = ease_out_cubic(clampf((t - 0.30f) / 0.70f, 0.0f, 1.0f)) * fade;
    if (ta > 0.01f) {
        draw_vec_str(prog_seg, "ARCH LINUX", cx, 495.0f, 64.0f, 94.0f, 24.0f, 6.5f, 0.92f, 0.96f, 1.0f, ta, sweep);
        draw_vec_str(prog_seg, "BY RUDRA",   cx, 638.0f, 40.0f, 58.0f, 20.0f, 4.8f, 0.24f, 0.84f, 0.98f, ta * 0.95f, sweep);
    }
}

static int run_self_test(void) {
    ShellState st; init_state(&st);
    uint64_t t = 1000;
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
    desk_remove_app(d, 3); if (desk_tile_count(d) != 3) return 25;
    desk_remove_app(d, 0); if (desk_tile_count(d) != 2) return 26;
    desk_remove_app(d, 2); if (desk_tile_count(d) != 1) return 27;
    desk_remove_app(d, 1); if (desk_tile_count(d) != 0) return 28;
    printf("M21_LIQUID_OS_FINAL_SELF_TEST=PASS\n");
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

int main(int argc, char **argv) {
    if (argc > 1 && strcmp(argv[1], "--self-test") == 0) return run_self_test();
    signal(SIGINT, on_sig); signal(SIGTERM, on_sig);

    int kms_fd = open("/dev/dri/card0", O_RDWR | O_CLOEXEC);
    if (kms_fd < 0) return 1;
    drmSetMaster(kms_fd);
    drmModeRes *res = drmModeGetResources(kms_fd);
    if (!res) return 1;
    drmModeConnector *conn = NULL;
    for (int i = 0; i < res->count_connectors; i++) {
        conn = drmModeGetConnector(kms_fd, res->connectors[i]);
        if (conn && conn->connection == DRM_MODE_CONNECTED && conn->count_modes > 0) break;
        if (conn) { drmModeFreeConnector(conn); conn = NULL; }
    }
    if (!conn) return 1;

    drmModeModeInfo mode = conn->modes[0];
    uint32_t phys_w = mode.hdisplay, phys_h = mode.vdisplay, crtc_id = res->crtcs[0];
    uint32_t fb_id[2] = {0, 0};
    uint64_t fb_size[2] = {0, 0};
    uint8_t *fb_map[2] = {NULL, NULL};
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

    g_vid_buf = calloc((size_t)VID_W * (size_t)VID_H * 4ULL, 1);
    pthread_t vid_thr;
    pthread_create(&vid_thr, NULL, video_wallpaper_thread, NULL);

    GLuint tex_bg = 0;
    glGenTextures(1, &tex_bg);
    glActiveTexture(GL_TEXTURE0);
    glBindTexture(GL_TEXTURE_2D, tex_bg);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_LINEAR);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
    glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA, VID_W, VID_H, 0, GL_RGBA, GL_UNSIGNED_BYTE, g_vid_buf);

    GLuint prog_wall = compile_prog(VS_QUAD, FS_WALLPAPER);
    GLuint prog_glass = compile_prog(VS_QUAD, FS_GLASS);
    GLuint prog_seg = compile_prog(VS_QUAD, FS_SEG);

    const float quad[8] = { -1.0f,-1.0f, 1.0f,-1.0f, -1.0f,1.0f, 1.0f,1.0f };
    GLuint vbo = 0; glGenBuffers(1, &vbo); glBindBuffer(GL_ARRAY_BUFFER, vbo);
    glBufferData(GL_ARRAY_BUFFER, sizeof(quad), quad, GL_STATIC_DRAW);
    glEnableVertexAttribArray(0); glVertexAttribPointer(0, 2, GL_FLOAT, GL_FALSE, 0, 0);
    glEnable(GL_BLEND); glBlendFunc(GL_SRC_ALPHA, GL_ONE_MINUS_SRC_ALPHA);

    struct libevdev *tdev = NULL;
    int tfd = open_touch_device(&tdev);
    int raw_x = 0, raw_y = 0, max_x = 1080, max_y = 2340;
    if (tdev) {
        const struct input_absinfo *ax = libevdev_get_abs_info(tdev, ABS_MT_POSITION_X);
        const struct input_absinfo *ay = libevdev_get_abs_info(tdev, ABS_MT_POSITION_Y);
        if (ax && ax->maximum > 0) max_x = ax->maximum;
        if (ay && ay->maximum > 0) max_y = ay->maximum;
    }

    ShellState st; init_state(&st);
    uint64_t t0 = now_ms(), prev_ms = t0;
    int cur_fb = 0;

    while (!g_quit) {
        uint64_t cur_ms = now_ms();
        float dt = clampf((float)(cur_ms - prev_ms) * 0.001f, 0.001f, 0.05f);
        float elapsed = (float)(cur_ms - t0) * 0.001f;
        prev_ms = cur_ms;

        term_poll(&st);

        if (tdev) {
            struct input_event ev;
            while (libevdev_next_event(tdev, LIBEVDEV_READ_FLAG_NORMAL, &ev) == LIBEVDEV_READ_STATUS_SUCCESS) {
                if (ev.type == EV_ABS) {
                    if (ev.code == ABS_MT_POSITION_X || ev.code == ABS_X) raw_x = ev.value;
                    if (ev.code == ABS_MT_POSITION_Y || ev.code == ABS_Y) raw_y = ev.value;
                    st.tx = ((float)raw_y / (float)max_y) * LOGICAL_W;
                    st.ty = (1.0f - (float)raw_x / (float)max_x) * LOGICAL_H;
                    st.cur_x = st.tx; st.cur_y = st.ty; st.cur_vis = true;
                    if (st.touch_down) {
                        if (st.drag_split_active) {
                            st.drag_x = st.tx; st.drag_y = st.ty;
                            st.hover_side = (st.tx < LOGICAL_W * 0.5f) ? 0 : 1;
                            st.hover_slot = (st.ty < (LOGICAL_H - st.vp_shift) * 0.5f) ? 0 : 1;
                        } else if (st.hold_taskbar_app >= 0 && (cur_ms - st.td_ms >= 320 || st.td_y - st.ty > 32.0f)) {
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
                            st.appbar_scroll = clampf(st.appbar_scroll - (st.ty - st.sw_last_y), 0.0f, 540.0f);
                            st.sw_last_y = st.ty;
                            st.edge_consumed = true;
                        } else {
                            handle_edge_swipe(&st, st.td_x, st.td_y, st.tx, st.ty, cur_ms);
                        }
                    }
                } else if (ev.type == EV_KEY && ev.code == BTN_TOUCH) {
                    if (ev.value == 1) {
                        st.touch_down = true;
                        st.td_x = st.sw_last_x = st.tx;
                        st.td_y = st.sw_last_y = st.ty;
                        st.td_ms = cur_ms;
                        st.edge_consumed = false;
                        st.sw_dragged = false;
                        st.hold_taskbar_app = find_taskbar_app_at(&st, st.tx, st.ty);
                    } else if (ev.value == 0) {
                        if (st.drag_split_active) {
                            desk_drop_split(&st, st.drag_app_idx, st.hover_side, st.hover_slot);
                            st.drag_split_active = false; st.drag_app_idx = -1;
                        } else if (!st.edge_consumed && !st.sw_dragged && hypotf(st.tx - st.td_x, st.ty - st.td_y) < 24.0f) {
                            handle_tap(&st, st.tx, st.ty);
                        }
                        st.touch_down = false; st.hold_taskbar_app = -1;
                    }
                }
            }
            if (st.touch_down && !st.drag_split_active && st.hold_taskbar_app >= 0 && cur_ms - st.td_ms >= 320) {
                st.drag_split_active = true; st.drag_app_idx = st.hold_taskbar_app;
                st.drag_x = st.tx; st.drag_y = st.ty;
                st.hover_side = (st.tx < LOGICAL_W * 0.5f) ? 0 : 1; st.hover_slot = 0;
            }
        }

        pthread_mutex_lock(&g_vid_mtx);
        if (g_vid_dirty) {
            glActiveTexture(GL_TEXTURE0);
            glBindTexture(GL_TEXTURE_2D, tex_bg);
            glTexSubImage2D(GL_TEXTURE_2D, 0, 0, 0, VID_W, VID_H, GL_RGBA, GL_UNSIGNED_BYTE, g_vid_buf);
            g_vid_dirty = false;
        }
        pthread_mutex_unlock(&g_vid_mtx);

        float sp = clampf(dt * 12.0f, 0.0f, 1.0f);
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
                st.apps[i].launch_t = clampf(st.apps[i].launch_t + dt * 3.8f, 0.0f, 1.0f);
        }

        glViewport(0, 0, (GLsizei)phys_w, (GLsizei)phys_h);
        glUseProgram(prog_wall);
        glUniform1i(glGetUniformLocation(prog_wall, "uBgTex"), 0);
        glDrawArrays(GL_TRIANGLE_STRIP, 0, 4);

        if (st.sw_morph < 0.95f) {
            DesktopState *d = &st.desks[st.active_desk];
            int apps[4]; Rect rects[4];
            int n = compute_tile_rects(d, st.vp_shift, apps, rects);
            for (int i = 0; i < n; i++) {
                AppItem *a = &st.apps[apps[i]];
                float e = ease_out_cubic(a->launch_t);
                Rect r = {
                    lerpf(a->origin.x, rects[i].x, e), lerpf(a->origin.y, rects[i].y, e),
                    lerpf(a->origin.w, rects[i].w, e), lerpf(a->origin.h, rects[i].h, e)
                };
                draw_box(prog_glass, r, 38.0f, 1.0f, 1.0f, 1.0f, 0.92f * (1.0f - st.sw_morph), 1.0f);
                draw_box(prog_glass, (Rect){r.x + r.w - 178.0f, r.y + 18.0f, 44.0f, 44.0f}, 22.0f, 1.0f, 1.0f, 1.0f, 0.95f * (1.0f - st.sw_morph), 0.0f);
                draw_box(prog_glass, (Rect){r.x + r.w - 122.0f, r.y + 18.0f, 44.0f, 44.0f}, 22.0f, 1.0f, 1.0f, 1.0f, 0.95f * (1.0f - st.sw_morph), 0.0f);
                draw_box(prog_glass, (Rect){r.x + r.w - 66.0f,  r.y + 18.0f, 44.0f, 44.0f}, 22.0f, 1.0f, 1.0f, 1.0f, 0.95f * (1.0f - st.sw_morph), 0.0f);
                draw_seg(prog_seg, r.x + r.w - 166.0f, r.y + 40.0f, r.x + r.w - 146.0f, r.y + 40.0f, 3.0f, 0.95f, 0.78f, 0.22f, 1.0f - st.sw_morph, -1.0f);
                draw_seg(prog_seg, r.x + r.w - 108.0f, r.y + 32.0f, r.x + r.w - 92.0f,  r.y + 48.0f, 3.0f, 0.24f, 0.88f, 0.44f, 1.0f - st.sw_morph, -1.0f);
                draw_seg(prog_seg, r.x + r.w - 54.0f,  r.y + 30.0f, r.x + r.w - 34.0f,  r.y + 50.0f, 3.0f, 0.96f, 0.28f, 0.30f, 1.0f - st.sw_morph, -1.0f);
                draw_seg(prog_seg, r.x + r.w - 34.0f,  r.y + 30.0f, r.x + r.w - 54.0f,  r.y + 50.0f, 3.0f, 0.96f, 0.28f, 0.30f, 1.0f - st.sw_morph, -1.0f);
                /* Render Real Arch Linux PTY Terminal lines when Terminal/Files is open */
                if ((apps[i] == 10 || apps[i] == 9) && e > 0.85f) {
                    for (int row = 0; row < TERM_LINES; row++) {
                        if (st.term_buf[row][0] == '\0') continue;
                        size_t len = strlen(st.term_buf[row]);
                        float tx0 = r.x + 36.0f, ty0 = r.y + 92.0f + row * 46.0f;
                        if (ty0 + 30.0f > r.y + r.h) break;
                        for (size_t c = 0; c < len && tx0 + 22.0f < r.x + r.w - 24.0f; c++) {
                            if (st.term_buf[row][c] != ' ')
                                draw_vec_glyph(prog_seg, st.term_buf[row][c], tx0, ty0, 16.0f, 24.0f, 2.0f, 0.86f, 0.95f, 1.0f, 0.94f, -1.0f);
                            tx0 += 22.0f;
                        }
                    }
                }
            }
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
                AppItem *da = &st.apps[st.drag_app_idx];
                draw_box(prog_glass, (Rect){st.drag_x - 48.0f, st.drag_y - 48.0f, 96.0f, 96.0f}, 26.0f, 1.0f, 1.0f, 1.0f, 0.96f, 0.0f);
                draw_vec_glyph(prog_seg, da->tag, st.drag_x - 18.0f, st.drag_y - 22.0f, 36.0f, 44.0f, 4.5f, da->r, da->g, da->b, 1.0f, -1.0f);
            }
        }

        if (st.sw_morph > 0.01f) {
            draw_box(prog_glass, (Rect){0.0f, 0.0f, LOGICAL_W, LOGICAL_H}, 0.0f, 0.0f, 0.0f, 0.0f, 0.48f * st.sw_morph, 2.0f);
            for (int d = 0; d < st.desk_count; d++) {
                float cx = LOGICAL_W * 0.5f + (st.desks[d].gx - st.sw_cam_x) * 840.0f;
                float cy = LOGICAL_H * 0.5f + (st.desks[d].gy - st.sw_cam_y) * 510.0f;
                float sc = lerpf(1.30f, 1.0f, st.sw_morph);
                float cw = 680.0f * sc, ch = 400.0f * sc;
                draw_box(prog_glass, (Rect){cx - cw * 0.5f, cy - ch * 0.5f, cw, ch}, 38.0f, 1.0f, 1.0f, 1.0f, 0.96f * st.sw_morph, 0.0f);
            }
            Rect pb = {LOGICAL_W - 122.0f, 34.0f, 88.0f, 88.0f};
            draw_box(prog_glass, pb, 26.0f, 1.0f, 1.0f, 1.0f, 0.98f * st.sw_morph, 0.0f);
            draw_vec_glyph(prog_seg, '+', pb.x + 22.0f, pb.y + 22.0f, 44.0f, 44.0f, 4.5f, 0.96f, 0.98f, 1.0f, st.sw_morph, -1.0f);
        }

        if (st.appbar_anim > 0.01f) {
            float ox = lerpf(-APPBAR_W - 24.0f, 0.0f, st.appbar_anim);
            for (int i = 0; i < APP_COUNT; i++) {
                Rect r = get_appbar_icon_rect(i, st.appbar_scroll);
                if (r.y + r.h < 0.0f || r.y > LOGICAL_H) continue;
                r.x += ox;
                draw_box(prog_glass, r, 26.0f, 1.0f, 1.0f, 1.0f, 0.98f * st.appbar_anim, 0.0f);
                draw_vec_glyph(prog_seg, st.apps[i].tag, r.x + 28.0f, r.y + 24.0f, 36.0f, 44.0f, 4.2f, st.apps[i].r, st.apps[i].g, st.apps[i].b, st.appbar_anim, -1.0f);
            }
        }

        if (st.agent_anim > 0.01f) {
            float ax = lerpf(-380.0f, 24.0f, st.agent_anim);
            draw_box(prog_glass, (Rect){ax, 24.0f, 340.0f, 110.0f}, 30.0f, 1.0f, 1.0f, 1.0f, 0.98f * st.agent_anim, 0.0f);
            float bar_w = 280.0f * ((float)st.agent_pct / 100.0f);
            draw_box(prog_glass, (Rect){ax + 30.0f, 92.0f, bar_w, 14.0f}, 7.0f, 0.92f, 0.96f, 1.0f, 0.90f * st.agent_anim, 2.0f);
        }

        if (st.cpe_anim > 0.01f) {
            float cx = lerpf(LOGICAL_W + 20.0f, LOGICAL_W - 356.0f, st.cpe_anim);
            const char cpe[3] = { 'C', 'P', 'E' };
            for (int b = 0; b < 3; b++) {
                Rect r = {cx + b * 114.0f, 22.0f, 106.0f, 78.0f};
                draw_box(prog_glass, r, 24.0f, 1.0f, 1.0f, 1.0f, 0.98f * st.cpe_anim, 0.0f);
                draw_vec_glyph(prog_seg, cpe[b], r.x + 39.0f, r.y + 22.0f, 28.0f, 34.0f, 3.6f, 0.95f, 0.97f, 1.0f, st.cpe_anim, -1.0f);
            }
        }

        if (st.kbd_anim > 0.01f) {
            float kh = 520.0f;
            float ky = lerpf(LOGICAL_H + 20.0f, LOGICAL_H - kh - st.vp_shift, st.kbd_anim);
            draw_box(prog_glass, (Rect){12.0f, ky, LOGICAL_W - 24.0f, kh - 10.0f}, 34.0f, 1.0f, 1.0f, 1.0f, 0.96f * st.kbd_anim, 0.0f);
            const int row_cols[6] = { 14, 14, 14, 13, 12, 9 };
            for (int row = 0; row < 6; row++) {
                int cols = row_cols[row];
                float gap = 10.0f;
                float kw = (LOGICAL_W - 64.0f - gap * (float)(cols - 1)) / (float)cols;
                float kh_key = (row == 0) ? 58.0f : 72.0f;
                float ry = ky + 18.0f + (row == 0 ? 0.0f : (68.0f + (row - 1) * 84.0f));
                for (int c = 0; c < cols; c++) {
                    Rect kr = {32.0f + c * (kw + gap), ry, kw, kh_key};
                    draw_box(prog_glass, kr, 16.0f, 1.0f, 1.0f, 1.0f, 0.96f * st.kbd_anim, 0.0f);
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
                draw_vec_glyph(prog_seg, st.apps[i].tag, r.x + 28.0f, r.y + 24.0f, 36.0f, 44.0f, 4.2f, st.apps[i].r, st.apps[i].g, st.apps[i].b, st.taskbar_anim, -1.0f);
                draw_box(prog_glass, (Rect){bx + 38.0f, ty + 96.0f, 16.0f, 6.0f}, 3.0f, 0.95f, 0.97f, 1.0f, 0.95f * st.taskbar_anim, 2.0f);
                bx += 108.0f;
            }
            const float ccx[4] = { LOGICAL_W - 456.0f, LOGICAL_W - 348.0f, LOGICAL_W - 240.0f, LOGICAL_W - 132.0f };
            const char cch[4]  = { 'W', 'B', 'L', 'R' };
            const float ccc[4][3] = {
                {0.25f, st.wifi_on ? 0.86f : 0.45f, 0.98f},
                {0.35f, 0.58f, st.bt_on ? 0.98f : 0.45f},
                {st.torch_on ? 1.0f : 0.72f, st.torch_on ? 0.86f : 0.72f, 0.30f},
                {0.96f, 0.32f, 0.34f}
            };
            for (int k = 0; k < 4; k++) {
                Rect r = {ccx[k], ty, 92.0f, 92.0f};
                draw_box(prog_glass, r, 26.0f, 1.0f, 1.0f, 1.0f, 0.98f * st.taskbar_anim, 0.0f);
                draw_vec_glyph(prog_seg, cch[k], r.x + 28.0f, r.y + 24.0f, 36.0f, 44.0f, 4.0f, ccc[k][0], ccc[k][1], ccc[k][2], st.taskbar_anim, -1.0f);
            }
        }

        /* Small Clean Pointer Cursor ONLY */
        if (st.cur_vis && elapsed >= 3.0f) {
            draw_box(prog_glass, (Rect){st.cur_x - 7.0f, st.cur_y - 7.0f, 14.0f, 14.0f}, 7.0f, 0.96f, 0.98f, 1.0f, 0.94f, 2.0f);
        }

        if (elapsed < 3.0f) {
            render_arch_rudra_boot(prog_glass, prog_seg, elapsed);
        }

        glFinish();
        glReadPixels(0, 0, (GLsizei)phys_w, (GLsizei)phys_h, GL_RGBA, GL_UNSIGNED_BYTE, fb_map[cur_fb]);
        drmModeSetCrtc(kms_fd, crtc_id, fb_id[cur_fb], 0, 0, &conn->connector_id, 1, &mode);
        drmModeDirtyFB(kms_fd, fb_id[cur_fb], NULL, 0);
        cur_fb ^= 1;
    }

    g_quit = 1;
    pthread_join(vid_thr, NULL);
    free(g_vid_buf);
    for (int b = 0; b < 2; b++) munmap(fb_map[b], fb_size[b]);
    if (tdev) libevdev_free(tdev);
    if (tfd >= 0) close(tfd);
    return 0;
}

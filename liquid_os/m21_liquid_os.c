#define _GNU_SOURCE
#include <stdio.h>
#include <stdlib.h>
#include <stdint.h>
#include <stdbool.h>
#include <string.h>
#include <math.h>
#include <unistd.h>
#include <fcntl.h>
#include <errno.h>
#include <time.h>
#include <signal.h>
#include <dirent.h>
#include <sys/mman.h>
#include <sys/ioctl.h>
#include <linux/input.h>

#include <xf86drm.h>
#include <xf86drmMode.h>
#include <gbm.h>
#include <EGL/egl.h>
#include <EGL/eglext.h>
#include <GLES3/gl3.h>

#define LOG_W 2340
#define LOG_H 1080
#define APPBAR_W 112.0f
#define NOTCH_Y0 435.0f
#define NOTCH_Y1 645.0f
#define TASKBAR_H 108.0f
#define KBD_H 330.0f
#define NUM_DESKS 5
#define MAX_APPS 11
#define MESH_N 16

static volatile sig_atomic_t g_running = 1;
static void on_sig(int s) { (void)s; g_running = 0; }

static double now_sec(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (double)ts.tv_sec + (double)ts.tv_nsec * 1e-9;
}

static float clampf(float v, float lo, float hi) {
    return v < lo ? lo : (v > hi ? hi : v);
}

static float spring_step(float cur, float target, float dt, float speed) {
    float k = 1.0f - expf(-speed * dt);
    float nxt = cur + (target - cur) * k;
    return fabsf(target - nxt) < 0.001f ? target : nxt;
}

static const char *VS_QUAD =
"#version 300 es\n"
"precision highp float;\n"
"layout(location=0) in vec2 aPos;\n"
"layout(location=1) in vec2 aUV;\n"
"out vec2 vUV;\n"
"void main() { vUV = aUV; gl_Position = vec4(aPos, 0.0, 1.0); }\n";

static const char *FS_WALLPAPER =
"#version 300 es\n"
"precision highp float;\n"
"in vec2 vUV;\n"
"out vec4 fragColor;\n"
"uniform float uTime;\n"
"uniform vec2 uCam;\n"
"float wave(vec2 p, float t) {\n"
"  float w = sin(p.x * 2.6 + t * 0.65) * cos(p.y * 2.1 - t * 0.45);\n"
"  w += 0.55 * sin((p.x * 1.4 - p.y * 1.9) * 2.2 + t * 0.85);\n"
"  w += 0.30 * cos((p.x * 3.1 + p.y * 2.7) - t * 0.55);\n"
"  return w;\n"
"}\n"
"void main() {\n"
"  vec2 uv = vUV + uCam * 0.04;\n"
"  vec2 p = (uv - 0.5) * vec2(2.16, 1.0);\n"
"  float h0 = wave(p, uTime);\n"
"  float hx = wave(p + vec2(0.018, 0.0), uTime) - h0;\n"
"  float hy = wave(p + vec2(0.0, 0.018), uTime) - h0;\n"
"  vec3 n = normalize(vec3(-hx * 5.2, -hy * 5.2, 1.0));\n"
"  vec3 lightDir = normalize(vec3(-0.45, 0.55, 0.72));\n"
"  float spec = pow(max(dot(reflect(-lightDir, n), vec3(0.0, 0.0, 1.0)), 0.0), 28.0);\n"
"  float fres = pow(1.0 - max(n.z, 0.0), 2.6);\n"
"  vec2 refrUV = p + n.xy * 0.14;\n"
"  float silk = 0.5 + 0.5 * sin(refrUV.x * 4.5 + h0 * 2.1 - uTime * 0.4);\n"
"  vec3 base = vec3(0.015, 0.020, 0.036);\n"
"  vec3 indigo = vec3(0.07, 0.12, 0.32);\n"
"  vec3 cyan = vec3(0.04, 0.48, 0.68);\n"
"  vec3 silver = vec3(0.75, 0.88, 1.0);\n"
"  vec3 col = mix(base, indigo, smoothstep(-0.6, 0.9, h0) * 0.65);\n"
"  col = mix(col, cyan, smoothstep(0.35, 1.0, silk) * (0.28 + 0.35 * fres));\n"
"  col += silver * (spec * 0.55 + fres * 0.22);\n"
"  float vig = 1.0 - 0.32 * dot(vUV - 0.5, vUV - 0.5);\n"
"  fragColor = vec4(col * vig, 1.0);\n"
"}\n";

static const char *FS_LIQUID_GLASS =
"#version 300 es\n"
"precision highp float;\n"
"in vec2 vUV;\n"
"out vec4 fragColor;\n"
"uniform sampler2D uBgTex;\n"
"uniform vec4 uRect;\n"
"uniform vec2 uScreen;\n"
"uniform float uRadius;\n"
"uniform vec4 uTint;\n"
"uniform float uActive;\n"
"float sdRoundRect(vec2 p, vec2 b, float r) {\n"
"  vec2 q = abs(p) - b + vec2(r);\n"
"  return length(max(q, 0.0)) + min(max(q.x, q.y), 0.0) - r;\n"
"}\n"
"void main() {\n"
"  vec2 size = uRect.zw;\n"
"  vec2 local = (vUV - 0.5) * size;\n"
"  float r = min(uRadius, min(size.x, size.y) * 0.48);\n"
"  float d = sdRoundRect(local, size * 0.5 - 1.5, r);\n"
"  if (d > 1.5) discard;\n"
"  float alpha = 1.0 - smoothstep(-1.0, 1.2, d);\n"
"  vec2 grad = normalize(vec2(\n"
"    sdRoundRect(local + vec2(1.0, 0.0), size * 0.5 - 1.5, r) - d,\n"
"    sdRoundRect(local + vec2(0.0, 1.0), size * 0.5 - 1.5, r) - d\n"
"  ) + 1e-5);\n"
"  float bevel = smoothstep(-22.0, 0.0, d);\n"
"  vec2 scrUV = (uRect.xy + vUV * size) / uScreen;\n"
"  vec2 refr = grad * bevel * bevel * 0.016;\n"
"  float cr = texture(uBgTex, clamp(scrUV - refr * 1.12, 0.001, 0.999)).r;\n"
"  float cg = texture(uBgTex, clamp(scrUV - refr * 1.00, 0.001, 0.999)).g;\n"
"  float cb = texture(uBgTex, clamp(scrUV - refr * 0.88, 0.001, 0.999)).b;\n"
"  vec3 bg = vec3(cr, cg, cb);\n"
"  vec2 px = 4.0 / uScreen;\n"
"  bg = bg * 0.56 + 0.11 * (\n"
"    texture(uBgTex, clamp(scrUV - refr + vec2(px.x, 0.0), 0.001, 0.999)).rgb +\n"
"    texture(uBgTex, clamp(scrUV - refr - vec2(px.x, 0.0), 0.001, 0.999)).rgb +\n"
"    texture(uBgTex, clamp(scrUV - refr + vec2(0.0, px.y), 0.001, 0.999)).rgb +\n"
"    texture(uBgTex, clamp(scrUV - refr - vec2(0.0, px.y), 0.001, 0.999)).rgb);\n"
"  float rim = exp(-abs(d) * 0.55);\n"
"  float tl = max(dot(-grad, normalize(vec2(-0.65, -0.76))), 0.0);\n"
"  float br = max(dot( grad, normalize(vec2(-0.65, -0.76))), 0.0);\n"
"  vec3 col = mix(bg, uTint.rgb, uTint.a * (0.28 + 0.15 * uActive));\n"
"  col += vec3(0.95, 0.98, 1.0) * (rim * (0.34 + 0.48 * tl + 0.22 * br));\n"
"  col += vec3(0.45, 0.85, 1.0) * (bevel * 0.14 + uActive * 0.10);\n"
"  fragColor = vec4(col, alpha * 0.95);\n"
"}\n";

static const char *FS_APP_SURFACE =
"#version 300 es\n"
"precision highp float;\n"
"in vec2 vUV;\n"
"out vec4 fragColor;\n"
"uniform vec2 uSize;\n"
"uniform float uRadius;\n"
"uniform vec4 uBgColor;\n"
"uniform vec4 uAccent;\n"
"uniform float uProgress;\n"
"float sdRoundRect(vec2 p, vec2 b, float r) {\n"
"  vec2 q = abs(p) - b + vec2(r);\n"
"  return length(max(q, 0.0)) + min(max(q.x, q.y), 0.0) - r;\n"
"}\n"
"void main() {\n"
"  vec2 local = (vUV - 0.5) * uSize;\n"
"  float d = sdRoundRect(local, uSize * 0.5 - 1.0, uRadius);\n"
"  if (d > 1.2) discard;\n"
"  float alpha = (1.0 - smoothstep(-1.0, 1.0, d)) * clamp(uProgress * 1.6, 0.0, 1.0);\n"
"  float glow = exp(-abs(d) * 0.18) * 0.14;\n"
"  vec3 col = mix(uBgColor.rgb, uAccent.rgb, smoothstep(1.0, 0.0, vUV.y) * 0.10) + uAccent.rgb * glow;\n"
"  fragColor = vec4(col, alpha * uBgColor.a);\n"
"}\n";

static const char *FS_SOLID =
"#version 300 es\n"
"precision highp float;\n"
"in vec2 vUV;\n"
"out vec4 fragColor;\n"
"uniform vec4 uColor;\n"
"uniform float uCircle;\n"
"void main() {\n"
"  float a = uColor.a;\n"
"  if (uCircle > 0.5) {\n"
"    float dist = length(vUV - 0.5) * 2.0;\n"
"    a *= 1.0 - smoothstep(0.82, 1.0, dist);\n"
"  }\n"
"  fragColor = vec4(uColor.rgb, a);\n"
"}\n";

static const char *FS_SCANOUT =
"#version 300 es\n"
"precision highp float;\n"
"in vec2 vUV;\n"
"out vec4 fragColor;\n"
"uniform sampler2D uTex;\n"
"void main() {\n"
"  vec2 luv = vec2(vUV.y, 1.0 - vUV.x);\n"
"  vec3 c = texture(uTex, luv).rgb;\n"
"  fragColor = vec4(c.b, c.g, c.r, 1.0);\n"
"}\n";

static GLuint compile_shader(GLenum type, const char *src) {
    GLuint sh = glCreateShader(type);
    glShaderSource(sh, 1, &src, NULL);
    glCompileShader(sh);
    GLint ok = 0;
    glGetShaderiv(sh, GL_COMPILE_STATUS, &ok);
    if (!ok) {
        char log[512];
        glGetShaderInfoLog(sh, sizeof(log), NULL, log);
        fprintf(stderr, "SHADER_ERR: %s\n", log);
        exit(1);
    }
    return sh;
}

static GLuint link_prog(const char *vs, const char *fs) {
    GLuint p = glCreateProgram();
    GLuint v = compile_shader(GL_VERTEX_SHADER, vs);
    GLuint f = compile_shader(GL_FRAGMENT_SHADER, fs);
    glAttachShader(p, v);
    glAttachShader(p, f);
    glLinkProgram(p);
    glDeleteShader(v);
    glDeleteShader(f);
    return p;
}

typedef struct {
    const char *name;
    const char *cmd;
    float r, g, b;
    bool running;
    int desktop;
    float ox, oy, ow, oh;
    float open_anim;
    float open_target;
} AppItem;

static const float DESK_POS[NUM_DESKS][2] = {
    { 0.0f,  0.0f },
    { 1.0f,  0.0f },
    { 0.0f,  1.0f },
    {-1.0f,  0.0f },
    { 0.0f, -1.0f }
};

typedef struct {
    bool show_appbar, show_taskbar, show_cpe, show_kbd, show_switcher, show_agent;
    float anim_appbar, anim_taskbar, anim_cpe, anim_kbd, anim_switcher, anim_agent;
    int active_desk, focused_desk;
    float cam_x, cam_y, vel_x, vel_y;
    int active_app;
    AppItem apps[MAX_APPS];
    bool wifi_on, bt_on;
    int torch_lvl, bat_pct, agent_pct;
    bool down, consumed;
    double last_toggle_t;
    float sx, sy, cx, cy, lx, ly;
} ShellState;

static void init_state(ShellState *st) {
    memset(st, 0, sizeof(*st));
    st->active_app = -1;
    st->wifi_on = true;
    st->bat_pct = 85;
    st->agent_pct = 100;
    const struct { const char *n; const char *c; float r, g, b; } defs[MAX_APPS] = {
        {"Chromium", "chromium", 0.22f, 0.56f, 0.98f},
        {"Google",   "google",   0.18f, 0.78f, 0.96f},
        {"Gemini",   "gemini",   0.62f, 0.42f, 0.98f},
        {"YouTube",  "youtube",  0.96f, 0.22f, 0.28f},
        {"Gmail",    "gmail",    0.96f, 0.44f, 0.34f},
        {"Drive",    "drive",    0.16f, 0.78f, 0.52f},
        {"Docs",     "docs",     0.25f, 0.60f, 0.98f},
        {"Sheets",   "sheets",   0.14f, 0.76f, 0.66f},
        {"GitHub",   "github",   0.46f, 0.52f, 0.92f},
        {"Files",    "files",    0.98f, 0.68f, 0.18f},
        {"Terminal", "terminal", 0.18f, 0.86f, 0.78f}
    };
    for (int i = 0; i < MAX_APPS; i++) {
        st->apps[i].name = defs[i].n;
        st->apps[i].cmd = defs[i].c;
        st->apps[i].r = defs[i].r;
        st->apps[i].g = defs[i].g;
        st->apps[i].b = defs[i].b;
        st->apps[i].desktop = 0;
    }
}

static void get_appbar_icon_rect(int idx, float slide, float *x, float *y, float *w, float *h) {
    float sz = 76.0f;
    *w = sz; *h = sz;
    *x = -APPBAR_W + slide * APPBAR_W + (APPBAR_W - sz) * 0.5f;
    if (idx < 5) *y = 26.0f + idx * 80.0f;
    else         *y = NOTCH_Y1 + 14.0f + (idx - 5) * 68.0f;
}

static void handle_gesture_release(ShellState *st, double tnow) {
    float dx = st->cx - st->sx;
    float dy = st->cy - st->sy;
    if (st->consumed || (tnow - st->last_toggle_t) < 0.26) return;

    if (st->sx < 120.0f && st->sy < 150.0f && dx > 55.0f) {
        st->show_agent = !st->show_agent;
        st->last_toggle_t = tnow; st->consumed = true; return;
    }
    if (st->sx < 95.0f && st->sy >= 150.0f && dx > 55.0f) {
        st->show_appbar = !st->show_appbar;
        st->last_toggle_t = tnow; st->consumed = true; return;
    }
    if (st->sy > (LOG_H - 95.0f) && dy < -55.0f) {
        st->show_taskbar = !st->show_taskbar;
        st->last_toggle_t = tnow; st->consumed = true; return;
    }
    if (st->sx > (LOG_W - 105.0f) && st->sy < (LOG_H * 0.5f) && dx < -55.0f) {
        st->show_cpe = !st->show_cpe;
        st->last_toggle_t = tnow; st->consumed = true; return;
    }
    if (st->sx > (LOG_W - 105.0f) && st->sy >= (LOG_H * 0.5f) && (dy > 45.0f || dx < -55.0f)) {
        st->show_kbd = !st->show_kbd;
        st->last_toggle_t = tnow; st->consumed = true; return;
    }
    if (st->sy < 85.0f && dy > 55.0f) {
        st->show_switcher = !st->show_switcher;
        if (st->show_switcher) {
            st->focused_desk = st->active_desk;
            st->cam_x = DESK_POS[st->active_desk][0];
            st->cam_y = DESK_POS[st->active_desk][1];
            st->vel_x = st->vel_y = 0.0f;
        }
        st->last_toggle_t = tnow; st->consumed = true; return;
    }
}

static void launch_app_from_origin(ShellState *st, int idx, float ox, float oy, float ow, float oh) {
    if (idx < 0 || idx >= MAX_APPS) return;
    if (st->active_app >= 0 && st->active_app != idx) st->apps[st->active_app].open_target = 0.0f;
    st->apps[idx].running = true;
    st->apps[idx].desktop = st->active_desk;
    st->apps[idx].ox = ox; st->apps[idx].oy = oy;
    st->apps[idx].ow = ow; st->apps[idx].oh = oh;
    st->apps[idx].open_anim = 0.02f;
    st->apps[idx].open_target = 1.0f;
    st->active_app = idx;
    st->show_appbar = false;
}

static void toggle_torch_hw(ShellState *st) {
    st->torch_lvl = (st->torch_lvl == 0) ? 4 : 0;
    DIR *d = opendir("/sys/bus/i2c/devices");
    if (!d) return;
    struct dirent *e;
    while ((e = readdir(d)) != NULL) {
        char p[256];
        snprintf(p, sizeof(p), "/sys/bus/i2c/devices/%s/torch_led", e->d_name);
        int fd = open(p, O_WRONLY);
        if (fd >= 0) {
            char v[8];
            int n = snprintf(v, sizeof(v), "%d\n", st->torch_lvl);
            if (write(fd, v, (size_t)n) < 0) {}
            close(fd);
            break;
        }
    }
    closedir(d);
}

static void refresh_sys_stats(ShellState *st) {
    FILE *f = fopen("/sys/class/power_supply/battery/capacity", "r");
    if (f) { if (fscanf(f, "%d", &st->bat_pct) != 1) {} fclose(f); }
    f = fopen("/tmp/m21_agent_progress.txt", "r");
    if (f) { if (fscanf(f, "%d", &st->agent_pct) != 1) {} fclose(f); }
}

static void handle_tap(ShellState *st, float tx, float ty) {
    if (st->show_switcher) {
        float card_w = LOG_W * 0.56f, card_h = LOG_H * 0.56f;
        float gap_x = card_w + 90.0f, gap_y = card_h + 75.0f;
        for (int i = 0; i < NUM_DESKS; i++) {
            float cx = LOG_W * 0.5f + (DESK_POS[i][0] - st->cam_x) * gap_x;
            float cy = LOG_H * 0.5f + (DESK_POS[i][1] - st->cam_y) * gap_y;
            if (fabsf(tx - cx) <= card_w * 0.5f && fabsf(ty - cy) <= card_h * 0.5f) {
                st->active_desk = i; st->focused_desk = i; st->show_switcher = false;
                return;
            }
        }
        return;
    }
    if (st->show_cpe && ty >= 14.0f && ty <= 80.0f && tx >= 1960.0f) {
        st->show_cpe = false; return;
    }
    if (st->show_appbar && tx <= APPBAR_W + 10.0f) {
        for (int i = 0; i < MAX_APPS; i++) {
            float x, y, w, h;
            get_appbar_icon_rect(i, st->anim_appbar, &x, &y, &w, &h);
            if (tx >= x && tx <= x + w && ty >= y && ty <= y + h) {
                launch_app_from_origin(st, i, x, y, w, h); return;
            }
        }
    }
    if (st->show_taskbar && ty >= (LOG_H - TASKBAR_H)) {
        float lx = 26.0f;
        for (int i = 0; i < MAX_APPS; i++) {
            if (!st->apps[i].running) continue;
            float w = 78.0f, h = 78.0f, y = LOG_H - TASKBAR_H + 10.0f;
            if (tx >= lx && tx <= lx + w && ty >= y && ty <= y + h) {
                if (st->active_app == i && st->apps[i].open_target > 0.5f) {
                    st->apps[i].open_target = 0.0f; st->active_app = -1;
                } else {
                    launch_app_from_origin(st, i, lx, y, w, h);
                }
                return;
            }
            lx += 94.0f;
        }
        float rx = LOG_W - 26.0f - 78.0f;
        for (int c = 0; c < 4; c++) {
            float y = LOG_H - TASKBAR_H + 14.0f;
            if (tx >= rx && tx <= rx + 78.0f && ty >= y && ty <= y + 78.0f) {
                if (c == 0) { if (system("systemctl reboot >/dev/null 2>&1 &") < 0) {} }
                else if (c == 1) { toggle_torch_hw(st); }
                else if (c == 2) { st->bt_on = !st->bt_on; }
                else if (c == 3) {
                    st->wifi_on = !st->wifi_on;
                    if (system(st->wifi_on ? "nmcli radio wifi on >/dev/null 2>&1 &"
                                           : "nmcli radio wifi off >/dev/null 2>&1 &") < 0) {}
                }
                return;
            }
            rx -= 94.0f;
        }
    }
    if (st->show_agent && tx > 520.0f) st->show_agent = false;
}

typedef struct {
    GLuint prog_wall, prog_glass, prog_app, prog_solid, prog_scan;
    GLuint bg_fbo, bg_tex, ui_fbo, ui_tex, out_fbo, out_tex;
    GLuint vao_quad, vbo_quad, vao_mesh, vbo_mesh, ebo_mesh;
    int mesh_idx_count;
} GpuState;

static void make_fbo(int w, int h, GLuint *fbo, GLuint *tex) {
    glGenTextures(1, tex);
    glBindTexture(GL_TEXTURE_2D, *tex);
    glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA, w, h, 0, GL_RGBA, GL_UNSIGNED_BYTE, NULL);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_LINEAR);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
    glGenFramebuffers(1, fbo);
    glBindFramebuffer(GL_FRAMEBUFFER, *fbo);
    glFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, *tex, 0);
}

static void draw_quad_px(GpuState *g, float x, float y, float w, float h) {
    float x0 = (x / LOG_W) * 2.0f - 1.0f;
    float x1 = ((x + w) / LOG_W) * 2.0f - 1.0f;
    float y0 = 1.0f - (y / LOG_H) * 2.0f;
    float y1 = 1.0f - ((y + h) / LOG_H) * 2.0f;
    float verts[16] = { x0,y0,0,0,  x1,y0,1,0,  x0,y1,0,1,  x1,y1,1,1 };
    glBindVertexArray(g->vao_quad);
    glBindBuffer(GL_ARRAY_BUFFER, g->vbo_quad);
    glBufferSubData(GL_ARRAY_BUFFER, 0, sizeof(verts), verts);
    glDrawArrays(GL_TRIANGLE_STRIP, 0, 4);
}

static void draw_glass_rect(GpuState *g, float x, float y, float w, float h, float r,
                            float tr, float tg, float tb, float ta, float active) {
    glUseProgram(g->prog_glass);
    glActiveTexture(GL_TEXTURE0);
    glBindTexture(GL_TEXTURE_2D, g->bg_tex);
    glUniform1i(glGetUniformLocation(g->prog_glass, "uBgTex"), 0);
    glUniform4f(glGetUniformLocation(g->prog_glass, "uRect"), x, y, w, h);
    glUniform2f(glGetUniformLocation(g->prog_glass, "uScreen"), (float)LOG_W, (float)LOG_H);
    glUniform1f(glGetUniformLocation(g->prog_glass, "uRadius"), r);
    glUniform4f(glGetUniformLocation(g->prog_glass, "uTint"), tr, tg, tb, ta);
    glUniform1f(glGetUniformLocation(g->prog_glass, "uActive"), active);
    draw_quad_px(g, x, y, w, h);
}

static void draw_solid(GpuState *g, float x, float y, float w, float h,
                       float r, float gr, float b, float a, bool circle) {
    glUseProgram(g->prog_solid);
    glUniform4f(glGetUniformLocation(g->prog_solid, "uColor"), r, gr, b, a);
    glUniform1f(glGetUniformLocation(g->prog_solid, "uCircle"), circle ? 1.0f : 0.0f);
    draw_quad_px(g, x, y, w, h);
}

static void draw_diverging_app(GpuState *g, const AppItem *app, float vp_h) {
    float t = clampf(app->open_anim, 0.0f, 1.0f);
    if (t <= 0.005f) return;
    float tx = 10.0f, ty = 10.0f, tw = LOG_W - 20.0f, th = vp_h - 20.0f;
    float verts[(MESH_N + 1) * (MESH_N + 1) * 4];
    int vi = 0;
    for (int iy = 0; iy <= MESH_N; iy++) {
        float v = (float)iy / MESH_N;
        float row_t = clampf((t - (1.0f - v) * 0.22f) / 0.78f, 0.0f, 1.0f);
        float ease = row_t * row_t * (3.0f - 2.0f * row_t);
        float spread = powf(ease, 0.72f);
        float x_left  = app->ox + (tx - app->ox) * spread;
        float x_right = (app->ox + app->ow) + ((tx + tw) - (app->ox + app->ow)) * spread;
        float y_top   = app->oy + (ty - app->oy) * ease;
        float y_bot   = (app->oy + app->oh) + ((ty + th) - (app->oy + app->oh)) * ease;
        float py = y_top + (y_bot - y_top) * v;
        for (int ix = 0; ix <= MESH_N; ix++) {
            float u = (float)ix / MESH_N;
            float px = x_left + (x_right - x_left) * u;
            verts[vi++] = (px / LOG_W) * 2.0f - 1.0f;
            verts[vi++] = 1.0f - (py / LOG_H) * 2.0f;
            verts[vi++] = u;
            verts[vi++] = v;
        }
    }
    glUseProgram(g->prog_app);
    glUniform2f(glGetUniformLocation(g->prog_app, "uSize"), tw, th);
    glUniform1f(glGetUniformLocation(g->prog_app, "uRadius"), 38.0f);
    glUniform4f(glGetUniformLocation(g->prog_app, "uBgColor"), 0.05f, 0.07f, 0.12f, 0.94f);
    glUniform4f(glGetUniformLocation(g->prog_app, "uAccent"), app->r, app->g, app->b, 1.0f);
    glUniform1f(glGetUniformLocation(g->prog_app, "uProgress"), t);
    glBindVertexArray(g->vao_mesh);
    glBindBuffer(GL_ARRAY_BUFFER, g->vbo_mesh);
    glBufferSubData(GL_ARRAY_BUFFER, 0, sizeof(verts), verts);
    glDrawElements(GL_TRIANGLES, g->mesh_idx_count, GL_UNSIGNED_SHORT, 0);
}

static int run_self_test(void) {
    ShellState st;
    init_state(&st);
    double t = 1.0;
    for (int k = 0; k < 10; k++) {
        st.sx = 500; st.sy = LOG_H - 20; st.cx = 500; st.cy = LOG_H - 180; st.consumed = false;
        handle_gesture_release(&st, t); t += 0.5;
        if (st.show_taskbar != ((k % 2) == 0)) { fprintf(stderr, "FAIL: taskbar toggle %d\n", k); return 1; }
    }
    st.sx = 40; st.sy = 60; st.cx = 160; st.cy = 60; st.consumed = false;
    handle_gesture_release(&st, t); t += 0.5;
    if (!st.show_agent || st.show_appbar) { fprintf(stderr, "FAIL: top-left agent\n"); return 1; }
    st.sx = 40; st.sy = 300; st.cx = 160; st.cy = 300; st.consumed = false;
    handle_gesture_release(&st, t); t += 0.5;
    if (!st.show_appbar) { fprintf(stderr, "FAIL: left appbar\n"); return 1; }
    for (int i = 0; i < MAX_APPS; i++) {
        float x, y, w, h;
        get_appbar_icon_rect(i, 1.0f, &x, &y, &w, &h);
        if (y + h > NOTCH_Y0 && y < NOTCH_Y1) { fprintf(stderr, "FAIL: notch overlap %d\n", i); return 1; }
    }
    st.sx = LOG_W - 20; st.sy = 200; st.cx = LOG_W - 140; st.cy = 200; st.consumed = false;
    handle_gesture_release(&st, t); t += 0.5;
    if (!st.show_cpe || st.show_kbd) { fprintf(stderr, "FAIL: right upper CPE\n"); return 1; }
    st.sx = LOG_W - 20; st.sy = 700; st.cx = LOG_W - 20; st.cy = 820; st.consumed = false;
    handle_gesture_release(&st, t); t += 0.5;
    if (!st.show_kbd) { fprintf(stderr, "FAIL: right lower kbd\n"); return 1; }
    st.sx = 1200; st.sy = 20; st.cx = 1200; st.cy = 150; st.consumed = false;
    handle_gesture_release(&st, t); t += 0.5;
    if (!st.show_switcher) { fprintf(stderr, "FAIL: switcher open\n"); return 1; }
    st.cam_x = DESK_POS[1][0]; st.cam_y = DESK_POS[1][1];
    handle_tap(&st, LOG_W * 0.5f, LOG_H * 0.5f);
    if (st.show_switcher || st.active_desk != 1) { fprintf(stderr, "FAIL: switcher tap\n"); return 1; }
    printf("M21_LIQUID_OS_SELF_TEST_PASSED_OK\n");
    return 0;
}

static int open_touch_evdev(int *min_x, int *max_x, int *min_y, int *max_y) {
    for (int i = 0; i < 16; i++) {
        char path[64];
        snprintf(path, sizeof(path), "/dev/input/event%d", i);
        int fd = open(path, O_RDONLY | O_NONBLOCK);
        if (fd < 0) continue;
        unsigned long absbits[(ABS_MAX / (8 * sizeof(unsigned long))) + 1] = {0};
        if (ioctl(fd, EVIOCGBIT(EV_ABS, sizeof(absbits)), absbits) >= 0) {
            if ((absbits[ABS_MT_POSITION_X / (8 * sizeof(unsigned long))] & (1UL << (ABS_MT_POSITION_X % (8 * sizeof(unsigned long))))) &&
                (absbits[ABS_MT_POSITION_Y / (8 * sizeof(unsigned long))] & (1UL << (ABS_MT_POSITION_Y % (8 * sizeof(unsigned long)))))) {
                struct input_absinfo ax, ay;
                ioctl(fd, EVIOCGABS(ABS_MT_POSITION_X), &ax);
                ioctl(fd, EVIOCGABS(ABS_MT_POSITION_Y), &ay);
                *min_x = ax.minimum; *max_x = ax.maximum > ax.minimum ? ax.maximum : 1080;
                *min_y = ay.minimum; *max_y = ay.maximum > ay.minimum ? ay.maximum : 2340;
                return fd;
            }
        }
        close(fd);
    }
    return -1;
}

int main(int argc, char **argv) {
    if (argc > 1 && strcmp(argv[1], "--self-test") == 0) return run_self_test();
    signal(SIGINT, on_sig);
    signal(SIGTERM, on_sig);

    int kms_fd = open("/dev/dri/card0", O_RDWR | O_CLOEXEC);
    if (kms_fd < 0) { perror("open card0"); return 1; }
    drmModeRes *res = drmModeGetResources(kms_fd);
    drmModeConnector *conn = NULL;
    for (int i = 0; res && i < res->count_connectors; i++) {
        drmModeConnector *c = drmModeGetConnector(kms_fd, res->connectors[i]);
        if (c && c->connection == DRM_MODE_CONNECTED && c->count_modes > 0) { conn = c; break; }
        if (c) drmModeFreeConnector(c);
    }
    if (!conn) { fprintf(stderr, "No KMS connector\n"); return 1; }
    drmModeModeInfo mode = conn->modes[0];
    uint32_t phys_w = mode.hdisplay, phys_h = mode.vdisplay;
    uint32_t crtc_id = res->crtcs[0];
    if (conn->encoder_id) {
        drmModeEncoder *enc = drmModeGetEncoder(kms_fd, conn->encoder_id);
        if (enc && enc->crtc_id) crtc_id = enc->crtc_id;
        if (enc) drmModeFreeEncoder(enc);
    }

    uint32_t fb_id[2] = {0};
    uint8_t *fb_map[2] = {0};
    uint64_t fb_size[2] = {0};
    for (int b = 0; b < 2; b++) {
        struct drm_mode_create_dumb creq = { .width = phys_w, .height = phys_h, .bpp = 32 };
        if (drmIoctl(kms_fd, DRM_IOCTL_MODE_CREATE_DUMB, &creq) < 0) { perror("CREATE_DUMB"); return 1; }
        fb_size[b] = creq.size;
        if (drmModeAddFB(kms_fd, phys_w, phys_h, 24, 32, creq.pitch, creq.handle, &fb_id[b]) < 0) { perror("AddFB"); return 1; }
        struct drm_mode_map_dumb mreq = { .handle = creq.handle };
        drmIoctl(kms_fd, DRM_IOCTL_MODE_MAP_DUMB, &mreq);
        fb_map[b] = mmap(0, creq.size, PROT_READ | PROT_WRITE, MAP_SHARED, kms_fd, mreq.offset);
    }

    int gpu_fd = open("/dev/dri/renderD128", O_RDWR | O_CLOEXEC);
    if (gpu_fd < 0) gpu_fd = kms_fd;
    struct gbm_device *gbm = gbm_create_device(gpu_fd);
    EGLDisplay edpy = eglGetPlatformDisplay(EGL_PLATFORM_GBM_KHR, gbm, NULL);
    eglInitialize(edpy, NULL, NULL);
    const EGLint cfg_attr[] = { EGL_RENDERABLE_TYPE, EGL_OPENGL_ES3_BIT, EGL_NONE };
    EGLConfig ecfg; EGLint ncfg = 0;
    eglChooseConfig(edpy, cfg_attr, &ecfg, 1, &ncfg);
    const EGLint ctx_attr[] = { EGL_CONTEXT_CLIENT_VERSION, 3, EGL_NONE };
    EGLContext ectx = eglCreateContext(edpy, ecfg, EGL_NO_CONTEXT, ctx_attr);
    eglMakeCurrent(edpy, EGL_NO_SURFACE, EGL_NO_SURFACE, ectx);

    GpuState gpu = {0};
    gpu.prog_wall  = link_prog(VS_QUAD, FS_WALLPAPER);
    gpu.prog_glass = link_prog(VS_QUAD, FS_LIQUID_GLASS);
    gpu.prog_app   = link_prog(VS_QUAD, FS_APP_SURFACE);
    gpu.prog_solid = link_prog(VS_QUAD, FS_SOLID);
    gpu.prog_scan  = link_prog(VS_QUAD, FS_SCANOUT);
    make_fbo(LOG_W, LOG_H, &gpu.bg_fbo, &gpu.bg_tex);
    make_fbo(LOG_W, LOG_H, &gpu.ui_fbo, &gpu.ui_tex);
    make_fbo((int)phys_w, (int)phys_h, &gpu.out_fbo, &gpu.out_tex);

    glGenVertexArrays(1, &gpu.vao_quad);
    glGenBuffers(1, &gpu.vbo_quad);
    glBindVertexArray(gpu.vao_quad);
    glBindBuffer(GL_ARRAY_BUFFER, gpu.vbo_quad);
    glBufferData(GL_ARRAY_BUFFER, 16 * sizeof(float), NULL, GL_DYNAMIC_DRAW);
    glEnableVertexAttribArray(0); glVertexAttribPointer(0, 2, GL_FLOAT, GL_FALSE, 4 * sizeof(float), (void*)0);
    glEnableVertexAttribArray(1); glVertexAttribPointer(1, 2, GL_FLOAT, GL_FALSE, 4 * sizeof(float), (void*)(2 * sizeof(float)));

    uint16_t idx[MESH_N * MESH_N * 6];
    int ii = 0;
    for (int y = 0; y < MESH_N; y++) {
        for (int x = 0; x < MESH_N; x++) {
            uint16_t a = (uint16_t)(y * (MESH_N + 1) + x);
            uint16_t b = a + 1, c = a + (MESH_N + 1), d = c + 1;
            idx[ii++] = a; idx[ii++] = b; idx[ii++] = c;
            idx[ii++] = b; idx[ii++] = d; idx[ii++] = c;
        }
    }
    gpu.mesh_idx_count = ii;
    glGenVertexArrays(1, &gpu.vao_mesh);
    glGenBuffers(1, &gpu.vbo_mesh);
    glGenBuffers(1, &gpu.ebo_mesh);
    glBindVertexArray(gpu.vao_mesh);
    glBindBuffer(GL_ARRAY_BUFFER, gpu.vbo_mesh);
    glBufferData(GL_ARRAY_BUFFER, (MESH_N + 1) * (MESH_N + 1) * 4 * sizeof(float), NULL, GL_DYNAMIC_DRAW);
    glBindBuffer(GL_ELEMENT_ARRAY_BUFFER, gpu.ebo_mesh);
    glBufferData(GL_ELEMENT_ARRAY_BUFFER, sizeof(idx), idx, GL_STATIC_DRAW);
    glEnableVertexAttribArray(0); glVertexAttribPointer(0, 2, GL_FLOAT, GL_FALSE, 4 * sizeof(float), (void*)0);
    glEnableVertexAttribArray(1); glVertexAttribPointer(1, 2, GL_FLOAT, GL_FALSE, 4 * sizeof(float), (void*)(2 * sizeof(float)));

    int min_x = 0, max_x = 1080, min_y = 0, max_y = 2340;
    int tfd = open_touch_evdev(&min_x, &max_x, &min_y, &max_y);
    int raw_x = 0, raw_y = 0;

    ShellState st;
    init_state(&st);
    double t0 = now_sec(), tprev = t0, tstat = 0.0;
    int cur_fb = 0;

    glEnable(GL_BLEND);
    glBlendFunc(GL_SRC_ALPHA, GL_ONE_MINUS_SRC_ALPHA);

    while (g_running) {
        double tnow = now_sec();
        float dt = clampf((float)(tnow - tprev), 0.004f, 0.05f);
        tprev = tnow;
        if (tnow - tstat > 2.0) { refresh_sys_stats(&st); tstat = tnow; }

        if (tfd >= 0) {
            struct input_event ev;
            while (read(tfd, &ev, sizeof(ev)) == (ssize_t)sizeof(ev)) {
                if (ev.type == EV_ABS) {
                    if (ev.code == ABS_MT_POSITION_X) raw_x = ev.value;
                    else if (ev.code == ABS_MT_POSITION_Y) raw_y = ev.value;
                    else if (ev.code == ABS_MT_TRACKING_ID) {
                        float nx = (float)(raw_x - min_x) / (float)(max_x - min_x);
                        float ny = (float)(raw_y - min_y) / (float)(max_y - min_y);
                        float lx = clampf(ny * LOG_W, 0.0f, (float)LOG_W);
                        float ly = clampf((1.0f - nx) * LOG_H, 0.0f, (float)LOG_H);
                        if (ev.value >= 0) {
                            st.down = true; st.consumed = false;
                            st.sx = st.cx = st.lx = lx; st.sy = st.cy = st.ly = ly;
                        } else if (st.down) {
                            st.down = false;
                            float move_dist = hypotf(st.cx - st.sx, st.cy - st.sy);
                            handle_gesture_release(&st, tnow);
                            if (!st.consumed && move_dist < 32.0f) handle_tap(&st, st.cx, st.cy);
                        }
                    }
                } else if (ev.type == EV_SYN && st.down) {
                    float nx = (float)(raw_x - min_x) / (float)(max_x - min_x);
                    float ny = (float)(raw_y - min_y) / (float)(max_y - min_y);
                    float lx = clampf(ny * LOG_W, 0.0f, (float)LOG_W);
                    float ly = clampf((1.0f - nx) * LOG_H, 0.0f, (float)LOG_H);
                    if (st.show_switcher) {
                        float dcx = -(lx - st.lx) / (LOG_W * 0.60f);
                        float dcy = -(ly - st.ly) / (LOG_H * 0.60f);
                        st.cam_x = clampf(st.cam_x + dcx, -1.35f, 1.35f);
                        st.cam_y = clampf(st.cam_y + dcy, -1.35f, 1.35f);
                        st.vel_x = dcx / dt * 0.35f; st.vel_y = dcy / dt * 0.35f;
                    }
                    st.lx = lx; st.ly = ly; st.cx = lx; st.cy = ly;
                }
            }
        }

        st.anim_appbar   = spring_step(st.anim_appbar,   st.show_appbar   ? 1.0f : 0.0f, dt, 16.0f);
        st.anim_taskbar  = spring_step(st.anim_taskbar,  st.show_taskbar  ? 1.0f : 0.0f, dt, 15.0f);
        st.anim_cpe      = spring_step(st.anim_cpe,      st.show_cpe      ? 1.0f : 0.0f, dt, 18.0f);
        st.anim_kbd      = spring_step(st.anim_kbd,      st.show_kbd      ? 1.0f : 0.0f, dt, 15.0f);
        st.anim_switcher = spring_step(st.anim_switcher, st.show_switcher ? 1.0f : 0.0f, dt, 12.0f);
        st.anim_agent    = spring_step(st.anim_agent,    st.show_agent    ? 1.0f : 0.0f, dt, 16.0f);

        if (st.show_switcher && !st.down) {
            st.cam_x = clampf(st.cam_x + st.vel_x * dt, -1.30f, 1.30f);
            st.cam_y = clampf(st.cam_y + st.vel_y * dt, -1.30f, 1.30f);
            st.vel_x *= expf(-6.5f * dt); st.vel_y *= expf(-6.5f * dt);
            float best_d = 999.0f;
            for (int i = 0; i < NUM_DESKS; i++) {
                float d = hypotf(st.cam_x - DESK_POS[i][0], st.cam_y - DESK_POS[i][1]);
                if (d < best_d) { best_d = d; st.focused_desk = i; }
            }
        }
        for (int i = 0; i < MAX_APPS; i++) {
            st.apps[i].open_anim = spring_step(st.apps[i].open_anim, st.apps[i].open_target, dt, 13.0f);
        }

        float vp_h = LOG_H - st.anim_taskbar * TASKBAR_H - st.anim_kbd * KBD_H;

        glBindFramebuffer(GL_FRAMEBUFFER, gpu.bg_fbo);
        glViewport(0, 0, LOG_W, LOG_H);
        glUseProgram(gpu.prog_wall);
        glUniform1f(glGetUniformLocation(gpu.prog_wall, "uTime"), (float)(tnow - t0));
        glUniform2f(glGetUniformLocation(gpu.prog_wall, "uCam"), st.cam_x, st.cam_y);
        draw_quad_px(&gpu, 0, 0, LOG_W, LOG_H);

        if (st.anim_switcher < 0.98f) {
            for (int i = 0; i < MAX_APPS; i++) {
                if (st.apps[i].desktop == st.active_desk && st.apps[i].open_anim > 0.005f) {
                    draw_diverging_app(&gpu, &st.apps[i], vp_h);
                }
            }
        }

        glBindFramebuffer(GL_READ_FRAMEBUFFER, gpu.bg_fbo);
        glBindFramebuffer(GL_DRAW_FRAMEBUFFER, gpu.ui_fbo);
        glBlitFramebuffer(0, 0, LOG_W, LOG_H, 0, 0, LOG_W, LOG_H, GL_COLOR_BUFFER_BIT, GL_NEAREST);
        glBindFramebuffer(GL_FRAMEBUFFER, gpu.ui_fbo);
        glViewport(0, 0, LOG_W, LOG_H);

        if (st.anim_switcher > 0.01f) {
            draw_solid(&gpu, 0, 0, LOG_W, LOG_H, 0.02f, 0.03f, 0.06f, 0.55f * st.anim_switcher, false);
            float scale = 1.0f - 0.44f * st.anim_switcher;
            float cw = LOG_W * scale, ch = LOG_H * scale;
            float gx = cw + 90.0f, gy = ch + 75.0f;
            for (int i = 0; i < NUM_DESKS; i++) {
                float cx = LOG_W * 0.5f + (DESK_POS[i][0] - st.cam_x) * gx * st.anim_switcher;
                float cy = LOG_H * 0.5f + (DESK_POS[i][1] - st.cam_y) * gy * st.anim_switcher;
                float foc = (i == st.focused_desk) ? 1.0f : 0.0f;
                draw_glass_rect(&gpu, cx - cw * 0.5f, cy - ch * 0.5f, cw, ch, 38.0f,
                                0.12f, 0.42f, 0.78f, 0.45f, foc);
            }
        }

        if (st.anim_appbar > 0.01f) {
            for (int i = 0; i < MAX_APPS; i++) {
                float x, y, w, h;
                get_appbar_icon_rect(i, st.anim_appbar, &x, &y, &w, &h);
                draw_glass_rect(&gpu, x, y, w, h, 22.0f, st.apps[i].r, st.apps[i].g, st.apps[i].b, 0.85f,
                                st.apps[i].running ? 1.0f : 0.0f);
                draw_solid(&gpu, x + 22, y + 22, w - 44, h - 44, st.apps[i].r, st.apps[i].g, st.apps[i].b, 0.92f, true);
            }
        }

        if (st.anim_taskbar > 0.01f) {
            float ty = LOG_H - st.anim_taskbar * TASKBAR_H + 10.0f;
            float lx = 26.0f;
            for (int i = 0; i < MAX_APPS; i++) {
                if (!st.apps[i].running) continue;
                draw_glass_rect(&gpu, lx, ty, 78.0f, 78.0f, 22.0f, st.apps[i].r, st.apps[i].g, st.apps[i].b, 0.85f,
                                (st.active_app == i) ? 1.0f : 0.0f);
                draw_solid(&gpu, lx + 22, ty + 22, 34, 34, st.apps[i].r, st.apps[i].g, st.apps[i].b, 0.95f, true);
                draw_solid(&gpu, lx + 35, ty + 84, 8, 8, 0.45f, 0.92f, 1.0f, 0.95f, true);
                lx += 94.0f;
            }
            const float cc_col[4][3] = {
                {0.96f, 0.28f, 0.32f}, {0.98f, 0.76f, 0.20f},
                {0.25f, 0.65f, 0.98f}, {0.16f, 0.84f, 0.62f}
            };
            float rx = LOG_W - 26.0f - 78.0f;
            for (int c = 0; c < 4; c++) {
                float act = (c == 3 && st.wifi_on) || (c == 2 && st.bt_on) || (c == 1 && st.torch_lvl > 0) ? 1.0f : 0.0f;
                draw_glass_rect(&gpu, rx, ty, 78.0f, 78.0f, 22.0f, cc_col[c][0], cc_col[c][1], cc_col[c][2], 0.80f, act);
                draw_solid(&gpu, rx + 25, ty + 25, 28, 28, cc_col[c][0], cc_col[c][1], cc_col[c][2], act > 0.5f ? 0.95f : 0.35f, true);
                rx -= 94.0f;
            }
        }

        if (st.anim_cpe > 0.01f) {
            float cy = -80.0f + st.anim_cpe * 96.0f;
            float cx = LOG_W - 356.0f;
            for (int b = 0; b < 3; b++) {
                draw_glass_rect(&gpu, cx + b * 114.0f, cy, 104.0f, 58.0f, 20.0f, 0.20f, 0.78f, 0.98f, 0.72f, 0.3f);
            }
        }

        if (st.anim_kbd > 0.01f) {
            float ky0 = LOG_H - st.anim_kbd * KBD_H + 14.0f;
            for (int r = 0; r < 4; r++) {
                int cols = (r == 3) ? 6 : 10;
                float kw = (LOG_W - 140.0f - (cols - 1) * 14.0f) / (float)cols;
                for (int c = 0; c < cols; c++) {
                    draw_glass_rect(&gpu, 70.0f + c * (kw + 14.0f), ky0 + r * 76.0f, kw, 64.0f, 18.0f,
                                    0.45f, 0.72f, 0.98f, 0.45f, 0.0f);
                }
            }
        }

        if (st.anim_agent > 0.01f) {
            float ax = -480.0f + st.anim_agent * 504.0f;
            draw_glass_rect(&gpu, ax, 24.0f, 450.0f, 170.0f, 28.0f, 0.32f, 0.78f, 0.98f, 0.65f, 1.0f);
            draw_solid(&gpu, ax + 28.0f, 134.0f, 394.0f, 20.0f, 0.15f, 0.20f, 0.30f, 0.75f, false);
            draw_solid(&gpu, ax + 28.0f, 134.0f, 394.0f * (clampf((float)st.agent_pct, 0.0f, 100.0f) / 100.0f),
                       20.0f, 0.15f, 0.92f, 0.85f, 0.98f, false);
        }

        glBindFramebuffer(GL_FRAMEBUFFER, gpu.out_fbo);
        glViewport(0, 0, (int)phys_w, (int)phys_h);
        glUseProgram(gpu.prog_scan);
        glActiveTexture(GL_TEXTURE0);
        glBindTexture(GL_TEXTURE_2D, gpu.ui_tex);
        glUniform1i(glGetUniformLocation(gpu.prog_scan, "uTex"), 0);
        float full[16] = { -1,-1, 0,0,  1,-1, 1,0,  -1,1, 0,1,  1,1, 1,1 };
        glBindVertexArray(gpu.vao_quad);
        glBindBuffer(GL_ARRAY_BUFFER, gpu.vbo_quad);
        glBufferSubData(GL_ARRAY_BUFFER, 0, sizeof(full), full);
        glDrawArrays(GL_TRIANGLE_STRIP, 0, 4);

        glReadPixels(0, 0, (int)phys_w, (int)phys_h, GL_RGBA, GL_UNSIGNED_BYTE, fb_map[cur_fb]);
        drmModeSetCrtc(kms_fd, crtc_id, fb_id[cur_fb], 0, 0, &conn->connector_id, 1, &mode);
        drmModeDirtyFB(kms_fd, fb_id[cur_fb], NULL, 0);
        cur_fb ^= 1;
    }

    for (int b = 0; b < 2; b++) munmap(fb_map[b], fb_size[b]);
    if (tfd >= 0) close(tfd);
    return 0;
}

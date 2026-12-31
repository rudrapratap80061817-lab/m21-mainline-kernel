import os, re, shutil

src = "liquid_os/m21_liquid_os.c"
bak = src + ".r6.bak"
assert os.path.exists(bak), "missing r6 backup"
shutil.copyfile(bak, src)
code = open(src).read()

# 1. Includes
inc_anchor = '#include "wlr-layer-shell-unstable-v1-client-protocol.h"'
inc_add = inc_anchor + '\n#include "wlr-foreign-toplevel-management-unstable-v1-client-protocol.h"\n#include "virtual-keyboard-unstable-v1-client-protocol.h"\n#include <poll.h>'
assert inc_anchor in code
code = code.replace(inc_anchor, inc_add, 1)

# 2. Forward declarations right after ShellState
code = code.replace("} ShellState;", """} ShellState;
static struct zwp_virtual_keyboard_v1 *g_wlvk = NULL;
static bool g_hud_dirty = true;
static ShellState *g_st_ptr = NULL;
static void wl_vk_combo(uint32_t mods, uint32_t keycode);
static void wl_goto_desktop(int d);
static void wl_vk_send_char(char ch);
static bool wl_toggle_or_focus_app(int app_idx);
static void wl_snap_app(int app_idx, int side);
""", 1)

# 3. Dual-layer HUD (scale=2 4x faster 60 FPS) + Virtual Keyboard + Foreign Toplevel
glob_anchor = "static double g_wl_px = 0, g_wl_py = 0;"
assert glob_anchor in code
r10_helpers = glob_anchor + r'''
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
"  <SPCE> = 65; <LWIN> = 133; <UP> = 111; <LEFT> = 113; <RGHT> = 114; <DOWN> = 116;\n"
" };\n"
" xkb_types \"complete\" { virtual_modifiers Super;\n"
"  type \"ONE_LEVEL\" { modifiers = none; level_name[Level1] = \"Any\"; };\n"
"  type \"TWO_LEVEL\" { modifiers = Shift; map[Shift] = Level2; level_name[Level1] = \"Base\"; level_name[Level2] = \"Shift\"; };\n"
" };\n"
" xkb_compatibility \"complete\" { interpret Any+AnyOf(all) { action = SetMods(modifiers=modMapMods); }; };\n"
" xkb_symbols \"pc+us\" {\n"
"  key <ESC> { [ Escape ] }; key <BKSP> { [ BackSpace ] }; key <TAB> { [ Tab ] }; key <RTRN> { [ Return ] }; key <SPCE> { [ space ] };\n"
"  key <LCTL> { [ Control_L ] }; key <LFSH> { [ Shift_L ] }; key <LWIN> { [ Super_L ] };\n"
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
"  modifier_map Shift { <LFSH> }; modifier_map Control { <LCTL> }; modifier_map Mod4 { <LWIN> };\n"
" };\n"
"};\n";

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
    if (!g_wlvk || !g_wldpy) return;
    if (mods & 1) zwp_virtual_keyboard_v1_key(g_wlvk, 0, 42, WL_KEYBOARD_KEY_STATE_PRESSED);
    if (mods & 4) zwp_virtual_keyboard_v1_key(g_wlvk, 0, 29, WL_KEYBOARD_KEY_STATE_PRESSED);
    if (mods & 64) zwp_virtual_keyboard_v1_key(g_wlvk, 0, 125, WL_KEYBOARD_KEY_STATE_PRESSED);
    if (mods) zwp_virtual_keyboard_v1_modifiers(g_wlvk, mods, 0, 0, 0);
    zwp_virtual_keyboard_v1_key(g_wlvk, 0, keycode, WL_KEYBOARD_KEY_STATE_PRESSED);
    zwp_virtual_keyboard_v1_key(g_wlvk, 0, keycode, WL_KEYBOARD_KEY_STATE_RELEASED);
    if (mods) zwp_virtual_keyboard_v1_modifiers(g_wlvk, 0, 0, 0, 0);
    if (mods & 64) zwp_virtual_keyboard_v1_key(g_wlvk, 0, 125, WL_KEYBOARD_KEY_STATE_RELEASED);
    if (mods & 4) zwp_virtual_keyboard_v1_key(g_wlvk, 0, 29, WL_KEYBOARD_KEY_STATE_RELEASED);
    if (mods & 1) zwp_virtual_keyboard_v1_key(g_wlvk, 0, 42, WL_KEYBOARD_KEY_STATE_RELEASED);
    wl_display_flush(g_wldpy);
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
    if (!g_wlvk) return;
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
    if (strstr(aid, "thunar") || strstr(aid, "Thunar")) return 1;
    if (strstr(aid, "chrom") || strstr(aid, "Chrom")) return 2;
    if (strstr(aid, "lxtask") || strstr(aid, "Lxtask")) return 3;
    if (strstr(aid, "nm-connection") || strstr(aid, "Nm-connection")) return 4;
    if (strstr(aid, "blueman") || strstr(aid, "Blueman")) return 5;
    if (strstr(aid, "pavucontrol") || strstr(aid, "Pavucontrol")) return 6;
    if (strstr(aid, "wofi")) return 7;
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
        wl_region_add(reg, g_wl_w - 24, 60, 24, g_wl_h - 120);
        wl_region_add(reg, 0, g_wl_h - 24, g_wl_w, 24);
        wl_region_add(reg, g_wl_w / 2 - 220, 0, 440, 20);
        if (st->agent_open) wl_region_add(reg, 0, 0, 160, 160);
        if (st->taskbar_open) wl_region_add(reg, 0, g_wl_h - (int)TASKBAR_H - 8, g_wl_w, (int)TASKBAR_H + 8);
        if (st->kbd_open) wl_region_add(reg, 0, g_wl_h - 530, g_wl_w, 530);
        if (st->cpe_open) wl_region_add(reg, g_wl_w - 370, 0, 370, 120);
        if (st->appbar_open) wl_region_add(reg, 0, 0, (int)APPBAR_W + 24, g_wl_h);
    }
    wl_surface_set_input_region(g_hudsurf, reg);
    wl_region_destroy(reg);
}
'''
code = code.replace(glob_anchor, r10_helpers, 1)

# 4. Reset on resize
cfg_old = "if (w > 0) g_wl_w = (int)w; if (h > 0) g_wl_h = (int)h; g_wl_cfg = true;"
cfg_new = "if (w > 0) g_wl_w = (int)w; if (h > 0) g_wl_h = (int)h; g_wl_cfg = true; g_bg_drawn = false; g_hud_dirty = true; g_last_input_region_hash = 0xFFFFFFFFu;"
assert cfg_old in code
code = code.replace(cfg_old, cfg_new, 1)

# 5. Bind foreign_toplevel + virtual_keyboard
glob_bind_anchor = 'else if (!strcmp(iface, zwlr_layer_shell_v1_interface.name)) g_wlls = wl_registry_bind(r, name, &zwlr_layer_shell_v1_interface, 1);'
glob_bind_new = glob_bind_anchor + '''
    else if (!strcmp(iface, zwlr_foreign_toplevel_manager_v1_interface.name)) { g_ft_mgr = wl_registry_bind(r, name, &zwlr_foreign_toplevel_manager_v1_interface, ver < 3 ? ver : 3); zwlr_foreign_toplevel_manager_v1_add_listener(g_ft_mgr, &g_ftm_l, NULL); }
    else if (!strcmp(iface, zwp_virtual_keyboard_manager_v1_interface.name)) g_vk_mgr = wl_registry_bind(r, name, &zwp_virtual_keyboard_manager_v1_interface, 1);'''
assert glob_bind_anchor in code
code = code.replace(glob_bind_anchor, glob_bind_new, 1)

# 6. Create g_hudsurf (LAYER_OVERLAY) + virtual keyboard
init_anchor = 'wl_surface_commit(g_wlsurf);\n    wl_display_roundtrip(g_wldpy);'
init_new = '''wl_surface_commit(g_wlsurf);
    g_hudsurf = wl_compositor_create_surface(g_wlcomp);
    g_hudlsurf = zwlr_layer_shell_v1_get_layer_surface(g_wlls, g_hudsurf, NULL, ZWLR_LAYER_SHELL_V1_LAYER_OVERLAY, "m21-liquid-hud");
    zwlr_layer_surface_v1_set_anchor(g_hudlsurf, ZWLR_LAYER_SURFACE_V1_ANCHOR_TOP | ZWLR_LAYER_SURFACE_V1_ANCHOR_BOTTOM | ZWLR_LAYER_SURFACE_V1_ANCHOR_LEFT | ZWLR_LAYER_SURFACE_V1_ANCHOR_RIGHT);
    zwlr_layer_surface_v1_set_exclusive_zone(g_hudlsurf, -1);
    zwlr_layer_surface_v1_set_keyboard_interactivity(g_hudlsurf, ZWLR_LAYER_SURFACE_V1_KEYBOARD_INTERACTIVITY_NONE);
    zwlr_layer_surface_v1_add_listener(g_hudlsurf, &g_wlls_l, NULL);
    wl_surface_commit(g_hudsurf);
    if (g_vk_mgr && g_wlseat) { g_wlvk = zwp_virtual_keyboard_manager_v1_create_virtual_keyboard(g_vk_mgr, g_wlseat); wl_vk_init_keymap(); }
    wl_display_roundtrip(g_wldpy);'''
assert init_anchor in code
code = code.replace(init_anchor, init_new, 1)

# 7. Half-res (scale=2) SHM buffers for 4x faster 60 FPS smooth HUD animations!
m_fmt = re.search(r'wl_shm_pool_create_buffer\([^;]+?(WL_SHM_FORMAT_\w+)\s*\)', code)
assert m_fmt
bg_fmt = m_fmt.group(1)
hud_fmt = bg_fmt.replace("XRGB", "ARGB").replace("XBGR", "ABGR")
buf_anchor = m_fmt.group(0) + ";"
hud_buf_code = buf_anchor + f'''
        uint32_t hpw = pw / 2, hph = ph / 2;
        size_t hsz = (size_t)hpw * (size_t)hph * 4;
        int hfd = memfd_create("m21-los-hud", MFD_CLOEXEC);
        if (hfd < 0 || ftruncate(hfd, (off_t)hsz) < 0) return false;
        g_hudmap[b] = mmap(NULL, hsz, PROT_READ | PROT_WRITE, MAP_SHARED, hfd, 0);
        if (g_hudmap[b] == MAP_FAILED) return false;
        struct wl_shm_pool *hp = wl_shm_create_pool(g_wlshm, hfd, (int32_t)hsz);
        g_hudbuf[b] = wl_shm_pool_create_buffer(hp, 0, (int32_t)hpw, (int32_t)hph, (int32_t)(hpw * 4), {hud_fmt});
        wl_shm_pool_destroy(hp); close(hfd);'''
code = code.replace(buf_anchor, hud_buf_code, 1)

# 8. Mark HUD dirty on input + wire send_key_to_focused
code = code.replace("wlev_push(EV_KEY, BTN_TOUCH, 1);", "g_hud_dirty = true; wlev_push(EV_KEY, BTN_TOUCH, 1);")
code = code.replace("wlev_push(EV_KEY, BTN_TOUCH, 0);", "g_hud_dirty = true; wlev_push(EV_KEY, BTN_TOUCH, 0);")
m_sk = re.search(r'static void send_key_to_focused\(ShellState \*st,\s*char ch\)\s*\{', code)
assert m_sk
code = code.replace(m_sk.group(0), m_sk.group(0) + "\n    if (g_wlvk) { wl_vk_send_char(ch); return; }", 1)

# 9. Launch ALL 8 real Linux apps via m21-run-app
launch_anchor = "if (app_idx == APP_FILES) files_reload(st);"
assert launch_anchor in code
launch_new = '''if (getenv("WAYLAND_DISPLAY")) {
        if (!wl_toggle_or_focus_app(app_idx)) {
            snprintf(st->pending_real_cmd, sizeof(st->pending_real_cmd), "/usr/local/bin/m21-run-app %d", app_idx);
        }
        g_hud_dirty = true;
        return;
    }
    ''' + launch_anchor
code = code.replace(launch_anchor, launch_new, 1)

# 10. Desktop Switcher real switch + remove EMPTY text + clean app names
sw_tap_old = "if (pt_in_rect(x, y, card)) { st->active_desk = d; st->switcher_open = false; return; }"
sw_tap_new = "if (pt_in_rect(x, y, card)) { st->active_desk = d; st->switcher_open = false; wl_goto_desktop(d); return; }"
assert sw_tap_old in code
code = code.replace(sw_tap_old, sw_tap_new, 1)
code = code.replace("delete_active_desktop(st); return;", "delete_active_desktop(st); wl_goto_desktop(st->active_desk); return;")
code = re.sub(r'draw_vec_str_center\(prog_seg,\s*"EMPTY"[^\n]+;', '/* clean wallpaper card, no EMPTY text */', code)
code = code.replace('"CALC","NOTES","SET","CLK"', '"WIFI","BT","AUDIO","APPS"')

# 11. Agent '+' app chooser tap + Copy / Paste / Enter real keystrokes
cpe_old = '''    if (st->cpe_open && y >= 20.0f && y <= 104.0f && x >= LOGICAL_W - 360.0f) {
        if (x >= LOGICAL_W - 130.0f) send_key_to_focused(st, '\\n');
        return;
    }'''
cpe_new = '''    if (st->agent_open && x >= 16.0f && x <= 148.0f && y >= 16.0f && y <= 148.0f) {
        snprintf(st->pending_real_cmd, sizeof(st->pending_real_cmd), "/usr/local/bin/m21-run-app 7");
        st->agent_open = false;
        g_hud_dirty = true;
        return;
    }
    if (st->cpe_open && y >= 20.0f && y <= 104.0f && x >= LOGICAL_W - 360.0f) {
        if (g_wlvk) {
            if (x < LOGICAL_W - 242.0f) wl_vk_combo(4, 46);
            else if (x < LOGICAL_W - 128.0f) wl_vk_combo(4, 47);
            else wl_vk_combo(0, 28);
        } else if (x >= LOGICAL_W - 130.0f) {
            send_key_to_focused(st, '\\n');
        }
        return;
    }'''
assert cpe_old in code
code = code.replace(cpe_old, cpe_new, 1)

# 12. Taskbar app toggle + REAL Wi-Fi & Bluetooth GUI Settings
tb_old = '''        int tapp = find_taskbar_app_at(st, x, y);
        if (tapp >= 0) {
            Rect org = {36.0f + tapp * 108.0f, LOGICAL_H - TASKBAR_H + 12.0f, 92.0f, 92.0f};
            desk_launch_app(st, tapp, org);
            return;
        }'''
tb_new = '''        int tapp = find_taskbar_app_at(st, x, y);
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
        }'''
assert tb_old in code
code = code.replace(tb_old, tb_new, 1)

wifi_old = 'if (pt_in_rect(x, y, cc_wifi))  { st->wifi_on = !st->wifi_on; int r = system(st->wifi_on ? "nmcli radio wifi on &" : "nmcli radio wifi off &"); (void)r; return; }'
wifi_new = 'if (pt_in_rect(x, y, cc_wifi))  { snprintf(st->pending_real_cmd, sizeof(st->pending_real_cmd), "/usr/local/bin/m21-run-app wifi"); st->taskbar_open = false; g_hud_dirty = true; return; }'
bt_old = 'if (pt_in_rect(x, y, cc_bt))    { st->bt_on = !st->bt_on; return; }'
bt_new = 'if (pt_in_rect(x, y, cc_bt))    { snprintf(st->pending_real_cmd, sizeof(st->pending_real_cmd), "/usr/local/bin/m21-run-app bt"); st->taskbar_open = false; g_hud_dirty = true; return; }'
assert wifi_old in code and bt_old in code
code = code.replace(wifi_old, wifi_new, 1).replace(bt_old, bt_new, 1)

# 13. Fix Desktop Shortcut tap in handle_tap (EXACT 2-line anchor inside handle_tap!)
tap_anchor = "    DesktopState *d = &st->desks[st->active_desk];\n    int apps[4]; Rect rects[4];"
tap_new = """    if (getenv("WAYLAND_DISPLAY")) {
        for (int i = 0; i < APP_COUNT; i++) {
            Rect sr = get_desk_shortcut_rect(i);
            if (pt_in_rect(x, y, sr)) {
                desk_launch_app(st, i, sr);
                return;
            }
        }
        return;
    }
    DesktopState *d = &st->desks[st->active_desk];
    int apps[4]; Rect rects[4];"""
assert tap_anchor in code, "missing handle_tap DesktopState anchor"
code = code.replace(tap_anchor, tap_new, 1)

# 14. Replace "AGENT 100%" bar with clean '+' Agent App Chooser button + remove touch dot
agent_old = '''        if (st.agent_anim > 0.01f) {
            float ax = lerpf(-380.0f, 24.0f, st.agent_anim);
            draw_box(prog_glass, (Rect){ax, 24.0f, 340.0f, 110.0f}, 30.0f, 1.0f, 1.0f, 1.0f, 0.98f * st.agent_anim, 0.0f);
            char ap[24]; snprintf(ap, sizeof(ap), "AGENT %d%%", st.agent_pct);
            draw_vec_str_left(prog_seg, ap, ax + 30.0f, 44.0f, 16.0f, 24.0f, 6.0f, 2.2f, 0.96f, 0.98f, 1.0f, st.agent_anim);'''
agent_new = '''        if (st.agent_anim > 0.01f) {
            float ax = lerpf(-140.0f, 24.0f, st.agent_anim);
            draw_box(prog_glass, (Rect){ax, 24.0f, 110.0f, 110.0f}, 30.0f, 1.0f, 1.0f, 1.0f, 0.98f * st.agent_anim, 0.0f);
            draw_vec_glyph(prog_seg, '+', ax + 28.0f, 52.0f, 54.0f, 54.0f, 5.0f, 0.96f, 0.98f, 1.0f, st.agent_anim, -1.0f);
            if (0) {'''
assert agent_old in code, "missing agent_anim block"
code = code.replace(agent_old, agent_new, 1)
code = code.replace(
    "draw_box(prog_glass, (Rect){ax + 30.0f, 92.0f, bar_w, 12.0f}, 6.0f, 0.24f, 0.88f, 1.0f, 0.92f * st.agent_anim, 2.0f);",
    "draw_box(prog_glass, (Rect){ax + 30.0f, 92.0f, bar_w, 12.0f}, 6.0f, 0.24f, 0.88f, 1.0f, 0.92f * st.agent_anim, 2.0f); }",
    1
)
code = code.replace("if (st.cur_vis) {", "if (0 && st.cur_vis) {", 1)

# 15. Set g_st_ptr everywhere + disable fake Liquid OS app windows in wl_mode
code = code.replace("init_state(&st);", "init_state(&st); g_st_ptr = &st;")
code = code.replace(
    "render_app_window(&st, prog_glass, prog_seg, apps[i], r,",
    "if (!wl_mode) render_app_window(&st, prog_glass, prog_seg, apps[i], r,",
    1
)

# 16. Dual-layer BG (full-res once) + HUD (scale=2 4x faster 60 FPS) + Idle 0% GPU poll()
sw_render_anchor = "        if (st.split_overlay_anim > 0.01f) {"
assert sw_render_anchor in code
bg_flush_code = '''        if (wl_mode) {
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
            glViewport(0, 0, (GLsizei)(phys_w / 2), (GLsizei)(phys_h / 2));
            glBlendFuncSeparate(GL_SRC_ALPHA, GL_ONE_MINUS_SRC_ALPHA, GL_ONE, GL_ONE_MINUS_SRC_ALPHA);
            glClearColor(0.0f, 0.0f, 0.0f, 0.0f);
            glClear(GL_COLOR_BUFFER_BIT);
        }
''' + sw_render_anchor
code = code.replace(sw_render_anchor, bg_flush_code, 1)

commit_old = '''        glReadPixels(0, 0, (GLsizei)phys_w, (GLsizei)phys_h, GL_RGBA, GL_UNSIGNED_BYTE, fb_map[cur_fb]);
        if (wl_mode) {
            wl_surface_set_buffer_transform(g_wlsurf, WL_OUTPUT_TRANSFORM_270);
            wl_surface_attach(g_wlsurf, g_wlbuf[cur_fb], 0, 0);
            wl_surface_damage_buffer(g_wlsurf, 0, 0, (int32_t)phys_w, (int32_t)phys_h);
            wl_surface_commit(g_wlsurf);'''
commit_new = '''        if (!wl_mode) glReadPixels(0, 0, (GLsizei)phys_w, (GLsizei)phys_h, GL_RGBA, GL_UNSIGNED_BYTE, fb_map[cur_fb]);
        if (wl_mode) {
            glReadPixels(0, 0, (GLsizei)(phys_w / 2), (GLsizei)(phys_h / 2), GL_RGBA, GL_UNSIGNED_BYTE, g_hudmap[cur_fb]);
            glViewport(0, 0, (GLsizei)phys_w, (GLsizei)phys_h);
            wl_surface_set_buffer_transform(g_hudsurf, WL_OUTPUT_TRANSFORM_270);
            wl_surface_set_buffer_scale(g_hudsurf, 2);
            wl_surface_attach(g_hudsurf, g_hudbuf[cur_fb], 0, 0);
            wl_surface_damage_buffer(g_hudsurf, 0, 0, (int32_t)(phys_w / 2), (int32_t)(phys_h / 2));
            wl_surface_commit(g_hudsurf);'''
assert commit_old in code
code = code.replace(commit_old, commit_new, 1)


code = code.replace(
    "desk_drop_split(&st, st.drag_app_idx, st.hover_side, st.hover_slot);",
    "desk_drop_split(&st, st.drag_app_idx, st.hover_side, st.hover_slot); if (wl_mode) wl_snap_app(st.drag_app_idx, st.hover_side);",
    1,
)

open(src, "w").write(code)
print("PATCH_R10_OK bg_fmt=", bg_fmt, "hud_fmt=", hud_fmt)

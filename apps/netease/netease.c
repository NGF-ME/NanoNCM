/*
 * NetEase — 网易云音乐 client for the iPod nano 7 over Bluetooth PAN.
 *
 * Talks to the NanoNCM service: ncm_call() runs NetEase API requests in the
 * service (eapi/weapi encryption, cookie jar), the player lives in the service
 * so playback continues after this app exits. Screens: home, QR login,
 * playlists, playlist tracks, search (pinyin IME, 26-key and 9-key), now playing.
 */
#include <string.h>
#include <stdio.h>
#include <stdlib.h>
#include "hb_sdk.h"
#include "hb_lv_surface.h"
#include "hb_shared.h"
#include "lvgl/lvgl.h"
#include "nano_os.h"
#include "nanonet_client.h"
#include "ncm_client.h"
#include "nn_font.h"
#include "jscan.h"
#include "libs/qrcode/qrcodegen.h"
#include "hb_touch_mb.h"

#define C_BG      0x101014
#define C_CARD    0x1c1c22
#define C_RED     0xdc2626
#define C_TEXT    0xf1f5f9
#define C_DIM     0x94a3b8
#define C_OK      0x22c55e
#define C_FAIL    0xef4444
#define C_BLUE    0x3b82f6
#define C_AMBER   0xf59e0b
#define MAX_ITEMS 500      /* list rows built from one response */
#define MAX_IDS   2000     /* playlist track ids (play-all queue) */
#define TR_PAGE   100      /* song details fetched per page */

static nanoncm_api_t *s_api;
static const lv_font_t *s_font = &lv_font_montserrat_16;   /* CJK when the asset loads */
static lv_obj_t *s_title, *s_back, *s_body, *s_mini, *s_mini_title, *s_mini_play;
static lv_obj_t *s_np_dl, *s_np_rep, *s_dl_status, *s_dl_btns;   /* reset on every screen change */
static uint32_t s_gen;              /* bumps on every screen change */
static uint32_t s_last_ms, s_last_status_ms;
static ncm_player_status_t s_ps;

/* list data for the current screen */
static uint64_t s_ids[MAX_IDS];
static int s_nids;
static uint64_t s_uid;
static char s_nick[64];
static char s_level[16] = "exhigh";

/* ---- async requests ------------------------------------------------------ */

typedef void (*req_cb_t)(const char *body, int status, void *ud);
typedef struct { int id; uint32_t gen; req_cb_t cb; void *ud; } pending_t;
static pending_t s_pend[8];

static bool request(const char *path, const char *json, int crypto, req_cb_t cb, void *ud)
{
    if (!s_api) return false;
    for (int i = 0; i < 8; i++) {
        if (s_pend[i].id) continue;
        int id = s_api->ncm_call(path, json, crypto);
        if (id <= 0) return false;
        s_pend[i] = (pending_t){ id, s_gen, cb, ud };
        return true;
    }
    return false;
}

static void poll_requests(void)
{
    for (int i = 0; i < 8; i++) {
        pending_t p = s_pend[i];
        if (!p.id) continue;
        const char *body = NULL;
        uint32_t len = 0;
        int st = 0;
        ncm_req_state_t rs = s_api->req_poll(p.id, &body, &len, &st);
        if (rs == NCM_REQ_PENDING) continue;
        s_pend[i].id = 0;
        if (p.gen == s_gen && p.cb) p.cb(rs == NCM_REQ_DONE ? body : NULL, st, p.ud);
        s_api->req_free(p.id);
    }
}

/* ---- widgets --------------------------------------------------------------- */

/* Setting a label's text invalidates (redraws) it even when nothing changed. */
static void set_text(lv_obj_t *l, const char *t)
{
    if (!l) return;
    const char *cur = lv_label_get_text(l);
    if (cur && !strcmp(cur, t)) return;
    lv_label_set_text(l, t);
}

/* A short message floating above the mini bar; hidden again by on_frame. */
static lv_obj_t *s_toast;
static uint32_t s_toast_until;

static void toast(const char *t)
{
    if (!s_toast) {
        s_toast = lv_label_create(lv_layer_top());
        lv_obj_set_width(s_toast, 216);
        lv_label_set_long_mode(s_toast, LV_LABEL_LONG_WRAP);
        lv_obj_set_style_text_align(s_toast, LV_TEXT_ALIGN_CENTER, 0);
        lv_obj_set_style_bg_color(s_toast, lv_color_hex(0x334155), 0);
        lv_obj_set_style_bg_opa(s_toast, LV_OPA_COVER, 0);
        lv_obj_set_style_text_color(s_toast, lv_color_hex(0xf1f5f9), 0);
        lv_obj_set_style_radius(s_toast, 10, 0);
        lv_obj_set_style_pad_all(s_toast, 10, 0);
        lv_obj_align(s_toast, LV_ALIGN_BOTTOM_MID, 0, -64);
    }
    lv_label_set_text(s_toast, t);
    lv_obj_remove_flag(s_toast, LV_OBJ_FLAG_HIDDEN);
    lv_obj_move_foreground(s_toast);
    s_toast_until = hb_time_uptime_ms() + 2500;
}

static void toast_tick(uint32_t now)
{
    if (s_toast && !lv_obj_has_flag(s_toast, LV_OBJ_FLAG_HIDDEN) && (int32_t)(now - s_toast_until) >= 0)
        lv_obj_add_flag(s_toast, LV_OBJ_FLAG_HIDDEN);
}

/* Feedback right after songs were handed to the download queue. */
static void toast_dl_added(int n, int total)
{
    char buf[128];
    if (n < 0) { toast("下载启动失败"); return; }
    if (n == 0) { toast(total > 1 ? "这些歌曲都已下载或已在下载队列中" : "已在下载队列中"); return; }
    if (total == 1 && s_ps.song_id && s_ps.state != NCM_PLAY_STOPPED && s_ps.buffered_pct < 100) {
        toast("已加入下载\n正在在线播放的这首会随播放一起保存，不用重新下载");
        return;
    }
    ncm_dl_status_t st;
    s_api->dl_status(&st);
    int k = total > 1 ? snprintf(buf, sizeof buf, "已加入下载队列 %d 首", n)
                      : snprintf(buf, sizeof buf, "已加入下载队列");
    if (total == 1 && s_ps.song_id && st.current_id == s_ps.song_id)
        snprintf(buf + k, sizeof buf - (size_t)k, "\n正在下载，可在首页“下载管理”查看进度");
    else if (st.pending > n)
        snprintf(buf + k, sizeof buf - (size_t)k, "\n前面还有 %d 首，可在首页“下载管理”查看", (int)st.pending - n);
    else
        snprintf(buf + k, sizeof buf - (size_t)k, "\n可在首页“下载管理”查看进度");
    toast(buf);
}

static lv_obj_t *label(lv_obj_t *parent, const char *text, uint32_t color)
{
    lv_obj_t *l = lv_label_create(parent);
    lv_label_set_text(l, text);
    lv_obj_set_style_text_color(l, lv_color_hex(color), 0);
    lv_obj_set_width(l, LV_PCT(100));
    lv_label_set_long_mode(l, LV_LABEL_LONG_WRAP);
    return l;
}

static lv_obj_t *button(lv_obj_t *parent, const char *text, lv_event_cb_t cb, void *ud, uint32_t color)
{
    lv_obj_t *b = lv_button_create(parent);
    lv_obj_set_width(b, LV_PCT(100));
    lv_obj_set_height(b, 44);
    lv_obj_set_style_bg_color(b, lv_color_hex(color), 0);
    lv_obj_set_style_radius(b, 10, 0);
    lv_obj_add_event_cb(b, cb, LV_EVENT_CLICKED, ud);
    lv_obj_t *l = lv_label_create(b);
    lv_label_set_text(l, text);
    lv_obj_center(l);
    return b;
}

/* ---- tap vs. scroll ----------------------------------------------------------
   A quick flick can reach LVGL as just "pressed here, released here" (the frame
   is slow while a long list redraws), and a touch that stops a momentum scroll is
   a press/release too; LVGL reports both as CLICKED. Rows only act on a tap that
   neither started during a scroll nor saw one, and did not move. */
static uint32_t s_last_scroll_ms, s_press_ms;
static lv_point_t s_press_pt;
static bool s_press_during_scroll;

static void on_list_scroll(lv_event_t *e) { (void)e; s_last_scroll_ms = hb_time_uptime_ms(); }

static void on_row_pressed(lv_event_t *e)
{
    (void)e;
    uint32_t now = hb_time_uptime_ms();
    s_press_ms = now;
    s_press_during_scroll = now - s_last_scroll_ms < 250;
    lv_indev_t *in = lv_indev_active();
    if (in) lv_indev_get_point(in, &s_press_pt);
}

static bool tap_ok(lv_event_t *e)
{
    (void)e;
    if (s_press_during_scroll) return false;
    if (s_last_scroll_ms >= s_press_ms) return false;           /* scrolled while held */
    lv_point_t p = s_press_pt;
    hb_touch_state_t t;
    if (hb_touch_mb_read(&t)) { p.x = t.x; p.y = t.y; }     /* true lift-off point */
    else {
        lv_indev_t *in = lv_indev_active();
        if (in) lv_indev_get_point(in, &p);
    }
    if (LV_ABS(p.x - s_press_pt.x) > 12 || LV_ABS(p.y - s_press_pt.y) > 12) return false;
    return true;
}

static lv_obj_t *list(void)
{
    lv_obj_t *l = lv_list_create(s_body);
    lv_obj_set_width(l, LV_PCT(100));
    lv_obj_set_flex_grow(l, 1);
    lv_obj_set_style_bg_color(l, lv_color_hex(C_CARD), 0);
    lv_obj_set_style_border_width(l, 0, 0);
    lv_obj_set_style_pad_all(l, 0, 0);
    lv_obj_add_event_cb(l, on_list_scroll, LV_EVENT_SCROLL, NULL);
    lv_obj_add_event_cb(l, on_list_scroll, LV_EVENT_SCROLL_BEGIN, NULL);
    return l;
}

static lv_obj_t *list_item(lv_obj_t *l, const char *main_text, const char *sub, lv_event_cb_t cb, intptr_t idx)
{
    lv_obj_t *b = lv_list_add_button(l, NULL, NULL);
    lv_obj_set_flex_flow(b, LV_FLEX_FLOW_COLUMN);
    lv_obj_set_style_pad_ver(b, 6, 0);
    lv_obj_set_style_bg_color(b, lv_color_hex(C_CARD), 0);
    lv_obj_set_style_text_color(b, lv_color_hex(C_TEXT), 0);
    lv_obj_t *t = lv_label_create(b);
    lv_label_set_text(t, main_text);
    lv_label_set_long_mode(t, LV_LABEL_LONG_DOT);
    lv_obj_set_width(t, LV_PCT(100));
    if (sub && *sub) {
        lv_obj_t *s = lv_label_create(b);
        lv_label_set_text(s, sub);
        lv_label_set_long_mode(s, LV_LABEL_LONG_DOT);
        lv_obj_set_width(s, LV_PCT(100));
        lv_obj_set_style_text_color(s, lv_color_hex(C_DIM), 0);
    }
    lv_obj_add_event_cb(b, on_row_pressed, LV_EVENT_PRESSED, NULL);
    lv_obj_add_event_cb(b, cb, LV_EVENT_CLICKED, (void *)idx);
    return b;
}

/* ---- navigation --------------------------------------------------------------- */

typedef enum { SC_HOME, SC_LOGIN, SC_PLAYLISTS, SC_TRACKS, SC_SEARCH, SC_NOW, SC_CACHE, SC_DOWNLOADS } screen_t;
static screen_t s_screen, s_stack[8];
static int s_depth;
static void show(screen_t sc);
static void build(screen_t sc);
static void dl_leave(void);

static void go(screen_t sc)
{
    if (s_depth < 8) s_stack[s_depth++] = s_screen;
    show(sc);
}
static void on_back(lv_event_t *e) { (void)e; show(s_depth ? s_stack[--s_depth] : SC_HOME); }

static void show(screen_t sc)
{
    s_gen++;
    if (s_screen == SC_DOWNLOADS || sc == SC_DOWNLOADS) dl_leave();
    s_screen = sc;
    lv_obj_clean(s_body);
    s_np_dl = s_np_rep = NULL;
    s_dl_status = NULL;
    s_dl_btns = NULL;
    if (sc == SC_HOME) s_depth = 0;
    if (s_depth) lv_obj_remove_flag(s_back, LV_OBJ_FLAG_HIDDEN);
    else lv_obj_add_flag(s_back, LV_OBJ_FLAG_HIDDEN);
    /* the now-playing screen has its own controls: give it the mini bar's room */
    if (sc == SC_NOW) lv_obj_add_flag(s_mini, LV_OBJ_FLAG_HIDDEN);
    else lv_obj_remove_flag(s_mini, LV_OBJ_FLAG_HIDDEN);
    lv_obj_set_style_pad_row(s_body, sc == SC_NOW ? 6 : 8, 0);
    lv_obj_set_scrollbar_mode(s_body, sc == SC_NOW ? LV_SCROLLBAR_MODE_OFF : LV_SCROLLBAR_MODE_AUTO);
    lv_obj_scroll_to_y(s_body, 0, LV_ANIM_OFF);
    build(sc);
}

/* ---- now playing helpers --------------------------------------------------- */

static void play_ids(int start)
{
    if (!s_api || s_nids <= 0) return;
    s_api->player_set_level(s_level);
    s_api->player_set_queue(s_ids, s_nids, start);
    go(SC_NOW);
}

static void artists(const char *song, char *out, size_t n)
{
    out[0] = 0;
    js_iter_t it;
    const char *a;
    js_arr_begin(&it, js_get(song, "ar"));
    while ((a = js_arr_next(&it))) {
        size_t k = strlen(out);
        if (k && k + 3 < n) { strcat(out, " / "); k += 3; }
        if (k + 1 < n) js_str(js_get(a, "name"), out + k, n - k);
    }
}

/* Sub-line for a song row; downloaded songs get a marker. */
static void song_sub(uint64_t id, const char *ar, const char *al, char *out, size_t n)
{
    bool kept = s_api && s_api->dl_is_kept && s_api->dl_is_kept(id);
    snprintf(out, n, "%s%s%s%s", kept ? LV_SYMBOL_DOWNLOAD " " : "", ar, al[0] ? " - " : "", al);
}

/* Fill a list with songs from a JSON array (search results / playlist tracks). */
static lv_obj_t *s_song_list;
static void on_song(lv_event_t *e) { if (tap_ok(e)) play_ids((int)(intptr_t)lv_event_get_user_data(e)); }

static int fill_songs(const char *arr)
{
    js_iter_t it;
    const char *s;
    s_nids = 0;
    js_arr_begin(&it, arr);
    while ((s = js_arr_next(&it)) && s_nids < MAX_ITEMS) {
        char name[128], ar[96], al[96], sub[200];
        js_str(js_get(s, "name"), name, sizeof name);
        artists(s, ar, sizeof ar);
        js_str(js_path(s, "al.name"), al, sizeof al);
        s_ids[s_nids] = (uint64_t)js_int(js_get(s, "id"), 0);
        song_sub(s_ids[s_nids], ar, al, sub, sizeof sub);
        list_item(s_song_list, name, sub, on_song, s_nids);
        s_nids++;
    }
    return s_nids;
}

/* ---- HOME -------------------------------------------------------------------- */

static lv_obj_t *s_home_status;
static int s_home_bt = -1;        /* NN_BT_* the home screen was built for */

static const char *bt_offline_text(const nn_bt_status_t *bt)
{
    switch (bt->state) {
    case NN_BT_STARTING: case NN_BT_CONNECTING: case NN_BT_CONNECTED: return "正在连接手机的蓝牙网络…";
    case NN_BT_ERROR: return "蓝牙不可用：请先在 iPod 设置中打开蓝牙";
    default: return "未联网：请先在 BT PAN 中连接手机热点";
    }
}

static void on_account(const char *body, int st, void *ud)
{
    (void)ud;
    if (!body) { lv_label_set_text_fmt(s_home_status, "账号信息获取失败 (%d)", st); return; }
    s_uid = (uint64_t)js_int(js_path(body, "profile.userId"), 0);
    if (!s_uid) s_uid = (uint64_t)js_int(js_path(body, "account.id"), 0);
    js_str(js_path(body, "profile.nickname"), s_nick, sizeof s_nick);
    if (s_uid) lv_label_set_text_fmt(s_home_status, "已登录: %s", s_nick[0] ? s_nick : "(无昵称)");
    else lv_label_set_text(s_home_status, "登录已失效，请重新扫码");
}

static void on_go_login(lv_event_t *e) { (void)e; go(SC_LOGIN); }
static void on_go_playlists(lv_event_t *e) { (void)e; go(SC_PLAYLISTS); }
static void on_go_search(lv_event_t *e) { (void)e; go(SC_SEARCH); }
static void on_go_now(lv_event_t *e) { (void)e; go(SC_NOW); }
static void on_go_cache(lv_event_t *e) { (void)e; go(SC_CACHE); }
static void on_go_downloads(lv_event_t *e) { (void)e; go(SC_DOWNLOADS); }
static int s_pl_n;   /* playlist cache size (defined with the cache below) */
static void on_logout(lv_event_t *e)
{
    (void)e;
    if (s_api) s_api->ncm_logout();
    s_uid = 0;
    s_nick[0] = 0;
    s_pl_n = -1;
    show(SC_HOME);
}

static const char *const LEVELS[] = { "standard", "higher", "exhigh", "lossless", "hires" };
static const char *const LEVEL_NAMES = "标准 128k\n较高 192k\n极高 320k\n无损 FLAC\nHi-Res";
static void on_level(lv_event_t *e)
{
    uint32_t i = lv_dropdown_get_selected(lv_event_get_target(e));
    if (i < 5) {
        strlcpy(s_level, LEVELS[i], sizeof s_level);
        if (s_api) s_api->player_set_level(s_level);
    }
}

static void build_home(void)
{
    lv_label_set_text(s_title, "网易云音乐");
    lv_obj_t *card = lv_obj_create(s_body);
    lv_obj_set_size(card, LV_PCT(100), LV_SIZE_CONTENT);
    lv_obj_set_style_bg_color(card, lv_color_hex(C_CARD), 0);
    lv_obj_set_style_border_width(card, 0, 0);
    s_home_status = label(card, "", C_TEXT);
    if (!s_api) {
        lv_label_set_text(s_home_status, "NanoNCM 服务不可用");
        return;
    }
    nn_bt_status_t bt;
    s_api->net->bt_get_status(&bt);
    bool online = bt.state == NN_BT_ONLINE;
    bool logged = s_api->ncm_logged_in();
    s_home_bt = bt.state;
    if (!online) lv_label_set_text(s_home_status, bt_offline_text(&bt));
    else if (!logged) lv_label_set_text(s_home_status, "未登录");
    else if (s_uid) lv_label_set_text_fmt(s_home_status, "已登录: %s", s_nick);
    else {
        lv_label_set_text(s_home_status, "正在获取账号信息...");
        request("/api/nuser/account/get", "{}", 1, on_account, NULL);
    }
    if (!logged) button(s_body, LV_SYMBOL_IMAGE "  扫码登录", on_go_login, NULL, C_RED);
    else button(s_body, LV_SYMBOL_LIST "  我的歌单", on_go_playlists, NULL, C_RED);
    button(s_body, LV_SYMBOL_EYE_OPEN "  搜索", on_go_search, NULL, 0x374151);
    button(s_body, LV_SYMBOL_AUDIO "  正在播放", on_go_now, NULL, 0x374151);
    button(s_body, LV_SYMBOL_DOWNLOAD "  下载管理", on_go_downloads, NULL, 0x374151);

    lv_obj_t *row = lv_obj_create(s_body);
    lv_obj_set_size(row, LV_PCT(100), LV_SIZE_CONTENT);
    lv_obj_set_flex_flow(row, LV_FLEX_FLOW_ROW);
    lv_obj_set_flex_align(row, LV_FLEX_ALIGN_SPACE_BETWEEN, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER);
    lv_obj_set_style_bg_opa(row, LV_OPA_TRANSP, 0);
    lv_obj_set_style_border_width(row, 0, 0);
    lv_obj_set_style_pad_all(row, 0, 0);
    lv_obj_t *ql = lv_label_create(row);
    lv_label_set_text(ql, "音质");
    lv_obj_t *dd = lv_dropdown_create(row);
    lv_dropdown_set_options_static(dd, LEVEL_NAMES);
    for (int i = 0; i < 5; i++) if (!strcmp(s_level, LEVELS[i])) lv_dropdown_set_selected(dd, (uint32_t)i);
    lv_obj_set_width(dd, 150);
    lv_obj_add_event_cb(dd, on_level, LV_EVENT_VALUE_CHANGED, NULL);

    button(s_body, LV_SYMBOL_DRIVE "  缓存设置", on_go_cache, NULL, 0x374151);
    if (logged) button(s_body, "退出登录", on_logout, NULL, 0x262626);
}

/* ---- LOGIN (QR) -------------------------------------------------------------- */

#define QR_PX 200
static lv_obj_t *s_qr, *s_qr_status;
static uint32_t *s_qr_buf;

/* Render with qrcodegen into a plain XRGB8888 canvas: lv_qrcode's I1 canvas
   does not show through the NanoApps compositor. */
static bool qr_draw(const char *text)
{
    static uint8_t qr[qrcodegen_BUFFER_LEN_FOR_VERSION(10)], tmp[qrcodegen_BUFFER_LEN_FOR_VERSION(10)];
    if (!qrcodegen_encodeText(text, tmp, qr, qrcodegen_Ecc_MEDIUM, 1, 10, qrcodegen_Mask_AUTO, true))
        return false;
    int n = qrcodegen_getSize(qr), quiet = 2, scale = QR_PX / (n + 2 * quiet);
    int off = (QR_PX - n * scale) / 2;
    for (int y = 0; y < QR_PX; y++)
        for (int x = 0; x < QR_PX; x++) {
            int mx = (x - off) / scale, my = (y - off) / scale;
            bool dark = x >= off && y >= off && mx < n && my < n && qrcodegen_getModule(qr, mx, my);
            s_qr_buf[y * QR_PX + x] = dark ? 0xff000000u : 0xffffffffu;
        }
    lv_obj_invalidate(s_qr);
    return true;
}
static char s_qr_key[64];
static uint32_t s_qr_next;

static void on_qr_check(const char *body, int st, void *ud);

static void on_qr_key(const char *body, int st, void *ud)
{
    (void)ud;
    if (!body || js_str(js_get(body, "unikey"), s_qr_key, sizeof s_qr_key) <= 0) {
        lv_label_set_text_fmt(s_qr_status, "获取二维码失败 (%d)", st);
        return;
    }
    char url[128];
    snprintf(url, sizeof url, "https://music.163.com/login?codekey=%s", s_qr_key);
    if (!qr_draw(url)) { lv_label_set_text(s_qr_status, "二维码生成失败"); return; }
    lv_label_set_text(s_qr_status, "请使用网易云音乐 App 扫码");
    s_qr_next = hb_time_uptime_ms() + 2000;
}

static void on_qr_check(const char *body, int st, void *ud)
{
    (void)ud;
    if (!body) { lv_label_set_text_fmt(s_qr_status, "网络错误 (%d)，重试中", st); s_qr_next = hb_time_uptime_ms() + 3000; return; }
    int code = (int)js_int(js_get(body, "code"), 0);
    char nick[64] = "";
    switch (code) {
    case 800: lv_label_set_text(s_qr_status, "二维码已过期，点刷新"); s_qr_key[0] = 0; return;
    case 801: lv_label_set_text(s_qr_status, "等待扫码..."); break;
    case 802:
        js_str(js_get(body, "nickname"), nick, sizeof nick);
        lv_label_set_text_fmt(s_qr_status, "%s 已扫码，请在手机上确认", nick);
        break;
    case 803:
        lv_label_set_text(s_qr_status, "登录成功");
        s_uid = 0;
        show(SC_HOME);
        return;
    default:
        lv_label_set_text_fmt(s_qr_status, "状态 %d", code);
        break;
    }
    s_qr_next = hb_time_uptime_ms() + 2000;
}

static void qr_refresh(void)
{
    s_qr_key[0] = 0;
    s_qr_next = 0;
    lv_label_set_text(s_qr_status, "正在获取二维码...");
    request("/api/login/qrcode/unikey", "{\"type\":3}", 0, on_qr_key, NULL);
}
static void on_qr_refresh(lv_event_t *e) { (void)e; qr_refresh(); }

static void qr_tick(void)
{
    if (s_screen != SC_LOGIN || !s_qr_key[0] || !s_qr_next || hb_time_uptime_ms() < s_qr_next) return;
    s_qr_next = 0;
    char json[128];
    snprintf(json, sizeof json, "{\"key\":\"%s\",\"type\":3}", s_qr_key);
    request("/api/login/qrcode/client/login", json, 0, on_qr_check, NULL);
}

static void build_login(void)
{
    lv_label_set_text(s_title, "扫码登录");
    lv_obj_set_flex_align(s_body, LV_FLEX_ALIGN_START, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER);
    if (!s_qr_buf) s_qr_buf = malloc(QR_PX * QR_PX * 4);
    if (!s_qr_buf) { label(s_body, "内存不足", C_TEXT); return; }
    for (int i = 0; i < QR_PX * QR_PX; i++) s_qr_buf[i] = 0xffffffffu;
    s_qr = lv_canvas_create(s_body);
    lv_canvas_set_buffer(s_qr, s_qr_buf, QR_PX, QR_PX, LV_COLOR_FORMAT_XRGB8888);
    s_qr_status = label(s_body, "", C_TEXT);
    lv_obj_set_style_text_align(s_qr_status, LV_TEXT_ALIGN_CENTER, 0);
    button(s_body, LV_SYMBOL_REFRESH "  刷新", on_qr_refresh, NULL, 0x374151);
    qr_refresh();
}

/* ---- PLAYLISTS -------------------------------------------------------------- */

static lv_obj_t *s_pl_list, *s_pl_status;
static uint64_t s_pl_ids[200];
static char s_pl_name[96];
static uint64_t s_open_pl;

static void on_playlist(lv_event_t *e)
{
    if (!tap_ok(e)) return;
    int i = (int)(intptr_t)lv_event_get_user_data(e);
    s_open_pl = s_pl_ids[i];
    lv_obj_t *b = lv_event_get_target(e);
    lv_obj_t *t = lv_obj_get_child(b, 0);
    strlcpy(s_pl_name, t ? lv_label_get_text(t) : "", sizeof s_pl_name);
    go(SC_TRACKS);
}

/* cached so going back from a playlist does not refetch (and re-allocate) the list */
static char s_pl_names[200][64];
static int s_pl_counts[200], s_pl_n = -1;
static uint64_t s_pl_uid;

static void pl_fill(void)
{
    for (int i = 0; i < s_pl_n; i++) {
        char sub[32];
        snprintf(sub, sizeof sub, "%d 首", s_pl_counts[i]);
        list_item(s_pl_list, s_pl_names[i], sub, on_playlist, i);
    }
    lv_label_set_text_fmt(s_pl_status, "%d 个歌单", s_pl_n);
}

static void on_playlists(const char *body, int st, void *ud)
{
    (void)ud;
    if (!body) { lv_label_set_text_fmt(s_pl_status, "加载失败 (%d)", st); return; }
    js_iter_t it;
    const char *p;
    int n = 0;
    js_arr_begin(&it, js_get(body, "playlist"));
    while ((p = js_arr_next(&it)) && n < 200) {
        js_str(js_get(p, "name"), s_pl_names[n], sizeof s_pl_names[n]);
        s_pl_counts[n] = (int)js_int(js_get(p, "trackCount"), 0);
        s_pl_ids[n] = (uint64_t)js_int(js_get(p, "id"), 0);
        n++;
    }
    s_pl_n = n;
    s_pl_uid = s_uid;
    pl_fill();
}

static void load_user_playlists(void)
{
    char json[128];
    snprintf(json, sizeof json, "{\"uid\":%llu,\"limit\":200,\"offset\":0,\"includeVideo\":true}",
             (unsigned long long)s_uid);
    request("/api/user/playlist", json, 1, on_playlists, NULL);
}

static void on_pl_account(const char *body, int st, void *ud)
{
    on_account(body, st, ud);
    if (s_uid) {
        lv_label_set_text(s_pl_status, "加载中...");
        load_user_playlists();
    }
}

static void build_playlists(void)
{
    lv_label_set_text(s_title, "我的歌单");
    s_pl_status = label(s_body, "加载中...", C_DIM);
    s_pl_list = list();
    s_home_status = s_pl_status;
    if (s_uid && s_pl_n >= 0 && s_pl_uid == s_uid) pl_fill();
    else if (s_uid) load_user_playlists();
    else request("/api/nuser/account/get", "{}", 1, on_pl_account, NULL);
}

/* ---- TRACKS -------------------------------------------------------------------- */

static lv_obj_t *s_tr_status, *s_tr_more;
static int s_tr_loaded;            /* ids whose details are listed */
static int s_tr_total;             /* trackCount reported by the server */

static void tr_load_page(void);
static bool tap_ok(lv_event_t *e);
static void on_tr_more(lv_event_t *e) { if (tap_ok(e)) tr_load_page(); }

static void tr_status(void)
{
    if (s_tr_total > s_nids)
        lv_label_set_text_fmt(s_tr_status, "%d / %d 首（最多 %d 首）", s_tr_loaded, s_tr_total, MAX_IDS);
    else
        lv_label_set_text_fmt(s_tr_status, "%d / %d 首", s_tr_loaded, s_nids);
}

static void tr_more_button(const char *text)
{
    s_tr_more = lv_list_add_button(s_song_list, LV_SYMBOL_DOWN, text);
    lv_obj_set_style_bg_color(s_tr_more, lv_color_hex(C_CARD), 0);
    lv_obj_set_style_text_color(s_tr_more, lv_color_hex(C_DIM), 0);
    lv_obj_add_event_cb(s_tr_more, on_row_pressed, LV_EVENT_PRESSED, NULL);
    lv_obj_add_event_cb(s_tr_more, on_tr_more, LV_EVENT_CLICKED, NULL);
}

/* song/detail returns songs in an order of its own: place each by its id. */
static void on_tr_page(const char *body, int st, void *ud)
{
    int want = (int)(intptr_t)ud;
    if (s_tr_more) { lv_obj_delete(s_tr_more); s_tr_more = NULL; }
    if (!body) {
        lv_label_set_text_fmt(s_tr_status, "加载失败 (%d)", st);
        tr_more_button("重试");
        return;
    }
    const char *songs = js_get(body, "songs");
    int end = s_tr_loaded + want;
    for (int i = s_tr_loaded; i < end; i++) {
        js_iter_t it;
        const char *sg;
        js_arr_begin(&it, songs);
        while ((sg = js_arr_next(&it))) {
            if ((uint64_t)js_int(js_get(sg, "id"), 0) != s_ids[i]) continue;
            char name[128], ar[96], al[96], sub[200];
            js_str(js_get(sg, "name"), name, sizeof name);
            artists(sg, ar, sizeof ar);
            js_str(js_path(sg, "al.name"), al, sizeof al);
            song_sub(s_ids[i], ar, al, sub, sizeof sub);
            list_item(s_song_list, name, sub, on_song, i);
            break;
        }
    }
    s_tr_loaded = end;
    tr_status();
    if (s_tr_loaded < s_nids) tr_more_button("加载更多");
}

static void tr_load_page(void)
{
    int n = s_nids - s_tr_loaded;
    if (n <= 0) return;
    if (n > TR_PAGE) n = TR_PAGE;
    /* {"c":"[{\"id\":123},...]"} */
    char *json = malloc((size_t)n * 32 + 16);
    if (!json) return;
    size_t k = (size_t)sprintf(json, "{\"c\":\"[");
    for (int i = 0; i < n; i++)
        k += (size_t)sprintf(json + k, "%s{\\\"id\\\":%llu}", i ? "," : "",
                             (unsigned long long)s_ids[s_tr_loaded + i]);
    strcpy(json + k, "]\"}");
    if (s_tr_more) lv_label_set_text(lv_obj_get_child(s_tr_more, 1), "加载中...");
    if (!request("/api/v3/song/detail", json, 0, on_tr_page, (void *)(intptr_t)n))
        lv_label_set_text(s_tr_status, "请求队列已满，稍后再试");
    free(json);
}

static void on_tracks(const char *body, int st, void *ud)
{
    (void)ud;
    if (!body) { lv_label_set_text_fmt(s_tr_status, "加载失败 (%d)", st); return; }
    js_iter_t it;
    const char *t;
    s_nids = 0;
    js_arr_begin(&it, js_path(body, "playlist.trackIds"));
    while ((t = js_arr_next(&it)) && s_nids < MAX_IDS)
        s_ids[s_nids++] = (uint64_t)js_int(js_get(t, "id"), 0);
    s_tr_total = (int)js_int(js_path(body, "playlist.trackCount"), s_nids);
    s_tr_loaded = 0;
    if (!s_nids) { lv_label_set_text(s_tr_status, "歌单是空的"); return; }
    tr_status();
    tr_load_page();
}

static void on_play_all(lv_event_t *e) { (void)e; play_ids(0); }

static lv_obj_t *btn_row(void)
{
    lv_obj_t *row = lv_obj_create(s_body);
    lv_obj_set_size(row, LV_PCT(100), LV_SIZE_CONTENT);
    lv_obj_set_flex_flow(row, LV_FLEX_FLOW_ROW);
    lv_obj_set_style_bg_opa(row, LV_OPA_TRANSP, 0);
    lv_obj_set_style_border_width(row, 0, 0);
    lv_obj_set_style_pad_all(row, 0, 0);
    lv_obj_set_style_pad_column(row, 8, 0);
    lv_obj_remove_flag(row, LV_OBJ_FLAG_SCROLLABLE);
    return row;
}
static lv_obj_t *row_button(lv_obj_t *row, const char *text, lv_event_cb_t cb, uint32_t color)
{
    lv_obj_t *b = button(row, text, cb, NULL, color);
    lv_obj_set_width(b, LV_SIZE_CONTENT);
    lv_obj_set_flex_grow(b, 1);
    return b;
}

static void on_dl_all(lv_event_t *e)
{
    (void)e;
    if (!s_api || !s_api->dl_add || s_nids <= 0) return;
    int n = s_api->dl_add(s_ids, s_nids);
    if (n > 0) lv_label_set_text_fmt(s_tr_status, "已加入下载队列 %d 首（首页“下载管理”查看进度）", n);
    else lv_label_set_text(s_tr_status, n == 0 ? "全部已下载或已在队列中" : "下载启动失败");
    toast_dl_added(n, s_nids);
}

static void build_tracks(void)
{
    lv_label_set_text(s_title, s_pl_name);
    s_tr_status = label(s_body, "加载中...", C_DIM);
    lv_obj_t *row = btn_row();
    row_button(row, LV_SYMBOL_PLAY " 播放全部", on_play_all, C_RED);
    row_button(row, LV_SYMBOL_DOWNLOAD " 下载全部", on_dl_all, 0x374151);
    s_song_list = list();
    s_tr_more = NULL;
    s_nids = s_tr_loaded = s_tr_total = 0;
    char json[96];
    /* n=0: only trackIds (small); details come page by page */
    snprintf(json, sizeof json, "{\"id\":%llu,\"n\":0,\"s\":8}", (unsigned long long)s_open_pl);
    request("/api/v6/playlist/detail", json, 0, on_tracks, NULL);
}

/* ---- SEARCH ------------------------------------------------------------------- */

static lv_obj_t *s_ta, *s_kb, *s_ime, *s_sr_status;
static bool s_k9;

static void on_search_result(const char *body, int st, void *ud)
{
    (void)ud;
    if (!body) { lv_label_set_text_fmt(s_sr_status, "搜索失败 (%d)", st); return; }
    lv_obj_clean(s_song_list);
    int n = fill_songs(js_path(body, "result.songs"));
    lv_label_set_text_fmt(s_sr_status, "%d 条结果（共 %d）", n, (int)js_int(js_path(body, "result.songCount"), 0));
}

static void do_search(void)
{
    const char *q = lv_textarea_get_text(s_ta);
    if (!q || !*q) return;
    char json[512];
    char esc[300];
    size_t k = 0;
    for (const char *p = q; *p && k < sizeof esc - 3; p++) {
        if (*p == '"' || *p == '\\') esc[k++] = '\\';
        esc[k++] = *p;
    }
    esc[k] = 0;
    snprintf(json, sizeof json, "{\"s\":\"%s\",\"type\":1,\"limit\":50,\"offset\":0,\"total\":true}", esc);
    lv_label_set_text(s_sr_status, "搜索中...");
    lv_obj_add_flag(s_kb, LV_OBJ_FLAG_HIDDEN);
    lv_obj_add_flag(lv_ime_pinyin_get_cand_panel(s_ime), LV_OBJ_FLAG_HIDDEN);
    request("/api/cloudsearch/pc", json, 0, on_search_result, NULL);
}

static void on_kb(lv_event_t *e)
{
    lv_event_code_t c = lv_event_get_code(e);
    if (c == LV_EVENT_READY) do_search();
    else if (c == LV_EVENT_CANCEL) lv_obj_add_flag(s_kb, LV_OBJ_FLAG_HIDDEN);
}
static void on_ta_focus(lv_event_t *e) { (void)e; lv_obj_remove_flag(s_kb, LV_OBJ_FLAG_HIDDEN); }
static void on_go(lv_event_t *e) { (void)e; do_search(); }
static void on_k9(lv_event_t *e)
{
    s_k9 = !s_k9;
    lv_ime_pinyin_set_mode(s_ime, s_k9 ? LV_IME_PINYIN_MODE_K9 : LV_IME_PINYIN_MODE_K26);
    lv_label_set_text(lv_obj_get_child(lv_event_get_target(e), 0), s_k9 ? "26键" : "九键");
    lv_obj_remove_flag(s_kb, LV_OBJ_FLAG_HIDDEN);
}

static void build_search(void)
{
    lv_label_set_text(s_title, "搜索");
    lv_obj_t *row = lv_obj_create(s_body);
    lv_obj_set_size(row, LV_PCT(100), LV_SIZE_CONTENT);
    lv_obj_set_flex_flow(row, LV_FLEX_FLOW_ROW);
    lv_obj_set_style_bg_opa(row, LV_OPA_TRANSP, 0);
    lv_obj_set_style_border_width(row, 0, 0);
    lv_obj_set_style_pad_all(row, 0, 0);
    lv_obj_set_style_pad_column(row, 4, 0);
    s_ta = lv_textarea_create(row);
    lv_textarea_set_one_line(s_ta, true);
    lv_textarea_set_placeholder_text(s_ta, "歌名 / 歌手");
    lv_obj_set_flex_grow(s_ta, 1);
    lv_obj_add_event_cb(s_ta, on_ta_focus, LV_EVENT_FOCUSED, NULL);
    lv_obj_add_event_cb(s_ta, on_ta_focus, LV_EVENT_CLICKED, NULL);
    lv_obj_t *k9 = lv_button_create(row);
    lv_obj_set_size(k9, 52, 40);
    lv_obj_add_event_cb(k9, on_k9, LV_EVENT_CLICKED, NULL);
    lv_obj_t *kl = lv_label_create(k9);
    lv_label_set_text(kl, s_k9 ? "26键" : "九键");
    lv_obj_center(kl);
    lv_obj_t *go_b = lv_button_create(row);
    lv_obj_set_size(go_b, 40, 40);
    lv_obj_set_style_bg_color(go_b, lv_color_hex(C_RED), 0);
    lv_obj_add_event_cb(go_b, on_go, LV_EVENT_CLICKED, NULL);
    lv_obj_t *gl = lv_label_create(go_b);
    lv_label_set_text(gl, LV_SYMBOL_RIGHT);
    lv_obj_center(gl);

    s_sr_status = label(s_body, "", C_DIM);
    s_song_list = list();
    s_nids = 0;

    /* keyboard + pinyin IME live on the top layer so they float over the list */
    s_kb = lv_keyboard_create(lv_layer_top());
    lv_obj_set_size(s_kb, LV_PCT(100), 200);
    lv_obj_align(s_kb, LV_ALIGN_BOTTOM_MID, 0, 0);
    lv_keyboard_set_textarea(s_kb, s_ta);
    lv_obj_add_event_cb(s_kb, on_kb, LV_EVENT_ALL, NULL);
    s_ime = lv_ime_pinyin_create(lv_layer_top());
    lv_ime_pinyin_set_keyboard(s_ime, s_kb);
    lv_ime_pinyin_set_mode(s_ime, s_k9 ? LV_IME_PINYIN_MODE_K9 : LV_IME_PINYIN_MODE_K26);
    lv_obj_t *cand = lv_ime_pinyin_get_cand_panel(s_ime);
    lv_obj_set_size(cand, LV_PCT(100), 36);
    lv_obj_align_to(cand, s_kb, LV_ALIGN_OUT_TOP_MID, 0, 0);
    lv_obj_set_style_text_font(cand, s_font, 0);
}

/* The search screen's floating widgets are not children of s_body. */
static void drop_floating(void)
{
    if (s_ime) { lv_obj_delete(s_ime); s_ime = NULL; }
    if (s_kb) { lv_obj_delete(s_kb); s_kb = NULL; }
}

/* ---- CACHE ------------------------------------------------------------------ */

static const uint32_t CACHE_MB[] = { 0, 256, 512, 1024, 2048, 4096 };
static const char *const CACHE_NAMES = "关闭\n256 MB\n512 MB\n1 GB\n2 GB\n4 GB";
static lv_obj_t *s_cache_info;

static void cache_refresh(void)
{
    uint32_t limit = 0, used = 0;
    int songs = 0;
    s_api->cache_info(&limit, &used, &songs);
    if (!limit) lv_label_set_text(s_cache_info, "缓存已关闭：每次播放都从网络加载");
    else lv_label_set_text_fmt(s_cache_info, "已缓存 %d 首，占用 %lu MB / %lu MB\n"
                               "完整播完的歌曲会存到本机，再次播放无需联网；"
                               "超出上限时自动删除最久未播放的歌曲。",
                               songs, (unsigned long)used, (unsigned long)limit);
}

static void on_cache_limit(lv_event_t *e)
{
    uint32_t i = lv_dropdown_get_selected(lv_event_get_target(e));
    if (i < sizeof CACHE_MB / sizeof CACHE_MB[0]) s_api->cache_set_limit(CACHE_MB[i]);
    cache_refresh();
}

static void on_cache_clear(lv_event_t *e)
{
    (void)e;
    s_api->cache_clear();
    cache_refresh();
}

static void build_cache(void)
{
    lv_label_set_text(s_title, "缓存设置");
    if (!s_api || !s_api->cache_info) { label(s_body, "服务版本过旧", C_TEXT); return; }
    lv_obj_t *row = lv_obj_create(s_body);
    lv_obj_set_size(row, LV_PCT(100), LV_SIZE_CONTENT);
    lv_obj_set_flex_flow(row, LV_FLEX_FLOW_ROW);
    lv_obj_set_flex_align(row, LV_FLEX_ALIGN_SPACE_BETWEEN, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER);
    lv_obj_set_style_bg_opa(row, LV_OPA_TRANSP, 0);
    lv_obj_set_style_border_width(row, 0, 0);
    lv_obj_set_style_pad_all(row, 0, 0);
    lv_obj_t *l = lv_label_create(row);
    lv_label_set_text(l, "缓存上限");
    lv_obj_t *dd = lv_dropdown_create(row);
    lv_dropdown_set_options_static(dd, CACHE_NAMES);
    uint32_t limit = 0;
    s_api->cache_info(&limit, NULL, NULL);
    for (uint32_t i = 0; i < sizeof CACHE_MB / sizeof CACHE_MB[0]; i++)
        if (CACHE_MB[i] == limit) lv_dropdown_set_selected(dd, i);
    lv_obj_set_width(dd, 120);
    lv_obj_add_event_cb(dd, on_cache_limit, LV_EVENT_VALUE_CHANGED, NULL);
    s_cache_info = label(s_body, "", C_DIM);
    button(s_body, LV_SYMBOL_TRASH "  清空缓存", on_cache_clear, NULL, 0x262626);
    cache_refresh();
}

/* ---- NOW PLAYING ---------------------------------------------------------------- */

static lv_obj_t *s_np_title, *s_np_artist, *s_np_info, *s_np_msg, *s_np_slider, *s_np_time, *s_np_play;
static bool s_dragging;

static void on_prev(lv_event_t *e) { (void)e; if (s_api) s_api->player_prev(); }
static void on_next(lv_event_t *e) { (void)e; if (s_api) s_api->player_next(); }
static void on_playpause(lv_event_t *e)
{
    (void)e;
    if (!s_api) return;
    if (s_ps.state == NCM_PLAY_PAUSED) s_api->player_pause(false);
    else if (s_ps.state == NCM_PLAY_PLAYING || s_ps.state == NCM_PLAY_LOADING) s_api->player_pause(true);
    else if (s_ps.queue_len > 0) s_api->player_play_index(s_ps.queue_index < 0 ? 0 : s_ps.queue_index);
}
static void on_slider(lv_event_t *e)
{
    lv_event_code_t c = lv_event_get_code(e);
    if (c == LV_EVENT_PRESSED) s_dragging = true;
    else if (c == LV_EVENT_RELEASED) {
        s_dragging = false;
        if (s_api && s_ps.duration_ms)
            s_api->player_seek((uint32_t)((uint64_t)lv_slider_get_value(s_np_slider) * s_ps.duration_ms / 1000u));
    }
}

static lv_obj_t *round_btn(lv_obj_t *parent, const char *sym, lv_event_cb_t cb, int size, uint32_t color)
{
    lv_obj_t *b = lv_button_create(parent);
    lv_obj_set_size(b, size, size);
    lv_obj_set_style_radius(b, LV_RADIUS_CIRCLE, 0);
    lv_obj_set_style_bg_color(b, lv_color_hex(color), 0);
    lv_obj_add_event_cb(b, cb, LV_EVENT_CLICKED, NULL);
    lv_obj_t *l = lv_label_create(b);
    lv_label_set_text(l, sym);
    lv_obj_set_style_text_font(l, &lv_font_montserrat_24, 0);
    lv_obj_center(l);
    return b;
}

/* 240 x 432 screen, 40 px title bar, no mini bar: ~376 px of body.
   art 100 + title 20 + artist 18 + slider 26 + time 18 + buttons 56 + icons 36 + info 18
   + msg 18 + 8 gaps of 6 = ~358 px. */
static void repeat_icon(void)
{
    if (!s_np_rep) return;
    int r = s_ps.repeat;
    lv_obj_set_style_text_color(lv_obj_get_child(s_np_rep, 0), lv_color_hex(r ? C_RED : 0x6b7280), 0);
    lv_obj_t *one = lv_obj_get_child(s_np_rep, 1);
    if (r == NCM_REPEAT_ONE) lv_obj_remove_flag(one, LV_OBJ_FLAG_HIDDEN);
    else lv_obj_add_flag(one, LV_OBJ_FLAG_HIDDEN);
}

static void on_repeat(lv_event_t *e)
{
    (void)e;
    if (!s_api || !s_api->player_set_repeat) return;
    int r = s_ps.repeat == NCM_REPEAT_OFF ? NCM_REPEAT_ALL : s_ps.repeat == NCM_REPEAT_ALL ? NCM_REPEAT_ONE : NCM_REPEAT_OFF;
    s_api->player_set_repeat(r);
    s_ps.repeat = r;
    repeat_icon();
    toast(r == NCM_REPEAT_ALL ? "列表循环" : r == NCM_REPEAT_ONE ? "单曲循环" : "顺序播放（不循环）");
}

static void on_dl_cur(lv_event_t *e)
{
    (void)e;
    if (!s_api || !s_api->dl_add || !s_ps.song_id) return;
    uint64_t id = s_ps.song_id;
    if (s_api->dl_is_kept(id)) { toast("这首歌已下载到本地"); return; }
    int n = s_api->dl_add(&id, 1);
    toast_dl_added(n, 1);
}

/* a bare icon (no outline / background) that dims while pressed */
static lv_obj_t *icon_btn(lv_obj_t *parent, const char *sym, lv_event_cb_t cb)
{
    lv_obj_t *b = lv_button_create(parent);
    lv_obj_set_size(b, 56, 36);
    lv_obj_set_style_bg_opa(b, LV_OPA_TRANSP, 0);
    lv_obj_set_style_shadow_width(b, 0, 0);
    lv_obj_set_style_border_width(b, 0, 0);
    lv_obj_set_style_outline_width(b, 0, 0);
    lv_obj_set_style_opa(b, LV_OPA_50, LV_STATE_PRESSED);
    lv_obj_set_ext_click_area(b, 6);
    lv_obj_add_event_cb(b, cb, LV_EVENT_CLICKED, NULL);
    lv_obj_t *l = lv_label_create(b);
    lv_label_set_text(l, sym);
    lv_obj_set_style_text_font(l, &lv_font_montserrat_20, 0);
    lv_obj_center(l);
    return b;
}

static void build_now(void)
{
    lv_label_set_text(s_title, "正在播放");
    lv_obj_t *art = lv_obj_create(s_body);
    lv_obj_set_size(art, 92, 92);
    lv_obj_set_style_radius(art, LV_RADIUS_CIRCLE, 0);
    lv_obj_set_style_bg_color(art, lv_color_hex(0x2a2a33), 0);
    lv_obj_set_style_border_color(art, lv_color_hex(C_RED), 0);
    lv_obj_set_style_border_width(art, 3, 0);
    lv_obj_set_style_pad_all(art, 0, 0);
    lv_obj_remove_flag(art, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_t *note = lv_label_create(art);
    lv_label_set_text(note, LV_SYMBOL_AUDIO);
    lv_obj_set_style_text_font(note, &lv_font_montserrat_28, 0);
    lv_obj_center(note);

    s_np_title = label(s_body, "", C_TEXT);
    lv_obj_set_style_text_align(s_np_title, LV_TEXT_ALIGN_CENTER, 0);
    lv_label_set_long_mode(s_np_title, LV_LABEL_LONG_SCROLL_CIRCULAR);
    s_np_artist = label(s_body, "", C_DIM);
    lv_obj_set_style_text_align(s_np_artist, LV_TEXT_ALIGN_CENTER, 0);
    lv_label_set_long_mode(s_np_artist, LV_LABEL_LONG_DOT);

    s_np_slider = lv_slider_create(s_body);
    lv_obj_set_size(s_np_slider, LV_PCT(90), 6);
    lv_obj_set_style_margin_ver(s_np_slider, 5, 0);
    lv_slider_set_range(s_np_slider, 0, 1000);
    lv_obj_set_style_bg_color(s_np_slider, lv_color_hex(C_RED), LV_PART_INDICATOR);
    lv_obj_set_style_bg_color(s_np_slider, lv_color_hex(0xffffff), LV_PART_KNOB);
    lv_obj_set_style_pad_all(s_np_slider, 4, LV_PART_KNOB);
    lv_obj_set_ext_click_area(s_np_slider, 14);
    lv_obj_add_event_cb(s_np_slider, on_slider, LV_EVENT_ALL, NULL);
    s_np_time = label(s_body, "", C_DIM);
    lv_obj_set_style_text_align(s_np_time, LV_TEXT_ALIGN_CENTER, 0);
    lv_label_set_long_mode(s_np_time, LV_LABEL_LONG_DOT);

    lv_obj_t *row = lv_obj_create(s_body);
    lv_obj_set_size(row, LV_PCT(100), 56);
    lv_obj_set_flex_flow(row, LV_FLEX_FLOW_ROW);
    lv_obj_set_flex_align(row, LV_FLEX_ALIGN_SPACE_EVENLY, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER);
    lv_obj_set_style_bg_opa(row, LV_OPA_TRANSP, 0);
    lv_obj_set_style_border_width(row, 0, 0);
    lv_obj_set_style_pad_all(row, 0, 0);
    lv_obj_remove_flag(row, LV_OBJ_FLAG_SCROLLABLE);
    round_btn(row, LV_SYMBOL_PREV, on_prev, 46, 0x374151);
    s_np_play = round_btn(row, LV_SYMBOL_PLAY, on_playpause, 56, C_RED);
    round_btn(row, LV_SYMBOL_NEXT, on_next, 46, 0x374151);

    /* secondary controls under the transport row: plain icons */
    lv_obj_t *row2 = lv_obj_create(s_body);
    lv_obj_set_size(row2, LV_PCT(100), 36);
    lv_obj_set_flex_flow(row2, LV_FLEX_FLOW_ROW);
    lv_obj_set_flex_align(row2, LV_FLEX_ALIGN_SPACE_EVENLY, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER);
    lv_obj_set_style_bg_opa(row2, LV_OPA_TRANSP, 0);
    lv_obj_set_style_border_width(row2, 0, 0);
    lv_obj_set_style_pad_all(row2, 0, 0);
    lv_obj_remove_flag(row2, LV_OBJ_FLAG_SCROLLABLE);
    s_np_rep = icon_btn(row2, LV_SYMBOL_LOOP, on_repeat);
    lv_obj_t *one = lv_label_create(s_np_rep);          /* "1" badge for repeat-one */
    lv_label_set_text(one, "1");
    lv_obj_set_style_text_font(one, &lv_font_montserrat_14, 0);
    lv_obj_set_style_text_color(one, lv_color_hex(C_RED), 0);
    lv_obj_align(one, LV_ALIGN_CENTER, 15, 7);
    lv_obj_add_flag(one, LV_OBJ_FLAG_HIDDEN);
    s_np_dl = icon_btn(row2, LV_SYMBOL_DOWNLOAD, on_dl_cur);

    int32_t lh = lv_font_get_line_height(s_font);
    s_np_info = label(s_body, "", C_DIM);
    lv_obj_set_style_text_align(s_np_info, LV_TEXT_ALIGN_CENTER, 0);
    lv_label_set_long_mode(s_np_info, LV_LABEL_LONG_DOT);
    lv_obj_set_height(s_np_info, lh);                 /* one line: "..." instead of wrapping */
    s_np_msg = label(s_body, "", 0xfca5a5);
    lv_obj_set_style_text_align(s_np_msg, LV_TEXT_ALIGN_CENTER, 0);
    lv_label_set_long_mode(s_np_msg, LV_LABEL_LONG_DOT);
    lv_obj_set_height(s_np_msg, lh);
    lv_obj_set_flex_align(s_body, LV_FLEX_ALIGN_START, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER);
}

static const char *level_name(const char *l)
{
    for (int i = 0; i < 5; i++) if (!strcmp(l, LEVELS[i])) {
        static const char *const n[] = { "标准", "较高", "极高", "无损", "Hi-Res" };
        return n[i];
    }
    return l;
}

static void update_player_ui(void)
{
    if (!s_api) return;
    s_api->player_get_status(&s_ps);
    bool playing = s_ps.state == NCM_PLAY_PLAYING || s_ps.state == NCM_PLAY_LOADING;
    const char *title = s_ps.title[0] ? s_ps.title : (s_ps.queue_len ? "..." : "未在播放");
    if (s_screen != SC_NOW) {
        set_text(s_mini_title, title);
        set_text(lv_obj_get_child(s_mini_play, 0), playing ? LV_SYMBOL_PAUSE : LV_SYMBOL_PLAY);
        return;
    }
    set_text(s_np_title, title);
    set_text(s_np_artist, s_ps.artist);
    set_text(lv_obj_get_child(s_np_play, 0), playing ? LV_SYMBOL_PAUSE : LV_SYMBOL_PLAY);
    repeat_icon();
    if (s_np_dl && s_api->dl_is_kept) {
        /* kept: check mark; downloading now: percentage; otherwise the icon */
        const char *t = LV_SYMBOL_DOWNLOAD;
        char pct[8];
        ncm_dl_status_t st;
        if (s_ps.song_id && s_api->dl_is_kept(s_ps.song_id)) t = LV_SYMBOL_OK;
        else if (s_ps.song_id && s_api->dl_status) {
            s_api->dl_status(&st);
            if (st.current_id == s_ps.song_id && st.current_size) {
                snprintf(pct, sizeof pct, "%lu%%", (unsigned long)((uint64_t)st.current_got * 100u / st.current_size));
                t = pct;
            }
        }
        lv_obj_t *dl = lv_obj_get_child(s_np_dl, 0);
        lv_obj_set_style_text_font(dl, t == pct ? &lv_font_montserrat_14 : &lv_font_montserrat_20, 0);
        lv_obj_set_style_text_color(dl, lv_color_hex(t == pct ? C_BLUE : !strcmp(t, LV_SYMBOL_OK) ? C_OK : C_TEXT), 0);
        set_text(dl, t);
    }
    if (!s_dragging && s_ps.duration_ms) {
        int32_t v = (int32_t)((uint64_t)s_ps.position_ms * 1000u / s_ps.duration_ms);
        if (v != lv_slider_get_value(s_np_slider)) lv_slider_set_value(s_np_slider, v, LV_ANIM_OFF);
    }
    char buf[96];
    uint32_t p = s_ps.position_ms / 1000u, d = s_ps.duration_ms / 1000u;
    snprintf(buf, sizeof buf, "%lu:%02lu / %lu:%02lu  ·  %d/%d", (unsigned long)(p / 60), (unsigned long)(p % 60),
             (unsigned long)(d / 60), (unsigned long)(d % 60), (int)s_ps.queue_index + 1, (int)s_ps.queue_len);
    set_text(s_np_time, buf);
    if (s_ps.codec[0]) {
        char b2[24] = "";
        if (s_ps.buffered_pct < 100) snprintf(b2, sizeof b2, " · %lu%%", (unsigned long)s_ps.buffered_pct);
        snprintf(buf, sizeof buf, "%s · %s %luk · %lu.%lukHz%s", level_name(s_ps.level),
                 !strcmp(s_ps.codec, "flac") ? "FLAC" : "MP3", (unsigned long)(s_ps.bitrate / 1000u),
                 (unsigned long)(s_ps.sample_rate / 1000u), (unsigned long)(s_ps.sample_rate % 1000u / 100u), b2);
        set_text(s_np_info, buf);
    } else set_text(s_np_info, "");
    set_text(s_np_msg, s_ps.state == NCM_PLAY_ERROR || s_ps.state == NCM_PLAY_LOADING ? s_ps.message : "");
}

/* ---- DOWNLOADS ------------------------------------------------------------------
   One list: the download queue first (status icon, progress bar, tap for
   pause / resume / cancel), then the downloaded songs (green check; tap plays,
   long press deletes). Every 400 ms the list is brought up to date in place:
   each song keeps its row (rows are matched by song id), so a finished
   download moves one row instead of rebuilding the list. LVGL objects are
   slow to make on the nano (a few ms each), so only the head of the queue and
   a page of downloads get rows. */

#define DQ_SHOW 10                 /* queue rows listed */
#define DL_PAGE 15                 /* downloaded songs added per "加载更多" */
#define DL_ROWS_MAX 150            /* downloaded songs listed at most */

typedef struct { lv_obj_t *icon, *title, *sub, *bar; } dq_row_t;
typedef struct { uint64_t id; lv_obj_t *btn; dq_row_t r; } dl_rowref_t;
static ncm_dl_item_t s_dq[DQ_SHOW];            /* queue head, in list order */
static ncm_dl_item_t s_dq_seen[DQ_SHOW];       /* what each queue row shows */
static dl_rowref_t s_dqr[DQ_SHOW], s_dlr[DL_ROWS_MAX];
static int s_dqn, s_dln;                         /* rows made */
static int s_dq_shown, s_dq_total;
static int s_kept_n = -1;                      /* songs in s_ids (-1: read again) */
static int s_dl_want;                          /* downloaded songs to list */
static lv_obj_t *s_dl_list, *s_dl_more, *s_dl_pause_all, *s_dl_cancel_all, *s_dl_sync;
static lv_obj_t *s_q_hdr, *s_q_rest, *s_k_hdr, *s_k_empty, *s_k_play;
static int s_dl_unsynced = -1;     /* downloads not in the iPod's music library yet */
static bool s_long_pressed;
static lv_obj_t *s_dl_mbox;
static uint64_t s_dl_del_id;
static uint64_t s_dl_act_id;

static const char *dl_reason(const ncm_dl_item_t *it, char *buf, size_t n)
{
    switch (it->reason) {
    case NCM_DLR_UNAVAILABLE: snprintf(buf, n, "失败：无版权或需要会员（%ld）", (long)it->code); break;
    case NCM_DLR_TRIAL: snprintf(buf, n, "失败：只能试听，无法下载完整版"); break;
    case NCM_DLR_STORAGE: snprintf(buf, n, "失败：无法写入 iPod 存储"); break;
    case NCM_DLR_FORMAT: snprintf(buf, n, "失败：音频格式不受支持（不是 MP3 / FLAC）"); break;
    default: snprintf(buf, n, "失败：网络错误"); break;
    }
    return buf;
}

/* icon, colour, sub-line and bar for one queue item */
static void dq_row_update(dq_row_t *r, const ncm_dl_item_t *it)
{
    const char *icon = LV_SYMBOL_DOWNLOAD;
    uint32_t color = C_BLUE;
    char sub[160];
    unsigned pct = it->total ? (unsigned)((uint64_t)it->got * 100u / it->total) : 0;
    bool bar = false;
    switch (it->state) {
    case NCM_DL_QUEUED:
        if (it->flags & NCM_DLF_VIA_PLAYER) {
            snprintf(sub, sizeof sub, "随在线播放保存 %u%%", pct);
            bar = true;
        } else {
            icon = LV_SYMBOL_BULLET; color = C_DIM;
            snprintf(sub, sizeof sub, "等待下载%s%s", it->artist[0] ? " · " : "", it->artist);
        }
        break;
    case NCM_DL_ACTIVE:
        if (it->flags & NCM_DLF_VIA_PLAYER) {
            snprintf(sub, sizeof sub, "随在线播放保存 %u%%", pct);
        } else if (it->flags & NCM_DLF_WAITING) {
            color = C_AMBER;
            snprintf(sub, sizeof sub, "在线播放占用网络，稍后继续 · %u%%", pct);
        } else if (it->total) {
            snprintf(sub, sizeof sub, "下载中 %u%% · %lu.%lu / %lu.%lu MB", pct,
                     (unsigned long)(it->got >> 20), (unsigned long)((it->got & 0xfffff) * 10u >> 20),
                     (unsigned long)(it->total >> 20), (unsigned long)((it->total & 0xfffff) * 10u >> 20));
        } else snprintf(sub, sizeof sub, "准备下载...");
        bar = true;
        break;
    case NCM_DL_PAUSED:
        icon = LV_SYMBOL_PAUSE; color = C_AMBER;
        snprintf(sub, sizeof sub, "已暂停（点按继续）");
        break;
    default:
        icon = LV_SYMBOL_CLOSE; color = C_FAIL;
        dl_reason(it, sub, sizeof sub);
        break;
    }
    set_text(r->icon, icon);
    lv_obj_set_style_text_color(r->icon, lv_color_hex(color), 0);
    char title[80];
    if (it->title[0]) set_text(r->title, it->title);
    else { snprintf(title, sizeof title, "歌曲 %llu", (unsigned long long)it->id); set_text(r->title, title); }
    set_text(r->sub, sub);
    lv_obj_set_style_text_color(r->sub, lv_color_hex(it->state == NCM_DL_FAILED ? 0xfca5a5 : C_DIM), 0);
    if (bar) {
        lv_obj_remove_flag(r->bar, LV_OBJ_FLAG_HIDDEN);
        if (lv_bar_get_value(r->bar) != (int32_t)pct) lv_bar_set_value(r->bar, (int32_t)pct, LV_ANIM_OFF);
    } else lv_obj_add_flag(r->bar, LV_OBJ_FLAG_HIDDEN);
}

/* a list row: [icon] title / sub-line / (bar). Fixed height, children placed
   by hand: nested flex rows with content-sized, wrapping labels made LVGL lay
   a long list out over and over (35 queued + 27 downloaded songs took 8 s). */
static lv_obj_t *dl_row(const char *icon, uint32_t icolor, dq_row_t *out, bool bar)
{
    lv_obj_t *b = lv_list_add_button(s_dl_list, NULL, NULL);
    lv_obj_set_layout(b, LV_LAYOUT_NONE);
    lv_obj_remove_flag(b, LV_OBJ_FLAG_SCROLLABLE);
    int32_t lh = lv_font_get_line_height(lv_obj_get_style_text_font(b, LV_PART_MAIN));
    lv_obj_set_style_pad_ver(b, 6, 0);
    lv_obj_set_style_pad_left(b, 32, 0);
    lv_obj_set_height(b, 6 + lh + 2 + lh + (bar ? 8 : 0) + 6 + lv_obj_get_style_border_width(b, LV_PART_MAIN));
    lv_obj_set_style_bg_color(b, lv_color_hex(C_CARD), 0);
    lv_obj_set_style_text_color(b, lv_color_hex(C_TEXT), 0);
    out->icon = lv_label_create(b);
    lv_label_set_text(out->icon, icon);
    lv_obj_set_style_text_font(out->icon, &lv_font_montserrat_16, 0);
    lv_obj_set_style_text_color(out->icon, lv_color_hex(icolor), 0);
    lv_obj_align(out->icon, LV_ALIGN_LEFT_MID, -24, 0);
    out->title = lv_label_create(b);
    lv_label_set_long_mode(out->title, LV_LABEL_LONG_DOT);
    lv_obj_set_size(out->title, LV_PCT(100), lh);
    lv_label_set_text(out->title, "");
    out->sub = lv_label_create(b);
    lv_label_set_long_mode(out->sub, LV_LABEL_LONG_DOT);
    lv_obj_set_size(out->sub, LV_PCT(100), lh);
    lv_obj_set_pos(out->sub, 0, lh + 2);
    lv_obj_set_style_text_color(out->sub, lv_color_hex(C_DIM), 0);
    lv_label_set_text(out->sub, "");
    out->bar = NULL;
    if (bar) {
        out->bar = lv_bar_create(b);
        lv_obj_set_size(out->bar, LV_PCT(100), 4);
        lv_obj_set_pos(out->bar, 0, 2 * lh + 6);
        lv_obj_remove_flag(out->bar, LV_OBJ_FLAG_CLICKABLE);
        lv_bar_set_range(out->bar, 0, 100);
        lv_obj_set_style_bg_color(out->bar, lv_color_hex(0x334155), 0);
        lv_obj_set_style_bg_color(out->bar, lv_color_hex(C_BLUE), LV_PART_INDICATOR);
        lv_obj_add_flag(out->bar, LV_OBJ_FLAG_HIDDEN);
    }
    lv_obj_add_event_cb(b, on_row_pressed, LV_EVENT_PRESSED, NULL);
    return b;
}

static lv_obj_t *dl_header(const char *text)
{
    lv_obj_t *h = lv_list_add_text(s_dl_list, text);
    lv_label_set_long_mode(h, LV_LABEL_LONG_WRAP);
    lv_obj_set_style_bg_color(h, lv_color_hex(0x15151a), 0);
    lv_obj_set_style_bg_opa(h, LV_OPA_COVER, 0);
    lv_obj_set_style_text_color(h, lv_color_hex(C_DIM), 0);
    lv_obj_set_style_pad_ver(h, 4, 0);
    return h;
}

/* ---- queue item actions ---- */

static void dl_mbox_close(void)
{
    if (s_dl_mbox) { lv_msgbox_close(s_dl_mbox); s_dl_mbox = NULL; }
    s_dl_del_id = 0;
    s_dl_act_id = 0;
}

static void on_dq_action(lv_event_t *e)
{
    int op = (int)(intptr_t)lv_event_get_user_data(e);
    if (op && s_dl_act_id && s_api->dl_ctl) s_api->dl_ctl(s_dl_act_id, op);
    dl_mbox_close();
}

static lv_obj_t *mbox_button(const char *text, lv_event_cb_t cb, intptr_t ud, uint32_t color)
{
    lv_obj_t *b = lv_msgbox_add_footer_button(s_dl_mbox, text);
    if (color) lv_obj_set_style_bg_color(b, lv_color_hex(color), 0);
    lv_obj_add_event_cb(b, cb, LV_EVENT_CLICKED, (void *)ud);
    return b;
}

/* index of the row whose button got the event, -1 if none */
static int row_of(const dl_rowref_t *rows, int n, lv_event_t *e)
{
    lv_obj_t *b = lv_event_get_current_target(e);
    for (int i = 0; i < n; i++) if (rows[i].btn == b) return i;
    return -1;
}

static void on_dq_row(lv_event_t *e)
{
    if (!tap_ok(e) || s_dl_mbox) return;
    int i = row_of(s_dqr, s_dqn, e);
    if (i < 0 || i >= s_dq_shown) return;
    const ncm_dl_item_t *it = &s_dq[i];
    s_dl_act_id = it->id;
    s_dl_mbox = lv_msgbox_create(NULL);
    lv_obj_set_width(s_dl_mbox, 228);
    char t[96];
    snprintf(t, sizeof t, "%s", it->title[0] ? it->title : "这首歌");
    lv_msgbox_add_text(s_dl_mbox, t);
    if (it->state == NCM_DL_PAUSED) mbox_button("继续", on_dq_action, NCM_DL_OP_RESUME, C_BLUE);
    else if (it->state == NCM_DL_FAILED) mbox_button("重试", on_dq_action, NCM_DL_OP_RESUME, C_BLUE);
    else mbox_button("暂停", on_dq_action, NCM_DL_OP_PAUSE, 0x4b5563);
    mbox_button(it->state == NCM_DL_FAILED ? "移除" : "取消下载", on_dq_action, NCM_DL_OP_CANCEL, C_RED);
    mbox_button("关闭", on_dq_action, 0, 0);
}

/* ---- downloaded songs ---- */

static void on_dl_song(lv_event_t *e)
{
    if (s_long_pressed) { s_long_pressed = false; return; }
    int i = row_of(s_dlr, s_dln, e);
    if (tap_ok(e) && i >= 0 && i < s_nids) play_ids(i);
}

static void on_dl_del(lv_event_t *e)
{
    bool del = (bool)(intptr_t)lv_event_get_user_data(e);
    if (del && s_dl_del_id) {
        s_api->dl_remove(s_dl_del_id);
        s_kept_n = -1;              /* the list is read again on the next tick */
    }
    dl_mbox_close();
}

static void on_dl_long(lv_event_t *e)
{
    s_long_pressed = true;
    int i = row_of(s_dlr, s_dln, e);
    if (s_dl_mbox || i < 0) return;
    s_dl_del_id = s_dlr[i].id;
    s_dl_mbox = lv_msgbox_create(NULL);
    lv_obj_set_width(s_dl_mbox, 220);
    lv_msgbox_add_text(s_dl_mbox, "删除这首已下载的歌曲？");
    mbox_button("删除", on_dl_del, 1, C_RED);
    mbox_button("取消", on_dl_del, 0, 0);
}

static void kept_fill(dq_row_t *r, uint64_t id)
{
    char title[128], artist[128], sub[160];
    uint32_t dur = 0;
    if (!s_api->dl_meta(id, title, sizeof title, artist, sizeof artist, &dur)) {
        snprintf(title, sizeof title, "%llu", (unsigned long long)id);
        artist[0] = 0;
    }
    snprintf(sub, sizeof sub, "%s · %lu:%02lu", artist, (unsigned long)(dur / 60000u), (unsigned long)(dur / 1000u % 60u));
    set_text(r->title, title);
    set_text(r->sub, sub);
}

static void dl_refresh(void);
static void on_dl_more(lv_event_t *e)
{
    if (!tap_ok(e)) return;
    s_dl_want += DL_PAGE;
    if (s_dl_want > DL_ROWS_MAX) s_dl_want = DL_ROWS_MAX;
    dl_refresh();
}
static void on_dl_play_all(lv_event_t *e) { if (tap_ok(e)) play_ids(0); }

/* ---- the iPod's own music library ----
   Downloads play only in this app. Music Sync (NanoSYNC) adds them to the
   iPod's "Music": the button asks the service to leave it a request and to
   have the resident open it on the next return to the Home screen. */

static void dl_sync_update(void)
{
    if (!s_dl_sync) return;
    s_dl_unsynced = s_api->dl_unsynced ? s_api->dl_unsynced() : -1;
    if (s_dl_unsynced > 0) {
        char t[64];
        snprintf(t, sizeof t, LV_SYMBOL_AUDIO "  加入 iPod“音乐”（%d 首）", s_dl_unsynced);
        set_text(lv_obj_get_child(s_dl_sync, 0), t);
        lv_obj_remove_flag(s_dl_sync, LV_OBJ_FLAG_HIDDEN);
    } else {
        lv_obj_add_flag(s_dl_sync, LV_OBJ_FLAG_HIDDEN);
    }
}

static void on_dl_sync_answer(lv_event_t *e)
{
    bool yes = (bool)(intptr_t)lv_event_get_user_data(e);
    dl_mbox_close();
    if (!yes) return;
    if (s_api->musicsync(NCM_MS_REQUEST)) toast("请按 Home 键：Music Sync 会自动打开并开始同步");
    else toast("无法写入同步请求");
}

static void on_dl_sync(lv_event_t *e)
{
    (void)e;
    if (s_dl_mbox || !s_api->musicsync) return;
    s_dl_mbox = lv_msgbox_create(NULL);
    lv_obj_set_width(s_dl_mbox, 220);
    if (!s_api->musicsync(NCM_MS_INSTALLED)) {
        lv_msgbox_add_text(s_dl_mbox, "需要先安装 Music Sync 应用。\n\n"
                                      "也可以把 iPod 连到 Mac，用 NanoNCM 的 tools/ipod_import.py --netease 导入。");
        mbox_button("好", on_dl_sync_answer, 0, 0);
        return;
    }
    char t[300];
    snprintf(t, sizeof t, "把 %d 首下载加入 iPod 的“音乐”？\n\n点“同步”后按 Home 键，Music Sync 会自动打开并开始同步，"
                          "完成后按提示重启 iPod。\n\nFLAC 格式的歌无法在 iPod 上转换，请在 Mac 上用 ipod_import.py 导入。",
             s_dl_unsynced);
    lv_msgbox_add_text(s_dl_mbox, t);
    mbox_button("同步", on_dl_sync_answer, 1, C_OK);
    mbox_button("取消", on_dl_sync_answer, 0, 0);
}

/* ---- whole list ---- */

static void dl_status_text(const ncm_dl_status_t *st)
{
    char buf[160];
    int k = snprintf(buf, sizeof buf, "已下载 %d 首 · %lu MB", (int)st->kept_songs, (unsigned long)st->kept_mb);
    if (st->kept_songs && s_dl_unsynced == 0)
        k += snprintf(buf + k, sizeof buf - (size_t)k, "，都已在 iPod“音乐”里");
    if (s_dq_total)
        snprintf(buf + k, sizeof buf - (size_t)k, "\n队列 %d 首：下载中/等待 %d，暂停 %d，失败 %d", s_dq_total,
                 (int)st->pending, (int)st->paused, (int)st->failed);
    set_text(s_dl_status, buf);
    if (s_dl_btns) {
        if (s_dq_total) lv_obj_remove_flag(s_dl_btns, LV_OBJ_FLAG_HIDDEN);
        else lv_obj_add_flag(s_dl_btns, LV_OBJ_FLAG_HIDDEN);
    }
    if (s_dl_pause_all)
        set_text(lv_obj_get_child(s_dl_pause_all, 0),
                 st->pending ? LV_SYMBOL_PAUSE " 全部暂停" : LV_SYMBOL_PLAY " 全部继续");
}

static bool id_in(const uint64_t *ids, int from, int m, uint64_t id)
{
    for (int k = from; k < m; k++) if (ids[k] == id) return true;
    return false;
}

/* rows[0..*n) sit in the list from child index `base`, in order. Make them
   show ids[0..m) (m <= the arrays' size): a song keeps its row; a new song
   takes a row whose song left, else gets a new row; rows left over go. seen,
   for queue rows, is what each row shows (cleared for a row given a new song). */
static void reconcile(dl_rowref_t *rows, ncm_dl_item_t *seen, int *n, const uint64_t *ids, int m, int base)
{
    for (int i = 0; i < m; i++) {
        int j = i;
        while (j < *n && rows[j].id != ids[i]) j++;
        if (j == *n) {
            for (j = *n - 1; j >= i && id_in(ids, i + 1, m, rows[j].id); j--) {}
            if (j < i) {            /* every row is still needed: a new one (*n < m here) */
                j = (*n)++;
                if (seen) {
                    rows[j].btn = dl_row(LV_SYMBOL_BULLET, C_DIM, &rows[j].r, true);
                    lv_obj_add_event_cb(rows[j].btn, on_dq_row, LV_EVENT_CLICKED, NULL);
                } else {
                    rows[j].btn = dl_row(LV_SYMBOL_OK, C_OK, &rows[j].r, false);
                    lv_obj_add_event_cb(rows[j].btn, on_dl_song, LV_EVENT_CLICKED, NULL);
                    lv_obj_add_event_cb(rows[j].btn, on_dl_long, LV_EVENT_LONG_PRESSED, NULL);
                }
            }
            rows[j].id = ids[i];
            if (seen) memset(&seen[j], 0, sizeof seen[j]);
            else kept_fill(&rows[j].r, ids[i]);
        }
        if (j != i) {
            dl_rowref_t t = rows[i]; rows[i] = rows[j]; rows[j] = t;
            if (seen) { ncm_dl_item_t u = seen[i]; seen[i] = seen[j]; seen[j] = u; }
        }
        if (lv_obj_get_index(rows[i].btn) != base + i) lv_obj_move_to_index(rows[i].btn, base + i);
    }
    while (*n > m) lv_obj_delete(rows[--*n].btn);
}

static void show_if(lv_obj_t *o, bool on)
{
    if (lv_obj_has_flag(o, LV_OBJ_FLAG_HIDDEN) != on) return;
    if (on) lv_obj_remove_flag(o, LV_OBJ_FLAG_HIDDEN);
    else lv_obj_add_flag(o, LV_OBJ_FLAG_HIDDEN);
}

/* every 400 ms on this screen (and right after a change): bring the list up to date */
static void dl_refresh(void)
{
    if (!s_dl_list) return;
    ncm_dl_status_t st;
    s_api->dl_status(&st);
    char h[96];

    /* the queue */
    s_dq_total = s_api->dl_queue(s_dq, 0, DQ_SHOW);
    s_dq_shown = s_dq_total < DQ_SHOW ? s_dq_total : DQ_SHOW;
    uint64_t qids[DQ_SHOW];
    for (int i = 0; i < s_dq_shown; i++) qids[i] = s_dq[i].id;
    reconcile(s_dqr, s_dq_seen, &s_dqn, qids, s_dq_shown, lv_obj_get_index(s_q_hdr) + 1);
    for (int i = 0; i < s_dqn; i++)
        if (memcmp(&s_dq_seen[i], &s_dq[i], sizeof s_dq[i])) {
            s_dq_seen[i] = s_dq[i];
            dq_row_update(&s_dqr[i].r, &s_dq[i]);
        }
    show_if(s_q_hdr, s_dq_total > 0);
    if (s_dq_total) { snprintf(h, sizeof h, "下载队列 · %d 首", s_dq_total); set_text(s_q_hdr, h); }
    show_if(s_q_rest, s_dq_total > s_dq_shown);
    if (s_dq_total > s_dq_shown) {
        snprintf(h, sizeof h, "……还有 %d 首在队列中", s_dq_total - s_dq_shown);
        set_text(s_q_rest, h);
    }

    /* the downloaded songs: read again when their number changed */
    bool kept_changed = s_kept_n != (int)st.kept_songs;
    if (kept_changed) {
        s_nids = s_kept_n = s_api->dl_list(s_ids, MAX_IDS);
        dl_sync_update();
        snprintf(h, sizeof h, "已下载 · %d 首", s_kept_n);
        set_text(s_k_hdr, h);
        show_if(s_k_empty, s_kept_n == 0);
        show_if(s_k_play, s_kept_n > 0);
    }
    int want = s_dl_want < s_nids ? s_dl_want : s_nids;
    if (kept_changed || want != s_dln) reconcile(s_dlr, NULL, &s_dln, s_ids, want, lv_obj_get_index(s_k_play) + 1);
    show_if(s_dl_more, s_dln < s_nids && s_dln < DL_ROWS_MAX);    /* new rows go before it: it stays last */
    dl_status_text(&st);
}
static void on_dl_pause_all(lv_event_t *e)
{
    (void)e;
    if (!s_api->dl_ctl) return;
    ncm_dl_status_t st;
    s_api->dl_status(&st);
    s_api->dl_ctl(0, st.pending ? NCM_DL_OP_PAUSE : NCM_DL_OP_RESUME);
    toast(st.pending ? "已暂停全部下载" : "已继续全部下载");
}

static void on_dl_cancel_all_yes(lv_event_t *e)
{
    bool yes = (bool)(intptr_t)lv_event_get_user_data(e);
    if (yes && s_api->dl_ctl) { s_api->dl_ctl(0, NCM_DL_OP_CANCEL); toast("已取消全部下载"); }
    dl_mbox_close();
}
static void on_dl_cancel_all(lv_event_t *e)
{
    (void)e;
    if (s_dl_mbox) return;
    s_dl_mbox = lv_msgbox_create(NULL);
    lv_obj_set_width(s_dl_mbox, 220);
    lv_msgbox_add_text(s_dl_mbox, "取消队列中的全部下载？已下载的歌曲不受影响。");
    mbox_button("全部取消", on_dl_cancel_all_yes, 1, C_RED);
    mbox_button("返回", on_dl_cancel_all_yes, 0, 0);
}

/* leaving the screen: its objects are gone */
static void dl_leave(void)
{
    dl_mbox_close();
    s_dl_list = s_dl_more = s_dl_pause_all = s_dl_cancel_all = s_dl_sync = NULL;
    s_q_hdr = s_q_rest = s_k_hdr = s_k_empty = s_k_play = NULL;
    s_dqn = s_dln = s_dq_shown = s_dq_total = 0;
    s_kept_n = -1;
}

static void build_downloads(void)
{
    lv_label_set_text(s_title, "下载管理");
    s_dl_status = NULL; s_dl_btns = NULL;
    dl_leave();
    if (!s_api || !s_api->dl_list || !s_api->dl_queue) { label(s_body, "服务版本过旧，请重启 iPod", C_TEXT); return; }
    s_dl_status = label(s_body, "", C_DIM);
    s_dl_btns = btn_row();
    s_dl_pause_all = row_button(s_dl_btns, LV_SYMBOL_PAUSE " 全部暂停", on_dl_pause_all, 0x374151);
    s_dl_cancel_all = row_button(s_dl_btns, LV_SYMBOL_CLOSE " 全部取消", on_dl_cancel_all, 0x374151);
    lv_obj_set_height(s_dl_pause_all, 36);
    lv_obj_set_height(s_dl_cancel_all, 36);
    s_dl_sync = button(s_body, "", on_dl_sync, NULL, C_OK);
    lv_obj_set_height(s_dl_sync, 36);
    lv_obj_add_flag(s_dl_sync, LV_OBJ_FLAG_HIDDEN);
    s_dl_list = list();
    /* fixed parts; the rows go between them */
    s_q_hdr = dl_header("");
    s_q_rest = dl_header("");
    s_k_hdr = dl_header("");
    s_k_empty = dl_header("还没有下载完成的歌曲。在歌单页点“下载全部”，或在正在播放页点下载按钮。");
    s_k_play = lv_list_add_button(s_dl_list, LV_SYMBOL_PLAY, "播放全部已下载");
    lv_obj_set_style_bg_color(s_k_play, lv_color_hex(C_CARD), 0);
    lv_obj_set_style_text_color(s_k_play, lv_color_hex(C_TEXT), 0);
    lv_obj_add_event_cb(s_k_play, on_row_pressed, LV_EVENT_PRESSED, NULL);
    lv_obj_add_event_cb(s_k_play, on_dl_play_all, LV_EVENT_CLICKED, NULL);
    s_dl_more = lv_list_add_button(s_dl_list, LV_SYMBOL_DOWN, "加载更多");
    lv_obj_set_style_bg_color(s_dl_more, lv_color_hex(C_CARD), 0);
    lv_obj_set_style_text_color(s_dl_more, lv_color_hex(C_DIM), 0);
    lv_obj_add_event_cb(s_dl_more, on_row_pressed, LV_EVENT_PRESSED, NULL);
    lv_obj_add_event_cb(s_dl_more, on_dl_more, LV_EVENT_CLICKED, NULL);
    s_dl_want = DL_PAGE;
    dl_refresh();
}

/* ---- frame / build --------------------------------------------------------------- */

static void build(screen_t sc)
{
    if (sc != SC_SEARCH) drop_floating();
    lv_obj_set_flex_align(s_body, LV_FLEX_ALIGN_START, LV_FLEX_ALIGN_START, LV_FLEX_ALIGN_START);
    switch (sc) {
    case SC_HOME: build_home(); break;
    case SC_LOGIN: build_login(); break;
    case SC_PLAYLISTS: build_playlists(); break;
    case SC_TRACKS: build_tracks(); break;
    case SC_SEARCH: build_search(); break;
    case SC_NOW: build_now(); update_player_ui(); break;
    case SC_CACHE: build_cache(); break;
    case SC_DOWNLOADS: build_downloads(); break;
    }
}

/* The CJK font is a service asset in parts (no 1.4 MB block needed). If it
   cannot be loaded now (memory, a busy disk), the UI starts with the built-in
   font and on_frame tries again. */
static int s_font_tries;
static uint32_t s_font_retry_ms;
static bool load_cjk(void)
{
    uint32_t len = 0, part = 0;
    const void *const *parts = s_api->asset_parts ? s_api->asset_parts("cjk16.bin", &len, &part) : NULL;
    const lv_font_t *f = parts ? nn_font_from_parts(parts, part, len, &lv_font_montserrat_16) : NULL;
    if (!f) {
        nano_log("app: CJK font not available (try %d, os free %lu KB largest %lu KB)", s_font_tries + 1,
                 (unsigned long)(nano_os_heap_free() >> 10), (unsigned long)(nano_os_heap_largest() >> 10));
        return false;
    }
    s_font = f;
    return true;
}

static void font_retry(uint32_t now)
{
    if (s_font != &lv_font_montserrat_16 || s_font_tries >= 10 || now - s_font_retry_ms < 3000) return;
    s_font_retry_ms = now;
    s_font_tries++;
    if (!load_cjk()) return;
    nano_log("app: CJK font loaded on retry %d", s_font_tries);
    lv_obj_set_style_text_font(lv_screen_active(), s_font, 0);    /* children inherit it */
    lv_obj_set_style_text_font(lv_layer_top(), s_font, 0);
}

static void on_frame(void)
{
    uint32_t now = hb_time_uptime_ms();
    if (now - s_last_ms < 100) return;
    s_last_ms = now;
    toast_tick(now);
    static uint32_t s_mem_log_ms;
    if (now - s_mem_log_ms >= 30000) {
        s_mem_log_ms = now;
        unsigned long used = 0, peak = 0;
        int pools = 0;
        nano_malloc_stats(&used, &peak, &pools);
        nano_log("app: heap used %lu KB peak %lu KB in %d pools, os free %lu KB largest %lu KB",
                 used >> 10, peak >> 10, pools, (unsigned long)(nano_os_heap_free() >> 10),
                 (unsigned long)(nano_os_heap_largest() >> 10));
    }
    if (!s_api) return;
    font_retry(now);
    poll_requests();
    qr_tick();
    if (now - s_last_status_ms >= 400) {
        s_last_status_ms = now;
        update_player_ui();
        if (s_screen == SC_DOWNLOADS) dl_refresh();
        if (s_screen == SC_HOME && s_home_bt >= 0) {     /* follow the PAN link */
            nn_bt_status_t bt;
            s_api->net->bt_get_status(&bt);
            if ((bt.state == NN_BT_ONLINE) != (s_home_bt == NN_BT_ONLINE)) show(SC_HOME);
            else if (bt.state != NN_BT_ONLINE && bt.state != s_home_bt) {
                s_home_bt = bt.state;
                lv_label_set_text(s_home_status, bt_offline_text(&bt));
            }
        }
    }
}

static void on_mini(lv_event_t *e) { (void)e; if (s_screen != SC_NOW) go(SC_NOW); }

void lv_app_main(void)
{
    const char *err = NULL;
    nanonet_app_heap_init();
    s_api = ncm_connect(&err);
    if (s_api && s_api->log) nano_log_attach(s_api->log);
    if (s_api) nano_log("app: start, code %p, hb_shared %p, screen obj %p, service %p",
                        (void *)lv_app_main, (void *)hb_shared, (void *)lv_screen_active(), (void *)s_api);
    if (s_api) {
        load_cjk();
        /* a sync request this app left behind (Music Sync never opened) */
        if (s_api->musicsync) s_api->musicsync(NCM_MS_CANCEL);
    }

    lv_obj_t *scr = lv_screen_active();
    lv_obj_set_style_bg_color(scr, lv_color_hex(C_BG), 0);
    lv_obj_set_style_text_color(scr, lv_color_hex(C_TEXT), 0);
    lv_obj_set_style_text_font(scr, s_font, 0);
    lv_obj_set_style_text_font(lv_layer_top(), s_font, 0);
    lv_obj_set_flex_flow(scr, LV_FLEX_FLOW_COLUMN);
    lv_obj_set_style_pad_all(scr, 0, 0);
    lv_obj_set_style_pad_row(scr, 0, 0);

    lv_obj_t *bar = lv_obj_create(scr);
    lv_obj_set_size(bar, LV_PCT(100), 40);
    lv_obj_set_style_bg_color(bar, lv_color_hex(C_RED), 0);
    lv_obj_set_style_radius(bar, 0, 0);
    lv_obj_set_style_border_width(bar, 0, 0);
    lv_obj_set_style_pad_all(bar, 4, 0);
    lv_obj_remove_flag(bar, LV_OBJ_FLAG_SCROLLABLE);
    s_back = lv_button_create(bar);
    lv_obj_set_size(s_back, 40, 32);
    lv_obj_align(s_back, LV_ALIGN_LEFT_MID, 0, 0);
    lv_obj_set_style_bg_opa(s_back, LV_OPA_TRANSP, 0);
    lv_obj_set_style_shadow_width(s_back, 0, 0);
    lv_obj_add_event_cb(s_back, on_back, LV_EVENT_CLICKED, NULL);
    lv_obj_t *bl = lv_label_create(s_back);
    lv_label_set_text(bl, LV_SYMBOL_LEFT);
    lv_obj_center(bl);
    s_title = lv_label_create(bar);
    lv_obj_set_width(s_title, 150);
    lv_label_set_long_mode(s_title, LV_LABEL_LONG_DOT);
    lv_obj_set_style_text_align(s_title, LV_TEXT_ALIGN_CENTER, 0);
    lv_obj_align(s_title, LV_ALIGN_CENTER, 0, 0);

    s_body = lv_obj_create(scr);
    lv_obj_set_width(s_body, LV_PCT(100));
    lv_obj_set_flex_grow(s_body, 1);
    lv_obj_set_flex_flow(s_body, LV_FLEX_FLOW_COLUMN);
    lv_obj_set_style_bg_opa(s_body, LV_OPA_TRANSP, 0);
    lv_obj_set_style_border_width(s_body, 0, 0);
    lv_obj_set_style_radius(s_body, 0, 0);
    lv_obj_set_style_pad_all(s_body, 8, 0);
    lv_obj_set_style_pad_row(s_body, 8, 0);

    s_mini = lv_obj_create(scr);
    lv_obj_set_size(s_mini, LV_PCT(100), 48);
    lv_obj_set_style_bg_color(s_mini, lv_color_hex(C_CARD), 0);
    lv_obj_set_style_radius(s_mini, 0, 0);
    lv_obj_set_style_border_width(s_mini, 0, 0);
    lv_obj_set_style_pad_hor(s_mini, 8, 0);
    lv_obj_remove_flag(s_mini, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_add_flag(s_mini, LV_OBJ_FLAG_CLICKABLE);
    lv_obj_add_event_cb(s_mini, on_mini, LV_EVENT_CLICKED, NULL);
    s_mini_title = lv_label_create(s_mini);
    lv_obj_set_width(s_mini_title, 170);
    lv_label_set_long_mode(s_mini_title, LV_LABEL_LONG_DOT);
    lv_obj_align(s_mini_title, LV_ALIGN_LEFT_MID, 0, 0);
    s_mini_play = lv_button_create(s_mini);
    lv_obj_set_size(s_mini_play, 40, 36);
    lv_obj_align(s_mini_play, LV_ALIGN_RIGHT_MID, 0, 0);
    lv_obj_set_style_bg_color(s_mini_play, lv_color_hex(C_RED), 0);
    lv_obj_add_event_cb(s_mini_play, on_playpause, LV_EVENT_CLICKED, NULL);
    lv_obj_t *pl = lv_label_create(s_mini_play);
    lv_label_set_text(pl, LV_SYMBOL_PLAY);
    lv_obj_center(pl);
    lv_label_set_text(s_mini_title, "");

    if (s_api) {
        /* reconnect to the last paired phone (no-op while already connecting/online) */
        nn_bt_status_t bt;
        s_api->net->bt_get_status(&bt);
        if (bt.state == NN_BT_OFF || bt.state == NN_BT_READY || bt.state == NN_BT_ERROR)
            s_api->net->bt_auto_connect();
    }
    show(SC_HOME);
    if (!s_api) lv_label_set_text_fmt(s_home_status, "NanoNCM 服务不可用: %s", err ? err : "?");
    /* development: <data dir>/dev_screen.txt ("now" / "downloads") opens that screen */
    char ds[16] = "";
    const char *dsp = NANONCM_DATA_DIR "/dev_screen.txt";
    uint32_t dn = hb_fs_exists(dsp) ? hb_fs_read(dsp, ds, sizeof ds - 1) : 0;
    ds[dn] = 0;
    if (s_api && !strncmp(ds, "now", 3)) go(SC_NOW);
    else if (s_api && !strncmp(ds, "downloads", 9)) go(SC_DOWNLOADS);
    if (s_api) nano_log("app: framebuffer %p", hb_lv_framebuffer());
    hb_lv_set_frame_cb(on_frame);
    if (s_api) nano_log("app: ui ready");
}

#include "wifi_ui.h"

#include <cstdio>
#include <cstring>

#include "esp_log.h"
#include "net.h"

LV_FONT_DECLARE(homi_font_14);
LV_FONT_DECLARE(homi_font_18);

namespace {

const char *TAG = "wifi_ui";

constexpr uint32_t C_BG = 0x0B0D11;
constexpr uint32_t C_ROW = 0x1A2030;
constexpr uint32_t C_ROW_PRESSED = 0x2C3A55;
constexpr uint32_t C_FIELD = 0x05070A;
constexpr uint32_t C_TEXT = 0xE8ECF4;
constexpr uint32_t C_SUB = 0x8C96AA;
constexpr uint32_t C_ON = 0xF2C14E;
constexpr uint32_t C_OFF = 0x3A4256;
constexpr uint32_t C_BAD = 0xFF7A6B;

constexpr int MAX_ROWS = 22;
constexpr uint32_t MULTI_TAP_MS = 1000; // повторное нажатие той же кнопки быстрее — следующая буква
constexpr int MAX_PASS = 63;            // WPA2: 8…63 символа

enum class Page { List, Saved, Keys, Status };

lv_obj_t *scr = nullptr;
lv_timer_t *timer = nullptr;
Page page = Page::List;

// список
lv_obj_t *list_box = nullptr;
lv_obj_t *badge = nullptr;
NetAp rows[MAX_ROWS];
int n_rows = 0;
uint32_t shown_gen = UINT32_MAX;

// сохранённая сеть: подключиться / забыть
lv_obj_t *saved_box = nullptr;
lv_obj_t *saved_title = nullptr;
lv_obj_t *saved_connect = nullptr;

// клавиатура
lv_obj_t *keys_box = nullptr;
lv_obj_t *keys_title = nullptr;
lv_obj_t *field = nullptr;
lv_obj_t *key_labels[12] = {};
int mode = 0;                 // 0 abc, 1 ABC, 2 123, 3 знаки
char text[MAX_PASS + 1] = {};
int text_len = 0;
int last_key = -1;
uint32_t last_ms = 0;
int tap_idx = 0;
uint32_t hint_until = 0;

// результат подключения
lv_obj_t *status_box = nullptr;
lv_obj_t *status_text = nullptr;
lv_obj_t *status_retry = nullptr;
lv_obj_t *status_list = nullptr;
bool status_from_keys = false;

NetAp target{};               // сеть, с которой работаем

// Кнопки: 1…9 — индексы 0…8, «режим» — 9, «0» — 10, «стереть» — 11.
const char *const GROUPS[4][10] = {
    {".-_@1", "abc2", "def3", "ghi4", "jkl5", "mno6", "pqrs7", "tuv8", "wxyz9", " 0"},
    {".-_@1", "ABC2", "DEF3", "GHI4", "JKL5", "MNO6", "PQRS7", "TUV8", "WXYZ9", " 0"},
    {"1", "2", "3", "4", "5", "6", "7", "8", "9", "0"},
    {".,-_", "@#$%", "&*+=", "!?~^", "()[]", "{}<>", "/\\|", "'\"`", ":;", " "},
};
const char *const LABELS[4][10] = {
    {".-_@", "abc", "def", "ghi", "jkl", "mno", "pqrs", "tuv", "wxyz", "пробел"},
    {".-_@", "ABC", "DEF", "GHI", "JKL", "MNO", "PQRS", "TUV", "WXYZ", "пробел"},
    {"1", "2", "3", "4", "5", "6", "7", "8", "9", "0"},
    {".,-_", "@#$%", "&*+=", "!?~^", "()[]", "{}<>", "/\\|", "'\"`", ":;", "пробел"},
};
const char *const MODE_NAMES[4] = {"abc", "ABC", "123", "#+="};

void set_text(lv_obj_t *l, const char *s)
{
    if (std::strcmp(lv_label_get_text(l), s) != 0) lv_label_set_text(l, s);
}

void show(lv_obj_t *o, bool on)
{
    if (!o) return;
    if (on) lv_obj_remove_flag(o, LV_OBJ_FLAG_HIDDEN);
    else lv_obj_add_flag(o, LV_OBJ_FLAG_HIDDEN);
}

lv_obj_t *box(lv_obj_t *parent)
{
    lv_obj_t *o = lv_obj_create(parent);
    lv_obj_remove_style_all(o);
    lv_obj_set_size(o, 360, 360);
    lv_obj_center(o);
    lv_obj_remove_flag(o, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_remove_flag(o, LV_OBJ_FLAG_CLICKABLE); // касания мимо кнопок — экрану (свайп «назад»)
    return o;
}

lv_obj_t *label(lv_obj_t *parent, const lv_font_t *font, uint32_t color, int x, int y, const char *s)
{
    lv_obj_t *l = lv_label_create(parent);
    lv_obj_set_style_text_font(l, font, 0);
    lv_obj_set_style_text_color(l, lv_color_hex(color), 0);
    lv_obj_set_style_text_align(l, LV_TEXT_ALIGN_CENTER, 0);
    lv_label_set_text(l, s);
    lv_obj_align(l, LV_ALIGN_CENTER, x, y);
    return l;
}

lv_obj_t *button(lv_obj_t *parent, int w, int h, int x, int y, const char *s, lv_event_cb_t cb, intptr_t arg,
                 bool accent = false, lv_obj_t **lbl = nullptr)
{
    lv_obj_t *b = lv_button_create(parent);
    lv_obj_remove_style_all(b);
    lv_obj_set_size(b, w, h);
    lv_obj_align(b, LV_ALIGN_CENTER, x, y);
    lv_obj_set_style_radius(b, 14, 0);
    lv_obj_set_style_bg_opa(b, LV_OPA_COVER, 0);
    lv_obj_set_style_bg_color(b, lv_color_hex(accent ? C_ON : C_ROW), 0);
    lv_obj_set_style_bg_color(b, lv_color_hex(accent ? 0xD9A93A : C_ROW_PRESSED), LV_STATE_PRESSED);
    lv_obj_set_style_text_color(b, lv_color_hex(accent ? C_BG : C_TEXT), 0);
    lv_obj_add_event_cb(b, cb, LV_EVENT_CLICKED, (void *)arg);
    lv_obj_t *l = lv_label_create(b);
    lv_obj_set_style_text_font(l, &homi_font_18, 0);
    lv_label_set_text(l, s);
    lv_obj_center(l);
    if (lbl) *lbl = l;
    return b;
}

const char *signal_word(int rssi)
{
    if (rssi >= -60) return "отличный сигнал";
    if (rssi >= -70) return "хороший сигнал";
    if (rssi >= -80) return "слабый сигнал";
    return "очень слабый сигнал";
}

void go(Page p);

// ---------- список сетей ----------

void on_row(lv_event_t *e);

void on_refresh_list(lv_event_t *)
{
    net_scan();
    shown_gen = UINT32_MAX;
}

void build_rows()
{
    lv_obj_clean(list_box);
    n_rows = net_scan_results(rows, MAX_ROWS);
    n_rows += net_saved_hidden(rows + n_rows, MAX_ROWS - n_rows);
    for (int i = 0; i < n_rows; i++) {
        const NetAp &a = rows[i];
        lv_obj_t *r = lv_button_create(list_box);
        lv_obj_set_size(r, 290, 56);
        lv_obj_set_style_radius(r, 18, 0);
        lv_obj_set_style_bg_color(r, lv_color_hex(C_ROW), 0);
        lv_obj_set_style_bg_color(r, lv_color_hex(C_ROW_PRESSED), LV_STATE_PRESSED);
        lv_obj_set_style_shadow_width(r, 0, 0);
        lv_obj_set_style_border_width(r, 0, 0);
        lv_obj_set_style_pad_all(r, 0, 0);
        lv_obj_remove_flag(r, LV_OBJ_FLAG_SCROLLABLE);
        lv_obj_add_event_cb(r, on_row, LV_EVENT_CLICKED, (void *)(intptr_t)i);

        lv_obj_t *n = lv_label_create(r);
        lv_label_set_text(n, a.ssid);
        lv_label_set_long_mode(n, LV_LABEL_LONG_MODE_DOTS);
        lv_obj_set_width(n, 290 - 18 - 40);
        lv_obj_set_style_text_font(n, &homi_font_18, 0);
        lv_obj_set_style_text_color(n, lv_color_hex(C_TEXT), 0);
        lv_obj_align(n, LV_ALIGN_TOP_LEFT, 18, 6);

        char sub[64];
        if (a.current) std::snprintf(sub, sizeof(sub), "подключено · %s", signal_word(a.rssi));
        else if (a.saved && a.rssi == -127) std::snprintf(sub, sizeof(sub), "сохранена · не рядом");
        else if (a.saved) std::snprintf(sub, sizeof(sub), "сохранена · %s", signal_word(a.rssi));
        else std::snprintf(sub, sizeof(sub), "%s%s", signal_word(a.rssi), a.secure ? "" : " · без пароля");
        lv_obj_t *v = lv_label_create(r);
        lv_label_set_text(v, sub);
        lv_label_set_long_mode(v, LV_LABEL_LONG_MODE_DOTS);
        lv_obj_set_width(v, 290 - 18 - 40);
        lv_obj_set_style_text_font(v, &homi_font_14, 0);
        lv_obj_set_style_text_color(v, lv_color_hex(C_SUB), 0);
        lv_obj_align(v, LV_ALIGN_BOTTOM_LEFT, 18, -6);

        lv_obj_t *dot = lv_obj_create(r);
        lv_obj_remove_style_all(dot);
        lv_obj_set_size(dot, 14, 14);
        lv_obj_set_style_radius(dot, LV_RADIUS_CIRCLE, 0);
        lv_obj_set_style_bg_opa(dot, LV_OPA_COVER, 0);
        lv_obj_set_style_bg_color(dot, lv_color_hex(a.current ? C_ON : a.saved ? C_SUB : C_OFF), 0);
        lv_obj_align(dot, LV_ALIGN_RIGHT_MID, -18, 0);
    }
    // В конце списка — «Обновить».
    lv_obj_t *r = lv_button_create(list_box);
    lv_obj_set_size(r, 200, 48);
    lv_obj_set_style_radius(r, 18, 0);
    lv_obj_set_style_bg_color(r, lv_color_hex(C_ROW), 0);
    lv_obj_set_style_bg_color(r, lv_color_hex(C_ROW_PRESSED), LV_STATE_PRESSED);
    lv_obj_set_style_shadow_width(r, 0, 0);
    lv_obj_add_event_cb(r, on_refresh_list, LV_EVENT_CLICKED, nullptr);
    lv_obj_t *l = lv_label_create(r);
    lv_obj_set_style_text_font(l, &homi_font_18, 0);
    lv_obj_set_style_text_color(l, lv_color_hex(C_TEXT), 0);
    lv_label_set_text(l, "Обновить");
    lv_obj_center(l);
    lv_obj_scroll_to_y(list_box, 0, LV_ANIM_OFF);
}

void update_badge()
{
    const NetStatus s = net_status();
    char b[80];
    if (net_scanning()) std::snprintf(b, sizeof(b), "Wi-Fi · ищу сети…");
    else if (s.state == NetState::Online) std::snprintf(b, sizeof(b), "Wi-Fi · %s", s.ssid);
    else if (s.state == NetState::Setup) std::snprintf(b, sizeof(b), "Wi-Fi · нет сети");
    else std::snprintf(b, sizeof(b), "Wi-Fi · подключение…");
    set_text(badge, b);
}

void on_row(lv_event_t *e)
{
    const int i = (int)(intptr_t)lv_event_get_user_data(e);
    if (i < 0 || i >= n_rows) return;
    target = rows[i];
    ESP_LOGI(TAG, "Выбрана сеть %s (%s)", target.ssid, target.saved ? "сохранена" : target.secure ? "с паролем" : "открытая");
    if (target.saved) { go(Page::Saved); return; }
    if (!target.secure) {
        net_join(target.ssid, "");
        status_from_keys = false;
        go(Page::Status);
        return;
    }
    std::memset(text, 0, sizeof(text));
    text_len = 0;
    mode = 0;
    go(Page::Keys);
}

// ---------- сохранённая сеть ----------

void on_saved_connect(lv_event_t *)
{
    net_join(target.ssid, nullptr);
    status_from_keys = false;
    go(Page::Status);
}

void on_saved_forget(lv_event_t *)
{
    ESP_LOGI(TAG, "Забыть сеть %s", target.ssid);
    net_forget(target.ssid);
    net_scan();
    shown_gen = UINT32_MAX;
    go(Page::List);
}

void on_to_list(lv_event_t *) { go(Page::List); }

// ---------- клавиатура ----------

void refresh_field()
{
    // В поле — хвост пароля (последние 13 символов) и курсор.
    char shown[80];
    const int max_tail = 13;
    if (text_len > max_tail) std::snprintf(shown, sizeof(shown), "…%s|", text + text_len - max_tail);
    else std::snprintf(shown, sizeof(shown), "%s|", text);
    set_text(field, shown);
}

void refresh_key_labels()
{
    for (int k = 0; k < 12; k++) {
        if (!key_labels[k]) continue;
        const char *s;
        if (k < 9) s = LABELS[mode][k];
        else if (k == 9) s = MODE_NAMES[mode];
        else if (k == 10) s = LABELS[mode][9];
        else s = "стереть";
        set_text(key_labels[k], s);
    }
}

void refresh_keys_title()
{
    char t[64];
    if (lv_tick_get() < hint_until) {
        set_text(keys_title, "минимум 8 символов");
        lv_obj_set_style_text_color(keys_title, lv_color_hex(C_BAD), 0);
        return;
    }
    std::snprintf(t, sizeof(t), "Пароль: %s", target.ssid);
    set_text(keys_title, t);
    lv_obj_set_style_text_color(keys_title, lv_color_hex(C_SUB), 0);
}

void on_key(lv_event_t *e)
{
    const int k = (int)(intptr_t)lv_event_get_user_data(e);
    const uint32_t now = lv_tick_get();
    if (k == 9) { // режим: abc → ABC → 123 → знаки
        mode = (mode + 1) % 4;
        last_key = -1;
        refresh_key_labels();
        return;
    }
    if (k == 11) { // стереть
        if (text_len) text[--text_len] = 0;
        last_key = -1;
        refresh_field();
        return;
    }
    const char *g = GROUPS[mode][k == 10 ? 9 : k];
    const int glen = (int)std::strlen(g);
    if (k == last_key && glen > 1 && now - last_ms < MULTI_TAP_MS && text_len > 0) {
        tap_idx = (tap_idx + 1) % glen; // та же кнопка снова — следующий символ на месте последнего
        text[text_len - 1] = g[tap_idx];
    } else if (text_len < MAX_PASS) {
        tap_idx = 0;
        text[text_len++] = g[0];
        text[text_len] = 0;
    }
    last_key = k;
    last_ms = now;
    refresh_field();
}

void on_keys_ok(lv_event_t *)
{
    if (text_len < 8) {
        hint_until = lv_tick_get() + 2000;
        refresh_keys_title();
        return;
    }
    ESP_LOGI(TAG, "Подключение к %s (пароль %d симв.)", target.ssid, text_len);
    net_join(target.ssid, text);
    status_from_keys = true;
    go(Page::Status);
}

// ---------- результат ----------

void on_status_retry(lv_event_t *) { go(Page::Keys); }

void refresh_status()
{
    const NetStatus s = net_status();
    char t[120];
    switch (s.join) {
    case Join::Trying:
    case Join::Idle:
        std::snprintf(t, sizeof(t), "Подключаюсь к\n%s…", target.ssid);
        show(status_retry, false);
        show(status_list, false);
        lv_obj_set_style_text_color(status_text, lv_color_hex(C_TEXT), 0);
        break;
    case Join::Ok:
        std::snprintf(t, sizeof(t), "Готово!\nВ сети %s", s.join_ssid);
        std::memset(text, 0, sizeof(text));
        text_len = 0;
        show(status_retry, false);
        show(status_list, true);
        lv_obj_set_style_text_color(status_text, lv_color_hex(C_ON), 0);
        break;
    case Join::Failed:
        std::snprintf(t, sizeof(t), "%s\n%s", s.join_ssid, net_reason_text(s.join_reason));
        show(status_retry, status_from_keys);
        show(status_list, true);
        lv_obj_set_style_text_color(status_text, lv_color_hex(C_BAD), 0);
        break;
    }
    set_text(status_text, t);
}

// ---------- страницы ----------

void go(Page p)
{
    page = p;
    show(list_box, p == Page::List);
    show(saved_box, p == Page::Saved);
    show(keys_box, p == Page::Keys);
    show(status_box, p == Page::Status);
    show(badge, p == Page::List);
    if (p == Page::List) {
        std::memset(text, 0, sizeof(text));
        text_len = 0;
        shown_gen = UINT32_MAX;
        update_badge();
    } else if (p == Page::Saved) {
        char t[96];
        std::snprintf(t, sizeof(t), "%s\n%s", target.ssid,
                      target.current ? "подключено" : target.rssi == -127 ? "сохранена, сейчас не рядом" : "сохранена");
        set_text(saved_title, t);
        show(saved_connect, !target.current && target.rssi != -127);
    } else if (p == Page::Keys) {
        last_key = -1;
        hint_until = 0;
        refresh_key_labels();
        refresh_keys_title();
        refresh_field();
    } else {
        refresh_status();
    }
}

void on_timer(lv_timer_t *)
{
    if (page == Page::List) {
        update_badge();
        const uint32_t g = net_scan_gen();
        if (g != shown_gen && !net_scanning()) {
            shown_gen = g;
            build_rows();
        }
    } else if (page == Page::Status) {
        refresh_status();
    } else if (page == Page::Keys && hint_until && lv_tick_get() >= hint_until) {
        hint_until = 0;
        refresh_keys_title();
    }
}

void on_deleted(lv_event_t *)
{
    if (timer) lv_timer_delete(timer);
    timer = nullptr;
    std::memset(text, 0, sizeof(text));
    text_len = 0;
    scr = list_box = badge = saved_box = saved_title = saved_connect = nullptr;
    keys_box = keys_title = field = status_box = status_text = status_retry = status_list = nullptr;
    for (auto &l : key_labels) l = nullptr;
}

void build_list(lv_obj_t *parent)
{
    list_box = lv_obj_create(parent);
    lv_obj_remove_style_all(list_box);
    lv_obj_set_size(list_box, 360, 360);
    lv_obj_center(list_box);
    lv_obj_set_flex_flow(list_box, LV_FLEX_FLOW_COLUMN);
    lv_obj_set_flex_align(list_box, LV_FLEX_ALIGN_START, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER);
    lv_obj_set_style_pad_row(list_box, 8, 0);
    lv_obj_set_style_pad_top(list_box, 70, 0);
    lv_obj_set_style_pad_bottom(list_box, 90, 0);
    lv_obj_set_scrollbar_mode(list_box, LV_SCROLLBAR_MODE_OFF);
    lv_obj_set_scroll_dir(list_box, LV_DIR_VER);

    badge = lv_label_create(parent);
    lv_obj_set_style_text_font(badge, &homi_font_14, 0);
    lv_obj_set_style_text_color(badge, lv_color_hex(C_ON), 0);
    lv_obj_set_style_bg_color(badge, lv_color_hex(C_FIELD), 0);
    lv_obj_set_style_bg_opa(badge, LV_OPA_COVER, 0);
    lv_obj_set_style_pad_hor(badge, 10, 0);
    lv_obj_set_style_pad_ver(badge, 4, 0);
    lv_obj_set_style_radius(badge, 10, 0);
    lv_label_set_long_mode(badge, LV_LABEL_LONG_MODE_DOTS);
    lv_obj_set_style_max_width(badge, 220, 0);
    lv_label_set_text(badge, "Wi-Fi");
    lv_obj_align(badge, LV_ALIGN_TOP_MID, 0, 22);
}

void build_saved(lv_obj_t *parent)
{
    saved_box = box(parent);
    saved_title = label(saved_box, &homi_font_18, C_TEXT, 0, -80, "");
    lv_label_set_long_mode(saved_title, LV_LABEL_LONG_MODE_DOTS);
    lv_obj_set_width(saved_title, 260);
    saved_connect = button(saved_box, 220, 52, 0, -10, "Подключиться", on_saved_connect, 0, true);
    button(saved_box, 220, 52, 0, 52, "Забыть сеть", on_saved_forget, 0);
    button(saved_box, 160, 44, 0, 112, "Отмена", on_to_list, 0);
}

void build_keys(lv_obj_t *parent)
{
    keys_box = box(parent);
    keys_title = label(keys_box, &homi_font_14, C_SUB, 0, -146, "");
    lv_label_set_long_mode(keys_title, LV_LABEL_LONG_MODE_DOTS);
    lv_obj_set_width(keys_title, 200);

    // Поле пароля и «ОК».
    lv_obj_t *f = lv_obj_create(keys_box);
    lv_obj_remove_style_all(f);
    lv_obj_set_size(f, 196, 40);
    lv_obj_align(f, LV_ALIGN_CENTER, -38, -104);
    lv_obj_set_style_radius(f, 12, 0);
    lv_obj_set_style_bg_opa(f, LV_OPA_COVER, 0);
    lv_obj_set_style_bg_color(f, lv_color_hex(C_FIELD), 0);
    lv_obj_set_style_border_width(f, 1, 0);
    lv_obj_set_style_border_color(f, lv_color_hex(C_OFF), 0);
    lv_obj_remove_flag(f, LV_OBJ_FLAG_CLICKABLE);
    field = lv_label_create(f);
    lv_obj_set_style_text_font(field, &homi_font_18, 0);
    lv_obj_set_style_text_color(field, lv_color_hex(C_TEXT), 0);
    lv_label_set_text(field, "|");
    lv_obj_align(field, LV_ALIGN_LEFT_MID, 10, 0);
    button(keys_box, 72, 40, 104, -104, "ОК", on_keys_ok, 0, true);

    // 3 × 4 кнопки по 80 × 44: углы нижнего ряда ещё внутри круга.
    for (int k = 0; k < 12; k++) {
        const int col = k % 3, row = k / 3;
        button(keys_box, 80, 44, (col - 1) * 86, -44 + row * 50, "", on_key, k, false, &key_labels[k]);
    }
}

void build_status(lv_obj_t *parent)
{
    status_box = box(parent);
    status_text = label(status_box, &homi_font_18, C_TEXT, 0, -40, "");
    lv_obj_set_width(status_text, 270);
    lv_label_set_long_mode(status_text, LV_LABEL_LONG_MODE_WRAP);
    status_retry = button(status_box, 200, 50, 0, 40, "Ввести снова", on_status_retry, 0, true);
    status_list = button(status_box, 200, 50, 0, 100, "К списку сетей", on_to_list, 0);
}

} // namespace

void wifi_ui_build(lv_obj_t *s)
{
    scr = s;
    build_list(s);
    build_saved(s);
    build_keys(s);
    build_status(s);
    lv_obj_add_event_cb(s, on_deleted, LV_EVENT_DELETE, nullptr);
    timer = lv_timer_create(on_timer, 300, nullptr);
    n_rows = 0;
    net_scan();
    go(Page::List);
    ESP_LOGI(TAG, "Экран Wi-Fi");
}

bool wifi_ui_back()
{
    if (!scr || page == Page::List) return false;
    go(Page::List);
    return true;
}

void wifi_ui_summary(char *out, size_t len, bool *on)
{
    const NetStatus s = net_status();
    *on = s.state == NetState::Online;
    if (s.state == NetState::Online) std::snprintf(out, len, "%s · %s", s.ssid, signal_word(s.rssi));
    else if (s.state == NetState::Setup) std::snprintf(out, len, "нет сети · настройка");
    else std::snprintf(out, len, "подключение к %s…", s.ssid);
}

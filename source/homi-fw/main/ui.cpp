#include "ui.h"

#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <ctime>

#include "driver/gpio.h"
#include "esp_log.h"
#include "home.h"
#include "lvgl.h"
#include "net.h"
#include "perf.h"
#include "power.h"
#include "remote.h"
#include "pet.h"
#include "saver.h"
#include "timers.h"
#include "wifi_ui.h"

LV_FONT_DECLARE(homi_font_14);
LV_FONT_DECLARE(homi_font_18);

namespace {

const char *TAG = "ui";

// ---------- размеры и палитра (SPEC.md §5, меню) ----------
constexpr int SCREEN = 360;
constexpr int ROW_H = 56;
constexpr int ROW_GAP = 8;
constexpr int ROOM_W_CENTER = 300;  // строка комнаты по центру круга
constexpr int ROOM_W_EDGE = 220;    // и у края
constexpr int EMPH_RANGE = 150;     // на каком расстоянии от центра строка становится «краевой», px
constexpr uint32_t ANIM_MS = 220;
constexpr gpio_num_t BOOT_PIN = GPIO_NUM_0;

constexpr uint32_t C_BG = 0x0B0D11;
constexpr uint32_t C_ROW = 0x1A2030;
constexpr uint32_t C_ROW_EDGE = 0x121620;
constexpr uint32_t C_ROW_PRESSED = 0x2C3A55;
constexpr uint32_t C_TEXT = 0xE8ECF4;
constexpr uint32_t C_TEXT_EDGE = 0x5A6275;
constexpr uint32_t C_SUB = 0x8C96AA;
constexpr uint32_t C_ON = 0xF2C14E;
constexpr uint32_t C_OFF = 0x3A4256;
constexpr uint32_t C_BADGE = 0x05070A;

struct RowUi {
    lv_obj_t *row = nullptr;
    lv_obj_t *name = nullptr;
    lv_obj_t *value = nullptr;
    lv_obj_t *dot = nullptr;
};

enum class View { Saver, Pet, Station, Rooms, Room, Remote, Clock, Wifi }; // Clock — таймер/будильник, Wifi — сети (экран в room_scr)

View view = View::Saver;
constexpr uint32_t SAVER_IDLE_MS = 60 * 1000; // без касаний минуту — на заставку

lv_obj_t *saver_scr = nullptr;
lv_obj_t *pet_scr = nullptr; // маскот: свайп вправо с заставки
int room_idx = -1;
uint32_t shown_gen = UINT32_MAX;
uint32_t last_nav_ms = 0;

lv_obj_t *rooms_scr = nullptr;
lv_obj_t *rooms_list = nullptr;
lv_obj_t *top_badge = nullptr;  // часы / состояние сети на экране комнат
RowUi room_rows[16];
// После комнат в списке — «Таймер», «Будильник», «Wi-Fi» (номера N_ROOMS, N_ROOMS + 1, N_ROOMS + 2).
constexpr int N_EXTRA = 3;
const char *const EXTRA_NAMES[N_EXTRA] = {"Таймер", "Будильник", "Wi-Fi"};

lv_obj_t *room_scr = nullptr;
lv_obj_t *room_badge = nullptr;
RowUi dev_rows[16];
int n_dev_rows = 0;

lv_obj_t *remote_scr = nullptr;

void go_back();
void go_home();
void open_rooms();
void open_pet();
void open_station(int idx, lv_screen_load_anim_t anim);
bool nav_allowed();
int station_idx = -1;
void to_saver(bool animate);
void open_remote(int device);

// Меняет текст, только если он другой: иначе LVGL перерисует метку впустую.
void set_text(lv_obj_t *l, const char *s)
{
    if (std::strcmp(lv_label_get_text(l), s) != 0) lv_label_set_text(l, s);
}

// ---------- общие элементы ----------

lv_obj_t *make_badge(lv_obj_t *scr, uint32_t color)
{
    lv_obj_t *l = lv_label_create(scr);
    lv_obj_set_style_text_font(l, &homi_font_14, 0);
    lv_obj_set_style_text_color(l, lv_color_hex(color), 0);
    lv_obj_set_style_text_align(l, LV_TEXT_ALIGN_CENTER, 0);
    lv_obj_set_style_bg_color(l, lv_color_hex(C_BADGE), 0);
    lv_obj_set_style_bg_opa(l, LV_OPA_COVER, 0);
    lv_obj_set_style_pad_hor(l, 10, 0);
    lv_obj_set_style_pad_ver(l, 4, 0);
    lv_obj_set_style_radius(l, 10, 0);
    lv_label_set_text(l, "");
    lv_obj_align(l, LV_ALIGN_TOP_MID, 0, 22);
    return l;
}

void on_gesture(lv_event_t *)
{
    const lv_dir_t dir = lv_indev_get_gesture_dir(lv_indev_active());
    ESP_LOGI(TAG, "Жест: %s%s", dir == LV_DIR_LEFT ? "влево" : dir == LV_DIR_RIGHT ? "вправо" : dir == LV_DIR_TOP ? "вверх" : "вниз",
             remote_dragging() ? " (палец на кольце — не назад)" : "");
    if (remote_dragging()) return;
    if (view == View::Saver) {
        // Заставка: вниз — шторка яркости, вверх — закрыть шторку или к комнатам.
        if (dir == LV_DIR_BOTTOM) saver_shade(true);
        else if (dir == LV_DIR_TOP) {
            if (saver_shade_open()) saver_shade(false);
            else open_rooms();
        } else if (dir == LV_DIR_RIGHT && !saver_shade_open()) open_pet();
        else if (dir == LV_DIR_LEFT && !saver_shade_open()) open_station(0, LV_SCREEN_LOAD_ANIM_MOVE_LEFT);
        return;
    }
    if (view == View::Station) {
        // Карусель станций: влево — дальше, вправо — обратно (к первой, потом к часам).
        if (dir == LV_DIR_LEFT) open_station(station_idx + 1, LV_SCREEN_LOAD_ANIM_MOVE_LEFT);
        else if (dir == LV_DIR_RIGHT) {
            if (station_idx > 0) open_station(station_idx - 1, LV_SCREEN_LOAD_ANIM_MOVE_RIGHT);
            else if (nav_allowed()) to_saver(true);
        }
        return;
    }
    if (dir == LV_DIR_LEFT) go_back(); // назад — свайп влево
}

lv_obj_t *make_screen()
{
    lv_obj_t *scr = lv_obj_create(nullptr);
    lv_obj_set_style_bg_color(scr, lv_color_hex(C_BG), 0);
    lv_obj_set_style_bg_opa(scr, LV_OPA_COVER, 0);
    lv_obj_remove_flag(scr, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_add_event_cb(scr, on_gesture, LV_EVENT_GESTURE, nullptr);
    return scr;
}

// Вертикальный список на весь круг; первая и последняя строки могут встать в центр.
lv_obj_t *make_list(lv_obj_t *scr)
{
    lv_obj_t *list = lv_obj_create(scr);
    lv_obj_remove_style_all(list);
    lv_obj_set_size(list, SCREEN, SCREEN);
    lv_obj_center(list);
    lv_obj_set_flex_flow(list, LV_FLEX_FLOW_COLUMN);
    lv_obj_set_flex_align(list, LV_FLEX_ALIGN_START, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER);
    lv_obj_set_style_pad_row(list, ROW_GAP, 0);
    lv_obj_set_style_pad_ver(list, (SCREEN - ROW_H) / 2, 0);
    lv_obj_set_scrollbar_mode(list, LV_SCROLLBAR_MODE_OFF);
    lv_obj_set_scroll_dir(list, LV_DIR_VER);
    lv_obj_set_scroll_snap_y(list, LV_SCROLL_SNAP_CENTER);
    return list;
}

RowUi make_row(lv_obj_t *list, int width, const char *name, bool with_dot, lv_event_cb_t on_click, int index)
{
    RowUi r;
    r.row = lv_button_create(list);
    lv_obj_set_size(r.row, width, ROW_H);
    lv_obj_set_style_radius(r.row, 18, 0);
    lv_obj_set_style_bg_color(r.row, lv_color_hex(C_ROW), 0);
    lv_obj_set_style_bg_color(r.row, lv_color_hex(C_ROW_PRESSED), LV_STATE_PRESSED);
    lv_obj_set_style_shadow_width(r.row, 0, 0);
    lv_obj_set_style_border_width(r.row, 0, 0);
    lv_obj_set_style_pad_all(r.row, 0, 0);
    lv_obj_remove_flag(r.row, LV_OBJ_FLAG_SCROLLABLE);
    // CLICKED приходит, только если палец не ушёл в прокрутку или свайп — случайно ничего не переключится.
    lv_obj_add_event_cb(r.row, on_click, LV_EVENT_CLICKED, (void *)(intptr_t)index);

    r.name = lv_label_create(r.row);
    lv_label_set_text(r.name, name);
    lv_obj_set_style_text_font(r.name, &homi_font_18, 0);
    lv_obj_set_style_text_color(r.name, lv_color_hex(C_TEXT), 0);
    lv_obj_align(r.name, LV_ALIGN_TOP_LEFT, 18, 6);

    r.value = lv_label_create(r.row);
    lv_label_set_text(r.value, "—");
    lv_label_set_long_mode(r.value, LV_LABEL_LONG_MODE_DOTS);
    lv_obj_set_width(r.value, width - 18 - 40);
    lv_obj_set_style_text_font(r.value, &homi_font_14, 0);
    lv_obj_set_style_text_color(r.value, lv_color_hex(C_SUB), 0);
    lv_obj_align(r.value, LV_ALIGN_BOTTOM_LEFT, 18, -6);

    r.dot = lv_obj_create(r.row);
    lv_obj_remove_style_all(r.dot);
    lv_obj_set_size(r.dot, 14, 14);
    lv_obj_set_style_radius(r.dot, LV_RADIUS_CIRCLE, 0);
    lv_obj_set_style_bg_opa(r.dot, LV_OPA_COVER, 0);
    lv_obj_set_style_bg_color(r.dot, lv_color_hex(C_OFF), 0);
    lv_obj_align(r.dot, LV_ALIGN_RIGHT_MID, -18, 0);
    if (!with_dot) lv_obj_add_flag(r.dot, LV_OBJ_FLAG_HIDDEN);
    return r;
}

// ---------- экран комнат ----------

// Строка в центре круга шире и ярче, к краям — уже и тусклее. Только цвета и ширина:
// прозрачность и масштаб заставили бы LVGL рисовать через слои, а это в разы медленнее.
// Одинаково для списка комнат и для строк внутри комнаты.
void emphasize(lv_obj_t *list, RowUi *rows, int n)
{
    lv_area_t la;
    lv_obj_get_coords(list, &la);
    const int32_t cy = (la.y1 + la.y2) / 2;
    for (int i = 0; i < n; i++) {
        lv_area_t a;
        lv_obj_get_coords(rows[i].row, &a);
        const int32_t d = std::abs((a.y1 + a.y2) / 2 - cy);
        const int t = d >= EMPH_RANGE ? 255 : d * 255 / EMPH_RANGE; // 0 — центр, 255 — край
        const int w = ROOM_W_CENTER - (ROOM_W_CENTER - ROOM_W_EDGE) * t / 255;
        if (lv_obj_get_width(rows[i].row) != w) {
            lv_obj_set_width(rows[i].row, w);
            lv_obj_set_width(rows[i].value, w - 18 - 40);
        }
        lv_obj_set_style_bg_color(rows[i].row, lv_color_mix(lv_color_hex(C_ROW_EDGE), lv_color_hex(C_ROW), t), 0);
        lv_obj_set_style_text_color(rows[i].name, lv_color_mix(lv_color_hex(C_TEXT_EDGE), lv_color_hex(C_TEXT), t), 0);
    }
}

void emphasize_rooms() { emphasize(rooms_list, room_rows, N_ROOMS + N_EXTRA); }

void on_rooms_scroll(lv_event_t *) { emphasize_rooms(); }

void on_room_scroll(lv_event_t *ev) { emphasize((lv_obj_t *)lv_event_get_target(ev), dev_rows, n_dev_rows); }

void open_room(int i);

void open_clock(int which);

void on_room_click(lv_event_t *ev)
{
    const int i = (int)(intptr_t)lv_event_get_user_data(ev);
    if (i >= N_ROOMS) open_clock(i - N_ROOMS);
    else open_room(i);
}

void build_rooms()
{
    rooms_scr = make_screen();
    rooms_list = make_list(rooms_scr);
    for (int i = 0; i < N_ROOMS; i++) room_rows[i] = make_row(rooms_list, ROOM_W_CENTER, ROOMS[i].name, true, on_room_click, i);
    for (int k = 0; k < N_EXTRA; k++)
        room_rows[N_ROOMS + k] = make_row(rooms_list, ROOM_W_CENTER, EXTRA_NAMES[k], true, on_room_click, N_ROOMS + k);
    lv_obj_add_event_cb(rooms_list, on_rooms_scroll, LV_EVENT_SCROLL, nullptr);
    top_badge = make_badge(rooms_scr, C_ON);
    lv_obj_update_layout(rooms_scr);
    emphasize_rooms();
}

void refresh_rooms()
{
    for (int i = 0; i < N_ROOMS; i++) {
        char text[96];
        bool on;
        home_room_summary(ROOMS[i], text, sizeof(text), &on);
        set_text(room_rows[i].value, text[0] ? text : "—");
        lv_obj_set_style_bg_color(room_rows[i].dot, lv_color_hex(on ? C_ON : C_OFF), 0);
    }
    for (int k = 0; k < N_EXTRA; k++) {
        char text[48];
        bool on;
        if (k == 0) timers_timer_summary(text, sizeof(text), &on);
        else if (k == 1) timers_alarm_summary(text, sizeof(text), &on);
        else wifi_ui_summary(text, sizeof(text), &on);
        set_text(room_rows[N_ROOMS + k].value, text);
        lv_obj_set_style_bg_color(room_rows[N_ROOMS + k].dot, lv_color_hex(on ? C_ON : C_OFF), 0);
    }
}

// ---------- экран комнаты ----------

void on_device_click(lv_event_t *ev)
{
    if (room_idx < 0) return;
    const int k = (int)(intptr_t)lv_event_get_user_data(ev);
    const Device &d = ROOMS[room_idx].devices[k];
    if (remote_supported(d)) { open_remote(k); return; }
    if (home_tap(d)) ESP_LOGI(TAG, "Нажато: %s / %s", ROOMS[room_idx].name, d.name);
}

void refresh_room()
{
    const Room &r = ROOMS[room_idx];
    for (int i = 0; i < n_dev_rows; i++) {
        char text[96];
        bool on;
        home_describe(r.devices[i], text, sizeof(text), &on);
        set_text(dev_rows[i].value, text);
        lv_obj_set_style_bg_color(dev_rows[i].dot, lv_color_hex(on ? C_ON : C_OFF), 0);
    }
    char clim[32], badge[64];
    home_room_climate(r, clim, sizeof(clim));
    std::snprintf(badge, sizeof(badge), "%s%s%s", r.name, clim[0] ? " · " : "", clim);
    set_text(room_badge, badge);
}

bool nav_allowed()
{
    // Не даём начать новый переход, пока идёт предыдущий.
    const uint32_t now = lv_tick_get();
    if (now - last_nav_ms < ANIM_MS + 30) return false;
    last_nav_ms = now;
    return true;
}

void open_room(int i)
{
    if (view != View::Rooms || !nav_allowed()) return;
    const Room &r = ROOMS[i];
    room_scr = make_screen();
    lv_obj_t *list = make_list(room_scr);
    n_dev_rows = r.count < 16 ? r.count : 16;
    for (int k = 0; k < n_dev_rows; k++) {
        const bool dot = r.devices[k].kind != Kind::Sensor && r.devices[k].kind != Kind::Weather;
        dev_rows[k] = make_row(list, ROOM_W_CENTER, r.devices[k].name, dot, on_device_click, k);
    }
    lv_obj_add_event_cb(list, on_room_scroll, LV_EVENT_SCROLL, nullptr);
    room_badge = make_badge(room_scr, C_ON);
    lv_obj_update_layout(room_scr);
    emphasize(list, dev_rows, n_dev_rows);
    room_idx = i;
    view = View::Room;
    refresh_room();
    lv_screen_load_anim(room_scr, LV_SCREEN_LOAD_ANIM_MOVE_RIGHT, ANIM_MS, 0, false);
    ESP_LOGI(TAG, "Комната: %s", r.name);
}

// Таймер (0) или будильник (1): свой экран на месте экрана комнаты, назад — свайп влево к списку.
void open_clock(int which)
{
    if (view != View::Rooms || !nav_allowed()) return;
    room_scr = make_screen();
    if (which == 0) timers_build_timer(room_scr);
    else if (which == 1) timers_build_alarm(room_scr);
    else wifi_ui_build(room_scr);
    view = which == 2 ? View::Wifi : View::Clock;
    lv_screen_load_anim(room_scr, LV_SCREEN_LOAD_ANIM_MOVE_RIGHT, ANIM_MS, 0, false);
    ESP_LOGI(TAG, "%s", which == 0 ? "Таймер" : which == 1 ? "Будильник" : "Wi-Fi");
}

void open_remote(int k)
{
    if (view != View::Room || !nav_allowed()) return;
    remote_scr = make_screen();
    if (!remote_build(remote_scr, ROOMS[room_idx], ROOMS[room_idx].devices[k])) {
        lv_obj_delete(remote_scr);
        remote_scr = nullptr;
        return;
    }
    view = View::Remote;
    lv_screen_load_anim(remote_scr, LV_SCREEN_LOAD_ANIM_MOVE_RIGHT, ANIM_MS, 0, false);
}

void to_rooms()
{
    view = View::Rooms;
    room_idx = -1;
    n_dev_rows = 0;
    shown_gen = UINT32_MAX; // обновить сводки комнат
    // auto_del: уходящий экран удалится после анимации.
    lv_screen_load_anim(rooms_scr, LV_SCREEN_LOAD_ANIM_MOVE_LEFT, ANIM_MS, 0, true);
    room_scr = nullptr;
}

// Заставка ↔ комнаты: оба экрана живут всё время, переход — сдвиг по вертикали.
void open_rooms()
{
    if (view != View::Saver || !nav_allowed()) return;
    saver_shade(false);
    view = View::Rooms;
    shown_gen = UINT32_MAX;
    lv_screen_load_anim(rooms_scr, LV_SCREEN_LOAD_ANIM_MOVE_TOP, ANIM_MS, 0, false);
    ESP_LOGI(TAG, "Комнаты");
}

void open_pet()
{
    if (view != View::Saver || !nav_allowed()) return;
    saver_shade(false);
    view = View::Pet;
    lv_screen_load_anim(pet_scr, LV_SCREEN_LOAD_ANIM_MOVE_RIGHT, ANIM_MS, 0, false);
    pet_set_active(true);
    ESP_LOGI(TAG, "Хоми");
}

// Пульты Станций рядом с заставкой: влево с часов — первая (Зал, Мини), ещё влево — вторая (Спальня, Макс);
// вправо — обратно. Станции берём из ROOMS по порядку.
struct StationRef { const Room *room; const Device *dev; };
StationRef stations[2];
int n_stations = 0;

void find_stations()
{
    for (int r = 0; r < N_ROOMS && n_stations < 2; r++) {
        if (!std::strcmp(ROOMS[r].name, "Весь свет") || !std::strcmp(ROOMS[r].name, "Климат")) continue;
        for (int i = 0; i < ROOMS[r].count && n_stations < 2; i++)
            if (ROOMS[r].devices[i].kind == Kind::Station) stations[n_stations++] = {&ROOMS[r], &ROOMS[r].devices[i]};
    }
}

void open_station(int idx, lv_screen_load_anim_t anim)
{
    if (idx < 0 || idx >= n_stations || !nav_allowed()) return;
    const bool from_station = view == View::Station; // прошлый пульт станции удалит загрузка
    if (from_station) remote_close();
    saver_shade(false);
    remote_scr = make_screen();
    remote_build(remote_scr, *stations[idx].room, *stations[idx].dev);
    view = View::Station;
    station_idx = idx;
    lv_screen_load_anim(remote_scr, anim, ANIM_MS, 0, from_station);
    ESP_LOGI(TAG, "Станция %d: %s", idx + 1, stations[idx].dev->name);
}

// С любого экрана — на заставку. animate=false — по бездействию (никто не смотрит, без анимации дешевле).
void to_saver(bool animate)
{
    if (view == View::Saver) return;
    if (view == View::Station) {
        remote_close();
        view = View::Saver;
        station_idx = -1;
        saver_refresh();
        lv_screen_load_anim(saver_scr, animate ? LV_SCREEN_LOAD_ANIM_MOVE_RIGHT : LV_SCREEN_LOAD_ANIM_NONE,
                            animate ? ANIM_MS : 0, 0, true);
        remote_scr = nullptr;
        ESP_LOGI(TAG, "Заставка");
        return;
    }
    if (view == View::Pet) {
        // Маскот живёт рядом с заставкой: уходим обратно влево, экран не удаляем.
        pet_set_active(false);
        view = View::Saver;
        saver_refresh();
        lv_screen_load_anim(saver_scr, animate ? LV_SCREEN_LOAD_ANIM_MOVE_LEFT : LV_SCREEN_LOAD_ANIM_NONE,
                            animate ? ANIM_MS : 0, 0, false);
        ESP_LOGI(TAG, "Заставка");
        return;
    }
    if (view == View::Remote) {
        remote_close();
        lv_obj_delete(room_scr); // экран комнаты сейчас не показан — удаляем сразу, пульт удалит загрузка
        remote_scr = nullptr;
    }
    const bool del = view != View::Rooms; // экран комнат не удаляем — он постоянный
    view = View::Saver;
    room_idx = -1;
    n_dev_rows = 0;
    room_scr = nullptr;
    saver_refresh();
    lv_screen_load_anim(saver_scr, animate ? LV_SCREEN_LOAD_ANIM_MOVE_BOTTOM : LV_SCREEN_LOAD_ANIM_NONE,
                        animate ? ANIM_MS : 0, 0, del);
    ESP_LOGI(TAG, "Заставка");
}

void go_back()
{
    if (view == View::Saver || !nav_allowed()) return;
    if (view == View::Remote) {
        remote_close();
        view = View::Room;
        shown_gen = UINT32_MAX;
        lv_screen_load_anim(room_scr, LV_SCREEN_LOAD_ANIM_MOVE_LEFT, ANIM_MS, 0, true);
        remote_scr = nullptr;
        return;
    }
    if (view == View::Rooms || view == View::Pet || view == View::Station) { to_saver(true); return; }
    if (view == View::Wifi && wifi_ui_back()) return; // с клавиатуры/результата — сначала к списку сетей
    to_rooms();
}

// Пульт сам распознал медленный свайп влево: в карусели станций — следующая, иначе — назад.
void on_remote_left()
{
    if (view == View::Station) open_station(station_idx + 1, LV_SCREEN_LOAD_ANIM_MOVE_LEFT);
    else go_back();
}

// Двойное нажатие BOOT: сразу на заставку.
void go_home()
{
    if (view == View::Saver || !nav_allowed()) return;
    to_saver(true);
}

// ---------- таймеры ----------

void on_refresh(lv_timer_t *)
{
    if (view == View::Saver || view == View::Pet || view == View::Clock || view == View::Wifi || power_screen_is_off()) return; // заставку и таймеры обновляет on_second, маскот — свой таймер
    // Пульт обновляем каждый раз: у него истекают «ожидания подтверждения».
    if (view == View::Remote || view == View::Station) { remote_refresh(); return; }
    const uint32_t g = ha_generation();
    if (g == shown_gen) return;
    shown_gen = g;
    if (view == View::Rooms) refresh_rooms();
    else refresh_room();
}

// Подсветка и бездействие: через минуту без касаний — заставка, дальше power.cpp гасит экран.
void on_power(lv_timer_t *)
{
    if (power_tick()) ESP_LOGI(TAG, "Проснулись от касания");
    pet_set_active(view == View::Pet && !power_screen_is_off());
    saver_set_active(view == View::Saver && !power_screen_is_off());
    // Маскот — такой же «домашний» экран, как заставка: с него по бездействию не уходим.
    if (view != View::Saver && view != View::Pet && !remote_dragging() &&
        lv_display_get_inactive_time(nullptr) >= SAVER_IDLE_MS) {
        ESP_LOGI(TAG, "Минута без касаний");
        to_saver(false);
    }
    if (view == View::Saver && saver_shade_open() && lv_display_get_inactive_time(nullptr) >= 15000)
        saver_shade(false);
}

const char *ha_short(HaState s)
{
    switch (s) {
    case HaState::NoConfig: return "HA: нужен токен";
    case HaState::WaitNet: return "HA: ждёт Wi-Fi";
    case HaState::Connecting: return "HA: подключение…";
    case HaState::AuthFailed: return "HA: токен отклонён";
    case HaState::Online: return "";
    }
    return "";
}

void on_second(lv_timer_t *)
{
    // «движение 5 мин назад» стареет само, без событий HA — раз в 20 с перерисовать список.
    static int stale_tick = 0;
    if (++stale_tick % 20 == 0 && (view == View::Room || view == View::Rooms)) shown_gen = UINT32_MAX;
    timers_tick();
    if (view == View::Rooms) shown_gen = UINT32_MAX; // строка «Таймер · идёт 04:12» тикает каждую секунду
    const NetStatus n = net_status();
    char buf[160];
    if (n.state == NetState::Setup) {
        std::snprintf(buf, sizeof(buf), "Wi-Fi: %s\nпароль %s\n192.168.4.1", n.ap_ssid, n.ap_pass);
    } else {
        char clock[8] = "--:--";
        if (n.time_ok) {
            time_t now = time(nullptr);
            struct tm t;
            localtime_r(&now, &t);
            std::snprintf(clock, sizeof(clock), "%02d:%02d", t.tm_hour, t.tm_min);
        }
        const char *ha = n.state == NetState::Online ? ha_short(ha_state()) : "нет Wi-Fi";
        std::snprintf(buf, sizeof(buf), "%s%s%s", clock, ha[0] ? "\n" : "", ha);
    }
    set_text(top_badge, buf);
    if (view == View::Saver && !power_screen_is_off()) saver_refresh();

    static int perf_tick = 0;
    if (++perf_tick % 5 == 0) {
        const PerfStats s = perf_last();
        if (s.fps > 1)
            ESP_LOGI(TAG, "%lu к/с, кадр %lu/%lu мс", (unsigned long)s.fps, (unsigned long)(s.avg_frame_us / 1000),
                     (unsigned long)(s.max_frame_us / 1000));
    }
}

// Кнопка BOOT: одно нажатие — назад, двойное — на заставку, долгое — погасить экран.
// На погашенном экране любое нажатие только будит.
void on_boot_poll(lv_timer_t *)
{
    static bool was = false;
    static uint32_t down_ms = 0, up_ms = 0;
    static int clicks = 0;
    static bool wake_press = false; // это нажатие разбудило экран — больше ничего не делает
    const bool pressed = gpio_get_level(BOOT_PIN) == 0;
    const uint32_t now = lv_tick_get();
    if (pressed && !was && timers_ringing()) {
        // Звенит — BOOT только выключает звонок.
        timers_stop_ring();
        lv_display_trigger_activity(nullptr);
        wake_press = true;
        clicks = 0;
        was = pressed;
        return;
    }
    if (pressed && !was) {
        down_ms = now;
        wake_press = power_screen_is_off();
        if (wake_press) { power_wake(); clicks = 0; ESP_LOGI(TAG, "BOOT: проснулись"); }
        else lv_display_trigger_activity(nullptr);
    }
    if (!pressed && was && !wake_press) {
        if (now - down_ms >= 1000) {
            ESP_LOGI(TAG, "BOOT: долгое нажатие — гасим экран");
            clicks = 0;
            to_saver(false);
            power_screen_off();
        } else { clicks++; up_ms = now; }
    }
    if (!pressed && clicks && now - up_ms > 350) {
        ESP_LOGI(TAG, "BOOT: %d нажатие", clicks);
        if (clicks >= 2) go_home();
        else go_back();
        clicks = 0;
    }
    was = pressed;
}

} // namespace

void ui_start()
{
    home_start();

    gpio_config_t boot = {};
    boot.pin_bit_mask = 1ULL << BOOT_PIN;
    boot.mode = GPIO_MODE_INPUT;
    boot.pull_up_en = GPIO_PULLUP_ENABLE;
    gpio_config(&boot);

    remote_set_back(on_remote_left);
    find_stations();
    build_rooms();
    saver_scr = make_screen();
    saver_build(saver_scr);
    pet_scr = make_screen();
    pet_build(pet_scr);
    view = View::Saver;
    lv_obj_t *old = lv_screen_active();
    lv_screen_load(saver_scr);
    lv_obj_delete(old);

    power_start();
    timers_start();
    perf_init(lv_display_get_default());
    lv_timer_create(on_refresh, 150, nullptr);
    lv_timer_create(on_second, 1000, nullptr);
    lv_timer_create(on_boot_poll, 20, nullptr);
    lv_timer_create(on_power, 250, nullptr);
    on_second(nullptr);
    ESP_LOGI(TAG, "Заставка; экран комнат: %d строк", N_ROOMS);
}

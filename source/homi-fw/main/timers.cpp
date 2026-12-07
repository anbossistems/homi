#include "timers.h"

#include <cstdio>
#include <cstring>
#include <ctime>

#include "esp_log.h"
#include "esp_timer.h"
#include "net.h"
#include "nvs.h"
#include "power.h"
#include "sound.h"

LV_FONT_DECLARE(homi_font_14);
LV_FONT_DECLARE(homi_font_18);
LV_FONT_DECLARE(homi_font_clock);

namespace {

const char *TAG = "timers";

constexpr uint32_t C_BG = 0x0B0D11;
constexpr uint32_t C_ROW = 0x1A2030;
constexpr uint32_t C_ROW_PRESSED = 0x2C3A55;
constexpr uint32_t C_TEXT = 0xE8ECF4;
constexpr uint32_t C_SUB = 0x8C96AA;
constexpr uint32_t C_ON = 0xF2C14E;

constexpr int MAX_MIN = 99;
constexpr int SNOOZE_MIN = 5;

// ---------- состояние ----------

int timer_min = 5;            // на сколько ставить
bool timer_running = false;
int64_t timer_end_us = 0;

int alarm_h = 7, alarm_m = 0;
bool alarm_on = false;
int alarm_fired_key = -1;     // день·минута последнего срабатывания — чтобы не звонить дважды за минуту
int64_t snooze_end_us = 0;    // «ещё 5 минут»: когда позвонить снова (0 — нет)

enum class RingKind { None, Timer, Alarm };
RingKind ring_kind = RingKind::None;
lv_obj_t *ring_panel = nullptr;
bool ring_sound_was = false;

// Объекты открытого экрана (nullptr — экран закрыт).
lv_obj_t *t_time = nullptr, *t_idle_box, *t_run_box;
lv_obj_t *a_time = nullptr, *a_toggle, *a_toggle_lbl, *a_note;

void set_text(lv_obj_t *l, const char *s)
{
    if (std::strcmp(lv_label_get_text(l), s) != 0) lv_label_set_text(l, s);
}

int64_t now_us() { return esp_timer_get_time(); }

int timer_left_s()
{
    if (!timer_running) return timer_min * 60;
    const int64_t left = timer_end_us - now_us();
    return left <= 0 ? 0 : (int)((left + 999999) / 1000000);
}

void fmt_mmss(char *out, size_t len, int s) { std::snprintf(out, len, "%02d:%02d", s / 60, s % 60); }

void save_alarm()
{
    nvs_handle_t h;
    if (nvs_open("alarm", NVS_READWRITE, &h) != ESP_OK) return;
    nvs_set_u8(h, "h", (uint8_t)alarm_h);
    nvs_set_u8(h, "m", (uint8_t)alarm_m);
    nvs_set_u8(h, "on", alarm_on ? 1 : 0);
    nvs_commit(h);
    nvs_close(h);
}

// Минут до ближайшего срабатывания будильника (по часам), -1 — время неизвестно.
int alarm_minutes_left()
{
    if (!net_status().time_ok) return -1;
    time_t now = time(nullptr);
    struct tm t;
    localtime_r(&now, &t);
    int d = (alarm_h * 60 + alarm_m) - (t.tm_hour * 60 + t.tm_min);
    if (d <= 0) d += 24 * 60;
    return d;
}

// ---------- общие элементы ----------

lv_obj_t *label(lv_obj_t *parent, const lv_font_t *font, uint32_t color, int y, const char *text)
{
    lv_obj_t *l = lv_label_create(parent);
    lv_obj_set_style_text_font(l, font, 0);
    lv_obj_set_style_text_color(l, lv_color_hex(color), 0);
    lv_obj_set_style_text_align(l, LV_TEXT_ALIGN_CENTER, 0);
    lv_label_set_text(l, text);
    lv_obj_align(l, LV_ALIGN_CENTER, 0, y);
    return l;
}

lv_obj_t *button(lv_obj_t *parent, int w, int h, int x, int y, const char *text, lv_event_cb_t cb, intptr_t arg,
                 bool accent = false)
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
    lv_label_set_text(l, text);
    lv_obj_center(l);
    return b;
}

// Контейнер без фона на весь экран — чтобы прятать/показывать группу кнопок разом.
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

void show(lv_obj_t *o, bool on)
{
    if (on == lv_obj_has_flag(o, LV_OBJ_FLAG_HIDDEN)) {
        if (on) lv_obj_remove_flag(o, LV_OBJ_FLAG_HIDDEN);
        else lv_obj_add_flag(o, LV_OBJ_FLAG_HIDDEN);
    }
}

// ---------- экран таймера ----------

void refresh_timer_screen()
{
    if (!t_time) return;
    char buf[16];
    fmt_mmss(buf, sizeof(buf), timer_left_s());
    set_text(t_time, buf);
    show(t_idle_box, !timer_running);
    show(t_run_box, timer_running);
}

// arg: >0 — задать минуты; -1/+1/+5 кодируем как 1000+дельта.
void on_timer_set(lv_event_t *e)
{
    const int a = (int)(intptr_t)lv_event_get_user_data(e);
    if (a >= 1000 - 100) timer_min += a - 1000;
    else timer_min = a;
    if (timer_min < 1) timer_min = 1;
    if (timer_min > MAX_MIN) timer_min = MAX_MIN;
    refresh_timer_screen();
}

void on_timer_start(lv_event_t *)
{
    timer_running = true;
    timer_end_us = now_us() + (int64_t)timer_min * 60 * 1000000;
    ESP_LOGI(TAG, "Таймер: старт на %d мин", timer_min);
    sound_beep();
    refresh_timer_screen();
}

void on_timer_add(lv_event_t *)
{
    timer_end_us += 60LL * 1000000;
    if (timer_left_s() > MAX_MIN * 60) timer_end_us = now_us() + (int64_t)MAX_MIN * 60 * 1000000;
    refresh_timer_screen();
}

void on_timer_stop(lv_event_t *)
{
    timer_running = false;
    ESP_LOGI(TAG, "Таймер: остановлен");
    refresh_timer_screen();
}

void on_screen_deleted(lv_event_t *)
{
    t_time = nullptr;
    a_time = nullptr;
}

// ---------- экран будильника ----------

void refresh_alarm_screen()
{
    if (!a_time) return;
    char buf[96]; // кириллица — по 2 байта на букву
    std::snprintf(buf, sizeof(buf), "%02d:%02d", alarm_h, alarm_m);
    set_text(a_time, buf);
    set_text(a_toggle_lbl, alarm_on ? "Включён" : "Выключен");
    lv_obj_set_style_bg_color(a_toggle, lv_color_hex(alarm_on ? C_ON : C_ROW), 0);
    lv_obj_set_style_text_color(a_toggle, lv_color_hex(alarm_on ? C_BG : C_TEXT), 0);
    const int left = alarm_minutes_left();
    if (!alarm_on) set_text(a_note, "каждый день, когда включён");
    else if (left < 0) set_text(a_note, "каждый день (время ещё не получено)");
    else {
        std::snprintf(buf, sizeof(buf), "прозвенит через %d ч %02d мин", left / 60, left % 60);
        set_text(a_note, buf);
    }
}

// arg: 1 — +1 ч, 2 — −1 ч, 3 — +5 мин, 4 — −5 мин
void on_alarm_adj(lv_event_t *e)
{
    switch ((int)(intptr_t)lv_event_get_user_data(e)) {
    case 1: alarm_h = (alarm_h + 1) % 24; break;
    case 2: alarm_h = (alarm_h + 23) % 24; break;
    case 3: alarm_m += 5; if (alarm_m >= 60) alarm_m -= 60; break;
    case 4: alarm_m -= 5; if (alarm_m < 0) alarm_m += 60; break;
    }
    alarm_m -= alarm_m % 5;
    alarm_fired_key = -1;
    save_alarm();
    refresh_alarm_screen();
}

void on_alarm_toggle(lv_event_t *)
{
    alarm_on = !alarm_on;
    snooze_end_us = 0;
    alarm_fired_key = -1;
    save_alarm();
    ESP_LOGI(TAG, "Будильник %02d:%02d — %s", alarm_h, alarm_m, alarm_on ? "вкл" : "выкл");
    if (alarm_on) sound_beep();
    refresh_alarm_screen();
}

// ---------- звонок ----------

void close_ring()
{
    sound_stop();
    if (ring_panel) { lv_obj_delete(ring_panel); ring_panel = nullptr; }
    ring_kind = RingKind::None;
}

void on_ring_stop(lv_event_t *)
{
    ESP_LOGI(TAG, "Звонок: стоп");
    close_ring();
}

void on_ring_snooze(lv_event_t *)
{
    snooze_end_us = now_us() + (int64_t)SNOOZE_MIN * 60 * 1000000;
    ESP_LOGI(TAG, "Будильник: ещё %d мин", SNOOZE_MIN);
    close_ring();
}

void start_ring(RingKind k)
{
    if (ring_panel) close_ring();
    ring_kind = k;
    power_wake();
    sound_ring(k == RingKind::Timer ? Ring::Timer : Ring::Alarm);
    ring_sound_was = true;

    // Панель поверх всего: закрывает экран под ней и забирает касания.
    ring_panel = lv_obj_create(lv_layer_top());
    lv_obj_remove_style_all(ring_panel);
    lv_obj_set_size(ring_panel, 360, 360);
    lv_obj_center(ring_panel);
    lv_obj_set_style_bg_color(ring_panel, lv_color_hex(C_BG), 0);
    lv_obj_set_style_bg_opa(ring_panel, LV_OPA_COVER, 0);
    lv_obj_add_flag(ring_panel, LV_OBJ_FLAG_CLICKABLE);
    lv_obj_remove_flag(ring_panel, LV_OBJ_FLAG_SCROLLABLE);

    char buf[16];
    if (k == RingKind::Timer) {
        label(ring_panel, &homi_font_18, C_ON, -120, "Таймер");
        fmt_mmss(buf, sizeof(buf), 0);
    } else {
        label(ring_panel, &homi_font_18, C_ON, -120, "Будильник");
        std::snprintf(buf, sizeof(buf), "%02d:%02d", alarm_h, alarm_m);
    }
    label(ring_panel, &homi_font_clock, C_TEXT, -50, buf);
    button(ring_panel, 180, 56, 0, 40, "Стоп", on_ring_stop, 0, true);
    if (k == RingKind::Alarm) button(ring_panel, 180, 46, 0, 106, "Ещё 5 мин", on_ring_snooze, 0);
    else label(ring_panel, &homi_font_14, C_SUB, 100, "или кнопка BOOT");
    ESP_LOGI(TAG, "Звонок: %s", k == RingKind::Timer ? "таймер" : "будильник");
}

} // namespace

void timers_start()
{
    nvs_handle_t h;
    if (nvs_open("alarm", NVS_READONLY, &h) == ESP_OK) {
        uint8_t v;
        if (nvs_get_u8(h, "h", &v) == ESP_OK && v < 24) alarm_h = v;
        if (nvs_get_u8(h, "m", &v) == ESP_OK && v < 60) alarm_m = v;
        if (nvs_get_u8(h, "on", &v) == ESP_OK) alarm_on = v != 0;
        nvs_close(h);
    }
    sound_start();
    ESP_LOGI(TAG, "Будильник %02d:%02d — %s", alarm_h, alarm_m, alarm_on ? "вкл" : "выкл");
}

void timers_tick()
{
    if (timer_running && timer_left_s() == 0) {
        timer_running = false;
        start_ring(RingKind::Timer);
    }
    if (snooze_end_us && now_us() >= snooze_end_us) {
        snooze_end_us = 0;
        start_ring(RingKind::Alarm);
    }
    if (alarm_on && net_status().time_ok) {
        time_t now = time(nullptr);
        struct tm t;
        localtime_r(&now, &t);
        const int key = t.tm_yday * 1440 + t.tm_hour * 60 + t.tm_min;
        if (t.tm_hour == alarm_h && t.tm_min == alarm_m && key != alarm_fired_key) {
            alarm_fired_key = key;
            snooze_end_us = 0;
            start_ring(RingKind::Alarm);
        }
    }
    if (ring_panel) {
        // Пока звенит — экран не гаснет. Звонок замолк сам (2 мин) — панель остаётся, экран живёт по обычным правилам.
        if (sound_ringing()) power_wake();
        else if (ring_sound_was) { ring_sound_was = false; ESP_LOGI(TAG, "Звонок не остановили — замолк сам"); }
    }
    refresh_timer_screen();
    refresh_alarm_screen();
}

void timers_build_timer(lv_obj_t *scr)
{
    label(scr, &homi_font_18, C_SUB, -128, "Таймер");
    t_time = label(scr, &homi_font_clock, C_TEXT, -62, "");
    lv_obj_add_event_cb(scr, on_screen_deleted, LV_EVENT_DELETE, nullptr);

    t_idle_box = box(scr);
    button(t_idle_box, 80, 42, -88, 12, "–1", on_timer_set, 1000 - 1);
    button(t_idle_box, 80, 42, 0, 12, "+1", on_timer_set, 1000 + 1);
    button(t_idle_box, 80, 42, 88, 12, "+5", on_timer_set, 1000 + 5);
    button(t_idle_box, 80, 42, -88, 62, "5 мин", on_timer_set, 5);
    button(t_idle_box, 80, 42, 0, 62, "10 мин", on_timer_set, 10);
    button(t_idle_box, 80, 42, 88, 62, "30 мин", on_timer_set, 30);
    button(t_idle_box, 150, 46, 0, 120, "Старт", on_timer_start, 0, true);

    t_run_box = box(scr);
    button(t_run_box, 150, 46, 0, 24, "+1 мин", on_timer_add, 0);
    button(t_run_box, 150, 46, 0, 90, "Стоп", on_timer_stop, 0, true);
    refresh_timer_screen();
}

void timers_build_alarm(lv_obj_t *scr)
{
    label(scr, &homi_font_18, C_SUB, -128, "Будильник");
    a_time = label(scr, &homi_font_clock, C_TEXT, -62, "");
    lv_obj_add_event_cb(scr, on_screen_deleted, LV_EVENT_DELETE, nullptr);
    button(scr, 74, 42, -117, 12, "–1 ч", on_alarm_adj, 2);
    button(scr, 74, 42, -39, 12, "+1 ч", on_alarm_adj, 1);
    button(scr, 74, 42, 39, 12, "–5 м", on_alarm_adj, 4);
    button(scr, 74, 42, 117, 12, "+5 м", on_alarm_adj, 3);
    a_toggle = button(scr, 170, 46, 0, 70, "", on_alarm_toggle, 0);
    a_toggle_lbl = lv_obj_get_child(a_toggle, 0);
    a_note = label(scr, &homi_font_14, C_SUB, 118, "");
    refresh_alarm_screen();
}

void timers_timer_summary(char *out, size_t len, bool *on)
{
    *on = timer_running;
    if (timer_running) {
        char t[16];
        fmt_mmss(t, sizeof(t), timer_left_s());
        std::snprintf(out, len, "идёт · %s", t);
    } else {
        std::snprintf(out, len, "не запущен");
    }
}

void timers_alarm_summary(char *out, size_t len, bool *on)
{
    *on = alarm_on;
    std::snprintf(out, len, "%02d:%02d · %s", alarm_h, alarm_m, alarm_on ? "вкл" : "выкл");
}

void timers_saver_line(char *out, size_t len)
{
    out[0] = 0;
    if (timer_running) {
        char t[16];
        fmt_mmss(t, sizeof(t), timer_left_s());
        std::snprintf(out, len, "таймер %s", t);
    } else if (snooze_end_us) {
        std::snprintf(out, len, "будильник отложен");
    }
}

bool timers_ringing() { return ring_panel != nullptr; }

void timers_stop_ring()
{
    if (!ring_panel) return;
    ESP_LOGI(TAG, "Звонок: стоп кнопкой BOOT");
    close_ring();
}

#include "saver.h"

#include <cstdio>
#include <cstring>
#include <ctime>

#include "esp_log.h"
#include "ha.h"
#include "home.h"
#include "net.h"
#include "power.h"
#include "rate.h"
#include "sky.h"
#include "timers.h"

LV_FONT_DECLARE(homi_font_14);
LV_FONT_DECLARE(homi_font_18);
LV_FONT_DECLARE(homi_font_clock);

namespace {

const char *TAG = "saver";

constexpr uint32_t C_BG = 0x0B0D11;
constexpr uint32_t C_ROW = 0x1A2030;
constexpr uint32_t C_TEXT = 0xE8ECF4;
constexpr uint32_t C_SUB = 0x8C96AA;
constexpr uint32_t C_DIM = 0x3A4256;
constexpr uint32_t C_ON = 0xF2C14E;
constexpr uint32_t C_LOW = 0xE5645A; // батарея ≤ 15 %

lv_obj_t *clock_lbl, *date_lbl, *weather_lbl, *temps_lbl, *status_lbl, *rate_lbl, *bat_icon, *bat_lbl;
lv_obj_t *shade = nullptr, *bri_slider, *bri_lbl, *night_note;
lv_obj_t *mode_btn[3]; // Авто / День / Ночь — в порядке NightMode
int shown_bat_color = -1;

void set_text(lv_obj_t *l, const char *s)
{
    if (std::strcmp(lv_label_get_text(l), s) != 0) lv_label_set_text(l, s);
}

lv_obj_t *label(lv_obj_t *parent, const lv_font_t *font, uint32_t color, int y)
{
    lv_obj_t *l = lv_label_create(parent);
    lv_obj_set_style_text_font(l, font, 0);
    lv_obj_set_style_text_color(l, lv_color_hex(color), 0);
    lv_obj_set_style_text_align(l, LV_TEXT_ALIGN_CENTER, 0);
    lv_label_set_text(l, "");
    lv_obj_align(l, LV_ALIGN_CENTER, 0, y);
    return l;
}

const char *ha_line()
{
    const NetStatus n = net_status();
    if (n.state == NetState::Setup) return "настройка Wi-Fi: см. комнаты";
    if (n.state != NetState::Online) return "нет Wi-Fi";
    switch (ha_state()) {
    case HaState::NoConfig: return "HA: нужен токен";
    case HaState::WaitNet:
    case HaState::Connecting: return "HA: подключение…";
    case HaState::AuthFailed: return "HA: токен отклонён";
    case HaState::Online: return "";
    }
    return "";
}

// «доллар 459,10 тг · +0,52» — курс Нацбанка РК; изменение — только если есть.
void rate_line(char *out, size_t n)
{
    const Rate r = rate_get();
    if (!r.ok) { out[0] = 0; return; }
    if (r.change >= 0.005f || r.change <= -0.005f) std::snprintf(out, n, "доллар %.2f тг · %+.2f", r.usd, r.change);
    else std::snprintf(out, n, "доллар %.2f тг", r.usd);
    for (char *c = out; *c; c++) if (*c == '.') *c = ','; // по-русски — запятая
}

// ---------- шторка ----------

void shade_show_values()
{
    char buf[48];
    std::snprintf(buf, sizeof(buf), "%d %%", (int)lv_slider_get_value(bri_slider));
    set_text(bri_lbl, buf);
    const NightMode m = power_night_mode();
    for (int i = 0; i < 3; i++) {
        const bool sel = (int)m == i;
        if (sel != lv_obj_has_state(mode_btn[i], LV_STATE_CHECKED)) {
            if (sel) lv_obj_add_state(mode_btn[i], LV_STATE_CHECKED);
            else lv_obj_remove_state(mode_btn[i], LV_STATE_CHECKED);
        }
    }
    const char *note = m == NightMode::Day   ? "всегда как днём: яркость ваша, гаснет через 5 мин"
                       : m == NightMode::Now ? "ночь до 07:00 (8 %, гаснет через 30 с), потом — авто"
                       : power_clock_night() ? "сейчас ночь — 8 %, гаснет через 30 с; в 07:00 — день"
                                             : "ночью (23–07) — 8 %, гаснет через 30 с";
    set_text(night_note, note);
}

void on_bri_changed(lv_event_t *)
{
    power_set_brightness(lv_slider_get_value(bri_slider), false);
    shade_show_values();
}

void on_bri_released(lv_event_t *)
{
    power_set_brightness(lv_slider_get_value(bri_slider), true);
    ESP_LOGI(TAG, "Яркость: %d %%", power_brightness());
}

void on_mode(lv_event_t *e)
{
    power_set_night_mode((NightMode)(intptr_t)lv_event_get_user_data(e));
    shade_show_values();
}

void build_shade(lv_obj_t *scr)
{
    shade = lv_obj_create(scr);
    lv_obj_remove_style_all(shade);
    lv_obj_set_size(shade, 360, 360);
    lv_obj_center(shade);
    lv_obj_set_style_bg_color(shade, lv_color_hex(C_BG), 0);
    lv_obj_set_style_bg_opa(shade, LV_OPA_COVER, 0);
    lv_obj_remove_flag(shade, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_add_flag(shade, LV_OBJ_FLAG_HIDDEN);

    lv_label_set_text(label(shade, &homi_font_18, C_TEXT, -96), "Яркость");
    bri_slider = lv_slider_create(shade);
    lv_obj_set_size(bri_slider, 230, 14);
    lv_obj_align(bri_slider, LV_ALIGN_CENTER, 0, -56);
    lv_slider_set_range(bri_slider, 5, 100);
    lv_obj_set_style_bg_color(bri_slider, lv_color_hex(C_ROW), LV_PART_MAIN);
    lv_obj_set_style_bg_opa(bri_slider, LV_OPA_COVER, LV_PART_MAIN);
    lv_obj_set_style_bg_color(bri_slider, lv_color_hex(C_ON), LV_PART_INDICATOR);
    lv_obj_set_style_bg_color(bri_slider, lv_color_hex(C_TEXT), LV_PART_KNOB);
    lv_obj_set_style_pad_all(bri_slider, 8, LV_PART_KNOB);
    lv_obj_set_style_shadow_width(bri_slider, 0, LV_PART_KNOB);
    // Зона касания выше полоски — палец не промахнётся; горизонтальное движение — не жест.
    lv_obj_set_ext_click_area(bri_slider, 20);
    lv_obj_remove_flag(bri_slider, LV_OBJ_FLAG_GESTURE_BUBBLE);
    lv_obj_add_event_cb(bri_slider, on_bri_changed, LV_EVENT_VALUE_CHANGED, nullptr);
    lv_obj_add_event_cb(bri_slider, on_bri_released, LV_EVENT_RELEASED, nullptr);
    bri_lbl = label(shade, &homi_font_18, C_ON, -22);

    lv_label_set_text(label(shade, &homi_font_18, C_TEXT, 22), "Режим экрана");
    static const char *const NAMES[3] = {"Авто", "День", "Ночь"};
    for (int i = 0; i < 3; i++) {
        lv_obj_t *b = lv_button_create(shade);
        mode_btn[i] = b;
        lv_obj_remove_style_all(b);
        lv_obj_set_size(b, 84, 40);
        lv_obj_align(b, LV_ALIGN_CENTER, (i - 1) * 90, 60);
        lv_obj_set_style_radius(b, 12, 0);
        lv_obj_set_style_bg_opa(b, LV_OPA_COVER, 0);
        lv_obj_set_style_bg_color(b, lv_color_hex(C_ROW), 0);
        lv_obj_set_style_bg_color(b, lv_color_hex(C_ON), LV_STATE_CHECKED);
        lv_obj_set_style_text_color(b, lv_color_hex(C_TEXT), 0);
        lv_obj_set_style_text_color(b, lv_color_hex(C_BG), LV_STATE_CHECKED); // подпись наследует цвет
        lv_obj_remove_flag(b, LV_OBJ_FLAG_GESTURE_BUBBLE);
        lv_obj_add_event_cb(b, on_mode, LV_EVENT_CLICKED, (void *)(intptr_t)i);
        lv_obj_t *l = lv_label_create(b);
        lv_obj_set_style_text_font(l, &homi_font_18, 0);
        lv_label_set_text(l, NAMES[i]);
        lv_obj_center(l);
    }
    night_note = label(shade, &homi_font_14, C_SUB, 104);
    lv_obj_set_width(night_note, 250);
    lv_label_set_long_mode(night_note, LV_LABEL_LONG_MODE_WRAP);

    lv_obj_t *hint = lv_label_create(shade);
    lv_obj_set_style_text_font(hint, &lv_font_montserrat_14, 0);
    lv_obj_set_style_text_color(hint, lv_color_hex(C_DIM), 0);
    lv_label_set_text(hint, LV_SYMBOL_UP);
    lv_obj_align(hint, LV_ALIGN_CENTER, 0, 145);
}

Sky *sky = nullptr;
lv_timer_t *sky_timer = nullptr;
bool sky_active = false;

void sky_tick(lv_timer_t *)
{
    // Под открытой шторкой небо не видно — не тратим кадры.
    if (!sky_active || saver_shade_open()) return;
    sky_frame(sky, lv_tick_get() / 1000.f);
}

} // namespace

void saver_set_active(bool on) { sky_active = on; }

void saver_build(lv_obj_t *scr)
{
    // Небо — первым, позади всего. Солнце/луна справа вверху, между батареей и краем — не за цифрами.
    sky = sky_build(scr, {270, 270, 58});
    sky_timer = lv_timer_create(sky_tick, 33, nullptr);

    // Батарея вверху: значок (Montserrat) + процент (наш шрифт).
    bat_icon = lv_label_create(scr);
    lv_obj_set_style_text_font(bat_icon, &lv_font_montserrat_14, 0);
    lv_obj_set_style_text_color(bat_icon, lv_color_hex(C_SUB), 0);
    lv_label_set_text(bat_icon, "");
    lv_obj_align(bat_icon, LV_ALIGN_CENTER, -22, -134);
    bat_lbl = label(scr, &homi_font_14, C_SUB, -134);
    lv_obj_align(bat_lbl, LV_ALIGN_CENTER, 16, -134);

    clock_lbl = label(scr, &homi_font_clock, C_TEXT, -62);
    date_lbl = label(scr, &homi_font_18, C_SUB, -4);
    weather_lbl = label(scr, &homi_font_18, C_TEXT, 34);
    temps_lbl = label(scr, &homi_font_14, C_SUB, 64);
    status_lbl = label(scr, &homi_font_14, C_ON, 92);
    rate_lbl = label(scr, &homi_font_14, C_SUB, 114);

    lv_obj_t *hint = lv_label_create(scr);
    lv_obj_set_style_text_font(hint, &lv_font_montserrat_14, 0);
    lv_obj_set_style_text_color(hint, lv_color_hex(C_DIM), 0);
    lv_label_set_text(hint, LV_SYMBOL_UP);
    lv_obj_align(hint, LV_ALIGN_CENTER, 0, 134);

    build_shade(scr);
    saver_refresh();
}

void saver_refresh()
{
    static const char *const WEEKDAYS[] = {"воскресенье", "понедельник", "вторник", "среда", "четверг", "пятница", "суббота"};
    static const char *const MONTHS[] = {"января", "февраля", "марта", "апреля", "мая", "июня",
                                         "июля", "августа", "сентября", "октября", "ноября", "декабря"};
    char buf[96];
    if (net_status().time_ok) {
        time_t now = time(nullptr);
        struct tm t;
        localtime_r(&now, &t);
        std::snprintf(buf, sizeof(buf), "%02d:%02d", t.tm_hour, t.tm_min);
        set_text(clock_lbl, buf);
        std::snprintf(buf, sizeof(buf), "%s, %d %s", WEEKDAYS[t.tm_wday], t.tm_mday, MONTHS[t.tm_mon]);
        set_text(date_lbl, buf);
    } else {
        set_text(clock_lbl, "--:--");
        set_text(date_lbl, "время ещё не получено");
    }
    home_weather(buf, sizeof(buf));
    set_text(weather_lbl, buf);
    home_temps(buf, sizeof(buf));
    set_text(temps_lbl, buf);
    // Строка состояния: проблема со связью важнее всего, потом идущий таймер, потом — где сейчас движение.
    if (const char *h = ha_line(); h[0]) set_text(status_lbl, h);
    else {
        timers_saver_line(buf, sizeof(buf));
        if (!buf[0]) home_motion(buf, sizeof(buf));
        set_text(status_lbl, buf);
    }
    rate_line(buf, sizeof(buf));
    set_text(rate_lbl, buf);

    const Battery b = power_battery();
    if (!b.ok) {
        set_text(bat_icon, "");
        set_text(bat_lbl, "");
    } else {
        const char *icon = b.charging ? LV_SYMBOL_CHARGE
                           : b.percent >= 80 ? LV_SYMBOL_BATTERY_FULL
                           : b.percent >= 55 ? LV_SYMBOL_BATTERY_3
                           : b.percent >= 30 ? LV_SYMBOL_BATTERY_2
                           : b.percent >= 10 ? LV_SYMBOL_BATTERY_1
                                             : LV_SYMBOL_BATTERY_EMPTY;
        set_text(bat_icon, icon);
        std::snprintf(buf, sizeof(buf), "%d %%", b.percent);
        set_text(bat_lbl, buf);
        const int color = b.charging ? 1 : b.percent <= 15 ? 2 : 0;
        if (color != shown_bat_color) {
            shown_bat_color = color;
            const uint32_t c = color == 1 ? C_ON : color == 2 ? C_LOW : C_SUB;
            lv_obj_set_style_text_color(bat_icon, lv_color_hex(c), 0);
            lv_obj_set_style_text_color(bat_lbl, lv_color_hex(c), 0);
        }
    }
    if (saver_shade_open()) shade_show_values();
    if (sky) sky_update(sky);
}

void saver_shade(bool open)
{
    if (!shade || open == saver_shade_open()) return;
    if (open) {
        lv_slider_set_value(bri_slider, power_brightness(), LV_ANIM_OFF);
        shade_show_values();
        lv_obj_remove_flag(shade, LV_OBJ_FLAG_HIDDEN);
    } else {
        lv_obj_add_flag(shade, LV_OBJ_FLAG_HIDDEN);
    }
    ESP_LOGI(TAG, "Шторка: %s", open ? "открыта" : "закрыта");
}

bool saver_shade_open() { return shade && !lv_obj_has_flag(shade, LV_OBJ_FLAG_HIDDEN); }

#include "power.h"

#include <ctime>

#include "bsp/esp-bsp.h"
#include "esp_log.h"
#include "lvgl.h"
#include "net.h"
#include "nvs.h"

namespace {

const char *TAG = "power";

// Сроки бездействия, мс. Заставку включает ui.cpp (через минуту), здесь — только подсветка.
constexpr uint32_t DIM_MS = 2 * 60 * 1000;       // днём: через 2 мин — тусклее
constexpr uint32_t OFF_MS = 5 * 60 * 1000;       // днём: через 5 мин — погасить
constexpr uint32_t NIGHT_OFF_MS = 30 * 1000;     // ночью: через 30 с — погасить
constexpr int DIM_PERCENT = 10;                  // «тусклее» и ночная яркость
constexpr int NIGHT_PERCENT = 8;
constexpr uint32_t BATTERY_PERIOD_MS = 10000;

enum class Light { On, Dim, Off };
Light light = Light::On;

int day_brightness = 80;
NightMode night_mode = NightMode::Auto;
time_t night_until = 0; // «Ночь»: до какого момента (ближайшие 07:00); 0 — время ещё не известно

bool clock_night()
{
    if (!net_status().time_ok) return false;
    time_t now = time(nullptr);
    struct tm t;
    localtime_r(&now, &t);
    return t.tm_hour >= 23 || t.tm_hour < 7;
}

// Ближайшие 07:00 по местному времени.
time_t next_morning()
{
    time_t now = time(nullptr);
    struct tm t;
    localtime_r(&now, &t);
    if (t.tm_hour >= 7) t.tm_mday += 1; // mktime сам перенесёт месяц/год
    t.tm_hour = 7;
    t.tm_min = t.tm_sec = 0;
    t.tm_isdst = -1;
    return mktime(&t);
}

const char *mode_name(NightMode m)
{
    return m == NightMode::Auto ? "авто" : m == NightMode::Day ? "всегда день" : "ночь до 07:00";
}
int applied = -1;

Battery battery = {};
uint32_t battery_t = 0;
uint32_t battery_log_t = 0;

void apply(int percent)
{
    if (percent == applied) return;
    applied = percent;
    bsp_display_brightness_set(percent);
}

int target_on() { return power_is_night() ? NIGHT_PERCENT : day_brightness; }

// % по напряжению покоя Li-ion 3,7 В (кусочно-линейно). Под нагрузкой занижает на 1–3 %.
int percent_from_mv(int mv)
{
    static const int curve[][2] = {{3300, 0}, {3500, 5}, {3600, 12}, {3700, 30}, {3750, 42}, {3800, 52},
                                   {3900, 66}, {4000, 78}, {4100, 90}, {4200, 100}};
    if (mv <= curve[0][0]) return 0;
    for (size_t i = 1; i < sizeof(curve) / sizeof(curve[0]); i++)
        if (mv <= curve[i][0])
            return curve[i - 1][1] + (mv - curve[i - 1][0]) * (curve[i][1] - curve[i - 1][1]) / (curve[i][0] - curve[i - 1][0]);
    return 100;
}

void read_battery()
{
    bsp_battery_data_t d;
    if (bsp_battery_get_data(&d) != ESP_OK || !d.present) {
        battery.ok = false;
        return;
    }
    battery.ok = true;
    battery.voltage_mv = d.voltage_mv;
    battery.current_ma = d.current_ma;
    battery.charging = d.current_ma > 15;
    battery.percent = percent_from_mv(d.voltage_mv);
    // Раз в минуту — в лог, чтобы сверить свою кривую с процентом датчика.
    if (lv_tick_get() - battery_log_t > 60000 || !battery_log_t) {
        battery_log_t = lv_tick_get() | 1;
        ESP_LOGI(TAG, "Батарея: %d мВ, %d мА → %d %% (датчик: %u %%)", d.voltage_mv, d.current_ma, battery.percent,
                 (unsigned)d.percent);
    }
}

// ---------- пробуждение двойным тапом ----------
// Пока экран тусклый или погашен, касания до интерфейса не доходят (LVGL видит «не нажато» —
// значит, и бездействие не сбрасывается). Будят только два коротких касания подряд рядом друг с другом.
constexpr uint32_t TAP_MAX_MS = 350; // касание дольше — не тап (ладонь, рукав)
constexpr uint32_t TAP_GAP_MS = 450; // от отпускания первого до нажатия второго
constexpr int TAP_NEAR_PX = 70;      // второй тап — рядом с первым

lv_indev_read_cb_t touch_read_orig = nullptr;
bool was_pressed = false;
uint32_t press_t = 0, last_tap_t = 0;
lv_point_t press_p = {}, last_tap_p = {};
bool have_tap = false;

void guarded_read(lv_indev_t *in, lv_indev_data_t *data)
{
    touch_read_orig(in, data);
    if (light == Light::On) { was_pressed = false; have_tap = false; return; }

    const bool pressed = data->state == LV_INDEV_STATE_PRESSED;
    const uint32_t now = lv_tick_get();
    if (pressed && !was_pressed) {
        // Второй тап должен начаться вскоре после первого — иначе этот становится «первым».
        if (have_tap && now - last_tap_t > TAP_GAP_MS) have_tap = false;
        press_t = now;
        press_p = {(int32_t)data->point.x, (int32_t)data->point.y};
    } else if (!pressed && was_pressed) {
        const bool tap = now - press_t <= TAP_MAX_MS;
        const int dx = press_p.x - last_tap_p.x, dy = press_p.y - last_tap_p.y;
        if (tap && have_tap && dx * dx + dy * dy <= TAP_NEAR_PX * TAP_NEAR_PX) {
            have_tap = false;
            ESP_LOGI(TAG, "Двойной тап — просыпаемся");
            power_wake(); // палец уже поднят — интерфейс не получит ни нажатия, ни свайпа
        } else if (tap) {
            have_tap = true;
            last_tap_t = now;
            last_tap_p = press_p;
        } else {
            have_tap = false;
        }
    }
    was_pressed = pressed;
    data->state = LV_INDEV_STATE_RELEASED; // интерфейс касания не видит
}

void install_touch_guard()
{
    for (lv_indev_t *in = lv_indev_get_next(nullptr); in; in = lv_indev_get_next(in)) {
        if (lv_indev_get_type(in) != LV_INDEV_TYPE_POINTER) continue;
        touch_read_orig = lv_indev_get_read_cb(in);
        if (touch_read_orig) lv_indev_set_read_cb(in, guarded_read);
        ESP_LOGI(TAG, "Касания: в тусклом/погашенном экране будит двойной тап");
        return;
    }
    ESP_LOGW(TAG, "Тачскрин не найден — защиты от случайных касаний нет");
}

void save()
{
    nvs_handle_t h;
    if (nvs_open("disp", NVS_READWRITE, &h) != ESP_OK) return;
    nvs_set_u8(h, "bri", (uint8_t)day_brightness);
    // 0 — всегда день, 1 — авто (так хранилось и раньше: выкл/вкл), 2 — ночь до night_until.
    nvs_set_u8(h, "night", night_mode == NightMode::Day ? 0 : night_mode == NightMode::Auto ? 1 : 2);
    nvs_set_u32(h, "ntill", (uint32_t)night_until);
    nvs_commit(h);
    nvs_close(h);
}

} // namespace

void power_start()
{
    nvs_handle_t h;
    if (nvs_open("disp", NVS_READONLY, &h) == ESP_OK) {
        uint8_t v;
        if (nvs_get_u8(h, "bri", &v) == ESP_OK && v >= 5 && v <= 100) day_brightness = v;
        if (nvs_get_u8(h, "night", &v) == ESP_OK)
            night_mode = v == 0 ? NightMode::Day : v == 2 ? NightMode::Now : NightMode::Auto;
        uint32_t until;
        if (nvs_get_u32(h, "ntill", &until) == ESP_OK) night_until = (time_t)until;
        nvs_close(h);
    }
    applied = -1;
    apply(target_on());
    install_touch_guard();
    ESP_LOGI(TAG, "Яркость днём %d %%, режим экрана: %s", day_brightness, mode_name(night_mode));
}

bool power_is_night()
{
    switch (night_mode) {
    case NightMode::Day: return false;
    case NightMode::Now: return true;
    default: return clock_night();
    }
}

bool power_clock_night() { return clock_night(); }

// «Ночь» кончается в 07:00 — дальше снова «Авто». Пока время не известно, срок ставим, когда узнаем.
void check_night_until()
{
    if (night_mode != NightMode::Now || !net_status().time_ok) return;
    if (!night_until) { night_until = next_morning(); save(); return; }
    if (time(nullptr) < night_until) return;
    night_mode = NightMode::Auto;
    night_until = 0;
    save();
    ESP_LOGI(TAG, "07:00 — режим экрана снова «авто»");
}

bool power_tick()
{
    const uint32_t now = lv_tick_get();
    if (now - battery_t >= BATTERY_PERIOD_MS || !battery_t) {
        battery_t = now | 1;
        read_battery();
    }

    check_night_until();
    const uint32_t idle = lv_display_get_inactive_time(nullptr);
    if (light == Light::Off) {
        // Касания сюда не доходят (их съедает guarded_read); будят двойной тап и BOOT через power_wake.
        return false;
    }
    const bool night = power_is_night();
    if (idle >= (night ? NIGHT_OFF_MS : OFF_MS)) {
        power_screen_off();
    } else if (!night && idle >= DIM_MS) {
        if (light != Light::Dim) ESP_LOGI(TAG, "Бездействие — тусклее");
        light = Light::Dim;
        apply(DIM_PERCENT < day_brightness ? DIM_PERCENT : day_brightness);
    } else {
        light = Light::On;
        apply(target_on()); // заодно переход день ↔ ночь
    }
    return false;
}

void power_screen_off()
{
    if (light == Light::Off) return;
    light = Light::Off;
    apply(0);
    ESP_LOGI(TAG, "Экран погашен");
}

void power_wake()
{
    lv_display_trigger_activity(nullptr);
    if (light == Light::On) return;
    light = Light::On;
    apply(target_on());
    ESP_LOGI(TAG, "Экран включён");
}

bool power_screen_is_off() { return light == Light::Off; }

int power_brightness() { return day_brightness; }

void power_set_brightness(int percent, bool persist)
{
    if (percent < 5) percent = 5;
    if (percent > 100) percent = 100;
    day_brightness = percent;
    if (light == Light::On) apply(target_on());
    if (persist) save();
}

NightMode power_night_mode() { return night_mode; }

void power_set_night_mode(NightMode m)
{
    night_mode = m;
    night_until = m == NightMode::Now && net_status().time_ok ? next_morning() : 0;
    save();
    if (light == Light::On) apply(target_on());
    ESP_LOGI(TAG, "Режим экрана: %s", mode_name(m));
}

Battery power_battery() { return battery; }

#include "remote.h"

#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>

#include "esp_log.h"

LV_FONT_DECLARE(homi_font_14);
LV_FONT_DECLARE(homi_font_18);
LV_FONT_DECLARE(homi_font_32);

namespace {

const char *TAG = "remote";

constexpr uint32_t C_ROW = 0x1A2030;
constexpr uint32_t C_ROW_PRESSED = 0x2C3A55;
constexpr uint32_t C_TEXT = 0xE8ECF4;
constexpr uint32_t C_SUB = 0x8C96AA;
constexpr uint32_t C_ON = 0xF2C14E;
constexpr uint32_t C_OFF = 0x3A4256;
constexpr uint32_t C_BADGE = 0x05070A;
constexpr uint32_t C_DARK_TEXT = 0x15171C;
constexpr uint32_t PENDING_MS = 5000; // сколько ждать подтверждения от HA, показывая выбранное значение

const Room *room = nullptr;
const Device *dev = nullptr;
void (*back_cb)() = nullptr;

// Общие элементы: кольцо (у кондиционера и люстры), большая цифра, строка состояния, третья строка, питание.
lv_obj_t *arc, *value_lbl, *state_lbl, *info_lbl, *power_btn, *power_lbl;
bool dragging = false;
uint32_t shown_accent = 0xFFFFFFFF;
int shown_on = -1;

// Выбранное на панели, пока HA не подтвердил (иначе значение «прыгало» бы назад).
int want_value = -1; // температура или яркость, %
uint32_t want_value_t = 0;
char want_mode[24] = ""; // климат: режим; "*on" — включаем, режим ещё неизвестен; свет/ТВ: "on"/"off"
uint32_t want_mode_t = 0;
char want_fan[24] = "";
uint32_t want_fan_t = 0;
char want_source[40] = "";
uint32_t want_source_t = 0;
int want_ct = -1; // свет: тон, К
uint32_t want_ct_t = 0;

int want_hue = -1; // свет: цвет, градусы
uint32_t want_hue_t = 0;

// Свет: что задаёт кольцо — яркость, тон или цвет (кнопка листает по кругу, подпись — текущий режим).
enum class Ring { Bright, Tone, Hue };
Ring ring_mode = Ring::Bright;
lv_obj_t *tone_btn = nullptr, *tone_lbl = nullptr;
#define tone_mode (ring_mode == Ring::Tone)
#define hue_mode (ring_mode == Ring::Hue)
constexpr int HUE_STEP = 5; // шаг цвета на кольце, градусы
constexpr int CT_STEP = 100;          // шаг тона на кольце, К
constexpr uint32_t C_WARM = 0xFFB050; // цвет дуги на тёплом конце
constexpr uint32_t C_COLD = 0xCFE4FF; // и на холодном

void set_text(lv_obj_t *l, const char *s)
{
    if (l && std::strcmp(lv_label_get_text(l), s) != 0) lv_label_set_text(l, s);
}

bool get(HaEntity *e) { return dev && home_get(dev->entity, e); }

bool unavailable(const HaEntity &e) { return !std::strcmp(e.state, "unavailable") || !std::strcmp(e.state, "unknown"); }

bool expired(uint32_t t) { return lv_tick_get() - t > PENDING_MS; }

uint32_t mode_color(const char *m)
{
    if (!std::strcmp(m, "cool")) return 0x7FC8FF;
    if (!std::strcmp(m, "heat")) return 0xF2995E;
    if (!std::strcmp(m, "dry")) return 0x9AD1A0;
    if (!std::strcmp(m, "fan_only")) return 0xB0B8C8;
    if (!std::strcmp(m, "auto") || !std::strcmp(m, "heat_cool")) return 0xC9A7F2;
    return C_ON;
}

// Элемент списка "a,b,c" со сдвигом step от cur (по кругу); skip_off — пропускать "off".
// cur не найден: step > 0 — первый, step < 0 — последний.
bool step_in_list(const char *list, const char *cur, int step, bool skip_off, char *out, size_t len)
{
    char items[12][40];
    int n = 0;
    for (const char *p = list; *p && n < 12;) {
        const char *c = std::strchr(p, ',');
        const size_t l = c ? (size_t)(c - p) : std::strlen(p);
        if (l < sizeof(items[0]) && !(skip_off && l == 3 && !std::strncmp(p, "off", 3))) {
            std::memcpy(items[n], p, l);
            items[n][l] = 0;
            n++;
        }
        p += l + (c ? 1 : 0);
    }
    if (!n) return false;
    int at = -1;
    for (int i = 0; i < n; i++)
        if (!std::strcmp(items[i], cur)) at = i;
    const int next = at < 0 ? (step > 0 ? 0 : n - 1) : ((at + step) % n + n) % n;
    size_t l = std::strlen(items[next]);
    if (l >= len) l = len - 1;
    std::memcpy(out, items[next], l);
    out[l] = 0;
    return true;
}

const char *domain()
{
    switch (dev->kind) {
    case Kind::Climate: return "climate";
    case Kind::Light: return "light";
    default: return "media_player";
    }
}

void call(const char *service, const char *data = nullptr)
{
    if (dev) ha_call(domain(), service, dev->entity, data);
}

// ---------- состояние с учётом ещё не подтверждённого ----------

// Климат: режим ("off", "cool", …, "*on").
const char *climate_mode(const HaEntity &e)
{
    if (want_mode[0]) {
        const bool done = !std::strcmp(want_mode, "*on") ? std::strcmp(e.state, "off") != 0 : !std::strcmp(e.state, want_mode);
        if (done || expired(want_mode_t)) want_mode[0] = 0;
    }
    return want_mode[0] ? want_mode : e.state;
}

// Свет и ТВ: включено ли.
bool device_on(const HaEntity &e)
{
    const bool on = std::strcmp(e.state, "off") != 0 && std::strcmp(e.state, "standby") != 0;
    if (want_mode[0] && ((!std::strcmp(want_mode, "on")) == on || expired(want_mode_t))) want_mode[0] = 0;
    return want_mode[0] ? !std::strcmp(want_mode, "on") : on;
}

const char *climate_fan(const HaEntity &e)
{
    if (want_fan[0] && (!std::strcmp(e.fan_mode, want_fan) || expired(want_fan_t))) want_fan[0] = 0;
    return want_fan[0] ? want_fan : e.fan_mode;
}

const char *tv_source(const HaEntity &e)
{
    if (want_source[0] && (!std::strcmp(e.source, want_source) || expired(want_source_t))) {
        // ИК-телевизор не сообщает источник: оставляем выбранный на панели как «последний известный».
        if (!e.source[0]) return want_source;
        want_source[0] = 0;
    }
    return want_source[0] ? want_source : e.source;
}

int brightness_pct(const HaEntity &e) { return e.brightness >= 0 ? (e.brightness * 100 + 127) / 255 : -1; }

// Значение кольца из HA: температура или яркость.
int ha_value(const HaEntity &e)
{
    if (dev->kind == Kind::Climate) return std::isnan(e.temp) ? -1 : (int)e.temp;
    if (dev->kind == Kind::Station) return std::isnan(e.volume) ? -1 : (int)std::lround(e.volume * 100);
    return brightness_pct(e);
}

int effective_value(const HaEntity &e)
{
    const int v = ha_value(e);
    if (want_value >= 0 && (v == want_value || expired(want_value_t))) want_value = -1;
    return want_value >= 0 ? want_value : v;
}

// Тон: HA может вернуть не ровно то, что просили (лампа округляет) — считаем подтверждённым в пределах шага.
int effective_ct(const HaEntity &e)
{
    if (want_ct >= 0 && ((e.ct_k >= 0 && std::abs(e.ct_k - want_ct) < CT_STEP) || expired(want_ct_t))) want_ct = -1;
    return want_ct >= 0 ? want_ct : e.ct_k;
}

bool has_tone(const HaEntity &e) { return e.min_ct_k > 0 && e.max_ct_k > e.min_ct_k; }

const char *tone_name(int k)
{
    if (k < 3500) return "тёплый";
    if (k < 5000) return "нейтральный";
    return "холодный";
}

uint32_t tone_color(int k)
{
    const int lo = lv_arc_get_min_value(arc), hi = lv_arc_get_max_value(arc);
    const int t = hi > lo ? (k - lo) * 255 / (hi - lo) : 0;
    return lv_color_to_u32(lv_color_mix(lv_color_hex(C_COLD), lv_color_hex(C_WARM), t)) & 0xFFFFFF;
}

// Цвет: в HA есть только когда лампа в режиме hs (в режиме тона hs_color — пересчёт, его не берём).
int ha_hue(const HaEntity &e) { return !std::strcmp(e.color_mode, "hs") && !std::isnan(e.hue) ? (int)std::lround(e.hue) % 360 : -1; }

int effective_hue(const HaEntity &e)
{
    const int h = ha_hue(e);
    if (want_hue >= 0 && ((h >= 0 && std::abs(h - want_hue) < HUE_STEP) || expired(want_hue_t))) want_hue = -1;
    return want_hue >= 0 ? want_hue : h;
}

bool has_hue(const HaEntity &e) { return std::strstr(e.color_modes, "hs") || std::strstr(e.color_modes, "rgb") || std::strstr(e.color_modes, "xy"); }

const char *hue_name(int h)
{
    static const struct { int upto; const char *name; } names[] = {
        {15, "красный"}, {40, "оранжевый"}, {65, "жёлтый"}, {150, "зелёный"}, {195, "бирюзовый"},
        {250, "синий"}, {290, "фиолетовый"}, {340, "розовый"}, {360, "красный"},
    };
    for (const auto &n : names)
        if (h < n.upto) return n.name;
    return "красный";
}

uint32_t hue_color(int h) { return lv_color_to_u32(lv_color_hsv_to_rgb((uint16_t)h, 100, 100)) & 0xFFFFFF; }

void show_value(int v)
{
    char buf[16];
    if (dev->kind == Kind::Climate) std::snprintf(buf, sizeof(buf), "%d°", v);
    else if (tone_mode) std::snprintf(buf, sizeof(buf), "%d K", v);
    else if (hue_mode) { set_text(value_lbl, hue_name(v)); return; }
    else std::snprintf(buf, sizeof(buf), "%d %%", v);
    set_text(value_lbl, buf);
}

// ---------- касания: кольцо и свайп ----------

// Кольцо ведём сами, а не через касания lv_arc: зона касания — всё, что дальше RING_TOUCH_R от центра,
// а не узкая полоса шириной с дугу у самого края стекла. Середина экрана остаётся для свайпа «назад».
constexpr int CENTER = 180;
constexpr int RING_TOUCH_R = 110;
constexpr float ARC_START = 135.f; // градусы, 0 — вправо, по часовой
constexpr float ARC_SPAN = 270.f;

constexpr int DECIDE_PX = 12;       // через сколько px движения решаем, кольцо это или свайп
constexpr float SWIPE_RATIO = 1.3f; // во сколько раз движение к центру должно быть больше, чем вдоль окружности
constexpr int SLOW_BACK_PX = 40;    // медленный свайп влево хотя бы на столько — тоже «назад»

enum class Touch { Middle, Undecided, Ring, Swipe };
Touch touch = Touch::Middle;

float last_rel = -1; // угол пальца вдоль дуги на прошлом шаге, -1 — ещё не было
int press_x, press_y;

// Угол точки вдоль дуги: 0 — начало (минимум), ARC_SPAN — конец. Нижний разрыв прижимается к ближнему концу.
float rel_angle(int dx, int dy)
{
    float a = std::atan2((float)dy, (float)dx) * 180.f / (float)M_PI - ARC_START;
    while (a < 0) a += 360.f;
    while (a >= 360.f) a -= 360.f;
    if (a > ARC_SPAN) a = a < ARC_SPAN + (360.f - ARC_SPAN) / 2 ? ARC_SPAN : 0.f;
    return a;
}

void ring_follow(const lv_point_t &p)
{
    float rel = rel_angle(p.x - CENTER, p.y - CENTER);
    // Палец прошёл через нижний разрыв от одного конца к другому — не прыгаем, держим прежний конец.
    if (last_rel >= 0 && std::fabs(rel - last_rel) > 180.f) rel = last_rel;
    last_rel = rel;
    const int lo = lv_arc_get_min_value(arc), hi = lv_arc_get_max_value(arc);
    const int step = tone_mode ? CT_STEP : hue_mode ? HUE_STEP : 1;
    int v = lo + (int)std::lround(rel / ARC_SPAN * (hi - lo) / step) * step;
    if (v > hi) v = hi;
    if (v == lv_arc_get_value(arc)) return;
    lv_arc_set_value(arc, v);
    show_value(v);
    if (tone_mode) {
        lv_obj_set_style_arc_color(arc, lv_color_hex(tone_color(v)), LV_PART_INDICATOR);
        set_text(state_lbl, tone_name(v));
    } else if (hue_mode) {
        lv_obj_set_style_arc_color(arc, lv_color_hex(hue_color(v)), LV_PART_INDICATOR);
        lv_obj_set_style_text_color(value_lbl, lv_color_hex(hue_color(v)), 0);
    }
}

void ring_release()
{
    dragging = false;
    last_rel = -1;
    const int v = lv_arc_get_value(arc);
    ESP_LOGI(TAG, "Кольцо: %d", v);
    HaEntity e;
    const bool known = get(&e);
    char data[40];
    if (dev->kind == Kind::Climate) {
        if (known && effective_value(e) == v) return; // не сдвинули
        std::snprintf(data, sizeof(data), "{\"temperature\":%d}", v);
        call("set_temperature", data);
    } else if (tone_mode) {
        // Свет, тон: тоже включает, если был выключен.
        if (known && device_on(e) && effective_ct(e) == v) return;
        std::snprintf(data, sizeof(data), "{\"color_temp_kelvin\":%d}", v);
        call("turn_on", data);
        std::snprintf(want_mode, sizeof(want_mode), "on");
        want_mode_t = lv_tick_get();
        want_ct = v;
        want_ct_t = lv_tick_get();
        remote_refresh();
        return;
    } else if (hue_mode) {
        // Свет, цвет: насыщенность полная; тоже включает, если был выключен.
        if (known && device_on(e) && effective_hue(e) == v) return;
        std::snprintf(data, sizeof(data), "{\"hs_color\":[%d,100]}", v);
        call("turn_on", data);
        std::snprintf(want_mode, sizeof(want_mode), "on");
        want_mode_t = lv_tick_get();
        want_hue = v;
        want_hue_t = lv_tick_get();
        remote_refresh();
        return;
    } else {
        if (dev->kind == Kind::Station) {
            // Станция: громкость. HA ждёт 0…1.
            if (known && effective_value(e) == v) return;
            std::snprintf(data, sizeof(data), "{\"volume_level\":%d.%02d}", v / 100, v % 100);
            call("volume_set", data);
            want_value = v;
            want_value_t = lv_tick_get();
            remote_refresh();
            return;
        }
        // Свет: кольцо и включает (если был выключен), и задаёт яркость.
        if (known && device_on(e) && effective_value(e) == v) return;
        std::snprintf(data, sizeof(data), "{\"brightness_pct\":%d}", v);
        call("turn_on", data);
        std::snprintf(want_mode, sizeof(want_mode), "on");
        want_mode_t = lv_tick_get();
    }
    want_value = v;
    want_value_t = lv_tick_get();
    remote_refresh();
}

// Касания самого экрана пульта (кнопки получают свои события сами и сюда не попадают).
void on_screen_touch(lv_event_t *ev)
{
    if (!dev) return; // жест уже увёл назад, экран доживает анимацию
    const lv_event_code_t code = lv_event_get_code(ev);
    lv_point_t p;
    lv_indev_get_point(lv_indev_active(), &p);
    const int dx = p.x - CENTER, dy = p.y - CENTER;
    if (code == LV_EVENT_PRESSED) {
        press_x = p.x;
        press_y = p.y;
        const bool ring_zone = arc && dx * dx + dy * dy > RING_TOUCH_R * RING_TOUCH_R;
        touch = ring_zone ? Touch::Undecided : Touch::Middle;
        dragging = ring_zone;
        last_rel = -1;
    } else if (code == LV_EVENT_PRESSING) {
        if (touch == Touch::Undecided) {
            // По первым DECIDE_PX решаем: вдоль окружности — кольцо, внутрь к центру — свайп (с края экрана
            // пальцем чаще всего начинают именно свайп «назад»). Проверено по логу касаний 07.12.
            const int mx = p.x - press_x, my = p.y - press_y;
            if (mx * mx + my * my >= DECIDE_PX * DECIDE_PX) {
                const float r = std::sqrt((float)((press_x - CENTER) * (press_x - CENTER) + (press_y - CENTER) * (press_y - CENTER)));
                const float ux = (press_x - CENTER) / r, uy = (press_y - CENTER) / r;
                const float radial = mx * ux + my * uy; // < 0 — к центру
                const float tangential = std::fabs(mx * -uy + my * ux);
                const bool swipe = radial < 0 && -radial > tangential * SWIPE_RATIO;
                touch = swipe ? Touch::Swipe : Touch::Ring;
                dragging = !swipe;
            }
        }
        if (touch == Touch::Ring) ring_follow(p);
    } else if (code == LV_EVENT_RELEASED || code == LV_EVENT_PRESS_LOST) {
        static const char *const names[] = {"середина", "касание кольца", "кольцо", "свайп с края"};
        ESP_LOGI(TAG, "Касание %d,%d → %d,%d (%s)", press_x, press_y, (int)p.x, (int)p.y, names[(int)touch]);
        const Touch t = touch;
        touch = Touch::Middle;
        if (t == Touch::Undecided) ring_follow(p); // просто ткнули в кольцо — ставим туда
        if (t == Touch::Undecided || t == Touch::Ring) { ring_release(); return; }
        dragging = false;
        // Жест LVGL не засчитывает медленный или короткий свайп — сами считаем «назад» любой заметный сдвиг влево.
        const int mx = p.x - press_x, my = p.y - press_y;
        if (code == LV_EVENT_RELEASED && mx <= -SLOW_BACK_PX && -mx > 2 * std::abs(my) && back_cb) {
            ESP_LOGI(TAG, "Медленный свайп влево — назад");
            back_cb();
        }
    }
}

// ---------- кнопки ----------

void on_climate_mode(lv_event_t *)
{
    HaEntity e;
    if (!get(&e)) return;
    const char *cur = climate_mode(e);
    char next[24];
    if (!step_in_list(e.hvac_modes, !std::strcmp(cur, "*on") ? "" : cur, 1, true, next, sizeof(next))) return;
    std::snprintf(want_mode, sizeof(want_mode), "%s", next);
    want_mode_t = lv_tick_get();
    char data[48];
    std::snprintf(data, sizeof(data), "{\"hvac_mode\":\"%s\"}", next);
    call("set_hvac_mode", data);
    remote_refresh();
}

void on_climate_fan(lv_event_t *)
{
    HaEntity e;
    if (!get(&e)) return;
    char next[24];
    if (!step_in_list(e.fan_modes, climate_fan(e), 1, false, next, sizeof(next))) return;
    std::snprintf(want_fan, sizeof(want_fan), "%s", next);
    want_fan_t = lv_tick_get();
    char data[48];
    std::snprintf(data, sizeof(data), "{\"fan_mode\":\"%s\"}", next);
    call("set_fan_mode", data);
    remote_refresh();
}

void on_power(lv_event_t *)
{
    if (dev->kind == Kind::Tv) {
        // ИК-телевизор: HA всегда видит его «idle» и не знает, включён ли он; один ИК-код питания
        // переключает. Проверено 07.12: оба нажатия («выкл» по мнению HA) и выключили, и включили ТВ.
        ESP_LOGI(TAG, "Питание ТВ: переключить");
        call("toggle");
        return;
    }
    HaEntity e;
    if (!get(&e)) return;
    bool on;
    if (dev->kind == Kind::Climate) {
        on = std::strcmp(climate_mode(e), "off") != 0;
        std::snprintf(want_mode, sizeof(want_mode), "%s", on ? "off" : "*on");
    } else {
        on = device_on(e);
        std::snprintf(want_mode, sizeof(want_mode), "%s", on ? "off" : "on");
    }
    want_mode_t = lv_tick_get();
    ESP_LOGI(TAG, "Питание: %s", on ? "выкл" : "вкл");
    call(on ? "turn_off" : "turn_on");
    remote_refresh();
}

void tv_source_step(int step)
{
    HaEntity e;
    if (!get(&e)) return;
    char next[40];
    if (!step_in_list(e.source_list, tv_source(e), step, false, next, sizeof(next))) return;
    std::snprintf(want_source, sizeof(want_source), "%s", next);
    want_source_t = lv_tick_get();
    char data[80];
    std::snprintf(data, sizeof(data), "{\"source\":\"%s\"}", next);
    ESP_LOGI(TAG, "Источник: %s", next);
    call("select_source", data);
    remote_refresh();
}

void on_source_prev(lv_event_t *) { tv_source_step(-1); }
void on_source_next(lv_event_t *) { tv_source_step(1); }

void on_volume_down(lv_event_t *) { call("volume_down"); }
void on_volume_up(lv_event_t *) { call("volume_up"); }

// ---------- станция ----------

lv_obj_t *play_lbl = nullptr, *src_btn = nullptr, *src_lbl = nullptr;

bool station_playing(const HaEntity &e)
{
    const bool playing = !std::strcmp(e.state, "playing");
    if (want_mode[0] && ((!std::strcmp(want_mode, "playing")) == playing || expired(want_mode_t))) want_mode[0] = 0;
    return want_mode[0] ? !std::strcmp(want_mode, "playing") : playing;
}

// У Станции turn_on включает следующий трек — поэтому только play/pause.
void on_play_pause(lv_event_t *)
{
    HaEntity e;
    if (!get(&e)) return;
    const bool playing = station_playing(e);
    std::snprintf(want_mode, sizeof(want_mode), "%s", playing ? "paused" : "playing");
    want_mode_t = lv_tick_get();
    ESP_LOGI(TAG, "Станция: %s", playing ? "пауза" : "играть");
    call("media_play_pause");
    remote_refresh();
}

void on_prev_track(lv_event_t *) { call("media_previous_track"); }
void on_next_track(lv_event_t *) { call("media_next_track"); }
void on_station_source(lv_event_t *) { tv_source_step(1); }

// ---------- построение ----------

lv_obj_t *make_label(lv_obj_t *parent, const lv_font_t *font, uint32_t color, int y)
{
    lv_obj_t *l = lv_label_create(parent);
    lv_obj_set_style_text_font(l, font, 0);
    lv_obj_set_style_text_color(l, lv_color_hex(color), 0);
    lv_obj_set_style_text_align(l, LV_TEXT_ALIGN_CENTER, 0);
    lv_label_set_text(l, "");
    lv_obj_align(l, LV_ALIGN_CENTER, 0, y);
    return l;
}

lv_obj_t *make_button(lv_obj_t *parent, const char *text, const lv_font_t *font, int x, int y, int w, int h,
                      lv_event_cb_t cb, lv_obj_t **label_out = nullptr)
{
    lv_obj_t *b = lv_button_create(parent);
    lv_obj_set_size(b, w, h);
    lv_obj_set_style_radius(b, h / 2, 0);
    lv_obj_set_style_bg_color(b, lv_color_hex(C_ROW), 0);
    lv_obj_set_style_bg_color(b, lv_color_hex(C_ROW_PRESSED), LV_STATE_PRESSED);
    lv_obj_set_style_shadow_width(b, 0, 0);
    lv_obj_set_style_border_width(b, 0, 0);
    lv_obj_set_style_pad_all(b, 0, 0);
    lv_obj_align(b, LV_ALIGN_CENTER, x, y);
    lv_obj_add_event_cb(b, cb, LV_EVENT_CLICKED, nullptr);
    lv_obj_t *l = lv_label_create(b);
    lv_obj_set_style_text_font(l, font, 0);
    lv_obj_set_style_text_color(l, lv_color_hex(C_TEXT), 0);
    lv_label_set_text(l, text);
    lv_obj_center(l);
    if (label_out) *label_out = l;
    return b;
}

void make_ring(lv_obj_t *scr, int lo, int hi, int value)
{
    // Дуга по краю круга; разрыв внизу — под кнопки.
    arc = lv_arc_create(scr);
    lv_obj_set_size(arc, 340, 340);
    lv_obj_center(arc);
    lv_arc_set_bg_angles(arc, 135, 45);
    lv_arc_set_range(arc, lo, hi);
    lv_arc_set_value(arc, value >= lo ? value : lo);
    lv_obj_set_style_bg_opa(arc, LV_OPA_TRANSP, 0);
    lv_obj_set_style_pad_all(arc, 0, 0);
    lv_obj_set_style_arc_width(arc, 14, LV_PART_MAIN);
    lv_obj_set_style_arc_color(arc, lv_color_hex(C_ROW), LV_PART_MAIN);
    lv_obj_set_style_arc_width(arc, 14, LV_PART_INDICATOR);
    lv_obj_set_style_arc_color(arc, lv_color_hex(C_OFF), LV_PART_INDICATOR);
    lv_obj_set_style_bg_color(arc, lv_color_hex(C_TEXT), LV_PART_KNOB);
    lv_obj_set_style_pad_all(arc, 5, LV_PART_KNOB);
    lv_obj_set_style_shadow_width(arc, 0, LV_PART_KNOB);
    // Дуга только рисует; касания разбирает экран (on_screen_touch).
    lv_obj_remove_flag(arc, LV_OBJ_FLAG_CLICKABLE);
}

// Всё внутри круга радиусом ~144: ползунок ходит по радиусу ~163 и кнопок не задевает.
// Нижний угол крайней кнопки: (±114, 88) — 144 px от центра, внутренняя кромка дуги 156.
void build_climate(lv_obj_t *scr)
{
    HaEntity e;
    const bool known = get(&e);
    const int lo = known && !std::isnan(e.min_temp) ? (int)e.min_temp : 16;
    const int hi = known && !std::isnan(e.max_temp) ? (int)e.max_temp : 30;
    make_ring(scr, lo, hi, known ? ha_value(e) : lo);

    value_lbl = make_label(scr, &homi_font_32, C_TEXT, -50);
    state_lbl = make_label(scr, &homi_font_18, C_ON, -8);
    info_lbl = make_label(scr, &homi_font_14, C_SUB, 20);

    make_button(scr, "Режим", &homi_font_14, -78, 66, 72, 44, on_climate_mode);
    power_btn = make_button(scr, "Питание", &homi_font_14, 0, 66, 72, 44, on_power, &power_lbl);
    make_button(scr, "Вент.", &homi_font_14, 78, 66, 72, 44, on_climate_fan);
}

// Переключает, что задаёт кольцо. Пределы тона — из HA; режимы, которых лампа не умеет, пропускаются.
void set_ring_mode(Ring m)
{
    HaEntity e;
    const bool known = get(&e);
    if (m == Ring::Tone && !(known && has_tone(e))) m = Ring::Hue;
    if (m == Ring::Hue && !(known && has_hue(e))) m = Ring::Bright;
    ring_mode = m;
    if (m == Ring::Tone) {
        lv_arc_set_range(arc, e.min_ct_k, e.max_ct_k);
        const int k = effective_ct(e);
        lv_arc_set_value(arc, k > 0 ? k : (e.min_ct_k + e.max_ct_k) / 2);
    } else if (m == Ring::Hue) {
        lv_arc_set_range(arc, 0, 360 - HUE_STEP);
        const int h = effective_hue(e);
        lv_arc_set_value(arc, h >= 0 ? h : 0);
    } else {
        lv_arc_set_range(arc, 1, 100);
        const int v = known ? effective_value(e) : -1;
        lv_arc_set_value(arc, v > 0 ? v : 1);
        lv_obj_set_style_text_color(value_lbl, lv_color_hex(C_TEXT), 0);
    }
    if (tone_btn) set_text(tone_lbl, m == Ring::Tone ? "Тон" : m == Ring::Hue ? "Цвет" : "Яркость");
    ESP_LOGI(TAG, "Кольцо задаёт: %s", lv_label_get_text(tone_lbl ? tone_lbl : value_lbl));
    shown_on = -1; // перекрасить дугу и подписи под новый режим
    remote_refresh();
}

void on_ring_mode(lv_event_t *)
{
    set_ring_mode(ring_mode == Ring::Bright ? Ring::Tone : ring_mode == Ring::Tone ? Ring::Hue : Ring::Bright);
}

void build_light(lv_obj_t *scr)
{
    HaEntity e;
    const bool known = get(&e);
    make_ring(scr, 1, 100, known ? brightness_pct(e) : 1);

    value_lbl = make_label(scr, &homi_font_32, C_TEXT, -40);
    state_lbl = make_label(scr, &homi_font_18, C_ON, 2);
    // Кнопка режима кольца — только если лампа умеет тон или цвет (HA присылает это и у выключенной).
    // Подпись — что кольцо задаёт сейчас; нажатие — следующий режим.
    if (known && (has_tone(e) || has_hue(e))) {
        tone_btn = make_button(scr, "Яркость", &homi_font_18, -60, 66, 104, 50, on_ring_mode, &tone_lbl);
        power_btn = make_button(scr, "Питание", &homi_font_18, 60, 66, 104, 50, on_power, &power_lbl);
    } else {
        power_btn = make_button(scr, "Питание", &homi_font_18, 0, 66, 140, 50, on_power, &power_lbl);
    }
}

// ТВ (ИК): громкость HA не знает — только кнопки «тише/громче»; источник — по списку из HA.
void build_tv(lv_obj_t *scr)
{
    power_btn = make_button(scr, LV_SYMBOL_POWER, &lv_font_montserrat_18, 0, -48, 150, 56, on_power, &power_lbl);
    // Подпись «Питание» шрифтом с кириллицей рядом со значком.
    lv_obj_t *cap = lv_label_create(power_btn);
    lv_obj_set_style_text_font(cap, &homi_font_18, 0);
    lv_obj_set_style_text_color(cap, lv_color_hex(C_TEXT), 0);
    lv_label_set_text(cap, "Питание");
    lv_obj_align(cap, LV_ALIGN_CENTER, 14, 0);
    lv_obj_align(power_lbl, LV_ALIGN_CENTER, -44, 0);

    lv_label_set_text(make_label(scr, &homi_font_14, C_SUB, 0), "источник");
    state_lbl = make_label(scr, &homi_font_18, C_TEXT, 24);
    make_button(scr, LV_SYMBOL_LEFT, &lv_font_montserrat_18, -104, 14, 56, 48, on_source_prev);
    make_button(scr, LV_SYMBOL_RIGHT, &lv_font_montserrat_18, 104, 14, 56, 48, on_source_next);

    lv_obj_t *vol = make_label(scr, &homi_font_14, C_SUB, 84);
    lv_label_set_text(vol, "громкость");
    make_button(scr, LV_SYMBOL_MINUS, &lv_font_montserrat_18, -86, 84, 64, 48, on_volume_down);
    make_button(scr, LV_SYMBOL_PLUS, &lv_font_montserrat_18, 86, 84, 64, 48, on_volume_up);
}

void set_power_style(bool on)
{
    lv_obj_set_style_bg_color(power_btn, lv_color_hex(on ? C_ON : C_ROW), 0);
    lv_obj_set_style_text_color(power_lbl, lv_color_hex(on ? C_DARK_TEXT : C_TEXT), 0);
}

void refresh_climate(const HaEntity &e)
{
    const char *mode = climate_mode(e);
    const bool on = std::strcmp(mode, "off") != 0;
    char buf[48];
    if (!dragging) {
        const int t = effective_value(e);
        if (t >= 0) {
            if (lv_arc_get_value(arc) != t) lv_arc_set_value(arc, t);
            show_value(t);
        }
    }
    if (!std::strcmp(mode, "*on")) set_text(state_lbl, "включение…");
    else if (!on) set_text(state_lbl, "выключен");
    else set_text(state_lbl, home_hvac_ru(mode));

    const char *fan = climate_fan(e);
    if (fan[0]) {
        std::snprintf(buf, sizeof(buf), "вентилятор: %s", home_fan_ru(fan));
        set_text(info_lbl, buf);
    }

    const uint32_t accent = on && std::strcmp(mode, "*on") ? mode_color(mode) : (on ? C_ON : C_OFF);
    // Стили меняем только при реальной смене: любая установка стиля заставляет LVGL перерисовать объект.
    if (accent == shown_accent && (int)on == shown_on) return;
    shown_accent = accent;
    shown_on = on;
    lv_obj_set_style_arc_color(arc, lv_color_hex(accent), LV_PART_INDICATOR);
    lv_obj_set_style_text_color(state_lbl, lv_color_hex(on ? accent : C_SUB), 0);
    lv_obj_set_style_text_color(value_lbl, lv_color_hex(on ? C_TEXT : C_SUB), 0);
    set_power_style(on);
}

void refresh_light(const HaEntity &e)
{
    const bool on = device_on(e);
    if (tone_mode) {
        if (!dragging) {
            const int k = effective_ct(e);
            const bool changed = k > 0 && lv_arc_get_value(arc) != k;
            if (changed) lv_arc_set_value(arc, k);
            const int shown = lv_arc_get_value(arc);
            if (on) show_value(shown);
            else set_text(value_lbl, "выкл");
            set_text(state_lbl, on ? tone_name(shown) : "кольцо — включить с тоном");
            if (changed || (int)on != shown_on)
                lv_obj_set_style_arc_color(arc, lv_color_hex(on ? tone_color(shown) : C_OFF), LV_PART_INDICATOR);
        }
        if ((int)on == shown_on) return;
        shown_on = on;
        lv_obj_set_style_text_color(value_lbl, lv_color_hex(on ? C_TEXT : C_SUB), 0);
        lv_obj_set_style_text_color(state_lbl, lv_color_hex(on ? C_TEXT : C_SUB), 0);
        lv_obj_set_style_text_font(state_lbl, on ? &homi_font_18 : &homi_font_14, 0);
        set_power_style(on);
        return;
    }
    if (hue_mode) {
        if (!dragging) {
            const int h = effective_hue(e);
            const bool changed = h >= 0 && lv_arc_get_value(arc) != h;
            if (changed) lv_arc_set_value(arc, h);
            const int shown = lv_arc_get_value(arc);
            if (on) show_value(shown);
            else set_text(value_lbl, "выкл");
            // Лампа сейчас в режиме тона — цвет ещё не выбран, кольцо покажет, с какого начнём.
            set_text(state_lbl, !on ? "кольцо — включить с цветом" : h >= 0 ? "цвет" : "сейчас тон — выберите цвет");
            if (changed || (int)on != shown_on) {
                lv_obj_set_style_arc_color(arc, lv_color_hex(on ? hue_color(shown) : C_OFF), LV_PART_INDICATOR);
                lv_obj_set_style_text_color(value_lbl, lv_color_hex(on ? hue_color(shown) : C_SUB), 0);
            }
        }
        if ((int)on == shown_on) return;
        shown_on = on;
        lv_obj_set_style_text_color(state_lbl, lv_color_hex(C_SUB), 0);
        lv_obj_set_style_text_font(state_lbl, &homi_font_14, 0);
        set_power_style(on);
        return;
    }
    if (!dragging) {
        const int v = effective_value(e);
        if (on && v > 0) {
            if (lv_arc_get_value(arc) != v) lv_arc_set_value(arc, v);
            show_value(v);
        } else if (!on) {
            set_text(value_lbl, "выкл");
        }
    }
    set_text(state_lbl, on ? "горит" : "кольцо — включить с яркостью");
    if ((int)on == shown_on) return;
    shown_on = on;
    lv_obj_set_style_arc_color(arc, lv_color_hex(on ? C_ON : C_OFF), LV_PART_INDICATOR);
    lv_obj_set_style_text_color(value_lbl, lv_color_hex(on ? C_TEXT : C_SUB), 0);
    lv_obj_set_style_text_color(state_lbl, lv_color_hex(on ? C_ON : C_SUB), 0);
    lv_obj_set_style_text_font(state_lbl, on ? &homi_font_18 : &homi_font_14, 0);
    set_power_style(on);
}

// Питание ТВ не подсвечиваем: включён ли он, неизвестно (см. on_power).
void refresh_tv(const HaEntity &e)
{
    const char *src = tv_source(e);
    set_text(state_lbl, src[0] ? src : "—");
}

// Станция: кольцо — громкость, по центру громкость, состояние и трек; внизу ⏮ ⏯ ⏭; у Макса ещё вход.
void build_station(lv_obj_t *scr)
{
    HaEntity e;
    const bool known = get(&e);
    make_ring(scr, 0, 100, known ? ha_value(e) : 0);

    value_lbl = make_label(scr, &homi_font_32, C_TEXT, -54);
    state_lbl = make_label(scr, &homi_font_18, C_ON, -14);
    info_lbl = make_label(scr, &homi_font_14, C_SUB, 12);
    lv_label_set_long_mode(info_lbl, LV_LABEL_LONG_MODE_DOTS);
    lv_obj_set_width(info_lbl, 230);

    make_button(scr, LV_SYMBOL_PREV, &lv_font_montserrat_18, -78, 66, 72, 44, on_prev_track);
    power_btn = make_button(scr, LV_SYMBOL_PLAY, &lv_font_montserrat_18, 0, 66, 72, 44, on_play_pause, &play_lbl);
    power_lbl = play_lbl;
    make_button(scr, LV_SYMBOL_NEXT, &lv_font_montserrat_18, 78, 66, 72, 44, on_next_track);
    // Вход (у Станции Макс: «Станция» / «HDMI») — под кнопками, в нижнем разрыве дуги.
    if (known && e.source_list[0])
        src_btn = make_button(scr, "", &homi_font_14, 0, 118, 120, 36, on_station_source, &src_lbl);
}

void refresh_station(const HaEntity &e)
{
    const bool playing = station_playing(e);
    if (!dragging) {
        const int v = effective_value(e);
        if (v >= 0) {
            if (lv_arc_get_value(arc) != v) lv_arc_set_value(arc, v);
            show_value(v);
        }
    }
    set_text(state_lbl, playing ? "играет" : !std::strcmp(e.state, "paused") ? "пауза" : "тишина");
    // Без трека в очереди play ничего не запустит (проверено 07.12) — подсказываем, что делать.
    const bool idle = !playing && std::strcmp(e.state, "paused") != 0;
    set_text(info_lbl, e.title[0] ? e.title : idle ? "нет трека — попросите Алису" : "");
    if (src_lbl) {
        char buf[56];
        const char *src = tv_source(e);
        std::snprintf(buf, sizeof(buf), "вход: %s", src[0] ? src : "—");
        set_text(src_lbl, buf);
    }
    if ((int)playing == shown_on) return;
    shown_on = playing;
    lv_label_set_text(play_lbl, playing ? LV_SYMBOL_PAUSE : LV_SYMBOL_PLAY);
    lv_obj_set_style_arc_color(arc, lv_color_hex(playing ? C_ON : 0x8C96AA), LV_PART_INDICATOR);
    lv_obj_set_style_text_color(state_lbl, lv_color_hex(playing ? C_ON : C_SUB), 0);
    set_power_style(playing);
}

} // namespace

bool remote_supported(const Device &d)
{
    return d.kind == Kind::Climate || d.kind == Kind::Tv || d.kind == Kind::Station || (d.kind == Kind::Light && d.dimmable);
}

void remote_set_back(void (*cb)()) { back_cb = cb; }

bool remote_build(lv_obj_t *scr, const Room &r, const Device &d)
{
    if (!remote_supported(d)) return false;
    room = &r;
    dev = &d;
    arc = value_lbl = state_lbl = info_lbl = power_btn = power_lbl = nullptr;
    dragging = false;
    touch = Touch::Middle;
    shown_accent = 0xFFFFFFFF;
    shown_on = -1;
    want_value = -1;
    want_mode[0] = want_fan[0] = want_source[0] = 0;
    want_ct = want_hue = -1;
    ring_mode = Ring::Bright;
    tone_btn = tone_lbl = nullptr;
    play_lbl = src_btn = src_lbl = nullptr;

    lv_obj_t *badge = lv_label_create(scr);
    lv_obj_set_style_text_font(badge, &homi_font_14, 0);
    lv_obj_set_style_text_color(badge, lv_color_hex(C_ON), 0);
    lv_obj_set_style_bg_color(badge, lv_color_hex(C_BADGE), 0);
    lv_obj_set_style_bg_opa(badge, LV_OPA_COVER, 0);
    lv_obj_set_style_pad_hor(badge, 10, 0);
    lv_obj_set_style_pad_ver(badge, 4, 0);
    lv_obj_set_style_radius(badge, 10, 0);
    char title[64];
    std::snprintf(title, sizeof(title), "%s · %s", r.name, d.name);
    lv_label_set_text(badge, title);
    lv_obj_align(badge, LV_ALIGN_TOP_MID, 0, 52);

    switch (d.kind) {
    case Kind::Climate: build_climate(scr); break;
    case Kind::Light: build_light(scr); break;
    case Kind::Station: build_station(scr); break;
    default: build_tv(scr); break;
    }
    static const lv_event_code_t touch_codes[] = {LV_EVENT_PRESSED, LV_EVENT_PRESSING, LV_EVENT_RELEASED, LV_EVENT_PRESS_LOST};
    for (lv_event_code_t c : touch_codes) lv_obj_add_event_cb(scr, on_screen_touch, c, nullptr);

    remote_refresh();
    ESP_LOGI(TAG, "Пульт: %s", title);
    return true;
}

void remote_refresh()
{
    if (!dev) return;
    HaEntity e;
    if (!get(&e)) {
        set_text(state_lbl, ha_state() == HaState::Online ? "нет данных" : "нет связи с HA");
        return;
    }
    if (unavailable(e)) {
        set_text(state_lbl, "недоступно");
        return;
    }
    switch (dev->kind) {
    case Kind::Climate: refresh_climate(e); break;
    case Kind::Light: refresh_light(e); break;
    case Kind::Station: refresh_station(e); break;
    default: refresh_tv(e); break;
    }
}

bool remote_dragging() { return dev && dragging; }

void remote_close()
{
    dragging = false;
    touch = Touch::Middle;
    room = nullptr;
    dev = nullptr;
}

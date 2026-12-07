#include "pet.h"

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <ctime>

#include "bsp/esp-bsp.h"
#include "esp_log.h"
#include "esp_random.h"
#include "ha.h"
#include "home.h"
#include "net.h"
#include "power.h"
#include "sky.h"
#include "sound.h"

LV_FONT_DECLARE(homi_font_14);
LV_FONT_DECLARE(homi_font_18);
LV_FONT_DECLARE(homi_font_32);

namespace {

const char *TAG = "pet";

// Геометрия и цвета — из симулятора (homi.html, drawEyes).
constexpr int EYE_LX = 118, EYE_RX = 242, EYE_Y = 176, EYE_R = 62, PUPIL_R = 26;
constexpr uint32_t C_EYE = 0xF4F8FF, C_EYE_LINE = 0x14203A, C_PUPIL = 0x16223A, C_ARC = 0xEEF6FF;
constexpr uint32_t C_BROW = 0x8FD0FF, C_SUB = 0x8C96AA, C_TEXT = 0xEAF3FF, C_HINT = 0x9FB4CC;
constexpr uint32_t C_YELLOW = 0xF5C451, C_GREEN = 0x5AC888, C_TEAR = 0x6FB3FF, C_RED = 0xEF6B6B;
constexpr uint32_t FRAME_MS = 33; // ~30 к/с: глазам хватает, остальным экранам не мешает

enum class Mood { Neutral, Happy, Wink, Sleepy, Sad, Surprised, Thinking, Attentive, Alert, Angry, Laugh, Dizzy };
const char *const MOOD_NAMES[] = {"спокойный", "радость", "подмигивание", "сонный", "грусть", "удивление",
                                  "раздумья", "внимание", "тревога", "злость", "смех", "головокружение"};
constexpr int N_MOODS = 12;

struct Eye {
    int cx0;
    lv_obj_t *white, *pupil, *glint, *happy, *closed, *brow;
    lv_point_precise_t brow_pts[3];
};
Eye eyes[2];
lv_obj_t *fx_lbl, *laugh_lbl, *tear, *dots[5], *greet1, *greet2, *status_lbl;

bool active = false;
lv_timer_t *timer = nullptr;

Mood event_mood = Mood::Neutral; // временная эмоция от события
uint32_t event_until = 0;
bool greeting = false;
int test_mood = -1;              // долгое нажатие листает все эмоции (для проверки)

float gaze_x = 0, gaze_y = 0, gaze_tx = 0, gaze_ty = 0;
uint32_t next_gaze = 0, next_blink = 0;
float blink = 0;

// ---------- утилиты: менять объект, только если правда изменилось (иначе лишняя перерисовка) ----------

void show(lv_obj_t *o, bool on)
{
    if (on == lv_obj_has_flag(o, LV_OBJ_FLAG_HIDDEN)) {
        if (on) lv_obj_remove_flag(o, LV_OBJ_FLAG_HIDDEN);
        else lv_obj_add_flag(o, LV_OBJ_FLAG_HIDDEN);
    }
}

void place(lv_obj_t *o, int x, int y, int w = -1, int h = -1)
{
    if (w >= 0 && (lv_obj_get_width(o) != w || lv_obj_get_height(o) != h)) lv_obj_set_size(o, w, h);
    if (lv_obj_get_x(o) != x || lv_obj_get_y(o) != y) lv_obj_set_pos(o, x, y);
}

// Объект по центру (cx, cy) экранных координат.
void place_c(lv_obj_t *o, int cx, int cy, int w, int h) { place(o, cx - w / 2, cy - h / 2, w, h); }

void set_text(lv_obj_t *l, const char *s)
{
    if (std::strcmp(lv_label_get_text(l), s) != 0) lv_label_set_text(l, s);
}

lv_obj_t *circle(lv_obj_t *parent, uint32_t color, int d)
{
    lv_obj_t *o = lv_obj_create(parent);
    lv_obj_remove_style_all(o);
    lv_obj_set_size(o, d, d);
    lv_obj_set_style_radius(o, LV_RADIUS_CIRCLE, 0);
    lv_obj_set_style_bg_color(o, lv_color_hex(color), 0);
    lv_obj_set_style_bg_opa(o, LV_OPA_COVER, 0);
    lv_obj_remove_flag(o, LV_OBJ_FLAG_CLICKABLE);
    return o;
}

lv_obj_t *arc_line(lv_obj_t *parent, int d, int a0, int a1, int width, uint32_t color)
{
    lv_obj_t *a = lv_arc_create(parent);
    lv_obj_set_size(a, d, d);
    lv_arc_set_bg_angles(a, a0, a1);
    lv_obj_set_style_arc_width(a, width, LV_PART_MAIN);
    lv_obj_set_style_arc_color(a, lv_color_hex(color), LV_PART_MAIN);
    lv_obj_set_style_arc_rounded(a, true, LV_PART_MAIN);
    lv_obj_set_style_arc_opa(a, LV_OPA_TRANSP, LV_PART_INDICATOR);
    lv_obj_set_style_bg_opa(a, LV_OPA_TRANSP, LV_PART_KNOB);
    lv_obj_set_style_pad_all(a, 0, LV_PART_KNOB);
    lv_obj_set_style_pad_all(a, 0, 0);
    lv_obj_remove_flag(a, LV_OBJ_FLAG_CLICKABLE);
    lv_obj_add_flag(a, LV_OBJ_FLAG_HIDDEN);
    return a;
}

lv_obj_t *label(lv_obj_t *parent, const lv_font_t *font, uint32_t color)
{
    lv_obj_t *l = lv_label_create(parent);
    lv_obj_set_style_text_font(l, font, 0);
    lv_obj_set_style_text_color(l, lv_color_hex(color), 0);
    lv_obj_set_style_text_align(l, LV_TEXT_ALIGN_CENTER, 0);
    lv_label_set_text(l, "");
    return l;
}

void label_at(lv_obj_t *l, int cx, int cy)
{
    const int x = cx - 180, y = cy - 180;
    if (lv_obj_get_style_align(l, LV_PART_MAIN) == LV_ALIGN_CENTER && lv_obj_get_style_x(l, LV_PART_MAIN) == x &&
        lv_obj_get_style_y(l, LV_PART_MAIN) == y)
        return;
    lv_obj_align(l, LV_ALIGN_CENTER, x, y);
}

uint32_t rnd(uint32_t n) { return esp_random() % n; }

// ---------- события → эмоции ----------

// Голос под эмоцию. Ночью (с учётом режима экрана) Хоми молчит — только мимика.
void voice(Mood m)
{
    if (power_is_night()) return;
    static const int8_t CHIRP_OF[N_MOODS] = {
        -1,                     // спокойный — молчит
        (int8_t)Chirp::Happy,   // радость
        (int8_t)Chirp::Hello,   // подмигивание (привет)
        (int8_t)Chirp::Sleepy,  // сонный
        (int8_t)Chirp::Sad,     // грусть
        (int8_t)Chirp::Surprise,// удивление
        (int8_t)Chirp::Hmm,     // раздумья
        (int8_t)Chirp::Ping,    // внимание
        (int8_t)Chirp::Alert,   // тревога
        (int8_t)Chirp::Angry,   // злость
        (int8_t)Chirp::Laugh,   // смех
        (int8_t)Chirp::Dizzy,   // головокружение
    };
    const int c = CHIRP_OF[(int)m];
    if (c >= 0) sound_chirp((Chirp)c);
}

void set_event(Mood m, uint32_t ms)
{
    // Та же эмоция ещё идёт (трясут без остановки) — только продлеваем, без повторного звука:
    // иначе каждый новый всплеск обрывал звук на полуслове.
    if (m == event_mood && (int32_t)(event_until - lv_tick_get()) > 0) {
        event_until = lv_tick_get() + ms;
        return;
    }
    event_mood = m;
    event_until = lv_tick_get() + ms;
    ESP_LOGI(TAG, "Эмоция: %s на %lu с", MOOD_NAMES[(int)m], (unsigned long)(ms / 1000));
    voice(m);
}

// Включился свет где-нибудь в доме — радость. Смотрим только переходы выкл → вкл.
void watch_lights()
{
    static uint32_t seen_gen = UINT32_MAX;
    static bool was_on[32];
    static bool primed = false;
    const uint32_t g = ha_generation();
    if (g == seen_gen) return;
    seen_gen = g;
    int k = 0;
    bool turned_on = false;
    for (int r = 0; r < N_ROOMS && k < 32; r++)
        for (int i = 0; i < ROOMS[r].count && k < 32; i++) {
            if (ROOMS[r].devices[i].kind != Kind::Light) continue;
            HaEntity e;
            const bool on = home_get(ROOMS[r].devices[i].entity, &e) && !std::strcmp(e.state, "on");
            if (primed && on && !was_on[k]) turned_on = true;
            was_on[k++] = on;
        }
    primed = ha_state() == HaState::Online;
    if (turned_on) set_event(Mood::Happy, 3000);
}

// Потрясли панель — головокружение. Всплеск |a| больше чем на 0,9 g от покоя 3 раза за 1,2 с.
void watch_shake()
{
    static uint32_t spikes[3] = {0, 0, 0};
    bsp_imu_data_t d;
    if (bsp_imu_get_data(&d) != ESP_OK) return;
    const float g = std::sqrt(d.accel_x * d.accel_x + d.accel_y * d.accel_y + d.accel_z * d.accel_z);
    if (std::fabs(g - 1.f) < 0.9f) return;
    const uint32_t now = lv_tick_get();
    if (now - spikes[2] < 120) return; // один толчок — один всплеск
    spikes[0] = spikes[1];
    spikes[1] = spikes[2];
    spikes[2] = now;
    if (spikes[0] && now - spikes[0] < 1200) {
        spikes[0] = spikes[1] = spikes[2] = 0;
        set_event(Mood::Dizzy, 5000);
    }
}

Mood current_mood()
{
    const uint32_t now = lv_tick_get();
    if (test_mood >= 0) return (Mood)test_mood;
    if ((int32_t)(event_until - now) > 0) return event_mood;
    greeting = false;
    const Battery b = power_battery();
    if (b.ok && b.percent < 20 && !b.charging) return Mood::Sad;
    if (power_is_night()) return Mood::Sleepy;
    return Mood::Neutral;
}

void on_tap(lv_event_t *)
{
    // Свайп влево уводит на заставку раньше, чем LVGL присылает «короткое нажатие» за этот же палец.
    if (!active) return;
    test_mood = -1;
    greeting = true;
    set_event(Mood::Wink, 4000);
}

void on_long(lv_event_t *)
{
    test_mood = (test_mood + 1) % N_MOODS;
    ESP_LOGI(TAG, "Проверка эмоций: %s", MOOD_NAMES[test_mood]);
    voice((Mood)test_mood);
}

// ---------- кадр ----------

void draw_status()
{
    char buf[96], weather[64];
    char clock[8] = "--:--";
    if (net_status().time_ok) {
        time_t now = time(nullptr);
        struct tm t;
        localtime_r(&now, &t);
        std::snprintf(clock, sizeof(clock), "%02d:%02d", t.tm_hour, t.tm_min);
    }
    home_weather(weather, sizeof(weather));
    std::snprintf(buf, sizeof(buf), "%s%s%s", clock, weather[0] ? " · " : "", weather);
    set_text(status_lbl, test_mood >= 0 ? MOOD_NAMES[test_mood] : buf);
}

Sky *sky = nullptr;

void frame(lv_timer_t *)
{
    if (!active) return;
    const uint32_t now = lv_tick_get();
    const float t = now / 1000.f;
    watch_lights();
    watch_shake();
    sky_frame(sky, t);
    const Mood m = current_mood();

    // Взгляд: при раздумьях — вверх-вправо, иначе бродит.
    if (m == Mood::Thinking) { gaze_tx = 0.7f; gaze_ty = -0.85f; }
    else if ((int32_t)(now - next_gaze) > 0) {
        gaze_tx = (rnd(1000) / 1000.f - 0.5f) * 1.5f;
        gaze_ty = (rnd(1000) / 1000.f - 0.5f) * 1.1f;
        next_gaze = now + 900 + rnd(2200);
    }
    gaze_x += (gaze_tx - gaze_x) * 0.22f;
    gaze_y += (gaze_ty - gaze_y) * 0.22f;

    // Моргание.
    if ((int32_t)(now - next_blink) > 0) {
        blink = 1;
        next_blink = now + (m == Mood::Alert ? 1200 : m == Mood::Attentive ? 3000 : 2400 + rnd(3200));
    }
    if (blink > 0) blink = blink > 0.16f ? blink - 0.16f : 0;

    float open = 1, pupil_k = 1, brow = 0;
    if (m == Mood::Sleepy) open = 0.4f;
    if (m == Mood::Happy || m == Mood::Laugh) open = 0.78f;
    if (m == Mood::Surprised) pupil_k = 0.72f;
    if (m == Mood::Thinking) brow = -0.12f;
    if (m == Mood::Angry) brow = 0.22f;
    if (m == Mood::Alert) { pupil_k = 0.8f; brow = 0.24f; }
    if (m == Mood::Sad) brow = -0.18f;
    if (blink > 0) open = std::fmax(0.03f, 1 - blink);

    const bool dizzy = m == Mood::Dizzy;
    const int wob_x = dizzy ? (int)std::lround(std::cos(t * 6.5f) * 7) : 0;
    const int wob_y = dizzy ? (int)std::lround(std::sin(t * 6.5f) * 5) : 0;

    for (int i = 0; i < 2; i++) {
        Eye &e = eyes[i];
        const bool arc = m == Mood::Happy || m == Mood::Laugh || (m == Mood::Wink && i == 0);
        const int cx = e.cx0 + wob_x;
        int cy = EYE_Y + (int)std::lround(std::sin(t * 1.4f + e.cx0) * 2.5f) + wob_y;
        if (m == Mood::Laugh) cy += (int)std::lround(std::sin(t * 26) * 1.6f);

        const bool closed = !arc && open < 0.22f;
        const bool white = !arc && !closed;
        show(e.happy, arc);
        show(e.closed, closed);
        show(e.white, white);
        if (arc) place_c(e.happy, cx, cy + 22, 90, 90); // дуга — верх окружности радиуса 45 с центром ниже глаза
        if (closed) place_c(e.closed, cx, cy - 4, 102, 102);

        const int h = std::max(6, (int)std::lround(2 * EYE_R * open));
        if (white) place_c(e.white, cx, cy, 2 * EYE_R, h);
        const bool pupil = white && open > 0.25f;
        show(e.pupil, pupil);
        if (pupil) {
            int pr = (int)std::lround(PUPIL_R * pupil_k);
            pr = std::min(pr, (int)(h / 2 * 0.8f));
            const int px = cx + (int)std::lround(gaze_x * EYE_R * 0.42f);
            const int py = cy + (int)std::lround(gaze_y * (h / 2) * 0.45f);
            place_c(e.pupil, px, py, 2 * pr, 2 * pr);
            const int gr = std::max(3, pr * 26 / 100);
            place(e.glint, pr - pr * 32 / 100 - gr, pr - pr * 36 / 100 - gr, 2 * gr, 2 * gr);
        }

        show(e.brow, white && brow != 0);
        if (white && brow != 0) {
            const int dir = cx < 180 ? 1 : -1;
            const int y0 = (int)std::lround(cy - EYE_R - 16 - brow * 20 * dir);
            const int y2 = (int)std::lround(cy - EYE_R - 16 + brow * 20 * dir);
            const lv_point_precise_t pts[3] = {{cx - 46, y0}, {cx, cy - EYE_R - 26}, {cx + 46, y2}};
            if (std::memcmp(pts, e.brow_pts, sizeof(pts)) != 0) {
                std::memcpy(e.brow_pts, pts, sizeof(pts));
                lv_line_set_points(e.brow, e.brow_pts, 3);
            }
        }
    }

    // Эффекты вокруг глаз.
    const char *fx = "";
    uint32_t fx_color = C_HINT;
    int fx_x = 306, fx_y = 96;
    switch (m) {
    case Mood::Sleepy: fx = "Z"; fx_x = 308; fx_y = 110 - (int)std::fmod(t * 12, 26.f); break;
    case Mood::Surprised: fx = "!"; fx_color = C_YELLOW; fx_y = 96 + (int)std::lround(std::sin(t * 8) * 3); break;
    case Mood::Thinking: fx = "?"; fx_x = 300; fx_y = 96 + (int)std::lround(std::sin(t * 2) * 3); break;
    case Mood::Alert: fx = "!"; fx_color = C_RED; fx_x = 254; break;
    default: break;
    }
    set_text(fx_lbl, fx);
    if (fx[0]) {
        static uint32_t shown_color = 0;
        if (fx_color != shown_color) {
            shown_color = fx_color;
            lv_obj_set_style_text_color(fx_lbl, lv_color_hex(fx_color), 0);
        }
        label_at(fx_lbl, fx_x, fx_y);
    }

    show(laugh_lbl, m == Mood::Laugh);
    if (m == Mood::Laugh) label_at(laugh_lbl, 180, 56 + (int)std::lround(std::sin(t * 10) * 2));

    show(tear, m == Mood::Sad);
    if (m == Mood::Sad) place_c(tear, 84, 200 + (int)std::fmod(t * 22, 34.f), 8, 12);

    // Конфетти при радости/смехе, звёздочки при головокружении.
    const bool confetti = m == Mood::Happy || m == Mood::Laugh;
    for (int i = 0; i < 5; i++) {
        const bool on = confetti || (dizzy && i < 3);
        show(dots[i], on);
        if (!on) continue;
        if (dizzy) {
            const float a = t * 4 + i * 2.094f;
            place_c(dots[i], 180 + (int)(std::cos(a) * 96), 74 + (int)(std::sin(a) * 22), 9, 9);
        } else {
            const float a = t * (m == Mood::Laugh ? 5.f : 1.6f) + i * 1.26f;
            place_c(dots[i], 180 + (int)(std::cos(a) * 130), 176 + (int)(std::sin(a) * 78), 6, 6);
        }
    }

    show(greet1, greeting);
    show(greet2, greeting);
    show(status_lbl, !greeting);
    static uint32_t status_t = 0;
    if (now - status_t > 1000) { status_t = now; draw_status(); sky_update(sky); }
}

} // namespace

void pet_build(lv_obj_t *scr)
{
    sky = sky_build(scr, {180, 236, 138}); // небо — первым, чтобы было позади глаз
    for (int i = 0; i < 2; i++) {
        Eye &e = eyes[i];
        e.cx0 = i == 0 ? EYE_LX : EYE_RX;
        e.white = circle(scr, C_EYE, 2 * EYE_R);
        lv_obj_set_style_border_width(e.white, 3, 0);
        lv_obj_set_style_border_color(e.white, lv_color_hex(C_EYE_LINE), 0);
        e.pupil = circle(scr, C_PUPIL, 2 * PUPIL_R);
        e.glint = circle(e.pupil, 0xFFFFFF, 14);
        e.happy = arc_line(scr, 90, 207, 333, 14, C_ARC);
        e.closed = arc_line(scr, 102, 32, 148, 6, C_ARC);
        e.brow = lv_line_create(scr);
        lv_obj_set_style_line_width(e.brow, 6, 0);
        lv_obj_set_style_line_color(e.brow, lv_color_hex(C_BROW), 0);
        lv_obj_set_style_line_rounded(e.brow, true, 0);
        lv_obj_add_flag(e.brow, LV_OBJ_FLAG_HIDDEN);
        std::memset(e.brow_pts, 0, sizeof(e.brow_pts));
    }
    fx_lbl = label(scr, &homi_font_32, C_HINT);
    laugh_lbl = label(scr, &homi_font_18, C_BROW);
    lv_label_set_text(laugh_lbl, "ха-ха");
    lv_obj_add_flag(laugh_lbl, LV_OBJ_FLAG_HIDDEN);
    tear = circle(scr, C_TEAR, 10);
    lv_obj_add_flag(tear, LV_OBJ_FLAG_HIDDEN);
    for (int i = 0; i < 5; i++) {
        dots[i] = circle(scr, i % 2 ? C_YELLOW : C_GREEN, 6);
        lv_obj_add_flag(dots[i], LV_OBJ_FLAG_HIDDEN);
    }
    greet1 = label(scr, &homi_font_18, C_TEXT);
    lv_label_set_text(greet1, "Привет, меня зовут Хоми");
    label_at(greet1, 180, 266);
    greet2 = label(scr, &homi_font_14, C_HINT);
    lv_label_set_text(greet2, "я твой помощник");
    label_at(greet2, 180, 292);
    lv_obj_add_flag(greet1, LV_OBJ_FLAG_HIDDEN);
    lv_obj_add_flag(greet2, LV_OBJ_FLAG_HIDDEN);
    status_lbl = label(scr, &homi_font_14, C_SUB);
    label_at(status_lbl, 180, 296);

    // Тап — привет и подмигивание; долгое нажатие — листать все эмоции (проверка).
    lv_obj_add_event_cb(scr, on_tap, LV_EVENT_SHORT_CLICKED, nullptr);
    lv_obj_add_event_cb(scr, on_long, LV_EVENT_LONG_PRESSED, nullptr);

    timer = lv_timer_create(frame, FRAME_MS, nullptr);
    draw_status();
}

void pet_set_active(bool on)
{
    if (on == active) return;
    active = on;
    if (on) {
        test_mood = -1;
        next_blink = lv_tick_get() + 800;
        frame(nullptr);
    }
}

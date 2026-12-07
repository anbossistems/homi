#include "sky.h"

#include <cmath>
#include <cstdio>
#include <cstring>
#include <ctime>

#include "esp_log.h"
#include "home.h"
#include "net.h"

namespace {

const char *TAG = "sky";

enum class Phase { Morning, Day, Evening, Night };
// Верх неба из симулятора (SKY[phase][0]), уже приглушённый вдвое к чёрному, и цвет облаков (SKY[phase][3]).
struct SkyColors { uint32_t bg, cloud, sun; };
const SkyColors COLORS[] = {
    {0x0F1B2C, 0xE1ECFA, 0xFFD9A0}, // утро
    {0x0E1D32, 0xEBF4FF, 0xFFD76A}, // день
    {0x1D1220, 0xCDBED7, 0xFFB066}, // вечер
    {0x05080E, 0x96A5C3, 0xD8E6FF}, // ночь
};

constexpr int N_STARS = 26, N_DROPS = 26, N_CLOUDS = 3, N_FOG = 4, N_RAYS = 8;


uint32_t mix_black(uint32_t c, int keep_256)
{
    const int r = ((c >> 16) & 0xFF) * keep_256 >> 8, g = ((c >> 8) & 0xFF) * keep_256 >> 8, b = (c & 0xFF) * keep_256 >> 8;
    return (uint32_t)(r << 16 | g << 8 | b);
}

lv_obj_t *blob(lv_obj_t *parent, int w, int h, uint32_t color, lv_opa_t opa)
{
    lv_obj_t *o = lv_obj_create(parent);
    lv_obj_remove_style_all(o);
    lv_obj_set_size(o, w, h);
    lv_obj_set_style_radius(o, LV_RADIUS_CIRCLE, 0);
    lv_obj_set_style_bg_color(o, lv_color_hex(color), 0);
    lv_obj_set_style_bg_opa(o, opa, 0); // заливка с прозрачностью дешёвая (не слой), в отличие от opa объекта
    lv_obj_remove_flag(o, LV_OBJ_FLAG_CLICKABLE);
    lv_obj_add_flag(o, LV_OBJ_FLAG_HIDDEN);
    return o;
}

lv_obj_t *line(lv_obj_t *parent, lv_point_precise_t *pts, int width, uint32_t color, lv_opa_t opa)
{
    lv_obj_t *l = lv_line_create(parent);
    lv_line_set_points(l, pts, 2);
    lv_obj_set_style_line_width(l, width, 0);
    lv_obj_set_style_line_color(l, lv_color_hex(color), 0);
    lv_obj_set_style_line_opa(l, opa, 0);
    lv_obj_set_style_line_rounded(l, true, 0);
    lv_obj_add_flag(l, LV_OBJ_FLAG_HIDDEN);
    return l;
}

void show(lv_obj_t *o, bool on)
{
    if (on == lv_obj_has_flag(o, LV_OBJ_FLAG_HIDDEN)) {
        if (on) lv_obj_remove_flag(o, LV_OBJ_FLAG_HIDDEN);
        else lv_obj_add_flag(o, LV_OBJ_FLAG_HIDDEN);
    }
}

void move_c(lv_obj_t *o, int cx, int cy)
{
    const int x = cx - lv_obj_get_width(o) / 2, y = cy - lv_obj_get_height(o) / 2;
    if (lv_obj_get_x(o) != x || lv_obj_get_y(o) != y) lv_obj_set_pos(o, x, y);
}

// Облако — контейнер без фона из трёх «пузырей» и подушки снизу (как cloud() в симуляторе).
lv_obj_t *make_cloud(lv_obj_t *parent, float s)
{
    lv_obj_t *c = lv_obj_create(parent);
    lv_obj_remove_style_all(c);
    lv_obj_set_size(c, (int)(120 * s), (int)(60 * s));
    lv_obj_remove_flag(c, LV_OBJ_FLAG_CLICKABLE);
    lv_obj_remove_flag(c, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_add_flag(c, LV_OBJ_FLAG_HIDDEN);
    const struct { int x, y, w, h; } parts[] = {{4, 34, 112, 24}, {14, 18, 44, 40}, {38, 4, 52, 52}, {72, 20, 40, 38}};
    for (const auto &p : parts) {
        lv_obj_t *b = blob(c, (int)(p.w * s), (int)(p.h * s), 0xFFFFFF, LV_OPA_40);
        lv_obj_set_pos(b, (int)(p.x * s), (int)(p.y * s));
        lv_obj_remove_flag(b, LV_OBJ_FLAG_HIDDEN);
    }
    return c;
}

void color_cloud(lv_obj_t *c, uint32_t color)
{
    for (uint32_t i = 0; i < lv_obj_get_child_count(c); i++)
        lv_obj_set_style_bg_color(lv_obj_get_child(c, i), lv_color_hex(color), 0);
}

Phase current_phase()
{
    if (!net_status().time_ok) return Phase::Day;
    time_t now = time(nullptr);
    struct tm t;
    localtime_r(&now, &t);
    const float h = t.tm_hour + t.tm_min / 60.f;
    if (h >= 6 && h < 11) return Phase::Morning;
    if (h >= 11 && h < 17) return Phase::Day;
    if (h >= 17 && h < 21) return Phase::Evening;
    return Phase::Night;
}

bool is(const char *w, const char *a) { return !std::strcmp(w, a); }

} // namespace

struct Sky {
    SkyLayout layout;
    lv_obj_t *screen;
    lv_obj_t *stars[N_STARS];
    lv_obj_t *sun, *rays[N_RAYS], *moon, *moon_shadow;
    lv_point_precise_t ray_pts[N_RAYS][2];
    lv_obj_t *clouds[N_CLOUDS];
    lv_obj_t *drops[N_DROPS];  // дождь: короткие линии
    lv_point_precise_t drop_pts[N_DROPS][2];
    lv_obj_t *flakes[N_DROPS]; // снег: точки
    lv_obj_t *fog[N_FOG];

    Phase phase = Phase::Night;
    bool show_stars, show_sun, show_moon, show_clouds, rainy, snowy, foggy;
    int sun_x = 180;
    int tick = 0;
    char shown_key[48] = "";
};


Sky *sky_build(lv_obj_t *scr, SkyLayout layout)
{
    Sky *s = new Sky();
    s->layout = layout;
    s->screen = scr;
    for (int i = 0; i < N_STARS; i++) s->stars[i] = blob(scr, i % 3 == 0 ? 4 : 3, i % 3 == 0 ? 4 : 3, 0xE6F0FF, LV_OPA_COVER);
    for (int i = 0; i < N_FOG; i++) s->fog[i] = blob(scr, 240, 32, 0xCDDCEE, (lv_opa_t)(26 + i * 8));
    for (int i = 0; i < N_RAYS; i++) {
        s->ray_pts[i][0] = s->ray_pts[i][1] = {0, 0};
        s->rays[i] = line(scr, s->ray_pts[i], 2, 0xFFE196, LV_OPA_60);
    }
    s->sun = blob(scr, 46, 46, 0xFFD76A, LV_OPA_70);
    s->moon = blob(scr, 48, 48, 0xE7EEFF, LV_OPA_70);
    s->moon_shadow = blob(scr, 40, 40, 0x05080E, LV_OPA_COVER);
    for (int i = 0; i < N_CLOUDS; i++) s->clouds[i] = make_cloud(scr, i == 0 ? 1.0f : i == 1 ? 0.8f : 0.6f);
    for (int i = 0; i < N_DROPS; i++) {
        s->drop_pts[i][0] = s->drop_pts[i][1] = {0, 0};
        s->drops[i] = line(scr, s->drop_pts[i], 2, 0xAACDFF, LV_OPA_50);
        s->flakes[i] = blob(scr, 4 + (i % 3) * 1, 4 + (i % 3) * 1, 0xEBF4FF, LV_OPA_70);
    }
    sky_update(s);
    return s;
}

void sky_update(Sky *s)
{
    HaEntity e;
    const char *w = home_get("weather.home_assistant", &e) ? e.state : "cloudy";
    const Phase p = current_phase();
    char key[48];
    std::snprintf(key, sizeof(key), "%d:%s", (int)p, w);
    if (!std::strcmp(key, s->shown_key)) return;
    std::snprintf(s->shown_key, sizeof(s->shown_key), "%s", key);
    s->phase = p;

    bool rainy = is(w, "rainy") || is(w, "pouring") || is(w, "lightning-rainy") || is(w, "snowy-rainy") || is(w, "lightning");
    s->snowy = is(w, "snowy") || is(w, "snowy-rainy");
    if (s->snowy) rainy = false; // снег с дождём — рисуем снег
    s->rainy = rainy;
    s->foggy = is(w, "fog");
    const bool clear = is(w, "clear") || is(w, "sunny") || is(w, "clear-night");
    const bool partly = is(w, "partlycloudy") || is(w, "partly_cloudy");
    const bool day = p == Phase::Day || p == Phase::Morning;
    s->show_stars = !day && !s->rainy && !s->snowy;
    s->show_sun = (clear || partly) && day;
    s->show_moon = (clear || partly) && !day;
    s->show_clouds = !clear;
    s->sun_x = clear ? s->layout.sun_x_clear : s->layout.sun_x_partly;
    const int sy = s->layout.sun_y;

    const SkyColors &c = COLORS[(int)p];
    lv_obj_set_style_bg_color(s->screen, lv_color_hex(c.bg), 0);
    lv_obj_set_style_bg_color(s->moon_shadow, lv_color_hex(c.bg), 0);
    lv_obj_set_style_bg_color(s->sun, lv_color_hex(c.sun), 0);
    for (int i = 0; i < N_CLOUDS; i++) color_cloud(s->clouds[i], mix_black(c.cloud, 200));

    for (int i = 0; i < N_STARS; i++) {
        show(s->stars[i], s->show_stars);
        if (s->show_stars) move_c(s->stars[i], (i * 53 + 17) % 350 + 5, (i * 37 + 11) % 150 + 70);
    }
    show(s->sun, s->show_sun);
    for (int i = 0; i < N_RAYS; i++) show(s->rays[i], s->show_sun);
    show(s->moon, s->show_moon);
    show(s->moon_shadow, s->show_moon);
    if (s->show_sun) move_c(s->sun, s->sun_x, sy);
    if (s->show_moon) { move_c(s->moon, s->sun_x, sy); move_c(s->moon_shadow, s->sun_x + 9, sy - 7); }
    for (int i = 0; i < N_CLOUDS; i++) show(s->clouds[i], s->show_clouds);
    for (int i = 0; i < N_DROPS; i++) { show(s->drops[i], s->rainy); show(s->flakes[i], s->snowy); }
    for (int i = 0; i < N_FOG; i++) show(s->fog[i], s->foggy);
    ESP_LOGI(TAG, "Небо: %s, %s", p == Phase::Morning ? "утро" : p == Phase::Day ? "день" : p == Phase::Evening ? "вечер" : "ночь", w);
}

void sky_frame(Sky *s, float t)
{
    s->tick++;
    // Звёзды мерцают — пореже (раз в 4 кадра) и всего 4 ступени яркости, чтобы не перерисовывать зря.
    if (s->show_stars && s->tick % 4 == 0) {
        for (int i = 0; i < N_STARS; i++) {
            const float tw = 0.35f + std::fabs(std::sin(t * 1.6f + i)) * 0.65f;
            const lv_opa_t opa = (lv_opa_t)(((int)(tw * 4)) * 255 / 4);
            if (lv_obj_get_style_bg_opa(s->stars[i], LV_PART_MAIN) != opa) lv_obj_set_style_bg_opa(s->stars[i], opa, 0);
        }
    }
    if (s->show_sun) {
        const int sx = s->sun_x, sy = s->layout.sun_y;
        for (int i = 0; i < N_RAYS; i++) {
            const float a = i / 8.f * 6.2832f + t * 0.35f;
            const lv_point_precise_t p0 = {sx + (int)std::lround(std::cos(a) * 30), sy + (int)std::lround(std::sin(a) * 30)};
            const lv_point_precise_t p1 = {sx + (int)std::lround(std::cos(a) * 42), sy + (int)std::lround(std::sin(a) * 42)};
            lv_point_precise_t *rp = s->ray_pts[i];
            if (p0.x != rp[0].x || p0.y != rp[0].y || p1.x != rp[1].x || p1.y != rp[1].y) {
                rp[0] = p0;
                rp[1] = p1;
                lv_line_set_points(s->rays[i], rp, 2);
            }
        }
    }
    if (s->show_clouds) {
        const float drift = std::fmod(t * 12, 420.f);
        const int ys[] = {158, 136, 176};
        const float offs[] = {0, 210, 320};
        for (int i = 0; i < N_CLOUDS; i++) {
            const int x = -140 + (int)std::fmod(drift + offs[i], 420.f);
            const int y = ys[i] - lv_obj_get_height(s->clouds[i]) / 2;
            if (lv_obj_get_x(s->clouds[i]) != x || lv_obj_get_y(s->clouds[i]) != y) lv_obj_set_pos(s->clouds[i], x, y);
        }
    }
    if (s->rainy) {
        for (int i = 0; i < N_DROPS; i++) {
            const int x = (int)std::fmod(i * 37 + std::fmod(t * 60, 40.f), 360.f);
            const int y = (int)std::fmod(i * 53 + t * 220, 300.f) + 70;
            s->drop_pts[i][0] = {x, y};
            s->drop_pts[i][1] = {x - 3, y + 12};
            lv_line_set_points(s->drops[i], s->drop_pts[i], 2);
        }
    }
    if (s->snowy) {
        for (int i = 0; i < N_DROPS; i++) {
            const int x = (int)std::fmod(i * 41 + std::sin(t * 0.8f + i) * 18 + 360, 360.f);
            const int y = (int)std::fmod(i * 47 + t * 55, 300.f) + 70;
            move_c(s->flakes[i], x, y);
        }
    }
    if (s->foggy) {
        for (int i = 0; i < N_FOG; i++) {
            const int y = 130 + i * 34 + (int)std::lround(std::sin(t * 0.6f + i) * 6);
            const int x = (int)std::fmod(t * 16 + i * 90, 460.f) - 60;
            move_c(s->fog[i], x, y);
        }
    }
}
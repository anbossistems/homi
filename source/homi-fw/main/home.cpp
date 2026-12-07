#include "home.h"

#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <ctime>

#include "esp_log.h"
#include "homi_config.h"
#include "net.h"

namespace {

const char *TAG = "home";

// ---------- дом (сущности — SPEC.md §5) ----------

const Device ZAL[] = {
    {"Свет", "light.zal_zal_switch_1", Kind::Light},
    {"Кондиционер", "climate.zal_konditsioner", Kind::Climate},
    {"Телевизор", "media_player.zal_televizor", Kind::Tv},
    {"Станция Мини", HOMI_STATION_ZAL, Kind::Station},
};
const Device KUHNIA[] = {
    // Люстра — три лампы, но в HA это одна общая сущность; отдельные лампочки не показываем.
    {"Люстра", "light.kukhnia_liustra_2", Kind::Light, true},
};
const Device SPALNIA[] = {
    {"Люстра", "light.spalnia_spalnia_liustra_switch_1", Kind::Light},
    {"Фонарик 1", "light.spalnia_fonarik_1_switch_1", Kind::Light},
    {"Фонарик 2", "light.spalnia_fonarik_2_switch_1", Kind::Light},
    {"Кондиционер", "climate.spalnia_konditsioner", Kind::Climate},
    {"Телевизор", "media_player.spalnia_televizor", Kind::Tv},
    {"Станция Макс", HOMI_STATION_SPALNIA, Kind::Station},
};
const Device SU[] = {
    {"Свет", "light.s_u_tualet_switch_1", Kind::Light},
    {"Движение", "binary_sensor.motion_sensor_motion", Kind::Motion},
};
const Device PRIHOZHAIA[] = {
    {"Свет", "light.prikhozhaia_prikhozhaia_switch_1", Kind::Light},
    {"Движение", "binary_sensor.pir_motion_sensor_motion", Kind::Motion}, // датчик в прихожей (не на кухне, как было в SPEC)
};
// Сводные «комнаты» внизу списка.
const Device ALL_LIGHT[] = {
    {"Зал", "light.zal_zal_switch_1", Kind::Light},
    {"Кухня: люстра", "light.kukhnia_liustra_2", Kind::Light, true},
    {"Спальня: люстра", "light.spalnia_spalnia_liustra_switch_1", Kind::Light},
    {"Спальня: фонарик 1", "light.spalnia_fonarik_1_switch_1", Kind::Light},
    {"Спальня: фонарик 2", "light.spalnia_fonarik_2_switch_1", Kind::Light},
    {"С/У", "light.s_u_tualet_switch_1", Kind::Light},
    {"Прихожая", "light.prikhozhaia_prikhozhaia_switch_1", Kind::Light},
};
const Device CLIMATE[] = {
    {"Зал: кондиционер", "climate.zal_konditsioner", Kind::Climate},
    {"Спальня: кондиционер", "climate.spalnia_konditsioner", Kind::Climate},
    {"Температура: зал", "sensor.zal_ik_pult_s_datchikom_temperatura", Kind::Sensor},
    {"Температура: спальня", "sensor.spalnia_ik_pult_s_datchikom_temperatura", Kind::Sensor},
    {"Влажность: зал", "sensor.zal_ik_pult_s_datchikom_vlazhnost", Kind::Sensor},
    {"Влажность: спальня", "sensor.spalnia_ik_pult_s_datchikom_vlazhnost", Kind::Sensor},
    {"Погода", "weather.home_assistant", Kind::Weather},
};

#define N(a) (int)(sizeof(a) / sizeof(a[0]))

} // namespace

const Room ROOMS[] = {
    {"Зал", ZAL, N(ZAL), "sensor.zal_ik_pult_s_datchikom_temperatura", "sensor.zal_ik_pult_s_datchikom_vlazhnost"},
    {"Кухня", KUHNIA, N(KUHNIA), nullptr, nullptr},
    {"Спальня", SPALNIA, N(SPALNIA), "sensor.spalnia_ik_pult_s_datchikom_temperatura", "sensor.spalnia_ik_pult_s_datchikom_vlazhnost"},
    {"С/У", SU, N(SU), nullptr, nullptr},
    {"Прихожая", PRIHOZHAIA, N(PRIHOZHAIA), nullptr, nullptr},
    {"Весь свет", ALL_LIGHT, N(ALL_LIGHT), nullptr, nullptr},
    {"Климат", CLIMATE, N(CLIMATE), nullptr, nullptr},
};
const int N_ROOMS = N(ROOMS);

namespace {

constexpr int MAX_IDS = 32;
const char *ids[MAX_IDS];
int n_ids = 0;

void add_id(const char *e)
{
    if (!e) return;
    for (int i = 0; i < n_ids; i++)
        if (!std::strcmp(ids[i], e)) return;
    if (n_ids < MAX_IDS) ids[n_ids++] = e;
    else ESP_LOGE(TAG, "Слишком много сущностей, %s пропущена", e);
}

int index_of(const char *e)
{
    for (int i = 0; i < n_ids; i++)
        if (!std::strcmp(ids[i], e)) return i;
    return -1;
}

bool unavailable(const HaEntity &e)
{
    return !std::strcmp(e.state, "unavailable") || !std::strcmp(e.state, "unknown");
}

bool is_on(Kind k, const HaEntity &e)
{
    if (unavailable(e)) return false;
    switch (k) {
    case Kind::Light: return !std::strcmp(e.state, "on");
    case Kind::Climate: return std::strcmp(e.state, "off") != 0;
    case Kind::Tv:
    case Kind::Station: return std::strcmp(e.state, "off") != 0 && std::strcmp(e.state, "standby") != 0;
    case Kind::Motion: return !std::strcmp(e.state, "on");
    default: return false;
    }
}

// «только что», «12 мин назад», «3 ч назад», «вчера» — сколько прошло с last_changed. Пусто — неизвестно.
void ago(double changed, char *out, size_t len)
{
    out[0] = 0;
    if (changed <= 0 || !net_status().time_ok) return;
    const long s = (long)(time(nullptr) - (time_t)changed);
    if (s < 0) return;
    if (s < 60) std::snprintf(out, len, "только что");
    else if (s < 3600) std::snprintf(out, len, "%ld мин назад", s / 60);
    else if (s < 86400) std::snprintf(out, len, "%ld ч назад", s / 3600);
    else std::snprintf(out, len, "%ld дн назад", s / 86400);
}

const char *weather_ru(const char *s)
{
    static const struct { const char *en, *ru; } map[] = {
        {"clear-night", "ясно"}, {"sunny", "солнечно"}, {"partlycloudy", "переменная облачность"},
        {"cloudy", "облачно"}, {"fog", "туман"}, {"rainy", "дождь"}, {"pouring", "ливень"},
        {"snowy", "снег"}, {"snowy-rainy", "снег с дождём"}, {"hail", "град"},
        {"lightning", "гроза"}, {"lightning-rainy", "гроза"}, {"windy", "ветер"},
        {"windy-variant", "ветер"}, {"exceptional", "необычная погода"},
    };
    for (const auto &m : map)
        if (!std::strcmp(s, m.en)) return m.ru;
    return s;
}

const char *hvac_ru(const char *s)
{
    if (!std::strcmp(s, "cool")) return "охлаждение";
    if (!std::strcmp(s, "heat")) return "обогрев";
    if (!std::strcmp(s, "dry")) return "осушение";
    if (!std::strcmp(s, "fan_only")) return "вентилятор";
    if (!std::strcmp(s, "auto") || !std::strcmp(s, "heat_cool")) return "авто";
    return s;
}

// Добавляет к строке часть через « · ».
void append(char *out, size_t len, const char *part)
{
    if (!part[0]) return;
    const size_t n = std::strlen(out);
    std::snprintf(out + n, len - n, "%s%s", n ? " · " : "", part);
}

// Значение датчика без лишних нулей: «26», «26.2».
bool sensor_value(const char *entity, float *v)
{
    HaEntity e;
    if (!entity || !home_get(entity, &e) || unavailable(e)) return false;
    char *end = nullptr;
    *v = std::strtof(e.state, &end);
    return end != e.state;
}

} // namespace

void home_start()
{
    for (int r = 0; r < N_ROOMS; r++) {
        for (int i = 0; i < ROOMS[r].count; i++) add_id(ROOMS[r].devices[i].entity);
        add_id(ROOMS[r].temp_entity);
        add_id(ROOMS[r].hum_entity);
    }
    ESP_LOGI(TAG, "Сущностей HA: %d", n_ids);
    ha_start(ids, n_ids);
}

bool home_get(const char *entity, HaEntity *out)
{
    const int i = index_of(entity);
    return i >= 0 && ha_entity(i, out);
}

void home_describe(const Device &d, char *out, size_t len, bool *on)
{
    *on = false;
    HaEntity e;
    if (!home_get(d.entity, &e)) {
        std::snprintf(out, len, "%s", ha_state() == HaState::Online ? "нет данных" : "—");
        return;
    }
    if (unavailable(e)) {
        std::snprintf(out, len, "недоступно");
        return;
    }
    *on = is_on(d.kind, e);
    const bool off = !std::strcmp(e.state, "off");
    switch (d.kind) {
    case Kind::Light:
        if (*on && e.brightness >= 0) std::snprintf(out, len, "вкл · %d %%", (e.brightness * 100 + 127) / 255);
        else std::snprintf(out, len, "%s", *on ? "вкл" : "выкл");
        break;
    case Kind::Climate:
        if (off && !std::isnan(e.cur_temp)) std::snprintf(out, len, "выкл · в комнате %.0f°", e.cur_temp);
        else if (off) std::snprintf(out, len, "выкл");
        else if (!std::isnan(e.temp)) std::snprintf(out, len, "%s · %.0f°", hvac_ru(e.state), e.temp);
        else std::snprintf(out, len, "%s", hvac_ru(e.state));
        break;
    case Kind::Tv:
    case Kind::Station:
        if (!std::strcmp(e.state, "playing")) std::snprintf(out, len, "%s", e.title[0] ? e.title : "играет");
        else if (!std::strcmp(e.state, "paused")) std::snprintf(out, len, "пауза%s%s", e.title[0] ? " · " : "", e.title);
        else std::snprintf(out, len, "%s", *on ? "вкл" : "выкл");
        break;
    case Kind::Sensor:
        std::snprintf(out, len, "%s%s%s", e.state, !std::strcmp(e.unit, "°C") ? "°" : (e.unit[0] ? " " : ""),
                      !std::strcmp(e.unit, "°C") ? "" : e.unit);
        break;
    case Kind::Weather:
        if (!std::isnan(e.temp)) std::snprintf(out, len, "%s · %.0f°", weather_ru(e.state), e.temp);
        else std::snprintf(out, len, "%s", weather_ru(e.state));
        break;
    case Kind::Motion: {
        char when[24];
        ago(e.changed, when, sizeof(when));
        if (*on) std::snprintf(out, len, "есть движение");
        else if (when[0]) std::snprintf(out, len, "нет · было %s", when);
        else std::snprintf(out, len, "нет движения");
        break;
    }
    }
}

void home_room_climate(const Room &r, char *out, size_t len)
{
    out[0] = 0;
    float v;
    char part[24];
    if (sensor_value(r.temp_entity, &v)) { std::snprintf(part, sizeof(part), "%.0f°", v); append(out, len, part); }
    if (sensor_value(r.hum_entity, &v)) { std::snprintf(part, sizeof(part), "%.0f %%", v); append(out, len, part); }
}

void home_room_summary(const Room &r, char *out, size_t len, bool *any_on)
{
    out[0] = 0;
    *any_on = false;
    int lights = 0, lights_on = 0, climate = 0, climate_on = 0, media_on = 0, motion_on = 0;
    for (int i = 0; i < r.count; i++) {
        const Device &d = r.devices[i];
        HaEntity e;
        const bool known = home_get(d.entity, &e);
        const bool on = known && is_on(d.kind, e);
        if (d.kind == Kind::Light) { lights++; lights_on += on; }
        else if (d.kind == Kind::Climate) { climate++; climate_on += on; }
        else if (d.kind == Kind::Tv || d.kind == Kind::Station) media_on += on && !std::strcmp(e.state, "playing");
        else if (d.kind == Kind::Motion) motion_on += on;
        *any_on |= on && d.kind == Kind::Light;
    }
    char part[48];
    if (lights == 1) append(out, len, lights_on ? "свет горит" : "свет выкл");
    else if (lights > 1) {
        if (lights_on) std::snprintf(part, sizeof(part), "горит %d из %d", lights_on, lights);
        else std::snprintf(part, sizeof(part), "свет выкл");
        append(out, len, part);
    }
    if (climate && !lights) {
        if (climate_on) std::snprintf(part, sizeof(part), "работает %d из %d", climate_on, climate);
        else std::snprintf(part, sizeof(part), "кондиционеры выкл");
        append(out, len, part);
    } else if (climate_on) {
        append(out, len, "кондиционер вкл");
    }
    if (media_on) append(out, len, "играет музыка");
    if (motion_on) append(out, len, "движение");
    home_room_climate(r, part, sizeof(part));
    append(out, len, part);
}

const char *home_hvac_ru(const char *mode) { return hvac_ru(mode); }

void home_weather(char *out, size_t len)
{
    out[0] = 0;
    HaEntity e;
    if (!home_get("weather.home_assistant", &e) || unavailable(e)) return;
    if (std::isnan(e.temp)) { std::snprintf(out, len, "%s", weather_ru(e.state)); return; }
    const int t = (int)std::lround(e.temp);
    // Минус — короткое тире: «−» (U+2212) в шрифте нет, а дефис выглядит мелко.
    std::snprintf(out, len, "%s · %s%d°", weather_ru(e.state), t < 0 ? "–" : "", t < 0 ? -t : t);
}

// «Зал» → «зал»: первая буква кириллицы — 2 байта UTF-8, строчную берём из той же таблицы.
void lower_first(char *s)
{
    if ((unsigned char)s[0] == 0xD0 && (unsigned char)s[1] >= 0x90 && (unsigned char)s[1] <= 0xAF) {
        const unsigned c = (unsigned char)s[1] + 0x20; // А–Я → а–я (п…я переходят в 0xD1 0x80…)
        if (c <= 0xBF) s[1] = (char)c;
        else { s[0] = (char)0xD1; s[1] = (char)(c - 0x40); }
    }
}

void home_temps(char *out, size_t len)
{
    out[0] = 0;
    char part[32];
    for (int r = 0; r < N_ROOMS; r++) {
        float v;
        if (!sensor_value(ROOMS[r].temp_entity, &v)) continue;
        std::snprintf(part, sizeof(part), "%s %.0f°", ROOMS[r].name, v);
        lower_first(part);
        append(out, len, part);
    }
}

void home_motion(char *out, size_t len)
{
    out[0] = 0;
    char rooms[96] = "", part[32];
    for (int r = 0; r < N_ROOMS; r++) {
        for (int i = 0; i < ROOMS[r].count; i++) {
            const Device &d = ROOMS[r].devices[i];
            HaEntity e;
            if (d.kind != Kind::Motion || !home_get(d.entity, &e) || !is_on(d.kind, e)) continue;
            std::snprintf(part, sizeof(part), "%s", ROOMS[r].name);
            lower_first(part);
            const size_t n = std::strlen(rooms);
            std::snprintf(rooms + n, sizeof(rooms) - n, "%s%s", n ? ", " : "", part);
        }
    }
    if (rooms[0]) std::snprintf(out, len, "движение: %s", rooms);
}

const char *home_fan_ru(const char *f)
{
    if (!std::strcmp(f, "auto")) return "авто";
    if (!std::strcmp(f, "low")) return "низкая";
    if (!std::strcmp(f, "medium") || !std::strcmp(f, "middle")) return "средняя";
    if (!std::strcmp(f, "high")) return "высокая";
    if (!std::strcmp(f, "quiet")) return "тихая";
    return f;
}

bool home_tap(const Device &d)
{
    switch (d.kind) {
    case Kind::Light: return ha_call("light", "toggle", d.entity);
    case Kind::Climate: return ha_call("climate", "toggle", d.entity);
    case Kind::Tv: return ha_call("media_player", "toggle", d.entity);
    // У Станции turn_on включает следующий трек — поэтому play/pause.
    case Kind::Station: return ha_call("media_player", "media_play_pause", d.entity);
    default: return false;
    }
}

#pragma once
// Модель дома: комнаты, устройства, сущности HA и человеческие тексты состояний.
// Здесь нет LVGL — экраны берут отсюда данные и отдают сюда нажатия.
#include <cstddef>
#include "ha.h"

enum class Kind { Light, Climate, Tv, Station, Sensor, Weather, Motion };

struct Device {
    const char *name;
    const char *entity;
    Kind kind;
    bool dimmable = false; // свет с яркостью — открывает пульт с кольцом вместо простого переключения
};

struct Room {
    const char *name;
    const Device *devices;
    int count;
    const char *temp_entity; // nullptr — нет датчика
    const char *hum_entity;
};

extern const Room ROOMS[];
extern const int N_ROOMS;

// Подписывает HA на все сущности из ROOMS (вызывать один раз при старте).
void home_start();

// Снимок сущности; false — HA ещё ничего не прислал.
bool home_get(const char *entity, HaEntity *out);

// Текст состояния устройства («вкл · 80 %», «охлаждение · 24°») и горит ли индикатор.
void home_describe(const Device &d, char *out, size_t len, bool *on);

// Сводка комнаты для списка комнат («свет: горит 2 из 3 · 26° · 45 %») и горит ли в ней что-то.
void home_room_summary(const Room &r, char *out, size_t len, bool *any_on);

// Заголовок комнаты: «26° · 45 %» или пусто.
void home_room_climate(const Room &r, char *out, size_t len);

// Заставка: «ясно · –18°» (пусто — HA ещё не прислал) и «зал 25° · спальня 24°».
void home_weather(char *out, size_t len);
void home_temps(char *out, size_t len);
// «движение: прихожая, с/у» — где датчики видят движение прямо сейчас; пусто — нигде.
void home_motion(char *out, size_t len);

// Русские названия режимов климата и скоростей вентилятора.
const char *home_hvac_ru(const char *mode);
const char *home_fan_ru(const char *fan);

// Нажатие на строку устройства: переключить. Возвращает false, если у устройства нет действия.
bool home_tap(const Device &d);

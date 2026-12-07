#pragma once
// Питание и подсветка (этап 5): яркость, ночной режим, гашение по бездействию, батарея.
// Все функции — из потока LVGL (под замком дисплея), кроме power_start.
#include <cstdint>

struct Battery {
    bool ok;          // датчик ответил
    int percent;      // 0–100, по напряжению (SOC датчика не откалиброван — SPEC §2)
    int voltage_mv;
    int current_ma;   // > 0 — заряжается
    bool charging;
};

// Читает настройки из NVS и выставляет яркость. Вызывать до bsp_display_show().
void power_start();

// Раз в ~250 мс: бездействие → тусклее → погасить; касание при погашенном экране — разбудить.
// Возвращает true, если экран только что проснулся (касание уже «съедено» и не нажмёт кнопку).
bool power_tick();

// Погасить сейчас (долгое нажатие BOOT) / разбудить (кнопка BOOT).
void power_screen_off();
void power_wake();
bool power_screen_is_off();

// Режим экрана: Auto — ночь по часам (23:00–07:00), Day — всегда как днём,
// Now — ночь прямо сейчас и до ближайших 07:00, потом сам возвращается в Auto.
enum class NightMode { Auto, Day, Now };

// Действует ли сейчас ночь (с учётом режима): яркость 8 %, гаснет через 30 с.
bool power_is_night();
// Ночь ли по часам (23:00–07:00), без учёта режима.
bool power_clock_night();

// Дневная яркость 5–100 % и режим экрана — сохраняются в NVS.
int power_brightness();
void power_set_brightness(int percent, bool save);
NightMode power_night_mode();
void power_set_night_mode(NightMode m);

// Последний замер батареи (обновляется раз в 10 с).
Battery power_battery();

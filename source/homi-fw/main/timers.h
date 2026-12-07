#pragma once
// Таймер (обратный отсчёт) и будильник (каждый день в HH:MM, настройки в NVS).
// Звонок показывается поверх любого экрана (lv_layer_top) и будит погашенный экран.
// Все функции — из потока LVGL.
#include <cstddef>
#include "lvgl.h"

void timers_start();
// Раз в секунду: отсчёт, проверка будильника, звонок.
void timers_tick();

// Экраны настройки (ui.cpp создаёт экран со своим обработчиком жестов, мы наполняем).
void timers_build_timer(lv_obj_t *scr);
void timers_build_alarm(lv_obj_t *scr);

// Строки в списке комнат: «идёт · 04:12», «07:30 · вкл»; on — точка горит.
void timers_timer_summary(char *out, size_t len, bool *on);
void timers_alarm_summary(char *out, size_t len, bool *on);
// Для заставки: «таймер 04:12» или пусто.
void timers_saver_line(char *out, size_t len);

// Звонит ли сейчас; остановить (кнопка BOOT).
bool timers_ringing();
void timers_stop_ring();

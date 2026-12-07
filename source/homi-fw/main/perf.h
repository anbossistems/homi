#pragma once
// Замер скорости отрисовки LVGL: кадры в секунду и время кадра.
#include <stdint.h>
#include "lvgl.h"

struct PerfStats {
    uint32_t fps;          // кадров за последнюю секунду
    uint32_t avg_frame_us; // среднее время кадра (отрисовка + отправка), мкс
    uint32_t max_frame_us; // худший кадр за секунду, мкс
    uint32_t wait_us;      // из среднего кадра: ожидание, пока экран примет прошлую полосу, мкс
    uint32_t flush_us;     // из среднего кадра: вызов flush (перестановка байтов + запуск DMA), мкс
    uint32_t strips;       // полос на кадр
};

// Подписывается на события дисплея. Вызывать под замком LVGL.
void perf_init(lv_display_t *disp);
// Итоги прошлой секунды (обновляются раз в секунду).
PerfStats perf_last();

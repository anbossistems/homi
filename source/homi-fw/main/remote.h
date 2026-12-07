#pragma once
// Пульты устройств (этап 4): кондиционер, телевизор, люстра с яркостью. Экран создаёт ui.cpp, пульт наполняет его.
#include "home.h"
#include "lvgl.h"

// Есть ли у устройства свой пульт (иначе нажатие просто переключает).
bool remote_supported(const Device &d);
// Что вызвать, когда пульт сам распознал свайп «назад» (медленный, который LVGL жестом не считает).
void remote_set_back(void (*cb)());
// Построить пульт на готовом пустом экране scr. Возвращает false, если пульта нет.
bool remote_build(lv_obj_t *scr, const Room &room, const Device &d);
// Обновить из HA (вызывать при смене ha_generation и раз в ~150 мс).
void remote_refresh();
// Палец сейчас ведёт кольцо пульта — такой жест не «назад».
bool remote_dragging();
// Экран пульта удаляется — забыть указатели.
void remote_close();

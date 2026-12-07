#include "perf.h"
#include "esp_timer.h"

namespace {

int64_t frame_start_us = 0;
int64_t wait_start_us = 0;
int64_t flush_start_us = 0;
uint32_t frames = 0;
uint64_t frame_sum_us = 0;
uint32_t frame_max_us = 0;
uint64_t wait_sum_us = 0;   // ожидание передачи — только внутри кадров
uint64_t flush_sum_us = 0;  // время в flush_cb — только внутри кадров
uint32_t strips_sum = 0;
PerfStats last{};

inline bool in_frame() { return frame_start_us != 0; }

void on_refr_start(lv_event_t *) { frame_start_us = esp_timer_get_time(); }

void on_refr_ready(lv_event_t *)
{
    if (!in_frame()) return;
    const uint32_t dt = (uint32_t)(esp_timer_get_time() - frame_start_us);
    frame_start_us = 0;
    frames++;
    frame_sum_us += dt;
    if (dt > frame_max_us) frame_max_us = dt;
}

void on_wait_start(lv_event_t *) { wait_start_us = esp_timer_get_time(); }
void on_wait_finish(lv_event_t *)
{
    if (in_frame() && wait_start_us) wait_sum_us += esp_timer_get_time() - wait_start_us;
    wait_start_us = 0;
}

void on_flush_start(lv_event_t *) { flush_start_us = esp_timer_get_time(); }
void on_flush_finish(lv_event_t *)
{
    if (in_frame() && flush_start_us) {
        flush_sum_us += esp_timer_get_time() - flush_start_us;
        strips_sum++;
    }
    flush_start_us = 0;
}

void on_second(lv_timer_t *)
{
    last.fps = frames;
    last.avg_frame_us = frames ? (uint32_t)(frame_sum_us / frames) : 0;
    last.max_frame_us = frame_max_us;
    last.wait_us = frames ? (uint32_t)(wait_sum_us / frames) : 0;
    last.flush_us = frames ? (uint32_t)(flush_sum_us / frames) : 0;
    last.strips = frames ? strips_sum / frames : 0;
    frames = 0;
    frame_sum_us = 0;
    frame_max_us = 0;
    wait_sum_us = 0;
    flush_sum_us = 0;
    strips_sum = 0;
}

} // namespace

void perf_init(lv_display_t *disp)
{
    // RENDER_START/READY приходят только когда есть что перерисовать (простой не считается).
    lv_display_add_event_cb(disp, on_refr_start, LV_EVENT_RENDER_START, nullptr);
    lv_display_add_event_cb(disp, on_refr_ready, LV_EVENT_RENDER_READY, nullptr);
    // Разбивка кадра: ожидание экрана и вызов flush; остальное — рисование.
    lv_display_add_event_cb(disp, on_wait_start, LV_EVENT_FLUSH_WAIT_START, nullptr);
    lv_display_add_event_cb(disp, on_wait_finish, LV_EVENT_FLUSH_WAIT_FINISH, nullptr);
    lv_display_add_event_cb(disp, on_flush_start, LV_EVENT_FLUSH_START, nullptr);
    lv_display_add_event_cb(disp, on_flush_finish, LV_EVENT_FLUSH_FINISH, nullptr);
    lv_timer_create(on_second, 1000, nullptr);
}

PerfStats perf_last() { return last; }

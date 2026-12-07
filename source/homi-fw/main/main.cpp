// Хоми — собственная прошивка панели Waveshare ESP32-S3-Touch-LCD-1.85B.
// Этап 4: экраны дома (комнаты → комната → пульт) поверх сети и клиента Home Assistant. План — SPEC.md.
#include "bsp/esp-bsp.h"
#include "esp_heap_caps.h"
#include "esp_log.h"
#include "net.h"
#include "nvs_flash.h"
#include "rate.h"
#include "ui.h"

static const char *TAG = "homi";

// Сколько осталось внутренней памяти (она общая для кода в IRAM, данных, стеков задач, буферов экрана и DMA).
static void log_mem(const char *stage)
{
    ESP_LOGI(TAG, "Память [%s]: внутр. %u (блок %u), PSRAM %u", stage,
             (unsigned)heap_caps_get_free_size(MALLOC_CAP_INTERNAL),
             (unsigned)heap_caps_get_largest_free_block(MALLOC_CAP_INTERNAL),
             (unsigned)heap_caps_get_free_size(MALLOC_CAP_SPIRAM));
}

extern "C" void app_main(void)
{
    ESP_LOGI(TAG, "Хоми: старт, этап 4");
    log_mem("старт");
    // Вместо bsp_init(): те же шаги по одному, с замером памяти. Не поднимаем то, что пока не нужно:
    // аудио (будильник/голос — позже), SD-карту (её нет) и кнопку BOOT через iot_button (опрашиваем сами).
    ESP_ERROR_CHECK(bsp_display_brightness_init());
    ESP_ERROR_CHECK(nvs_flash_init());
    log_mem("nvs");
    if (!bsp_display_start()) { ESP_LOGE(TAG, "Экран не запустился"); return; }
    log_mem("экран");
    if (bsp_rtc_init() != ESP_OK) ESP_LOGW(TAG, "Часы PCF85063 не ответили");
    if (bsp_imu_init() != ESP_OK) ESP_LOGW(TAG, "Гироскоп QMI8658 не ответил");
    if (bsp_battery_init() != ESP_OK) ESP_LOGW(TAG, "Датчик батареи BQ27220 не ответил");
    log_mem("часы, гироскоп, батарея");
    ESP_ERROR_CHECK(bsp_wifi_init());
    log_mem("Wi-Fi драйвер");
    net_start();
    log_mem("после net_start");

    if (!bsp_display_lock(UINT32_MAX)) return;
    ui_start();
    bsp_display_unlock();
    log_mem("после ui_start");

    ESP_ERROR_CHECK(bsp_display_show());
    log_mem("после display_show");
    rate_start(); // курс доллара Нацбанка РК — фоновая задача, ждёт сеть сама
    log_mem("после rate_start");
    heap_caps_print_heap_info(MALLOC_CAP_INTERNAL);
}

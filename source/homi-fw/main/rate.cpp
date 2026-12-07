#include "rate.h"

#include <cstdio>
#include <cstdlib>
#include <cstring>

#include "esp_crt_bundle.h"
#include "esp_heap_caps.h"
#include "esp_http_client.h"
#include "esp_log.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "net.h"

namespace {

const char *TAG = "rate";
const char *URL = "https://nationalbank.kz/rss/rates_all.xml";
constexpr size_t BUF_CAP = 48 * 1024;           // ответ ~17 КБ; буфер в PSRAM
constexpr uint32_t EVERY_MS = 60 * 60 * 1000;   // раз в час
constexpr uint32_t RETRY_MS = 2 * 60 * 1000;    // после ошибки — через 2 мин

portMUX_TYPE lock = portMUX_INITIALIZER_UNLOCKED;
Rate current;

char *buf;
size_t len;

esp_err_t on_http(esp_http_client_event_t *e)
{
    if (e->event_id == HTTP_EVENT_ON_DATA && len + e->data_len < BUF_CAP) {
        std::memcpy(buf + len, e->data, e->data_len);
        len += e->data_len;
        buf[len] = 0;
    }
    return ESP_OK;
}

// Число внутри <tag>…</tag> после позиции from.
bool tag_value(const char *from, const char *tag, float *out)
{
    char open[24];
    std::snprintf(open, sizeof(open), "<%s>", tag);
    const char *p = std::strstr(from, open);
    if (!p) return false;
    p += std::strlen(open);
    char *end;
    *out = std::strtof(p, &end);
    return end != p;
}

bool fetch()
{
    len = 0;
    buf[0] = 0;
    esp_http_client_config_t cfg = {};
    cfg.url = URL;
    cfg.crt_bundle_attach = esp_crt_bundle_attach;
    cfg.event_handler = on_http;
    cfg.timeout_ms = 15000;
    esp_http_client_handle_t c = esp_http_client_init(&cfg);
    if (!c) return false;
    const esp_err_t err = esp_http_client_perform(c);
    const int status = esp_http_client_get_status_code(c);
    esp_http_client_cleanup(c);
    if (err != ESP_OK || status != 200) {
        ESP_LOGW(TAG, "Курс: ошибка %s, HTTP %d, внутр. свободно %u", esp_err_to_name(err), status,
                 (unsigned)heap_caps_get_free_size(MALLOC_CAP_INTERNAL));
        return false;
    }
    // <item><title>USD</title><pubDate>…</pubDate><description>459.1</description>…<change>0.00</change>
    const char *item = std::strstr(buf, "<title>USD</title>");
    Rate r;
    if (!item || !tag_value(item, "description", &r.usd) || r.usd <= 0) {
        ESP_LOGW(TAG, "Курс: USD не найден в ответе (%u байт)", (unsigned)len);
        return false;
    }
    tag_value(item, "change", &r.change);
    r.ok = true;
    portENTER_CRITICAL(&lock);
    current = r;
    portEXIT_CRITICAL(&lock);
    ESP_LOGI(TAG, "Курс Нацбанка: $ = %.2f ₸ (%+.2f), ответ %u байт, внутр. свободно %u", r.usd, r.change, (unsigned)len,
             (unsigned)heap_caps_get_free_size(MALLOC_CAP_INTERNAL));
    return true;
}

void rate_task(void *)
{
    for (;;) {
        while (net_status().state != NetState::Online) vTaskDelay(pdMS_TO_TICKS(2000));
        const bool ok = fetch();
        vTaskDelay(pdMS_TO_TICKS(ok ? EVERY_MS : RETRY_MS));
    }
}

} // namespace

void rate_start()
{
    buf = (char *)heap_caps_malloc(BUF_CAP, MALLOC_CAP_SPIRAM);
    if (!buf) { ESP_LOGE(TAG, "Нет памяти под буфер курса"); return; }
    // Стек в PSRAM: TLS-рукопожатию нужен большой стек, внутренней памяти мало.
    if (xTaskCreatePinnedToCoreWithCaps(rate_task, "rate", 8192, nullptr, 2, nullptr, 0, MALLOC_CAP_SPIRAM) != pdPASS)
        ESP_LOGE(TAG, "Задача курса не создана");
}

Rate rate_get()
{
    portENTER_CRITICAL(&lock);
    const Rate r = current;
    portEXIT_CRITICAL(&lock);
    return r;
}

#include "net.h"

#include <cstdio>
#include <cstring>
#include <ctime>
#include <sys/time.h>

#include "bsp/esp-bsp.h"
#include "esp_event.h"
#include "esp_http_server.h"
#include "esp_log.h"
#include "esp_netif.h"
#include "esp_netif_sntp.h"
#include "esp_ota_ops.h"
#include "esp_random.h"
#include "esp_system.h"
#include "esp_timer.h"
#include "esp_wifi.h"
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"
#include "nvs.h"
#include "ha.h"
#include "cJSON.h"

namespace {

const char *TAG = "net";
const char *NVS_NS = "net";
const char *TZ = "<+05>-5";                 // Астана, UTC+5
constexpr uint32_t SETUP_AFTER_MS = 30000;  // нет связи столько времени → поднять точку доступа
constexpr uint32_t ROLLBACK_AFTER_MS = 120000; // новая прошивка не вышла в сеть → перезагрузка и откат

SemaphoreHandle_t lock;
NetStatus st{};
char wifi_pass[65] = {};
bool have_creds = false;
bool sntp_started = false;
bool pending_verify = false; // прошивка после OTA ещё не подтверждена
int64_t boot_us = 0;
httpd_handle_t http = nullptr;

struct Lock {
    Lock() { xSemaphoreTake(lock, portMAX_DELAY); }
    ~Lock() { xSemaphoreGive(lock); }
};

// Копирует строку в поле фиксированной длины (поля Wi-Fi не обязаны заканчиваться нулём).
template <size_t N> void copy_field(uint8_t (&dst)[N], const char *src)
{
    std::memset(dst, 0, N);
    for (size_t i = 0; i < N && src[i]; i++) dst[i] = (uint8_t)src[i];
}

// ---------- NVS ----------

void nvs_get(nvs_handle_t h, const char *key, char *out, size_t len)
{
    size_t n = len;
    if (nvs_get_str(h, key, out, &n) != ESP_OK) out[0] = 0;
}

void random_digits(char *out, int n)
{
    for (int i = 0; i < n; i++) out[i] = '0' + esp_random() % 10;
    out[n] = 0;
}

void load_settings()
{
    nvs_handle_t h;
    ESP_ERROR_CHECK(nvs_open(NVS_NS, NVS_READWRITE, &h));
    nvs_get(h, "ssid", st.ssid, sizeof(st.ssid));
    nvs_get(h, "pass", wifi_pass, sizeof(wifi_pass));
    nvs_get(h, "ap_pass", st.ap_pass, sizeof(st.ap_pass));
    nvs_get(h, "key", st.key, sizeof(st.key));
    // Пароль точки доступа и ключ создаются один раз и дальше не меняются.
    if (!st.ap_pass[0]) { random_digits(st.ap_pass, 8); nvs_set_str(h, "ap_pass", st.ap_pass); }
    if (!st.key[0]) { random_digits(st.key, 6); nvs_set_str(h, "key", st.key); }
    nvs_commit(h);
    nvs_close(h);
    have_creds = st.ssid[0] != 0;
    std::snprintf(st.ap_ssid, sizeof(st.ap_ssid), "Homi-Setup");
}

void save_wifi(const char *ssid, const char *pass)
{
    nvs_handle_t h;
    if (nvs_open(NVS_NS, NVS_READWRITE, &h) != ESP_OK) return;
    nvs_set_str(h, "ssid", ssid);
    nvs_set_str(h, "pass", pass);
    nvs_commit(h);
    nvs_close(h);
}

// ---------- время ----------

void rtc_to_system()
{
    bsp_sensor_datetime_t d{};
    if (bsp_rtc_get_datetime(&d) != ESP_OK || d.year < 2026) return;
    struct tm t{};
    t.tm_year = d.year - 1900; t.tm_mon = d.month - 1; t.tm_mday = d.day;
    t.tm_hour = d.hour; t.tm_min = d.minute; t.tm_sec = d.second;
    // В RTC храним местное время.
    timeval tv{.tv_sec = mktime(&t), .tv_usec = 0};
    settimeofday(&tv, nullptr);
    Lock l; st.time_ok = true;
    ESP_LOGI(TAG, "Время из RTC: %04u-%02u-%02u %02u:%02u", d.year, d.month, d.day, d.hour, d.minute);
}

void on_time_sync(struct timeval *)
{
    time_t now = time(nullptr);
    struct tm t;
    localtime_r(&now, &t);
    bsp_sensor_datetime_t d{};
    d.year = t.tm_year + 1900; d.month = t.tm_mon + 1; d.day = t.tm_mday;
    d.hour = t.tm_hour; d.minute = t.tm_min; d.second = t.tm_sec; d.weekday = t.tm_wday;
    bsp_rtc_set_datetime(&d);
    { Lock l; st.time_ok = true; }
    ESP_LOGI(TAG, "Время по SNTP: %02d:%02d:%02d, записано в RTC", t.tm_hour, t.tm_min, t.tm_sec);
}

void start_sntp()
{
    if (sntp_started) return;
    sntp_started = true;
    esp_sntp_config_t cfg = ESP_NETIF_SNTP_DEFAULT_CONFIG("pool.ntp.org");
    cfg.sync_cb = on_time_sync;
    esp_netif_sntp_init(&cfg);
}

// ---------- Wi-Fi ----------

void start_setup_ap()
{
    {
        Lock l;
        if (st.state == NetState::Setup) return;
        st.state = NetState::Setup;
    }
    wifi_config_t ap{};
    copy_field(ap.ap.ssid, st.ap_ssid);
    ap.ap.ssid_len = std::strlen(st.ap_ssid);
    copy_field(ap.ap.password, st.ap_pass);
    ap.ap.authmode = WIFI_AUTH_WPA2_PSK;
    ap.ap.max_connection = 2;
    ap.ap.channel = 1;
    esp_wifi_set_mode(WIFI_MODE_APSTA);
    esp_wifi_set_config(WIFI_IF_AP, &ap);
    ESP_LOGW(TAG, "Точка доступа %s, пароль на экране, адрес http://192.168.4.1", st.ap_ssid);
    // Без сохранённой сети подтверждать нечего — иначе прошивка откатится.
    if (pending_verify && !have_creds) { esp_ota_mark_app_valid_cancel_rollback(); pending_verify = false; }
}

void on_wifi(void *, esp_event_base_t base, int32_t id, void *data)
{
    if (base == WIFI_EVENT && id == WIFI_EVENT_STA_START && have_creds) {
        esp_wifi_connect();
    } else if (base == WIFI_EVENT && id == WIFI_EVENT_STA_DISCONNECTED) {
        auto *e = static_cast<wifi_event_sta_disconnected_t *>(data);
        { Lock l; if (st.state == NetState::Online) st.state = NetState::Connecting; st.ip[0] = 0; }
        ESP_LOGW(TAG, "Нет связи с %s (причина %d), повтор", st.ssid, e->reason);
        if (have_creds) esp_wifi_connect();
    } else if (base == IP_EVENT && id == IP_EVENT_STA_GOT_IP) {
        auto *e = static_cast<ip_event_got_ip_t *>(data);
        bool was_setup;
        {
            Lock l;
            was_setup = st.state == NetState::Setup;
            st.state = NetState::Online;
            std::snprintf(st.ip, sizeof(st.ip), IPSTR, IP2STR(&e->ip_info.ip));
        }
        ESP_LOGI(TAG, "В сети %s, IP %s", st.ssid, st.ip);
        if (was_setup) esp_wifi_set_mode(WIFI_MODE_STA); // сеть нашлась — точку доступа убираем
        start_sntp();
        if (pending_verify) {
            esp_ota_mark_app_valid_cancel_rollback();
            pending_verify = false;
            ESP_LOGI(TAG, "Новая прошивка подтверждена");
        }
    }
}

// Раз в секунду: уровень сигнала, переход в режим настройки, откат неподтверждённой прошивки.
void on_tick(void *)
{
    const uint32_t up_ms = (esp_timer_get_time() - boot_us) / 1000;
    NetState s;
    { Lock l; s = st.state; }
    if (s == NetState::Online) {
        wifi_ap_record_t ap;
        if (esp_wifi_sta_get_ap_info(&ap) == ESP_OK) { Lock l; st.rssi = ap.rssi; }
    }
    if (s == NetState::Connecting && up_ms > SETUP_AFTER_MS) start_setup_ap();
    if (pending_verify && up_ms > ROLLBACK_AFTER_MS) {
        ESP_LOGE(TAG, "Новая прошивка не вышла в сеть за %lu с — перезагрузка с откатом", (unsigned long)(ROLLBACK_AFTER_MS / 1000));
        esp_restart();
    }
}

// ---------- веб-страница ----------

// Разбор application/x-www-form-urlencoded: достаёт значение поля name.
bool form_field(const char *body, const char *name, char *out, size_t len)
{
    const size_t nlen = std::strlen(name);
    for (const char *p = body; p && *p; p = std::strchr(p, '&') ? std::strchr(p, '&') + 1 : nullptr) {
        if (std::strncmp(p, name, nlen) != 0 || p[nlen] != '=') continue;
        p += nlen + 1;
        size_t o = 0;
        while (*p && *p != '&' && o + 1 < len) {
            if (*p == '+') { out[o++] = ' '; p++; }
            else if (*p == '%' && p[1] && p[2]) {
                char hex[3] = {p[1], p[2], 0};
                out[o++] = (char)std::strtol(hex, nullptr, 16);
                p += 3;
            } else out[o++] = *p++;
        }
        out[o] = 0;
        return true;
    }
    out[0] = 0;
    return false;
}

void html_escape(const char *in, char *out, size_t len)
{
    size_t o = 0;
    for (; *in && o + 7 < len; in++) {
        const char *r = nullptr;
        switch (*in) { case '<': r = "&lt;"; break; case '>': r = "&gt;"; break; case '&': r = "&amp;"; break; case '"': r = "&quot;"; break; }
        if (r) { std::strcpy(out + o, r); o += std::strlen(r); } else out[o++] = *in;
    }
    out[o] = 0;
}

esp_err_t page_root(httpd_req_t *req)
{
    const NetStatus s = net_status();
    httpd_resp_set_type(req, "text/html; charset=utf-8");
    httpd_resp_sendstr_chunk(req,
        "<!doctype html><meta name=viewport content='width=device-width,initial-scale=1'>"
        "<title>Хоми</title><style>body{font-family:sans-serif;max-width:420px;margin:24px auto;padding:0 16px}"
        "input,select,button{width:100%;padding:10px;margin:6px 0 14px;font-size:16px;box-sizing:border-box}</style>"
        "<h2>Панель Хоми</h2>");

    char line[256], esc[100];
    html_escape(s.ssid, esc, sizeof(esc));
    std::snprintf(line, sizeof(line), "<p>Сеть: <b>%s</b> — %s %s</p>", s.ssid[0] ? esc : "не задана",
                  s.state == NetState::Online ? "в сети, IP" : "нет связи", s.ip);
    httpd_resp_sendstr_chunk(req, line);

    // Поле с подсказками: список найденных сетей, но имя можно ввести и вручную (скан может не пройти во время подключения).
    httpd_resp_sendstr_chunk(req, "<form method=post action=/wifi><label>Сеть Wi-Fi</label><input name=ssid list=nets autocomplete=off><datalist id=nets>");
    // Сканирование: блокирует на ~2 с, для страницы настройки это нормально.
    wifi_scan_config_t sc{};
    if (esp_wifi_scan_start(&sc, true) == ESP_OK) {
        uint16_t n = 20;
        wifi_ap_record_t recs[20];
        esp_wifi_scan_get_ap_records(&n, recs);
        for (int i = 0; i < n; i++) {
            if (!recs[i].ssid[0]) continue;
            html_escape((const char *)recs[i].ssid, esc, sizeof(esc));
            std::snprintf(line, sizeof(line), "<option value=\"%s\">%d дБм</option>", esc, recs[i].rssi);
            httpd_resp_sendstr_chunk(req, line);
        }
    }
    httpd_resp_sendstr_chunk(req, "</datalist><label>Пароль сети</label><input name=pass type=password>");
    if (s.state != NetState::Setup)
        httpd_resp_sendstr_chunk(req, "<label>Ключ панели (на экране)</label><input name=key inputmode=numeric>");
    httpd_resp_sendstr_chunk(req, "<button>Сохранить и перезагрузить</button></form>");
    if (s.state != NetState::Setup) httpd_resp_sendstr_chunk(req, "<p><a href=/ha>Настройка Home Assistant</a></p>");
    httpd_resp_sendstr_chunk(req, nullptr);
    return ESP_OK;
}

const char *ha_state_text(HaState s)
{
    switch (s) {
    case HaState::NoConfig: return "токен не задан";
    case HaState::WaitNet: return "ждёт Wi-Fi";
    case HaState::Connecting: return "подключение";
    case HaState::AuthFailed: return "токен отклонён";
    case HaState::Online: return "в сети";
    }
    return "?";
}

esp_err_t page_ha_form(httpd_req_t *req)
{
    char h[64], esc[100], line[400];
    bool has_token;
    ha_get_config(h, sizeof(h), &has_token);
    html_escape(h, esc, sizeof(esc));
    httpd_resp_set_type(req, "text/html; charset=utf-8");
    httpd_resp_sendstr_chunk(req,
        "<!doctype html><meta name=viewport content='width=device-width,initial-scale=1'>"
        "<title>Хоми — Home Assistant</title><style>body{font-family:sans-serif;max-width:420px;margin:24px auto;padding:0 16px}"
        "input,button{width:100%;padding:10px;margin:6px 0 14px;font-size:16px;box-sizing:border-box}</style>"
        "<h2>Home Assistant</h2>");
    std::snprintf(line, sizeof(line), "<p>Состояние: <b>%s</b>. Токен: %s.</p>", ha_state_text(ha_state()),
                  has_token ? "задан" : "не задан");
    httpd_resp_sendstr_chunk(req, line);
    std::snprintf(line, sizeof(line),
                  "<form method=post action=/ha><label>Адрес HA (хост:порт)</label><input name=host value=\"%s\">", esc);
    httpd_resp_sendstr_chunk(req, line);
    httpd_resp_sendstr_chunk(req,
        "<label>Долгоживущий токен (пусто — оставить прежний)</label><input name=token type=password autocomplete=off>"
        "<label>Ключ панели (на экране)</label><input name=key inputmode=numeric>"
        "<button>Сохранить</button></form>"
        "<p style=color:#666>Токен создаётся в HA: профиль пользователя → Безопасность → Долгоживущие токены.</p>");
    httpd_resp_sendstr_chunk(req, nullptr);
    return ESP_OK;
}

esp_err_t page_ha_state(httpd_req_t *req)
{
    char *s = ha_dump_json();
    httpd_resp_set_type(req, "application/json; charset=utf-8");
    const esp_err_t r = httpd_resp_sendstr(req, s ? s : "{}");
    cJSON_free(s);
    return r;
}

esp_err_t page_ha_save(httpd_req_t *req)
{
    static char body[1024];
    if (req->content_len >= sizeof(body)) return httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "Слишком длинный запрос");
    int got = 0;
    while (got < (int)req->content_len) {
        const int n = httpd_req_recv(req, body + got, req->content_len - got);
        if (n == HTTPD_SOCK_ERR_TIMEOUT) continue;
        if (n <= 0) return httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "Ошибка приёма");
        got += n;
    }
    body[got] = 0;
    const NetStatus s = net_status();
    char key[16], h[64], tok[400];
    form_field(body, "key", key, sizeof(key));
    if (std::strcmp(key, s.key) != 0) {
        std::memset(body, 0, sizeof(body));
        httpd_resp_set_status(req, "403 Forbidden");
        return httpd_resp_sendstr(req, "Неверный ключ панели");
    }
    form_field(body, "host", h, sizeof(h));
    form_field(body, "token", tok, sizeof(tok));
    std::memset(body, 0, sizeof(body)); // токен в открытом виде не держим дольше нужного
    ha_set_config(h, tok);
    std::memset(tok, 0, sizeof(tok));
    httpd_resp_set_status(req, "303 See Other");
    httpd_resp_set_hdr(req, "Location", "/ha");
    return httpd_resp_send(req, nullptr, 0);
}

esp_err_t page_wifi(httpd_req_t *req)
{
    char body[300] = {};
    const int len = httpd_req_recv(req, body, sizeof(body) - 1);
    if (len <= 0) return httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "Пустой запрос");
    body[len] = 0;

    const NetStatus s = net_status();
    char key[16];
    form_field(body, "key", key, sizeof(key));
    // Из домашней сети сменить Wi-Fi можно только с ключом с экрана; из точки доступа — без него.
    if (s.state != NetState::Setup && std::strcmp(key, s.key) != 0) {
        httpd_resp_set_status(req, "403 Forbidden");
        return httpd_resp_sendstr(req, "Неверный ключ панели");
    }
    char ssid[33], pass[65];
    form_field(body, "ssid", ssid, sizeof(ssid));
    form_field(body, "pass", pass, sizeof(pass));
    if (!ssid[0]) return httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "Не выбрана сеть");
    save_wifi(ssid, pass);
    ESP_LOGI(TAG, "Сохранена сеть %s, перезагрузка", ssid);
    httpd_resp_set_type(req, "text/html; charset=utf-8");
    httpd_resp_sendstr(req, "<meta charset=utf-8><p>Сохранено. Панель перезагружается и подключится к сети.</p>");
    vTaskDelay(pdMS_TO_TICKS(1000));
    esp_restart();
    return ESP_OK;
}

esp_err_t page_ota(httpd_req_t *req)
{
    char key[16] = {};
    const NetStatus s = net_status();
    if (httpd_req_get_hdr_value_str(req, "X-Homi-Key", key, sizeof(key)) != ESP_OK || std::strcmp(key, s.key) != 0) {
        httpd_resp_set_status(req, "403 Forbidden");
        return httpd_resp_sendstr(req, "bad key\n");
    }
    const esp_partition_t *part = esp_ota_get_next_update_partition(nullptr);
    esp_ota_handle_t ota;
    if (!part || esp_ota_begin(part, req->content_len, &ota) != ESP_OK)
        return httpd_resp_send_err(req, HTTPD_500_INTERNAL_SERVER_ERROR, "ota begin\n");

    ESP_LOGI(TAG, "OTA: приём %d байт в %s", req->content_len, part->label);
    static char buf[4096];
    int left = req->content_len;
    while (left > 0) {
        const int n = httpd_req_recv(req, buf, left < (int)sizeof(buf) ? left : sizeof(buf));
        if (n == HTTPD_SOCK_ERR_TIMEOUT) continue;
        if (n <= 0 || esp_ota_write(ota, buf, n) != ESP_OK) {
            esp_ota_abort(ota);
            return httpd_resp_send_err(req, HTTPD_500_INTERNAL_SERVER_ERROR, "ota write\n");
        }
        left -= n;
    }
    if (esp_ota_end(ota) != ESP_OK || esp_ota_set_boot_partition(part) != ESP_OK)
        return httpd_resp_send_err(req, HTTPD_500_INTERNAL_SERVER_ERROR, "ota verify\n");
    httpd_resp_sendstr(req, "ok, rebooting\n");
    ESP_LOGI(TAG, "OTA: готово, перезагрузка");
    vTaskDelay(pdMS_TO_TICKS(500));
    esp_restart();
    return ESP_OK;
}

esp_err_t page_status(httpd_req_t *req)
{
    const NetStatus s = net_status();
    const esp_app_desc_t *app = esp_app_get_description();
    char json[200];
    std::snprintf(json, sizeof(json), "{\"state\":%d,\"ip\":\"%s\",\"rssi\":%d,\"time_ok\":%s,\"version\":\"%s %s\",\"uptime_s\":%lld}\n",
                  (int)s.state, s.ip, s.rssi, s.time_ok ? "true" : "false", app->date, app->time,
                  (long long)((esp_timer_get_time() - boot_us) / 1000000));
    httpd_resp_set_type(req, "application/json");
    return httpd_resp_sendstr(req, json);
}

void start_http()
{
    httpd_config_t cfg = HTTPD_DEFAULT_CONFIG();
    cfg.stack_size = 8192;
    cfg.recv_wait_timeout = 15;
    if (httpd_start(&http, &cfg) != ESP_OK) { ESP_LOGE(TAG, "HTTP-сервер не запустился"); return; }
    const httpd_uri_t uris[] = {
        {.uri = "/", .method = HTTP_GET, .handler = page_root, .user_ctx = nullptr},
        {.uri = "/wifi", .method = HTTP_POST, .handler = page_wifi, .user_ctx = nullptr},
        {.uri = "/ota", .method = HTTP_POST, .handler = page_ota, .user_ctx = nullptr},
        {.uri = "/status", .method = HTTP_GET, .handler = page_status, .user_ctx = nullptr},
        {.uri = "/ha", .method = HTTP_GET, .handler = page_ha_form, .user_ctx = nullptr},
        {.uri = "/ha", .method = HTTP_POST, .handler = page_ha_save, .user_ctx = nullptr},
        {.uri = "/ha/state", .method = HTTP_GET, .handler = page_ha_state, .user_ctx = nullptr},
    };
    for (const auto &u : uris) httpd_register_uri_handler(http, &u);
}

} // namespace

void net_start()
{
    lock = xSemaphoreCreateMutex();
    boot_us = esp_timer_get_time();
    setenv("TZ", TZ, 1);
    tzset();

    esp_ota_img_states_t img;
    pending_verify = esp_ota_get_state_partition(esp_ota_get_running_partition(), &img) == ESP_OK &&
                     img == ESP_OTA_IMG_PENDING_VERIFY;
    if (pending_verify) ESP_LOGW(TAG, "Прошивка после обновления — ждём выхода в сеть для подтверждения");

    load_settings();
    rtc_to_system();

    esp_event_handler_register(WIFI_EVENT, ESP_EVENT_ANY_ID, on_wifi, nullptr);
    esp_event_handler_register(IP_EVENT, IP_EVENT_STA_GOT_IP, on_wifi, nullptr);

    if (have_creds) {
        wifi_config_t sta{};
        copy_field(sta.sta.ssid, st.ssid);
        copy_field(sta.sta.password, wifi_pass);
        sta.sta.threshold.authmode = wifi_pass[0] ? WIFI_AUTH_WPA2_PSK : WIFI_AUTH_OPEN;
        esp_wifi_set_mode(WIFI_MODE_STA);
        esp_wifi_set_config(WIFI_IF_STA, &sta);
        st.state = NetState::Connecting;
        ESP_LOGI(TAG, "Подключение к %s", st.ssid);
    }
    ESP_ERROR_CHECK(esp_wifi_start());
    if (!have_creds) start_setup_ap();
    start_http();

    const esp_timer_create_args_t targs = {.callback = on_tick, .arg = nullptr, .dispatch_method = ESP_TIMER_TASK, .name = "net_tick", .skip_unhandled_events = true};
    esp_timer_handle_t t;
    esp_timer_create(&targs, &t);
    esp_timer_start_periodic(t, 1000000);
}

NetStatus net_status()
{
    Lock l;
    return st;
}

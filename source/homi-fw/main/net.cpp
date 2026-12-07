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
#include "esp_heap_caps.h"
#include "freertos/FreeRTOS.h"
#include "freertos/queue.h"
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

constexpr int MAX_SAVED = 5;              // сколько сетей помнит панель
constexpr int MAX_SCAN = 24;              // сколько записей поиска храним
constexpr int RETRY_SAME = 3;             // столько раз подряд переподключаемся к той же сети, потом ищем другую
constexpr int TRIAL_TRIES = 2;            // попытки новой сети с экрана
constexpr uint32_t TRIAL_TIMEOUT_MS = 25000;
constexpr uint32_t REPICK_MS = 15000;     // ни одной знакомой сети рядом — повторный поиск через столько

SemaphoreHandle_t lock;
NetStatus st{};

struct Saved { char ssid[33]; char pass[65]; };
Saved saved[MAX_SAVED] = {};              // [0] — последняя удачная
int n_saved = 0;
int cur = -1;                             // номер сохранённой сети, к которой подключаемся (-1 — пробная)
int fails = 0;                            // неудачи подряд с текущей сетью
bool want_pick = false;                   // выбрать сеть по результатам поиска
uint32_t next_pick_ms = 0;
bool scanning = false;
bool scan_wanted = false;                 // поиск попросил экран, а драйвер был занят — повторить
uint32_t scan_gen = 0;
wifi_ap_record_t *scan_recs = nullptr;    // в PSRAM
int n_scan = 0;
bool ignore_leave = false;                // отключились сами (смена сети) — это событие не ошибка
bool trial = false;                       // идёт попытка новой сети с экрана
Saved trial_net{};
int trial_fails = 0;
uint32_t trial_start_ms = 0;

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

uint32_t now_ms() { return (uint32_t)(esp_timer_get_time() / 1000); }

// strncpy с гарантированным нулём в конце (и без ложного предупреждения компилятора).
void copy_str(char *dst, const char *src, size_t n)
{
    size_t i = 0;
    for (; i < n && src[i]; i++) dst[i] = src[i];
    dst[i] = 0;
}

// Сохранённые сети: ключи w0s/w0p … w4s/w4p, по порядку «последняя удачная — первая».
void store_saved()
{
    nvs_handle_t h;
    if (nvs_open(NVS_NS, NVS_READWRITE, &h) != ESP_OK) return;
    for (int i = 0; i < MAX_SAVED; i++) {
        char ks[4] = {'w', char('0' + i), 's', 0}, kp[4] = {'w', char('0' + i), 'p', 0};
        if (i < n_saved) { nvs_set_str(h, ks, saved[i].ssid); nvs_set_str(h, kp, saved[i].pass); }
        else { nvs_erase_key(h, ks); nvs_erase_key(h, kp); }
    }
    nvs_commit(h);
    nvs_close(h);
    st.saved = n_saved;
}

int find_saved(const char *ssid)
{
    for (int i = 0; i < n_saved; i++)
        if (!std::strcmp(saved[i].ssid, ssid)) return i;
    return -1;
}

// Сеть — в начало списка (новая или удачно подключённая). Старые сверх MAX_SAVED вытесняются.
void remember(const char *ssid, const char *pass)
{
    int i = find_saved(ssid);
    Saved s{};
    copy_str(s.ssid, ssid, sizeof(s.ssid) - 1);
    copy_str(s.pass, pass, sizeof(s.pass) - 1);
    if (i < 0) i = n_saved < MAX_SAVED ? n_saved++ : MAX_SAVED - 1;
    for (; i > 0; i--) saved[i] = saved[i - 1];
    saved[0] = s;
    std::memset(&s, 0, sizeof(s));
    store_saved();
}

void load_settings()
{
    nvs_handle_t h;
    ESP_ERROR_CHECK(nvs_open(NVS_NS, NVS_READWRITE, &h));
    n_saved = 0;
    for (int i = 0; i < MAX_SAVED; i++) {
        char ks[4] = {'w', char('0' + i), 's', 0}, kp[4] = {'w', char('0' + i), 'p', 0};
        nvs_get(h, ks, saved[n_saved].ssid, sizeof(saved[n_saved].ssid));
        nvs_get(h, kp, saved[n_saved].pass, sizeof(saved[n_saved].pass));
        if (saved[n_saved].ssid[0]) n_saved++;
    }
    // Прошивки до 2026-12-07 хранили одну сеть в ssid/pass — переносим в список.
    char old_ssid[33], old_pass[65];
    nvs_get(h, "ssid", old_ssid, sizeof(old_ssid));
    nvs_get(h, "pass", old_pass, sizeof(old_pass));
    nvs_get(h, "ap_pass", st.ap_pass, sizeof(st.ap_pass));
    nvs_get(h, "key", st.key, sizeof(st.key));
    // Пароль точки доступа и ключ создаются один раз и дальше не меняются.
    if (!st.ap_pass[0]) { random_digits(st.ap_pass, 8); nvs_set_str(h, "ap_pass", st.ap_pass); }
    if (!st.key[0]) { random_digits(st.key, 6); nvs_set_str(h, "key", st.key); }
    if (old_ssid[0]) { nvs_erase_key(h, "ssid"); nvs_erase_key(h, "pass"); }
    nvs_commit(h);
    nvs_close(h);
    if (old_ssid[0]) {
        ESP_LOGI(TAG, "Сеть %s перенесена в список сохранённых", old_ssid);
        remember(old_ssid, old_pass);
    }
    std::memset(old_pass, 0, sizeof(old_pass));
    st.saved = n_saved;
    std::snprintf(st.ap_ssid, sizeof(st.ap_ssid), "Homi-Setup");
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
//
// Сохранённых сетей до MAX_SAVED. При старте — подключение к последней удачной; если она не отвечает
// RETRY_SAME раз подряд — поиск и подключение к самой сильной из знакомых видимых. Новая сеть с экрана
// (net_join) пробуется отдельно и сохраняется только после удачного подключения.
//
// Вся логика выполняется в одном месте — в обработчике таймера (задача esp_timer, стек во внутренней
// памяти: из неё можно писать NVS). События Wi-Fi и команды экрана только кладутся в очередь.

enum class Cmd : uint8_t { StaStart, Disconnected, ScanDone, GotIp, Join, Forget, Scan };
struct CmdMsg {
    Cmd cmd;
    uint8_t reason;
    bool has_pass;
    char ssid[33];
    char pass[65];
};
QueueHandle_t cmds = nullptr;

void post(const CmdMsg &m)
{
    if (cmds) xQueueSend(cmds, &m, 0);
}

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
    if (pending_verify && n_saved == 0) { esp_ota_mark_app_valid_cancel_rollback(); pending_verify = false; }
}

// Настроить STA на сеть и подключиться. Если были подключены/подключались — сначала отключиться
// (это событие DISCONNECTED с причиной ASSOC_LEAVE пропускаем).
void connect_to(const char *ssid, const char *pass)
{
    wifi_config_t sta{};
    copy_field(sta.sta.ssid, ssid);
    copy_field(sta.sta.password, pass);
    sta.sta.threshold.authmode = pass[0] ? WIFI_AUTH_WPA2_PSK : WIFI_AUTH_OPEN;
    {
        Lock l;
        copy_str(st.ssid, ssid, sizeof(st.ssid) - 1);
        st.ssid[sizeof(st.ssid) - 1] = 0;
        if (st.state == NetState::Online) st.state = NetState::Connecting;
        st.ip[0] = 0;
    }
    ignore_leave = true;
    esp_wifi_disconnect();
    esp_wifi_set_config(WIFI_IF_STA, &sta);
    std::memset(&sta, 0, sizeof(sta));
    const esp_err_t e = esp_wifi_connect();
    ESP_LOGI(TAG, "Подключение к %s%s", ssid, e == ESP_OK ? "" : " (драйвер занят)");
}

void connect_saved(int i)
{
    cur = i;
    fails = 0;
    connect_to(saved[i].ssid, saved[i].pass);
}

bool start_scan_now()
{
    if (scanning) return true;
    wifi_scan_config_t sc{};
    if (esp_wifi_scan_start(&sc, false) != ESP_OK) return false; // STA подключается — драйвер не даст искать
    scanning = true;
    scan_wanted = false;
    return true;
}

// После поиска: самая сильная из знакомых видимых сетей.
void pick_from_scan()
{
    int best = -1, best_rssi = -127;
    for (int k = 0; k < n_scan; k++) {
        const int i = find_saved((const char *)scan_recs[k].ssid);
        if (i >= 0 && scan_recs[k].rssi > best_rssi) { best = i; best_rssi = scan_recs[k].rssi; }
    }
    if (best >= 0) {
        ESP_LOGI(TAG, "Выбрана знакомая сеть %s (%d дБм)", saved[best].ssid, best_rssi);
        want_pick = false;
        connect_saved(best);
    } else {
        ESP_LOGW(TAG, "Знакомых сетей рядом нет, повторный поиск через %lu с", (unsigned long)(REPICK_MS / 1000));
        next_pick_ms = now_ms() + REPICK_MS;
    }
}

void trial_failed(uint8_t reason)
{
    ESP_LOGW(TAG, "Новая сеть %s: не подключились (причина %d)", trial_net.ssid, reason);
    {
        Lock l;
        st.join = Join::Failed;
        st.join_reason = reason;
    }
    trial = false;
    std::memset(&trial_net, 0, sizeof(trial_net));
    // Вернуться к знакомым сетям.
    if (n_saved) { want_pick = true; next_pick_ms = 0; }
}

void handle(CmdMsg &m)
{
    switch (m.cmd) {
    case Cmd::StaStart:
        if (n_saved) connect_saved(0);
        break;

    case Cmd::Disconnected: {
        if (ignore_leave && m.reason == WIFI_REASON_ASSOC_LEAVE) { ignore_leave = false; break; } // сами отключились
        ignore_leave = false;
        ESP_LOGW(TAG, "Нет связи с %s (причина %d)", st.ssid, m.reason);
        if (trial) {
            if (++trial_fails < TRIAL_TRIES) esp_wifi_connect();
            else trial_failed(m.reason);
            break;
        }
        if (n_saved == 0) break;
        if (++fails < RETRY_SAME) { esp_wifi_connect(); break; }
        // Эта сеть не отвечает — ищем другую знакомую.
        fails = 0;
        want_pick = true;
        next_pick_ms = 0;
        start_scan_now();
        break;
    }

    case Cmd::ScanDone: {
        uint16_t n = MAX_SCAN;
        if (scan_recs) esp_wifi_scan_get_ap_records(&n, scan_recs);
        else { n = 0; esp_wifi_clear_ap_list(); }
        {
            Lock l;
            n_scan = n;
            scanning = false;
            scan_gen++;
        }
        ESP_LOGI(TAG, "Поиск сетей: найдено %u", n);
        NetState s;
        { Lock l; s = st.state; }
        if (want_pick && !trial && s != NetState::Online) pick_from_scan();
        break;
    }

    case Cmd::GotIp:
        fails = 0;
        want_pick = false;
        if (trial) {
            // Новая сеть заработала — теперь её запоминаем (первой в списке).
            remember(trial_net.ssid, trial_net.pass);
            cur = 0;
            trial = false;
            std::memset(&trial_net, 0, sizeof(trial_net));
            Lock l;
            st.join = Join::Ok;
        } else if (cur > 0) {
            // Подключились к знакомой сети — она становится первой (к ней пойдём после перезагрузки).
            Saved s = saved[cur];
            remember(s.ssid, s.pass);
            std::memset(&s, 0, sizeof(s));
            cur = 0;
        }
        start_sntp();
        if (pending_verify) {
            esp_ota_mark_app_valid_cancel_rollback();
            pending_verify = false;
            ESP_LOGI(TAG, "Новая прошивка подтверждена");
        }
        break;

    case Cmd::Join: {
        int i = find_saved(m.ssid);
        if (!m.has_pass && i >= 0) {
            ESP_LOGI(TAG, "С экрана: подключиться к сохранённой %s", m.ssid);
            trial = false;
            { Lock l; st.join = Join::Trying; copy_str(st.join_ssid, m.ssid, sizeof(st.join_ssid) - 1); }
            // Сохранённую сеть пробуем как новую: при неудаче вернёмся к прежней.
            trial_net = saved[i];
        } else {
            ESP_LOGI(TAG, "С экрана: новая сеть %s", m.ssid);
            std::memset(&trial_net, 0, sizeof(trial_net));
            copy_str(trial_net.ssid, m.ssid, sizeof(trial_net.ssid) - 1);
            copy_str(trial_net.pass, m.pass, sizeof(trial_net.pass) - 1);
        }
        {
            Lock l;
            st.join = Join::Trying;
            st.join_reason = 0;
            copy_str(st.join_ssid, m.ssid, sizeof(st.join_ssid) - 1);
            st.join_ssid[sizeof(st.join_ssid) - 1] = 0;
        }
        trial = true;
        trial_fails = 0;
        trial_start_ms = now_ms();
        want_pick = false;
        connect_to(trial_net.ssid, trial_net.pass);
        break;
    }

    case Cmd::Forget: {
        const int i = find_saved(m.ssid);
        if (i < 0) break;
        const bool was_cur = !std::strcmp(st.ssid, m.ssid);
        for (int k = i; k + 1 < n_saved; k++) saved[k] = saved[k + 1];
        n_saved--;
        std::memset(&saved[n_saved], 0, sizeof(Saved));
        store_saved();
        ESP_LOGI(TAG, "Сеть %s забыта, осталось %d", m.ssid, n_saved);
        if (was_cur) {
            cur = -1;
            ignore_leave = true;
            esp_wifi_disconnect();
            { Lock l; if (st.state == NetState::Online) st.state = NetState::Connecting; st.ip[0] = 0; st.ssid[0] = 0; }
            if (n_saved) { want_pick = true; next_pick_ms = 0; }
        } else if (cur > i) cur--;
        break;
    }

    case Cmd::Scan:
        if (!start_scan_now()) scan_wanted = true;
        break;
    }
    std::memset(m.pass, 0, sizeof(m.pass));
}

// События драйвера: только состояние для экрана и сообщение в очередь.
void on_wifi(void *, esp_event_base_t base, int32_t id, void *data)
{
    CmdMsg m{};
    if (base == WIFI_EVENT && id == WIFI_EVENT_STA_START) {
        m.cmd = Cmd::StaStart;
    } else if (base == WIFI_EVENT && id == WIFI_EVENT_STA_DISCONNECTED) {
        auto *e = static_cast<wifi_event_sta_disconnected_t *>(data);
        { Lock l; if (st.state == NetState::Online) st.state = NetState::Connecting; st.ip[0] = 0; }
        m.cmd = Cmd::Disconnected;
        m.reason = e->reason;
    } else if (base == WIFI_EVENT && id == WIFI_EVENT_SCAN_DONE) {
        m.cmd = Cmd::ScanDone;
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
        m.cmd = Cmd::GotIp;
    } else {
        return;
    }
    post(m);
}

// Каждые 200 мс: очередь команд; раз в секунду — сигнал, повторный поиск, таймаут пробной сети,
// режим настройки, откат прошивки.
void on_tick(void *)
{
    static CmdMsg m;
    while (cmds && xQueueReceive(cmds, &m, 0) == pdTRUE) handle(m);

    static int sub = 0;
    if (++sub < 5) return;
    sub = 0;
    const uint32_t up_ms = (esp_timer_get_time() - boot_us) / 1000;
    NetState s;
    { Lock l; s = st.state; }
    if (s == NetState::Online) {
        wifi_ap_record_t ap;
        if (esp_wifi_sta_get_ap_info(&ap) == ESP_OK) { Lock l; st.rssi = ap.rssi; }
    }
    if (trial && now_ms() - trial_start_ms > TRIAL_TIMEOUT_MS) {
        ignore_leave = true;
        esp_wifi_disconnect();
        trial_failed(0);
    }
    if (scan_wanted && !scanning) start_scan_now();
    if (want_pick && !trial && !scanning && s != NetState::Online && now_ms() >= next_pick_ms) {
        if (!start_scan_now()) next_pick_ms = now_ms() + 3000;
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
    // Последние результаты поиска (тот же, что на экране панели) и новый поиск — к следующему открытию.
    static NetAp aps[16];
    const int n = net_scan_results(aps, 16);
    for (int i = 0; i < n; i++) {
        html_escape(aps[i].ssid, esc, sizeof(esc));
        std::snprintf(line, sizeof(line), "<option value=\"%s\">%d дБм</option>", esc, aps[i].rssi);
        httpd_resp_sendstr_chunk(req, line);
    }
    net_scan();
    httpd_resp_sendstr_chunk(req, "</datalist><label>Пароль сети</label><input name=pass type=password>");
    if (s.state != NetState::Setup)
        httpd_resp_sendstr_chunk(req, "<label>Ключ панели (на экране)</label><input name=key inputmode=numeric>");
    httpd_resp_sendstr_chunk(req, "<button>Подключиться</button></form>"
                                  "<p style=color:#666>Сеть сохраняется, только если подключение удалось. "
                                  "Сетей можно сохранить до пяти — панель сама выберет ту, что рядом.</p>");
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
    char h[64], r[96], esc[100], resc[140], line[400];
    bool has_token;
    ha_get_config(h, sizeof(h), &has_token, r, sizeof(r));
    html_escape(h, esc, sizeof(esc));
    html_escape(r, resc, sizeof(resc));
    httpd_resp_set_type(req, "text/html; charset=utf-8");
    httpd_resp_sendstr_chunk(req,
        "<!doctype html><meta name=viewport content='width=device-width,initial-scale=1'>"
        "<title>Хоми — Home Assistant</title><style>body{font-family:sans-serif;max-width:420px;margin:24px auto;padding:0 16px}"
        "input,button{width:100%;padding:10px;margin:6px 0 14px;font-size:16px;box-sizing:border-box}</style>"
        "<h2>Home Assistant</h2>");
    std::snprintf(line, sizeof(line), "<p>Состояние: <b>%s%s</b>. Токен: %s.</p>", ha_state_text(ha_state()), ha_via_remote() ? " (через интернет)" : "",
                  has_token ? "задан" : "не задан");
    httpd_resp_sendstr_chunk(req, line);
    std::snprintf(line, sizeof(line),
                  "<form method=post action=/ha><label>Адрес HA дома (хост:порт)</label><input name=host value=\"%s\">", esc);
    httpd_resp_sendstr_chunk(req, line);
    std::snprintf(line, sizeof(line),
                  "<label>Адрес HA снаружи, через интернет (имя сервера, https; пусто — только дома)</label>"
                  "<input name=remote value=\"%s\" placeholder=\"homeassistant.xxxx.ts.net\">", resc);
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
    char key[16], h[64], r[96], tok[400];
    form_field(body, "key", key, sizeof(key));
    if (std::strcmp(key, s.key) != 0) {
        std::memset(body, 0, sizeof(body));
        httpd_resp_set_status(req, "403 Forbidden");
        return httpd_resp_sendstr(req, "Неверный ключ панели");
    }
    form_field(body, "host", h, sizeof(h));
    form_field(body, "token", tok, sizeof(tok));
    form_field(body, "remote", r, sizeof(r));
    std::memset(body, 0, sizeof(body)); // токен в открытом виде не держим дольше нужного
    ha_set_config(h, tok, r);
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
    net_join(ssid, pass);
    std::memset(pass, 0, sizeof(pass));
    std::memset(body, 0, sizeof(body));
    httpd_resp_set_type(req, "text/html; charset=utf-8");
    return httpd_resp_sendstr(req, "<meta charset=utf-8><p>Панель подключается к сети. Если пароль верный, через "
                                   "10–20 секунд она будет в этой сети (результат — на экране панели).</p>");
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

    // Очередь и результаты поиска — в PSRAM (внутренней памяти мало).
    cmds = xQueueCreateWithCaps(12, sizeof(CmdMsg), MALLOC_CAP_SPIRAM);
    scan_recs = (wifi_ap_record_t *)heap_caps_calloc(MAX_SCAN, sizeof(wifi_ap_record_t), MALLOC_CAP_SPIRAM);

    esp_event_handler_register(WIFI_EVENT, ESP_EVENT_ANY_ID, on_wifi, nullptr);
    esp_event_handler_register(IP_EVENT, IP_EVENT_STA_GOT_IP, on_wifi, nullptr);

    esp_wifi_set_mode(WIFI_MODE_STA);
    if (n_saved) {
        st.state = NetState::Connecting;
        copy_str(st.ssid, saved[0].ssid, sizeof(st.ssid) - 1);
        ESP_LOGI(TAG, "Сохранённых сетей: %d, первая — %s", n_saved, saved[0].ssid);
    }
    // Логика Wi-Fi — в таймере; запускаем до esp_wifi_start, чтобы STA_START не потерялся.
    const esp_timer_create_args_t targs = {.callback = on_tick, .arg = nullptr, .dispatch_method = ESP_TIMER_TASK, .name = "net_tick", .skip_unhandled_events = true};
    esp_timer_handle_t t;
    esp_timer_create(&targs, &t);
    esp_timer_start_periodic(t, 200000);

    ESP_ERROR_CHECK(esp_wifi_start());
    if (!n_saved) start_setup_ap();
    start_http();
}

NetStatus net_status()
{
    Lock l;
    return st;
}

void net_scan()
{
    CmdMsg m{};
    m.cmd = Cmd::Scan;
    post(m);
}

bool net_scanning()
{
    Lock l;
    return scanning || scan_wanted;
}

uint32_t net_scan_gen()
{
    Lock l;
    return scan_gen;
}

int net_scan_results(NetAp *out, int max)
{
    Lock l;
    int n = 0;
    for (int k = 0; k < n_scan && n < max; k++) {
        const wifi_ap_record_t &r = scan_recs[k];
        if (!r.ssid[0]) continue; // скрытые сети без имени не показываем
        bool dup = false;
        for (int j = 0; j < n; j++)
            if (!std::strcmp(out[j].ssid, (const char *)r.ssid)) { dup = true; break; }
        if (dup) continue; // одна сеть на нескольких точках — показываем самую сильную (драйвер сортирует по сигналу)
        NetAp &a = out[n++];
        copy_str(a.ssid, (const char *)r.ssid, sizeof(a.ssid) - 1);
        a.ssid[sizeof(a.ssid) - 1] = 0;
        a.rssi = r.rssi;
        a.secure = r.authmode != WIFI_AUTH_OPEN;
        a.saved = find_saved(a.ssid) >= 0;
        a.current = st.state == NetState::Online && !std::strcmp(st.ssid, a.ssid);
    }
    return n;
}

int net_saved_hidden(NetAp *out, int max)
{
    Lock l;
    int n = 0;
    for (int i = 0; i < n_saved && n < max; i++) {
        bool seen = false;
        for (int k = 0; k < n_scan; k++)
            if (!std::strcmp(saved[i].ssid, (const char *)scan_recs[k].ssid)) { seen = true; break; }
        if (seen) continue;
        NetAp &a = out[n++];
        copy_str(a.ssid, saved[i].ssid, sizeof(a.ssid) - 1);
        a.ssid[sizeof(a.ssid) - 1] = 0;
        a.rssi = -127;
        a.secure = saved[i].pass[0] != 0;
        a.saved = true;
        a.current = false;
    }
    return n;
}

void net_join(const char *ssid, const char *pass)
{
    CmdMsg m{};
    m.cmd = Cmd::Join;
    copy_str(m.ssid, ssid, sizeof(m.ssid) - 1);
    if (pass) { m.has_pass = true; copy_str(m.pass, pass, sizeof(m.pass) - 1); }
    {
        // Экран сразу видит «подключение», не дожидаясь очереди.
        Lock l;
        st.join = Join::Trying;
        st.join_reason = 0;
        copy_str(st.join_ssid, m.ssid, sizeof(st.join_ssid) - 1);
    }
    post(m);
    std::memset(m.pass, 0, sizeof(m.pass));
}

void net_forget(const char *ssid)
{
    CmdMsg m{};
    m.cmd = Cmd::Forget;
    copy_str(m.ssid, ssid, sizeof(m.ssid) - 1);
    post(m);
}

const char *net_reason_text(uint8_t reason)
{
    switch (reason) {
    case 0: return "сеть не ответила";
    case WIFI_REASON_NO_AP_FOUND: return "сеть не найдена";
    case WIFI_REASON_AUTH_FAIL:
    case WIFI_REASON_4WAY_HANDSHAKE_TIMEOUT:
    case WIFI_REASON_HANDSHAKE_TIMEOUT:
    case WIFI_REASON_AUTH_EXPIRE:
    case WIFI_REASON_MIC_FAILURE:
        return "неверный пароль";
    case WIFI_REASON_ASSOC_FAIL:
    case WIFI_REASON_CONNECTION_FAIL:
        return "сеть отклонила подключение";
    default: return "не удалось подключиться";
    }
}

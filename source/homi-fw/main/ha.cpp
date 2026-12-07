#include "ha.h"

#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <initializer_list>

#include "cJSON.h"
#include "esp_heap_caps.h"
#include "esp_log.h"
#include "esp_timer.h"
#include "esp_crt_bundle.h"
#include "esp_transport.h"
#include "esp_transport_ssl.h"
#include "esp_transport_tcp.h"
#include "esp_transport_ws.h"
#include "freertos/FreeRTOS.h"
#include "freertos/queue.h"
#include "freertos/semphr.h"
#include "freertos/task.h"
#include "homi_config.h"
#include "net.h"
#include "nvs.h"

namespace {

const char *TAG = "ha";
const char *NVS_NS = "ha";
const char *DEFAULT_HOST = HOMI_HA_HOST;
#ifdef HOMI_HA_REMOTE
const char *DEFAULT_REMOTE = HOMI_HA_REMOTE;
#else
const char *DEFAULT_REMOTE = "";
#endif
constexpr int MAX_ENT = 32;
constexpr size_t RX_CAP = 96 * 1024;       // буфер приёма в PSRAM: первый ответ подписки может быть большим
constexpr int64_t PING_EVERY_US = 30000000; // пинг раз в 30 с
constexpr int64_t DEAD_AFTER_US = 75000000; // нет ничего от HA 75 с — переподключение

struct Cmd {
    char domain[16];
    char service[32];
    char entity[80];
    char data[96];
};

SemaphoreHandle_t mtx;
const char *const *ids = nullptr;
int n_ids = 0;
HaEntity *ents = nullptr; // MAX_ENT штук, в PSRAM: таблица большая, внутренняя память нужна экрану и Wi-Fi
HaState state = HaState::NoConfig;
uint32_t gen = 0;
char host[64] = {};
char remote[96] = {};
char token[400] = {};
TaskHandle_t task = nullptr;
QueueHandle_t cmdq = nullptr;
char *rx = nullptr;
esp_transport_handle_t ws = nullptr;     // текущее соединение — одно из двух ниже
esp_transport_handle_t ws_lan = nullptr; // ws:// в домашней сети
esp_transport_handle_t ws_tls = nullptr; // wss:// через интернет (сертификат проверяется по встроенному набору)
bool via_remote = false;

struct Lock {
    Lock() { xSemaphoreTake(mtx, portMAX_DELAY); }
    ~Lock() { xSemaphoreGive(mtx); }
};

void *psram_malloc(size_t n) { return heap_caps_malloc(n, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT); }

void set_state(HaState s)
{
    Lock l;
    if (state != s) { state = s; gen++; }
}

void copy_str(char *dst, size_t len, const char *src)
{
    std::snprintf(dst, len, "%s", src ? src : "");
}

// ---------- состояние сущностей ----------

int find(const char *id)
{
    for (int i = 0; i < n_ids; i++)
        if (std::strcmp(ids[i], id) == 0) return i;
    return -1;
}

cJSON *get(const cJSON *o, const char *k) { return cJSON_GetObjectItemCaseSensitive(o, k); }

float num_or_nan(const cJSON *v) { return cJSON_IsNumber(v) ? (float)v->valuedouble : NAN; }

void reset_attrs(HaEntity &e)
{
    e.unit[0] = 0;
    e.brightness = -1;
    e.ct_k = e.min_ct_k = e.max_ct_k = -1;
    e.color_modes[0] = e.color_mode[0] = 0;
    e.hue = NAN;
    e.cur_temp = e.temp = e.humidity = NAN;
    e.title[0] = 0;
    e.hvac_modes[0] = e.fan_mode[0] = e.fan_modes[0] = 0;
    e.min_temp = e.max_temp = e.temp_step = NAN;
    e.volume = NAN;
    e.muted = false;
    e.source[0] = e.source_list[0] = 0;
}

// Массив строк → "a,b,c" (лишнее, что не влезло, отбрасывается).
void join_list(char *out, size_t len, const cJSON *arr)
{
    out[0] = 0;
    const cJSON *it;
    size_t n = 0;
    cJSON_ArrayForEach(it, arr) {
        if (!cJSON_IsString(it)) continue;
        const int w = std::snprintf(out + n, len - n, "%s%s", n ? "," : "", it->valuestring);
        if (w < 0 || n + w >= len) { out[n] = 0; break; }
        n += w;
    }
}

// Атрибуты из HA: берём только те, что нужны интерфейсу.
void apply_attrs(HaEntity &e, const cJSON *a)
{
    if (!cJSON_IsObject(a)) return;
    const cJSON *v;
    if ((v = get(a, "unit_of_measurement"))) copy_str(e.unit, sizeof(e.unit), cJSON_IsString(v) ? v->valuestring : "");
    if ((v = get(a, "brightness"))) e.brightness = cJSON_IsNumber(v) ? v->valueint : -1;
    if ((v = get(a, "color_temp_kelvin"))) e.ct_k = cJSON_IsNumber(v) ? v->valueint : -1;
    if ((v = get(a, "min_color_temp_kelvin"))) e.min_ct_k = cJSON_IsNumber(v) ? v->valueint : -1;
    if ((v = get(a, "max_color_temp_kelvin"))) e.max_ct_k = cJSON_IsNumber(v) ? v->valueint : -1;
    if ((v = get(a, "supported_color_modes"))) join_list(e.color_modes, sizeof(e.color_modes), v);
    if ((v = get(a, "color_mode"))) copy_str(e.color_mode, sizeof(e.color_mode), cJSON_IsString(v) ? v->valuestring : "");
    if ((v = get(a, "hs_color"))) e.hue = cJSON_IsArray(v) ? num_or_nan(cJSON_GetArrayItem(v, 0)) : NAN;
    if ((v = get(a, "current_temperature"))) e.cur_temp = num_or_nan(v);
    if ((v = get(a, "temperature"))) e.temp = num_or_nan(v);
    if ((v = get(a, "humidity"))) e.humidity = num_or_nan(v);
    if ((v = get(a, "media_title"))) copy_str(e.title, sizeof(e.title), cJSON_IsString(v) ? v->valuestring : "");
    if ((v = get(a, "hvac_modes"))) join_list(e.hvac_modes, sizeof(e.hvac_modes), v);
    if ((v = get(a, "fan_mode"))) copy_str(e.fan_mode, sizeof(e.fan_mode), cJSON_IsString(v) ? v->valuestring : "");
    if ((v = get(a, "fan_modes"))) join_list(e.fan_modes, sizeof(e.fan_modes), v);
    if ((v = get(a, "min_temp"))) e.min_temp = num_or_nan(v);
    if ((v = get(a, "max_temp"))) e.max_temp = num_or_nan(v);
    if ((v = get(a, "target_temp_step"))) e.temp_step = num_or_nan(v);
    if ((v = get(a, "volume_level"))) e.volume = num_or_nan(v);
    if ((v = get(a, "is_volume_muted"))) e.muted = cJSON_IsTrue(v);
    if ((v = get(a, "source"))) copy_str(e.source, sizeof(e.source), cJSON_IsString(v) ? v->valuestring : "");
    if ((v = get(a, "source_list"))) join_list(e.source_list, sizeof(e.source_list), v);
}

void remove_attrs(HaEntity &e, const cJSON *names)
{
    const cJSON *n;
    cJSON_ArrayForEach(n, names) {
        if (!cJSON_IsString(n)) continue;
        const char *k = n->valuestring;
        if (!std::strcmp(k, "unit_of_measurement")) e.unit[0] = 0;
        else if (!std::strcmp(k, "brightness")) e.brightness = -1;
        else if (!std::strcmp(k, "color_temp_kelvin")) e.ct_k = -1;
        else if (!std::strcmp(k, "min_color_temp_kelvin")) e.min_ct_k = -1;
        else if (!std::strcmp(k, "max_color_temp_kelvin")) e.max_ct_k = -1;
        else if (!std::strcmp(k, "supported_color_modes")) e.color_modes[0] = 0;
        else if (!std::strcmp(k, "color_mode")) e.color_mode[0] = 0;
        else if (!std::strcmp(k, "hs_color")) e.hue = NAN;
        else if (!std::strcmp(k, "current_temperature")) e.cur_temp = NAN;
        else if (!std::strcmp(k, "temperature")) e.temp = NAN;
        else if (!std::strcmp(k, "humidity")) e.humidity = NAN;
        else if (!std::strcmp(k, "media_title")) e.title[0] = 0;
        else if (!std::strcmp(k, "hvac_modes")) e.hvac_modes[0] = 0;
        else if (!std::strcmp(k, "fan_mode")) e.fan_mode[0] = 0;
        else if (!std::strcmp(k, "fan_modes")) e.fan_modes[0] = 0;
        else if (!std::strcmp(k, "min_temp")) e.min_temp = NAN;
        else if (!std::strcmp(k, "max_temp")) e.max_temp = NAN;
        else if (!std::strcmp(k, "target_temp_step")) e.temp_step = NAN;
        else if (!std::strcmp(k, "volume_level")) e.volume = NAN;
        else if (!std::strcmp(k, "is_volume_muted")) e.muted = false;
        else if (!std::strcmp(k, "source")) e.source[0] = 0;
        else if (!std::strcmp(k, "source_list")) e.source_list[0] = 0;
    }
}

// Состояние и время его смены ("lc" — last_changed, приходит вместе с новым "s").
void set_state_str(HaEntity &e, const cJSON *obj)
{
    const cJSON *s = get(obj, "s");
    if (cJSON_IsString(s)) copy_str(e.state, sizeof(e.state), s->valuestring);
    const cJSON *lc = get(obj, "lc");
    if (cJSON_IsNumber(lc)) e.changed = lc->valuedouble;
}

// Событие subscribe_entities: "a" — полное состояние, "c" — изменения (+ добавить, - убрать атрибуты), "r" — удалены.
void on_entities_event(const cJSON *ev)
{
    Lock l;
    const cJSON *it;
    cJSON_ArrayForEach(it, get(ev, "a")) {
        const int i = find(it->string);
        if (i < 0) continue;
        HaEntity &e = ents[i];
        e.known = true;
        reset_attrs(e);
        e.changed = 0;
        set_state_str(e, it);
        apply_attrs(e, get(it, "a"));
    }
    cJSON_ArrayForEach(it, get(ev, "c")) {
        const int i = find(it->string);
        if (i < 0) continue;
        HaEntity &e = ents[i];
        if (const cJSON *plus = get(it, "+")) {
            set_state_str(e, plus);
            apply_attrs(e, get(plus, "a"));
        }
        if (const cJSON *minus = get(it, "-")) remove_attrs(e, get(minus, "a"));
    }
    cJSON_ArrayForEach(it, get(ev, "r")) {
        if (!cJSON_IsString(it)) continue;
        const int i = find(it->valuestring);
        if (i >= 0) { ents[i].known = false; ents[i].state[0] = 0; }
    }
    gen++;
}

// ---------- обмен ----------

bool send_json(cJSON *j)
{
    char *s = cJSON_PrintUnformatted(j);
    if (!s) return false;
    const int len = std::strlen(s);
    const int n = esp_transport_ws_send_raw(ws, (ws_transport_opcodes_t)(WS_TRANSPORT_OPCODES_TEXT | WS_TRANSPORT_OPCODES_FIN), s, len, 5000);
    cJSON_free(s);
    return n == len;
}

// Читает одно сообщение целиком в rx. >0 — длина, 0 — ничего не пришло, <0 — связь потеряна.
int read_message(int timeout_ms)
{
    int n = esp_transport_read(ws, rx, RX_CAP - 1, timeout_ms);
    if (n < 0) return -1;
    if (n == 0) return 0;
    const ws_transport_opcodes_t op = esp_transport_ws_get_read_opcode(ws);
    if (op == WS_TRANSPORT_OPCODES_CLOSE) return -1;
    const int total = esp_transport_ws_get_read_payload_len(ws);
    bool too_big = total > (int)RX_CAP - 1;
    int off = n;
    while (off < total) {
        // Слишком большое сообщение дочитываем и выбрасываем, чтобы не сбиться с кадров.
        char *dst = too_big ? rx : rx + off;
        const int room = too_big ? (int)RX_CAP - 1 : total - off;
        const int m = esp_transport_read(ws, dst, room, 5000);
        if (m <= 0) return -1;
        off += m;
    }
    if (too_big) {
        ESP_LOGE(TAG, "Сообщение %d байт больше буфера %u — пропущено", total, (unsigned)RX_CAP);
        return 0;
    }
    if (op != WS_TRANSPORT_OPCODES_TEXT) return 0;
    rx[total] = 0;
    return total;
}

// Ждёт сообщение указанного типа (для входа). Возвращает разобранный JSON или nullptr.
cJSON *wait_type(int timeout_ms)
{
    const int64_t until = esp_timer_get_time() + (int64_t)timeout_ms * 1000;
    while (esp_timer_get_time() < until) {
        const int n = read_message(500);
        if (n < 0) { ESP_LOGW(TAG, "Чтение при входе: ошибка %d, errno %d", n, esp_transport_get_errno(ws)); return nullptr; }
        if (n == 0) continue;
        cJSON *j = cJSON_Parse(rx);
        if (!j) ESP_LOGW(TAG, "Не JSON (%d байт): %.60s", n, rx);
        return j;
    }
    return nullptr;
}

void handle_one(const cJSON *m, int64_t &last_rx)
{
    last_rx = esp_timer_get_time();
    const cJSON *type = get(m, "type");
    if (!cJSON_IsString(type)) return;
    if (!std::strcmp(type->valuestring, "event")) {
        on_entities_event(get(m, "event"));
    } else if (!std::strcmp(type->valuestring, "result")) {
        if (!cJSON_IsTrue(get(m, "success"))) {
            const cJSON *err = get(m, "error");
            const cJSON *msg = err ? get(err, "message") : nullptr;
            ESP_LOGW(TAG, "Команда %d не выполнена: %s", get(m, "id") ? get(m, "id")->valueint : -1,
                     cJSON_IsString(msg) ? msg->valuestring : "?");
        }
    }
}

void send_command(const Cmd &c, int id)
{
    cJSON *j = cJSON_CreateObject();
    cJSON_AddNumberToObject(j, "id", id);
    cJSON_AddStringToObject(j, "type", "call_service");
    cJSON_AddStringToObject(j, "domain", c.domain);
    cJSON_AddStringToObject(j, "service", c.service);
    cJSON *target = cJSON_AddObjectToObject(j, "target");
    cJSON_AddStringToObject(target, "entity_id", c.entity);
    if (c.data[0]) {
        if (cJSON *d = cJSON_Parse(c.data)) cJSON_AddItemToObject(j, "service_data", d);
    }
    ESP_LOGI(TAG, "→ %s.%s %s %s", c.domain, c.service, c.entity, c.data);
    send_json(j);
    cJSON_Delete(j);
}

enum class SessionEnd { NoConnect, Lost, AuthFailed, Reconfigured };

SessionEnd session(const char *h, int port, const char *tok)
{
    set_state(HaState::Connecting);
    if (esp_transport_connect(ws, h, port, ws == ws_tls ? 10000 : 4000) < 0) {
        ESP_LOGW(TAG, "Нет соединения с %s:%d", h, port);
        return SessionEnd::NoConnect;
    }
    SessionEnd end = SessionEnd::Lost;
    ESP_LOGI(TAG, "Соединение есть, ответ на рукопожатие %d; свободно внутр. %u", esp_transport_ws_get_upgrade_request_status(ws),
             (unsigned)heap_caps_get_free_size(MALLOC_CAP_INTERNAL));
    // auth шлём сразу, не дожидаясь auth_required. Причина — ошибка в transport_ws.c (ESP-IDF 5.5.4):
    // если auth_required пришёл в одном TCP-пакете с ответом 101, он остаётся в буфере транспорта,
    // а ws_read_header сначала ждёт новых данных в сокете (poll) и буфер не видит — вход висел 5 с
    // и шёл на повтор. Ответ auth_ok приходит в сокет, чтение просыпается и забирает оба сообщения.
    cJSON *auth = cJSON_CreateObject();
    cJSON_AddStringToObject(auth, "type", "auth");
    cJSON_AddStringToObject(auth, "access_token", tok);
    send_json(auth);
    cJSON_Delete(auth);

    cJSON *m = wait_type(5000);
    const cJSON *t = m ? get(m, "type") : nullptr;
    if (cJSON_IsString(t) && !std::strcmp(t->valuestring, "auth_required")) {
        cJSON_Delete(m);
        m = wait_type(5000);
        t = m ? get(m, "type") : nullptr;
    }
    if (!cJSON_IsString(t) || std::strcmp(t->valuestring, "auth_ok") != 0) {
        const bool invalid = cJSON_IsString(t) && !std::strcmp(t->valuestring, "auth_invalid");
        ESP_LOGE(TAG, "Вход в HA не удался: %s", invalid ? "токен отклонён" : m ? (cJSON_IsString(t) ? t->valuestring : "без type") : "нет ответа");
        cJSON_Delete(m);
        esp_transport_close(ws);
        return invalid ? SessionEnd::AuthFailed : SessionEnd::Lost;
    }
    const cJSON *ver = get(m, "ha_version");
    ESP_LOGI(TAG, "Вход в HA выполнен, версия %s", cJSON_IsString(ver) ? ver->valuestring : "?");
    cJSON_Delete(m);

    cJSON *sub = cJSON_CreateObject();
    cJSON_AddNumberToObject(sub, "id", 1);
    cJSON_AddStringToObject(sub, "type", "subscribe_entities");
    cJSON *arr = cJSON_AddArrayToObject(sub, "entity_ids");
    for (int i = 0; i < n_ids; i++) cJSON_AddItemToArray(arr, cJSON_CreateString(ids[i]));
    send_json(sub);
    cJSON_Delete(sub);
    set_state(HaState::Online);

    int next_id = 2;
    int64_t last_rx = esp_timer_get_time(), last_ping = last_rx;
    for (;;) {
        const int n = read_message(100);
        if (n < 0) { ESP_LOGW(TAG, "Связь с HA потеряна"); break; }
        if (n > 0) {
            if (cJSON *j = cJSON_Parse(rx)) {
                // HA может прислать пачку сообщений массивом.
                if (cJSON_IsArray(j)) {
                    const cJSON *it;
                    cJSON_ArrayForEach(it, j) handle_one(it, last_rx);
                } else {
                    handle_one(j, last_rx);
                }
                cJSON_Delete(j);
            }
        }
        Cmd c;
        while (xQueueReceive(cmdq, &c, 0) == pdTRUE) send_command(c, next_id++);

        const int64_t now = esp_timer_get_time();
        if (now - last_ping > PING_EVERY_US) {
            cJSON *p = cJSON_CreateObject();
            cJSON_AddNumberToObject(p, "id", next_id++);
            cJSON_AddStringToObject(p, "type", "ping");
            send_json(p);
            cJSON_Delete(p);
            last_ping = now;
        }
        if (now - last_rx > DEAD_AFTER_US) { ESP_LOGW(TAG, "HA молчит — переподключение"); break; }
        if (ulTaskNotifyTake(pdTRUE, 0)) { end = SessionEnd::Reconfigured; break; }
        if (net_status().state != NetState::Online) break;
    }
    esp_transport_close(ws);
    return end;
}

bool parse_host(const char *in, char *name, size_t len, int *port)
{
    *port = 8123;
    copy_str(name, len, in);
    if (char *c = std::strrchr(name, ':')) {
        *c = 0;
        *port = std::atoi(c + 1);
    }
    return name[0] && *port > 0 && *port < 65536;
}

void ha_task(void *)
{
    uint32_t backoff_ms = 2000;
    for (;;) {
        char h[64], r[sizeof(remote)], tok[sizeof(token)];
        {
            Lock l;
            copy_str(h, sizeof(h), host);
            copy_str(r, sizeof(r), remote);
            copy_str(tok, sizeof(tok), token);
        }
        if (!tok[0]) {
            set_state(HaState::NoConfig);
            ulTaskNotifyTake(pdTRUE, portMAX_DELAY); // ждём ввода токена на странице /ha
            continue;
        }
        if (net_status().state != NetState::Online) {
            set_state(HaState::WaitNet);
            vTaskDelay(pdMS_TO_TICKS(1000));
            continue;
        }
        char name[64];
        int port;
        if (!parse_host(h, name, sizeof(name), &port)) {
            ESP_LOGE(TAG, "Неверный адрес HA: %s", h);
            set_state(HaState::NoConfig);
            ulTaskNotifyTake(pdTRUE, portMAX_DELAY);
            continue;
        }
        const int64_t started = esp_timer_get_time();
        // Сначала домашний адрес (быстро и без шифрования), не вышло — внешний через интернет.
        ws = ws_lan;
        via_remote = false;
        SessionEnd end = session(name, port, tok);
        if (end == SessionEnd::NoConnect && r[0]) {
            char rname[sizeof(remote)];
            int rport;
            parse_host(r, rname, sizeof(rname), &rport);
            if (!std::strchr(r, ':')) rport = 443;
            ESP_LOGI(TAG, "Дома HA не отвечает — пробую через интернет: %s:%d", rname, rport);
            ws = ws_tls;
            via_remote = true;
            end = session(rname, rport, tok);
            if (end == SessionEnd::NoConnect) via_remote = false;
        }
        if (esp_timer_get_time() - started > 60000000) backoff_ms = 2000; // сессия была долгой — сеть в порядке
        { Lock l; gen++; }
        if (end == SessionEnd::Reconfigured) { backoff_ms = 2000; continue; }
        if (end == SessionEnd::AuthFailed) {
            set_state(HaState::AuthFailed);
            ulTaskNotifyTake(pdTRUE, pdMS_TO_TICKS(300000)); // новый токен или повтор через 5 мин
            continue;
        }
        set_state(HaState::Connecting);
        vTaskDelay(pdMS_TO_TICKS(backoff_ms));
        backoff_ms = backoff_ms < 30000 ? backoff_ms * 2 : 30000;
    }
}

void load_config()
{
    nvs_handle_t h;
    copy_str(host, sizeof(host), DEFAULT_HOST);
    copy_str(remote, sizeof(remote), DEFAULT_REMOTE);
    if (nvs_open(NVS_NS, NVS_READONLY, &h) != ESP_OK) return;
    size_t n = sizeof(host);
    if (nvs_get_str(h, "host", host, &n) != ESP_OK) copy_str(host, sizeof(host), DEFAULT_HOST);
    n = sizeof(token);
    if (nvs_get_str(h, "token", token, &n) != ESP_OK) token[0] = 0;
    n = sizeof(remote);
    if (nvs_get_str(h, "remote", remote, &n) != ESP_OK) copy_str(remote, sizeof(remote), DEFAULT_REMOTE);
    nvs_close(h);
}

} // namespace

void ha_start(const char *const *entity_ids, int count)
{
    mtx = xSemaphoreCreateMutex();
    cmdq = xQueueCreate(8, sizeof(Cmd));
    ids = entity_ids;
    n_ids = count < MAX_ENT ? count : MAX_ENT;
    ents = static_cast<HaEntity *>(heap_caps_calloc(MAX_ENT, sizeof(HaEntity), MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT));
    for (int i = 0; i < MAX_ENT; i++) reset_attrs(ents[i]);
    // Разбор больших JSON — в PSRAM, чтобы не съедать внутреннюю память (она нужна экрану и Wi-Fi).
    cJSON_Hooks hooks = {.malloc_fn = psram_malloc, .free_fn = free};
    cJSON_InitHooks(&hooks);
    rx = static_cast<char *>(psram_malloc(RX_CAP));
    ws_lan = esp_transport_ws_init(esp_transport_tcp_init());
    esp_transport_ws_set_path(ws_lan, "/api/websocket");
    esp_transport_handle_t ssl = esp_transport_ssl_init();
    esp_transport_ssl_crt_bundle_attach(ssl, esp_crt_bundle_attach);
    ws_tls = esp_transport_ws_init(ssl);
    esp_transport_ws_set_path(ws_tls, "/api/websocket");
    ws = ws_lan;
    load_config();
    ESP_LOGI(TAG, "HA: %s, снаружи: %s, токен %s", host, remote[0] ? remote : "нет", token[0] ? "задан" : "не задан");
    ESP_LOGI(TAG, "Свободно внутренней памяти: %u байт, наибольший блок %u", (unsigned)heap_caps_get_free_size(MALLOC_CAP_INTERNAL), (unsigned)heap_caps_get_largest_free_block(MALLOC_CAP_INTERNAL));
    // Стек в PSRAM: TLS-рукопожатию нужен стек побольше, а внутренней памяти мало. Задача не пишет во флеш.
    if (xTaskCreatePinnedToCoreWithCaps(ha_task, "ha", 12288, nullptr, 4, &task, 0, MALLOC_CAP_SPIRAM) != pdPASS)
        ESP_LOGE(TAG, "Задача HA не создана: не хватает памяти");
}

HaState ha_state() { Lock l; return state; }

uint32_t ha_generation() { Lock l; return gen; }

bool ha_entity(int index, HaEntity *out)
{
    if (index < 0 || index >= n_ids) return false;
    Lock l;
    *out = ents[index];
    return out->known;
}

bool ha_call(const char *domain, const char *service, const char *entity_id, const char *data_json)
{
    if (!cmdq) return false;
    Cmd c{};
    copy_str(c.domain, sizeof(c.domain), domain);
    copy_str(c.service, sizeof(c.service), service);
    copy_str(c.entity, sizeof(c.entity), entity_id);
    copy_str(c.data, sizeof(c.data), data_json);
    return xQueueSend(cmdq, &c, 0) == pdTRUE;
}

char *ha_dump_json()
{
    cJSON *root = cJSON_CreateObject();
    {
        Lock l;
        cJSON_AddNumberToObject(root, "state", (int)state);
        cJSON_AddNumberToObject(root, "generation", gen);
        cJSON *arr = cJSON_AddArrayToObject(root, "entities");
        for (int i = 0; i < n_ids; i++) {
            const HaEntity &e = ents[i];
            cJSON *o = cJSON_CreateObject();
            cJSON_AddStringToObject(o, "id", ids[i]);
            cJSON_AddBoolToObject(o, "known", e.known);
            cJSON_AddStringToObject(o, "state", e.state);
            if (e.changed > 0) cJSON_AddNumberToObject(o, "changed", e.changed);
            if (e.unit[0]) cJSON_AddStringToObject(o, "unit", e.unit);
            if (e.brightness >= 0) cJSON_AddNumberToObject(o, "brightness", e.brightness);
            if (e.ct_k >= 0) cJSON_AddNumberToObject(o, "color_temp_kelvin", e.ct_k);
            if (e.min_ct_k >= 0) cJSON_AddNumberToObject(o, "min_color_temp_kelvin", e.min_ct_k);
            if (e.max_ct_k >= 0) cJSON_AddNumberToObject(o, "max_color_temp_kelvin", e.max_ct_k);
            if (e.color_modes[0]) cJSON_AddStringToObject(o, "supported_color_modes", e.color_modes);
            if (e.color_mode[0]) cJSON_AddStringToObject(o, "color_mode", e.color_mode);
            if (!std::isnan(e.hue)) cJSON_AddNumberToObject(o, "hue", e.hue);
            if (!std::isnan(e.cur_temp)) cJSON_AddNumberToObject(o, "current_temperature", e.cur_temp);
            if (!std::isnan(e.temp)) cJSON_AddNumberToObject(o, "temperature", e.temp);
            if (!std::isnan(e.humidity)) cJSON_AddNumberToObject(o, "humidity", e.humidity);
            if (e.title[0]) cJSON_AddStringToObject(o, "media_title", e.title);
            if (e.hvac_modes[0]) cJSON_AddStringToObject(o, "hvac_modes", e.hvac_modes);
            if (e.fan_mode[0]) cJSON_AddStringToObject(o, "fan_mode", e.fan_mode);
            if (e.fan_modes[0]) cJSON_AddStringToObject(o, "fan_modes", e.fan_modes);
            if (!std::isnan(e.min_temp)) cJSON_AddNumberToObject(o, "min_temp", e.min_temp);
            if (!std::isnan(e.max_temp)) cJSON_AddNumberToObject(o, "max_temp", e.max_temp);
            if (!std::isnan(e.temp_step)) cJSON_AddNumberToObject(o, "temp_step", e.temp_step);
            if (!std::isnan(e.volume)) cJSON_AddNumberToObject(o, "volume", e.volume);
            if (e.muted) cJSON_AddTrueToObject(o, "muted");
            if (e.source[0]) cJSON_AddStringToObject(o, "source", e.source);
            if (e.source_list[0]) cJSON_AddStringToObject(o, "source_list", e.source_list);
            cJSON_AddItemToArray(arr, o);
        }
    }
    char *s = cJSON_PrintUnformatted(root);
    cJSON_Delete(root);
    return s;
}

void ha_get_config(char *h, size_t len, bool *has_token, char *r, size_t rlen)
{
    Lock l;
    copy_str(h, len, host);
    *has_token = token[0] != 0;
    if (r && rlen) copy_str(r, rlen, remote);
}

bool ha_via_remote() { Lock l; return state == HaState::Online && via_remote; }

void ha_set_config(const char *h, const char *tok, const char *r)
{
    {
        Lock l;
        if (h && h[0]) copy_str(host, sizeof(host), h);
        if (tok && tok[0]) copy_str(token, sizeof(token), tok);
        if (r) {
            // Принимаем и вставленную ссылку: «https://имя/» → «имя».
            for (const char *pre : {"https://", "wss://", "http://"})
                if (!std::strncmp(r, pre, std::strlen(pre))) { r += std::strlen(pre); break; }
            copy_str(remote, sizeof(remote), r);
            if (char *s = std::strchr(remote, '/')) *s = 0;
        }
        nvs_handle_t nh;
        if (nvs_open(NVS_NS, NVS_READWRITE, &nh) == ESP_OK) {
            nvs_set_str(nh, "host", host);
            nvs_set_str(nh, "remote", remote);
            if (tok && tok[0]) nvs_set_str(nh, "token", token);
            nvs_commit(nh);
            nvs_close(nh);
        }
    }
    ESP_LOGI(TAG, "Настройки HA сохранены: %s", h);
    if (task) xTaskNotifyGive(task);
}

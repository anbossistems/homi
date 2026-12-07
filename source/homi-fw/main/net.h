#pragma once
// Сеть панели: Wi-Fi (несколько сохранённых сетей, выбор самой сильной из видимых),
// точка доступа для первичной настройки, время (SNTP + RTC),
// веб-страница настройки и обновление прошивки по Wi-Fi (POST /ota).
#include <stdint.h>

enum class NetState : uint8_t {
    Connecting, // есть сохранённая сеть, подключаемся
    Online,     // подключены, есть IP
    Setup,      // точка доступа Homi-Setup для ввода сети (плюс попытки подключиться, если сеть сохранена)
};

// Подключение к новой сети, начатое с экрана (net_join).
enum class Join : uint8_t {
    Idle,
    Trying,  // идёт попытка
    Ok,      // подключились, сеть сохранена
    Failed,  // не вышло: причина в join_reason (код wifi_err_reason_t, 0 — нет ответа)
};

struct NetStatus {
    NetState state;
    char ssid[33];     // текущая сеть (к которой подключены или подключаемся)
    char ip[16];       // IP в сети
    int8_t rssi;       // уровень сигнала, дБм
    char ap_ssid[16];  // точка доступа настройки
    char ap_pass[12];  // её пароль (показывается на экране)
    char key[12];      // ключ для смены сети и OTA из домашней сети (показывается на экране)
    bool time_ok;      // время синхронизировано (SNTP) или взято из RTC
    Join join;
    uint8_t join_reason;
    char join_ssid[33];
    uint8_t saved;     // сколько сетей сохранено
};

// Сеть из результатов поиска.
struct NetAp {
    char ssid[33];
    int8_t rssi;
    bool secure;   // нужен пароль
    bool saved;    // есть в сохранённых
    bool current;  // подключены к ней сейчас
};

// Запуск после bsp_init(): читает настройки из NVS, подключается или поднимает точку доступа.
void net_start();
// Копия текущего состояния (потокобезопасно).
NetStatus net_status();

// Поиск сетей (асинхронно, ~2 с). Результаты — net_scan_results, номер свежего поиска — net_scan_gen.
void net_scan();
bool net_scanning();
uint32_t net_scan_gen();
// Видимые сети без повторов, по убыванию сигнала. Возвращает количество.
int net_scan_results(NetAp *out, int max);
// Сохранённые сети, которых сейчас не видно (для «забыть»). Возвращает количество.
int net_saved_hidden(NetAp *out, int max);

// Подключиться к сети. pass == nullptr — взять сохранённый пароль.
// Новая сеть сохраняется, только если подключение удалось; иначе панель вернётся к известным сетям.
void net_join(const char *ssid, const char *pass);
// Забыть сохранённую сеть (если подключены к ней — отключиться и выбрать другую).
void net_forget(const char *ssid);
// Текст причины неудачи для экрана.
const char *net_reason_text(uint8_t reason);

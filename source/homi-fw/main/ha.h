#pragma once
// Клиент Home Assistant WebSocket API: вход по токену, подписка на сущности (subscribe_entities),
// вызов служб. Работает в своей задаче; интерфейс читает снимки состояния и шлёт команды через очередь.
#include <cstddef>
#include <cstdint>

enum class HaState {
    NoConfig,   // нет токена — нужно ввести на странице http://<IP панели>/ha
    WaitNet,    // ждём Wi-Fi
    Connecting, // подключаемся / входим
    AuthFailed, // HA отверг токен
    Online,     // подписка активна
};

struct HaEntity {
    bool known;          // HA уже прислал состояние
    char state[32];      // "on", "off", "cool", "playing", "23.5", "unavailable", …
    double changed;      // last_changed — когда менялось состояние, секунды Unix (0 — неизвестно)
    char unit[8];        // unit_of_measurement (у датчиков)
    int brightness;      // 0–255 или -1
    // Свет: цветовая температура, К (-1 — нет); пределы есть и у выключенной лампы, если она умеет тон.
    int ct_k, min_ct_k, max_ct_k;
    char color_modes[64]; // supported_color_modes через запятую: "color_temp,brightness", …
    char color_mode[16];  // текущий: "color_temp", "hs", …
    float hue;            // hs_color[0], 0…360, или NAN
    float cur_temp;      // current_temperature (климат) или NAN
    float temp;          // temperature (климат: цель, погода: улица) или NAN
    float humidity;      // humidity или NAN
    char title[64];      // media_title
    // Климат
    char hvac_modes[96]; // hvac_modes через запятую: "off,cool,heat,…"
    char fan_mode[16];
    char fan_modes[96];  // через запятую
    float min_temp, max_temp, temp_step;
    // Медиаплееры
    float volume;        // volume_level 0…1 или NAN
    bool muted;
    char source[40];
    char source_list[200]; // через запятую
};

// Запуск. ids — список сущностей для подписки (строки должны жить всё время работы).
void ha_start(const char *const *ids, int count);

HaState ha_state();
// Растёт при каждом изменении состояния сущностей или связи — интерфейсу достаточно сравнить.
uint32_t ha_generation();
// Снимок состояния сущности по номеру в списке ha_start.
bool ha_entity(int index, HaEntity *out);
// Вызвать службу для сущности (не блокирует). data_json — необязательные поля service_data, например "{\"temperature\":24}".
bool ha_call(const char *domain, const char *service, const char *entity_id, const char *data_json = nullptr);

// Отладка: JSON со всеми сущностями и их состоянием (для страницы /ha/state). Вызывающий освобождает через cJSON_free.
char *ha_dump_json();

// Настройки (NVS "ha"): адрес в домашней сети "хост:порт", внешний адрес (имя сервера для доступа
// из интернета по https, напр. Tailscale Funnel; пусто — только дома) и токен.
// Пустой token при сохранении — оставить прежний; remote == nullptr — не менять.
void ha_get_config(char *host, size_t host_len, bool *has_token, char *remote = nullptr, size_t remote_len = 0);
void ha_set_config(const char *host, const char *token, const char *remote = nullptr);
// Через какой адрес сейчас связь: true — внешний (интернет), false — домашний.
bool ha_via_remote();

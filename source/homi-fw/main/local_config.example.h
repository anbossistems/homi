#pragma once
// Домашние настройки, которые не публикуются.
// Скопируйте этот файл в local_config.h (он в .gitignore) и впишите свои значения.
// Без local_config.h сборка возьмёт значения из этого примера.

// Адрес Home Assistant по умолчанию (host:port). Его же можно сменить на странице панели /ha.
#define HOMI_HA_HOST "192.168.1.10:8123"

// Сущности Яндекс Станций в HA (в ID есть серийный номер устройства).
#define HOMI_STATION_ZAL "media_player.yandex_station_zal"
#define HOMI_STATION_SPALNIA "media_player.yandex_station_spalnia"

// Адрес HA снаружи, для работы вне дома (например, Tailscale Funnel: имя.ts.net, https).
// Пусто — только домашняя сеть. Можно сменить на странице панели /ha.
#define HOMI_HA_REMOTE ""

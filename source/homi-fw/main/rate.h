#pragma once
// Курс доллара Нацбанка РК: раз в час с nationalbank.kz/rss/rates_all.xml (HTTPS, память TLS в PSRAM).

struct Rate {
    bool ok = false;
    float usd = 0;    // ₸ за $
    float change = 0; // изменение к прошлому курсу, ₸
};

// Запустить фоновую загрузку (после net_start).
void rate_start();
// Последний полученный курс (копия, потокобезопасно).
Rate rate_get();

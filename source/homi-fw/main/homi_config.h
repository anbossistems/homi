#pragma once
// Берёт локальные настройки, если они есть, иначе — пример.
#if __has_include("local_config.h")
#include "local_config.h"
#else
#include "local_config.example.h"
#endif

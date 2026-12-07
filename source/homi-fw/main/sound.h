#pragma once
// Звук (динамик ES8311 + усилитель). Своя задача: кодек и I2S включаются только на время звука
// и выключаются после — внутренняя память занята лишь пока звучит, усилитель в покое не шипит.

enum class Ring { Timer, Alarm };

void sound_start();
// Короткий «бип» (проверка звука).
void sound_beep();
// Голоса Хоми — короткие «бип-буп» под эмоцию. Во время звонка не звучат.
enum class Chirp { Hello, Happy, Sleepy, Sad, Surprise, Hmm, Ping, Alert, Angry, Laugh, Dizzy };
void sound_chirp(Chirp c);
// Звонок: повторяется, пока не вызовут sound_stop() (или 2 минуты — потом замолкает сам).
void sound_ring(Ring kind);
void sound_stop();
bool sound_ringing();

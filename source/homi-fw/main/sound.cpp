#include "sound.h"

#include <cmath>
#include <cstring>

#include "bsp/esp-bsp.h"
#include "esp_codec_dev.h"
#include "esp_heap_caps.h"
#include "esp_log.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/queue.h"
#include "freertos/task.h"

namespace {

const char *TAG = "sound";

constexpr int RATE = 22050;               // как настраивает BSP по умолчанию: 16 бит, моно
constexpr int CHUNK = RATE / 50;          // 20 мс — между кусками проверяем «стоп»
constexpr int VOLUME = 80;                // 0–100
constexpr int64_t RING_MAX_US = 120000000; // звонок сам замолкает через 2 мин

// Команда: 0–3 — служебные, дальше — голоса Хоми (CHIRP0 + номер Chirp).
enum class Cmd : uint8_t { Beep, RingTimer, RingAlarm, Stop, Chirp0 = 16 };

QueueHandle_t q;
volatile bool ringing = false;
int16_t *buf; // CHUNK отсчётов, в PSRAM

// Нота: частота (0 — тишина), длительность и частота в конце (глиссандо; 0 — без скольжения).
struct Note { int hz, ms, hz_end = 0; };

// Таймер — три коротких «пи» и пауза; будильник — двухтонный «ди-дон» дважды и пауза.
const Note BEEP[] = {{1320, 70}};
const Note TIMER[] = {{1760, 120}, {0, 90}, {1760, 120}, {0, 90}, {1760, 120}, {0, 700}};
const Note ALARM[] = {{988, 180}, {784, 260}, {0, 120}, {988, 180}, {784, 260}, {0, 800}};

// Голоса Хоми: короткие «бип-буп» со скольжением — звучат как речь, а не как писк.
struct Melody { const Note *notes; int n; };
const Note CH_HELLO[] = {{620, 90, 1180}, {0, 45}, {900, 120, 1500}};
const Note CH_HAPPY[] = {{1047, 70}, {1319, 70}, {1568, 120, 1760}};
const Note CH_SLEEPY[] = {{700, 420, 380}};
const Note CH_SAD[] = {{820, 260, 560}, {0, 60}, {600, 340, 400}};
const Note CH_SURPRISE[] = {{700, 160, 1750}};
const Note CH_HMM[] = {{520, 140, 560}, {0, 50}, {560, 200, 480}};
const Note CH_PING[] = {{1500, 60}};
const Note CH_ALERT[] = {{1600, 90}, {0, 70}, {1600, 90}};
const Note CH_ANGRY[] = {{300, 130, 260}, {0, 40}, {300, 160, 240}};
const Note CH_LAUGH[] = {{1250, 60, 950}, {0, 40}, {1250, 60, 950}, {0, 40}, {1250, 60, 950}, {0, 40}, {1300, 80, 900}};
const Note CH_DIZZY[] = {{1400, 380, 500}, {500, 260, 1000}, {1000, 220, 600}};
#define M(a) {a, sizeof(a) / sizeof(a[0])}
const Melody CHIRPS[] = {M(CH_HELLO), M(CH_HAPPY), M(CH_SLEEPY), M(CH_SAD), M(CH_SURPRISE), M(CH_HMM),
                         M(CH_PING),  M(CH_ALERT), M(CH_ANGRY),  M(CH_LAUGH), M(CH_DIZZY)};
#undef M
constexpr int N_CHIRPS = sizeof(CHIRPS) / sizeof(CHIRPS[0]);
float note_amp = 0.55f; // голоса Хоми — тише звонка

esp_codec_dev_handle_t open_speaker()
{
    const size_t before = heap_caps_get_free_size(MALLOC_CAP_INTERNAL);
    esp_codec_dev_handle_t c = bsp_audio_codec_speaker_init();
    if (!c) { ESP_LOGE(TAG, "Динамик не запустился"); bsp_audio_deinit(); return nullptr; }
    esp_codec_dev_sample_info_t fs = {};
    fs.bits_per_sample = 16;
    fs.channel = 1;
    fs.sample_rate = RATE;
    if (esp_codec_dev_open(c, &fs) != ESP_CODEC_DEV_OK) {
        ESP_LOGE(TAG, "Кодек не открылся");
        bsp_audio_deinit();
        return nullptr;
    }
    esp_codec_dev_set_out_vol(c, VOLUME);
    ESP_LOGI(TAG, "Динамик включён; внутр. память %u → %u", (unsigned)before,
             (unsigned)heap_caps_get_free_size(MALLOC_CAP_INTERNAL));
    return c;
}

void close_speaker(esp_codec_dev_handle_t c)
{
    esp_codec_dev_close(c);
    bsp_audio_deinit();
    ESP_LOGI(TAG, "Динамик выключен; внутр. память %u", (unsigned)heap_caps_get_free_size(MALLOC_CAP_INTERNAL));
}

// Играет ноту кусками по 20 мс; false — пришла команда (стоп или новый звук), прерываемся.
bool play_note(esp_codec_dev_handle_t c, const Note &n)
{
    const int total = RATE * n.ms / 1000;
    const int fade = RATE / 200; // 5 мс плавного входа/выхода — без щелчков
    float phase = 0;
    const float f0 = (float)n.hz, f1 = n.hz_end ? (float)n.hz_end : f0;
    for (int done = 0; done < total;) {
        if (uxQueueMessagesWaiting(q)) return false;
        const int len = total - done < CHUNK ? total - done : CHUNK;
        for (int i = 0; i < len; i++) {
            const int k = done + i;
            float amp = 0;
            if (n.hz) {
                amp = note_amp;
                if (k < fade) amp *= (float)k / fade;
                else if (total - k < fade) amp *= (float)(total - k) / fade;
            }
            buf[i] = (int16_t)(std::sin(phase) * amp * 32767);
            phase += 2 * (float)M_PI * (f0 + (f1 - f0) * k / total) / RATE;
            if (phase > 2 * (float)M_PI) phase -= 2 * (float)M_PI;
        }
        esp_codec_dev_write(c, buf, len * sizeof(int16_t));
        done += len;
    }
    return true;
}

// Играет мелодию; false — прервали.
bool play(esp_codec_dev_handle_t c, const Note *notes, int n)
{
    for (int i = 0; i < n; i++)
        if (!play_note(c, notes[i])) return false;
    return true;
}

void sound_task(void *)
{
    for (;;) {
        Cmd cmd;
        xQueueReceive(q, &cmd, portMAX_DELAY);
        if (cmd == Cmd::Stop) { ringing = false; continue; }
        esp_codec_dev_handle_t c = open_speaker();
        if (!c) { ringing = false; continue; }
        // Пока динамик открыт, следующие команды берём сразу, без выключения между ними.
        for (;;) {
            note_amp = 0.55f;
            if (cmd == Cmd::Beep) {
                play(c, BEEP, sizeof(BEEP) / sizeof(BEEP[0]));
            } else if ((int)cmd >= (int)Cmd::Chirp0 && (int)cmd < (int)Cmd::Chirp0 + N_CHIRPS) {
                note_amp = 0.38f;
                const Melody &m = CHIRPS[(int)cmd - (int)Cmd::Chirp0];
                play(c, m.notes, m.n);
            } else if (cmd == Cmd::RingTimer || cmd == Cmd::RingAlarm) {
                ringing = true;
                const Note *mel = cmd == Cmd::RingTimer ? TIMER : ALARM;
                const int n = cmd == Cmd::RingTimer ? sizeof(TIMER) / sizeof(TIMER[0]) : sizeof(ALARM) / sizeof(ALARM[0]);
                const int64_t until = esp_timer_get_time() + RING_MAX_US;
                while (play(c, mel, n) && esp_timer_get_time() < until) {}
                if (esp_timer_get_time() >= until) ESP_LOGI(TAG, "Звонок: 2 мин без ответа — замолкаю");
                ringing = false;
            }
            // Хвост тишины, чтобы последний звук доиграл из буферов I2S до выключения усилителя.
            if (!uxQueueMessagesWaiting(q)) play_note(c, {0, 120});
            if (xQueueReceive(q, &cmd, 0) != pdTRUE || cmd == Cmd::Stop) break;
        }
        ringing = false;
        close_speaker(c);
    }
}

void send(Cmd c)
{
    if (q) xQueueSend(q, &c, 0);
}

} // namespace

void sound_start()
{
    q = xQueueCreate(4, sizeof(Cmd));
    buf = (int16_t *)heap_caps_malloc(CHUNK * sizeof(int16_t), MALLOC_CAP_SPIRAM);
    if (!q || !buf) { ESP_LOGE(TAG, "Нет памяти под звук"); return; }
    if (xTaskCreatePinnedToCoreWithCaps(sound_task, "sound", 4096, nullptr, 5, nullptr, 1, MALLOC_CAP_SPIRAM) != pdPASS)
        ESP_LOGE(TAG, "Задача звука не создана");
}

void sound_beep() { send(Cmd::Beep); }
void sound_chirp(Chirp c)
{
    if (ringing) return; // звонок важнее — не перебиваем
    send((Cmd)((int)Cmd::Chirp0 + (int)c));
}
void sound_ring(Ring kind) { ringing = true; send(kind == Ring::Timer ? Cmd::RingTimer : Cmd::RingAlarm); }
void sound_stop() { send(Cmd::Stop); }
bool sound_ringing() { return ringing; }

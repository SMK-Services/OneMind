/* I2S speaker (MAX98357A) for esp32-01 — LEGACY I2S TX + RING-BUFFER streaming.
 *
 * A producer task streams the TTS WAV over HTTP (reading FAST so the TCP socket
 * is never idle) into a fixed 16 KB FreeRTOS ring buffer. A consumer task drains
 * the ring to I2S at real-time (i2s_write blocks = pacing). This keeps the
 * socket active, bounds RAM (no big malloc -> no OOM), and plays any length
 * smoothly at full 22050 Hz.
 *
 * Pins: BCLK=23  WS/LRC=4  DIN=5.  22050 Hz, 16-bit mono.
 */
#include "htsn_audio.h"

#include "esp_log.h"
#include "driver/i2s.h"
#include "esp_http_client.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "freertos/queue.h"
#include "freertos/ringbuf.h"

#include <string.h>
#include <stdlib.h>
#include <math.h>

static const char *TAG = "audio";

#define AUDIO_BCLK_GPIO 23
#define AUDIO_WS_GPIO   4
#define AUDIO_DIN_GPIO  5
#define AUDIO_PORT      I2S_NUM_0
#define AUDIO_RATE      22050
#define AUDIO_URL_MAX   256
#define RING_BYTES      16384

typedef struct { int kind; int freq; int ms; char url[AUDIO_URL_MAX]; } audio_msg;

static bool s_ready = false;
static RingbufHandle_t s_rb = NULL;
static QueueHandle_t s_q = NULL;
static volatile bool s_producing = false;
static volatile int64_t s_last_us = 0;

bool htsn_audio_ready(void) { return s_ready; }
bool htsn_audio_busy(void)
{
    return s_producing || (esp_timer_get_time() - s_last_us) < 500000;
}
void htsn_audio_stream_b64(const char *b64) { (void)b64; }   /* unused */

static void i2s_write_n(const void *d, size_t len)
{
    const uint8_t *p = d;
    size_t off = 0;
    while (off < len) {
        size_t chunk = len - off;
        if (chunk > 1024) chunk = 1024;
        size_t w = 0;
        if (i2s_write(AUDIO_PORT, p + off, chunk, &w, pdMS_TO_TICKS(1000)) != ESP_OK) break;
        if (w == 0) break;
        off += w;
    }
}

static void write_silence(void)
{
    static const int16_t z[1024] = {0};
    size_t w = 0;
    i2s_write(AUDIO_PORT, z, sizeof(z), &w, pdMS_TO_TICKS(200));
}

/* ---- consumer: drain ring -> I2S (silence when empty) ---- */
static void audio_task(void *arg)
{
    (void)arg;
    for (;;) {
        size_t len = 0;
        uint8_t *d = xRingbufferReceiveUpTo(s_rb, &len, pdMS_TO_TICKS(50), 512);
        if (d) {
            i2s_write_n(d, len);
            vRingbufferReturnItem(s_rb, d);
            s_last_us = esp_timer_get_time();
        } else {
            write_silence();
        }
    }
}

/* ---- producer helpers ---- */
static void rb_send(const void *d, size_t len)
{
    size_t off = 0;
    while (off < len) {
        size_t chunk = len - off;
        if (chunk > 512) chunk = 512;
        if (xRingbufferSend(s_rb, (const uint8_t *)d + off, chunk, pdMS_TO_TICKS(2000)) != pdTRUE) {
            ESP_LOGW(TAG, "ring full, dropped %u", (unsigned)chunk);
            break;
        }
        off += chunk;
    }
}

static void play_tone(int hz, int ms)
{
    if (hz <= 0 || ms <= 0) return;
    int total = AUDIO_RATE * ms / 1000;
    int16_t b[256];
    int n = 0;
    for (int i = 0; i < total; i++) {
        b[n++] = (int16_t)(11000.0f * sinf(2.0f * (float)M_PI * (float)hz * (float)i / (float)AUDIO_RATE));
        if (n == 256) { rb_send(b, sizeof(b)); n = 0; }
    }
    if (n) rb_send(b, (size_t)n * 2);
    ESP_LOGI(TAG, "tone %d Hz %d ms", hz, ms);
}

static void stream_url(const char *url)
{
    esp_http_client_config_t cfg = { .url = url, .timeout_ms = 12000 };
    esp_http_client_handle_t c = esp_http_client_init(&cfg);
    if (!c) return;
    if (esp_http_client_open(c, 0) == ESP_OK) {
        esp_http_client_fetch_headers(c);
        uint8_t head[512]; int hg = 0, r;
        while (hg < 512) { r = esp_http_client_read(c, (char *)head + hg, 512 - hg); if (r <= 0) break; hg += r; }
        int ds = -1;
        for (int i = 0; i + 4 <= hg; i++)
            if (!memcmp(head + i, "data", 4)) { ds = i + 8; break; }
        if (ds < 0) ds = 44;
        if (ds > hg) ds = hg;
        if (hg - ds > 0) rb_send(head + ds, (size_t)(hg - ds));
        uint8_t buf[512];
        while ((r = esp_http_client_read(c, (char *)buf, sizeof(buf))) > 0) {
            rb_send(buf, (size_t)r);           /* fast read -> ring; consumer paces */
        }
        esp_http_client_close(c);
    } else {
        ESP_LOGW(TAG, "open fail %s", url);
    }
    esp_http_client_cleanup(c);
}

/* ---- producer task ---- */
static void stream_task(void *arg)
{
    (void)arg;
    audio_msg m;
    for (;;) {
        if (xQueueReceive(s_q, &m, portMAX_DELAY) != pdTRUE) continue;
        s_producing = true;
        s_last_us = esp_timer_get_time();
        if (m.kind == 0) play_tone(m.freq, m.ms);
        else stream_url(m.url);
        s_producing = false;
        s_last_us = esp_timer_get_time();
    }
}

void htsn_audio_tone(int hz, int ms)
{
    if (!s_ready) return;
    audio_msg m = { .kind = 0, .freq = hz, .ms = ms };
    xQueueSend(s_q, &m, 0);
}

void htsn_audio_play_url(const char *url)
{
    if (!s_ready || !url || !url[0]) return;
    audio_msg m = { .kind = 1 };
    strncpy(m.url, url, sizeof(m.url) - 1);
    xQueueSend(s_q, &m, 0);
}

void htsn_audio_init(void)
{
    if (s_ready) return;
    i2s_config_t cfg = {
        .mode = I2S_MODE_MASTER | I2S_MODE_TX,
        .sample_rate = AUDIO_RATE,
        .bits_per_sample = I2S_BITS_PER_SAMPLE_16BIT,
        .channel_format = I2S_CHANNEL_FMT_ONLY_LEFT,
        .communication_format = I2S_COMM_FORMAT_STAND_I2S,
        .intr_alloc_flags = ESP_INTR_FLAG_LEVEL1,
        .dma_buf_count = 6, .dma_buf_len = 256, .use_apll = false,
        .tx_desc_auto_clear = true, .fixed_mclk = 0,
    };
    if (i2s_driver_install(AUDIO_PORT, &cfg, 0, NULL) != ESP_OK) { ESP_LOGW(TAG, "install fail"); return; }
    i2s_pin_config_t pins = {
        .mck_io_num = I2S_PIN_NO_CHANGE, .bck_io_num = AUDIO_BCLK_GPIO,
        .ws_io_num = AUDIO_WS_GPIO, .data_out_num = AUDIO_DIN_GPIO, .data_in_num = I2S_PIN_NO_CHANGE,
    };
    if (i2s_set_pin(AUDIO_PORT, &pins) != ESP_OK) { ESP_LOGW(TAG, "set_pin fail"); return; }
    s_rb = xRingbufferCreate(RING_BYTES, RINGBUF_TYPE_BYTEBUF);
    s_q = xQueueCreate(4, sizeof(audio_msg));
    xTaskCreate(audio_task, "htsn_audio", 4096, NULL, 5, NULL);   /* consumer (drain->I2S) */
    xTaskCreate(stream_task, "htsn_stream", 6144, NULL, 3, NULL); /* producer (HTTP->ring) */
    s_ready = true;
    ESP_LOGI(TAG, "MAX98357A legacy+ring %d B (BCLK23 WS4 DIN5 %d)", RING_BYTES, AUDIO_RATE);
}

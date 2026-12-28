#include "htsn_sonar.h"

#include "esp_log.h"
#include "esp_timer.h"
#include "esp_rom_sys.h"
#include "driver/gpio.h"
#include "driver/ledc.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <math.h>

static const char *TAG = "sonar";

/* ---- pins (esp32-02 actor board) ---- */
#ifndef HTSN_SONAR_TRIG_GPIO
#define HTSN_SONAR_TRIG_GPIO GPIO_NUM_13
#endif
/* ECHO moved from GPIO14 to GPIO36 (input-only is fine - the HC-SR04 echo is
 * actively driven through the 1k/2k divider, no pull-up needed) so GPIO14 can
 * serve as M0's tach input (pull-up capable) on the motor board. */
#ifndef HTSN_SONAR_ECHO_GPIO
#define HTSN_SONAR_ECHO_GPIO GPIO_NUM_36
#endif
#ifndef HTSN_SONAR_SERVO_GPIO
#define HTSN_SONAR_SERVO_GPIO GPIO_NUM_18
#endif
/* Tilt motor (up/down) on the camera head: second SG90, own LEDC channel on
 * the same 50 Hz timer. D19 is free on the actor board (buttons are 32/4/34/35
 * there); the D23 header pin proved unreliable, so the tilt moved to D19. */
#ifndef HTSN_SONAR_TILT_GPIO
#define HTSN_SONAR_TILT_GPIO GPIO_NUM_19
#endif

#define SONAR_ECHO_TIMEOUT_US  40000
#define SONAR_SWEEP_ANGLES     180          /* one step per degree */
#define SONAR_STEP_MS          35           /* time per angle step */
#define SERVO_FREQ_HZ          50           /* SG90: 50 Hz */
#define SERVO_MIN_US           1000         /* 0 deg (safe SG90 pulse) */
#define SERVO_MAX_US           2000         /* 180 deg (safe SG90 pulse) */
#define SERVO_DUTY_RES         LEDC_TIMER_14_BIT   /* enum: select 14-bit resolution */
#define SERVO_DUTY_MAX         (1u << 14)          /* 16384 = max duty count at 14-bit */
/* Auto both-motors test sweep: runs at boot and then repeats on this period.
 * It is skipped whenever the head has been manually/tracker-driven within one
 * period, so it yields to active control (person tracking, manual commands). */
#define AUTO_TEST_INTERVAL_MS  60000

static char g_dev_id[32] = "esp32-02";
static htsn_mqtt *g_mq = NULL;

static int16_t g_sweep[SONAR_SWEEP_ANGLES];
static int g_sweep_len = 0;
static int32_t g_sweep_id = 0;
static bool g_sweep_ok = false;

static volatile bool g_trigger = false;
static volatile bool g_sweeping = false;
static volatile bool g_test = false;
static volatile int  g_cur_angle = -1;
static volatile int  g_tilt = -1;
/* ms timestamp of the last manual/tracker servo command (deg/tilt). The auto
 * test sweep yields when this is recent, so it never fights active control. */
static volatile int64_t g_last_manual_ms = 0;
static int64_t g_last_auto_test_ms = 0;

/* ---------------- servos (SG90, 50 Hz PWM, one LEDC channel each) ----------------
 * Pan  (sides,  left/right)  -> GPIO18 / LEDC_CHANNEL_1
 * Tilt (up/down)             -> GPIO19 / LEDC_CHANNEL_2
 * duty = (us / 20000) * 2^14. 20000 us is the 50 Hz period; SERVO_DUTY_MAX
 * (16384) is the max count for 14-bit resolution. (The old code used the
 * LEDC_TIMER_14_BIT *enum* value (14) here, giving ~0-1 counts = no pulse, so
 * the servo never moved.) */
static void set_us(ledc_channel_t ch, uint16_t us) {
    uint32_t duty = ((uint32_t)us * SERVO_DUTY_MAX) / 20000u;
    ledc_set_duty(LEDC_LOW_SPEED_MODE, ch, duty);
    ledc_update_duty(LEDC_LOW_SPEED_MODE, ch);
}

static void deg_to_us(int deg, uint16_t *us) {
    if (deg < 0) deg = 0;
    if (deg > 180) deg = 180;
    *us = (uint16_t)(SERVO_MIN_US + (deg * (SERVO_MAX_US - SERVO_MIN_US)) / 180);
}

static void pan_set_angle(int deg) {
    uint16_t us;
    deg_to_us(deg, &us);
    set_us(LEDC_CHANNEL_1, us);
}

static void tilt_set_angle(int deg) {
    uint16_t us;
    deg_to_us(deg, &us);
    set_us(LEDC_CHANNEL_2, us);
}

/* ---------------- HC-SR04 read (blocking echo) ---------------- */
static int sonar_read_cm(void) {
    gpio_set_level(HTSN_SONAR_TRIG_GPIO, 0);
    esp_rom_delay_us(5);
    gpio_set_level(HTSN_SONAR_TRIG_GPIO, 1);
    esp_rom_delay_us(10);
    gpio_set_level(HTSN_SONAR_TRIG_GPIO, 0);

    int64_t t0 = esp_timer_get_time();
    while (gpio_get_level(HTSN_SONAR_ECHO_GPIO) == 0) {
        if (esp_timer_get_time() - t0 > SONAR_ECHO_TIMEOUT_US) return -1;
    }
    int64_t rise = esp_timer_get_time();
    while (gpio_get_level(HTSN_SONAR_ECHO_GPIO) == 1) {
        if (esp_timer_get_time() - t0 > SONAR_ECHO_TIMEOUT_US) {
            rise = -1;
            break;
        }
    }
    if (rise < 0) return -1;
    int64_t fall = esp_timer_get_time();
    float cm = (float)(fall - rise) / 58.0f;
    if (cm < 2.0f || cm > 400.0f) return -1;
    return (int)cm;
}

/* ---------------- publish sweep ---------------- */
static void publish_sweep(void) {
    if (!g_mq || g_sweep_len <= 0) return;
    /* {"id":"esp32-02","sonar":{"id":N,"sweep":[cm,..]},"ts":<unix>} */
    int buflen = 32 + g_sweep_len * 7;
    char *buf = malloc((size_t)buflen);
    if (!buf) return;
    int n = snprintf(buf, buflen, "{\"id\":\"%s\",\"sonar\":{\"id\":%ld,\"sweep\":[",
                     g_dev_id, (long)g_sweep_id);
    for (int i = 0; i < g_sweep_len; i++)
        n += snprintf(buf + n, buflen - n, "%s%d", i ? "," : "", g_sweep[i]);
    snprintf(buf + n, buflen - n, "]},\"ts\":%lld",
             (long long)esp_timer_get_time() / 1000000);
    htsn_mqtt_publish(g_mq, "tsn/sonar", buf);
    free(buf);
}

/* ---------------- full-range test sweep ----------------
 * Steps pan+tilt TOGETHER through the corners of the full range and parks
 * home. Both motors are commanded at the same instant each step, so it doubles
 * as a "can both motors move at once" (power-rail) check: if the 5 V supply is
 * marginal you'll see them stagger/lag instead of moving in unison. Runs on the
 * sonar task, so the MQTT command handler acks immediately (non-blocking). */
static void run_test_sweep(void) {
    /*  (pan, tilt) corners: near-low -> near-high diagonal -> far-high ->
     *   far-low diagonal -> home. 180/0 and 0/180 are the full-travel corners. */
    static const int pan[5]  = {0,   180, 180, 0,   90};
    static const int tilt[5] = {0,   0,   180, 180, 90};
    g_sweeping = true;                    /* hold the servos: no sonar sweep mid-test */
    ESP_LOGI(TAG, "test sweep: 5 corner steps, both motors together");
    for (int i = 0; i < 5; i++) {
        pan_set_angle(pan[i]);
        tilt_set_angle(tilt[i]);
        g_cur_angle = pan[i];
        g_tilt = tilt[i];
        ESP_LOGI(TAG, "test step %d: pan=%d tilt=%d", i, pan[i], tilt[i]);
        vTaskDelay(pdMS_TO_TICKS(1500));  /* let both servos reach the corner */
    }
    g_sweeping = false;
    ESP_LOGI(TAG, "test sweep done (parked 90/90)");
}

/* ---------------- sweep task ---------------- */
static void sonar_task(void *arg) {
    (void)arg;
    vTaskDelay(pdMS_TO_TICKS(500));   /* let the servo settle after init */

    ESP_LOGI(TAG, "pan self-test: hold 0/90/180/90/0 then sweep+range");
    { static const int holds[] = {0, 90, 180, 90, 0};
      for (int i = 0; i < 5; i++) {
          pan_set_angle(holds[i]);
          ESP_LOGI(TAG, "pan hold %d deg", holds[i]);
          vTaskDelay(pdMS_TO_TICKS(800));
      } }
    for (int a = 0; a <= 180; a += 15) {
        pan_set_angle(a);
        vTaskDelay(pdMS_TO_TICKS(150));
        int cm = sonar_read_cm();
        ESP_LOGI(TAG, "selftest %3d deg -> %d cm", a, cm);
    }
    for (int a = 180; a >= 0; a -= 15) {
        pan_set_angle(a);
        vTaskDelay(pdMS_TO_TICKS(150));
        int cm = sonar_read_cm();
        ESP_LOGI(TAG, "selftest %3d deg -> %d cm", a, cm);
    }
    pan_set_angle(90);
    vTaskDelay(pdMS_TO_TICKS(300));

    ESP_LOGI(TAG, "tilt self-test: hold 0/90/180/90");
    { static const int holds[] = {0, 90, 180, 90};
      for (int i = 0; i < 4; i++) {
          tilt_set_angle(holds[i]);
          ESP_LOGI(TAG, "tilt hold %d deg", holds[i]);
          vTaskDelay(pdMS_TO_TICKS(800));
      } }
    tilt_set_angle(90);
    vTaskDelay(pdMS_TO_TICKS(300));
    ESP_LOGI(TAG, "servo self-test done (pan+tilt parked at 90)");

    /* Automatic both-motors check on every boot: step pan+tilt together
     * through the full-travel corners so a marginal 5 V rail (motors
     * staggering instead of moving in unison) is visible without anyone
     * having to send {"test":1}. It then repeats every AUTO_TEST_INTERVAL_MS
     * (see the loop) while the head is idle. */
    run_test_sweep();
    g_last_auto_test_ms = esp_timer_get_time() / 1000;  /* next run in one period */

    for (;;) {
        vTaskDelay(pdMS_TO_TICKS(20));
        if (g_test) {
            g_test = false;
            while (g_sweeping) vTaskDelay(pdMS_TO_TICKS(100)); /* wait out a sonar sweep */
            run_test_sweep();
            g_last_auto_test_ms = esp_timer_get_time() / 1000;
            continue;
        }
        /* Periodic auto both-motors test (runs after boot too): only when the
         * servos are free, no motion sweep is pending, a full period has passed
         * since the last auto test, AND since the last manual/tracker command
         * (so it yields to active control and never fights the person tracker). */
        if (!g_sweeping && !g_trigger) {
            int64_t now = esp_timer_get_time() / 1000;
            if (now - g_last_auto_test_ms >= AUTO_TEST_INTERVAL_MS &&
                now - g_last_manual_ms >= AUTO_TEST_INTERVAL_MS) {
                g_last_auto_test_ms = now;
                run_test_sweep();
                continue;
            }
        }
        if (!g_trigger) continue;
        g_trigger = false;
        if (g_sweeping) continue;
        g_sweeping = true;
        ESP_LOGI(TAG, "sonar sweep start (motion)");

        for (int a = 0; a < SONAR_SWEEP_ANGLES; a++) {
            g_cur_angle = a;
            pan_set_angle(a);
            vTaskDelay(pdMS_TO_TICKS(SONAR_STEP_MS));  /* let servo move + echo settle */
            int cm = sonar_read_cm();
            g_sweep[a] = (int16_t)(cm < 0 ? -1 : cm);
        }
        pan_set_angle(90);             /* return to park position */
        g_sweep_len = SONAR_SWEEP_ANGLES;
        g_sweep_id++;
        g_sweep_ok = true;
        g_cur_angle = -1;
        g_sweeping = false;
        publish_sweep();
        ESP_LOGI(TAG, "sonar sweep done (%d angles)", g_sweep_len);
    }
}

/* ---------------- public API ---------------- */

void htsn_sonar_init(const char *device_id, htsn_mqtt *mq) {
    if (device_id) snprintf(g_dev_id, sizeof(g_dev_id), "%s", device_id);
    g_mq = mq;

    gpio_config_t io = {0};
    io.pin_bit_mask = (1ULL << HTSN_SONAR_TRIG_GPIO);
    io.mode = GPIO_MODE_OUTPUT;
    gpio_config(&io);
    gpio_set_level(HTSN_SONAR_TRIG_GPIO, 0);

    io.pin_bit_mask = (1ULL << HTSN_SONAR_ECHO_GPIO);
    io.mode = GPIO_MODE_INPUT;
    io.pull_up_en = GPIO_PULLUP_DISABLE;
    io.pull_down_en = GPIO_PULLDOWN_ENABLE;
    gpio_config(&io);

    /* servo PWM channel */
    ledc_timer_config_t tc = {
        .speed_mode = LEDC_LOW_SPEED_MODE,
        .duty_resolution = SERVO_DUTY_RES,
        .timer_num = LEDC_TIMER_1,
        .freq_hz = SERVO_FREQ_HZ,
        .clk_cfg = LEDC_AUTO_CLK,
    };
    esp_err_t er_timer = ledc_timer_config(&tc);
    ledc_channel_config_t ch = {
        .gpio_num = HTSN_SONAR_SERVO_GPIO,
        .speed_mode = LEDC_LOW_SPEED_MODE,
        .channel = LEDC_CHANNEL_1,
        .intr_type = LEDC_INTR_DISABLE,
        .timer_sel = LEDC_TIMER_1,
        .duty = 0,
        .hpoint = 0,
    };
    esp_err_t er_ch1 = ledc_channel_config(&ch);
    ledc_channel_config_t ch2 = {
        .gpio_num = HTSN_SONAR_TILT_GPIO,
        .speed_mode = LEDC_LOW_SPEED_MODE,
        .channel = LEDC_CHANNEL_2,
        .intr_type = LEDC_INTR_DISABLE,
        .timer_sel = LEDC_TIMER_1,
        .duty = 0,
        .hpoint = 0,
    };
    esp_err_t er_ch2 = ledc_channel_config(&ch2);
    pan_set_angle(0);
    tilt_set_angle(0);

    for (int i = 0; i < SONAR_SWEEP_ANGLES; i++) g_sweep[i] = -1;

    xTaskCreatePinnedToCore(sonar_task, "htsn_sonar", 4096, NULL, 5, NULL, 1);
    ESP_LOGI(TAG, "sonar ready v3: TRIG=%d ECHO=%d PAN=%d TILT=%d ledc t=0x%x c1=0x%x c2=0x%x (SG90)",
             HTSN_SONAR_TRIG_GPIO, HTSN_SONAR_ECHO_GPIO,
             HTSN_SONAR_SERVO_GPIO, HTSN_SONAR_TILT_GPIO,
             (unsigned)er_timer, (unsigned)er_ch1, (unsigned)er_ch2);
}

void htsn_sonar_trigger(void) { g_trigger = true; }

void htsn_sonar_test(void) { g_test = true; }

const int16_t *htsn_sonar_map(int *n) {
    if (n) *n = g_sweep_len;
    return g_sweep_ok ? g_sweep : NULL;
}

void htsn_sonar_motor(int dir, int duty_pct) {
    (void)duty_pct;
    if (dir == 1) pan_set_angle(0);         /* dummy, kept for API compat */
}

void htsn_sonar_set_angle(int deg) {
    if (deg < 0) deg = 0;
    if (deg > 180) deg = 180;
    g_cur_angle = deg;
    g_last_manual_ms = esp_timer_get_time() / 1000;  /* active control: pause auto test */
    pan_set_angle(deg);
    uint16_t us;
    deg_to_us(deg, &us);
    ESP_LOGI(TAG, "pan manual -> %d deg (pulse %u us)", deg, (unsigned)us);
}

void htsn_sonar_set_tilt(int deg) {
    if (deg < 0) deg = 0;
    if (deg > 180) deg = 180;
    g_tilt = deg;
    g_last_manual_ms = esp_timer_get_time() / 1000;  /* active control: pause auto test */
    tilt_set_angle(deg);
    uint16_t us;
    deg_to_us(deg, &us);
    ESP_LOGI(TAG, "tilt manual -> %d deg (pulse %u us)", deg, (unsigned)us);
}

int htsn_sonar_active_angle(void) { return g_cur_angle; }

int htsn_sonar_tilt_angle(void) { return g_tilt; }

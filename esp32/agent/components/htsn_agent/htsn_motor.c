#include "htsn_motor.h"

#include "driver/gpio.h"
#include "driver/ledc.h"
#include "esp_log.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include <stdio.h>
#include <string.h>

static const char *TAG = "motor";

#define MOTOR_PWM_FREQ_HZ   1000                        /* 1 kHz: cheap L298N enable stages
                                                        * miss 10 kHz pulses at partial duty
                                                        * (motors work at 100 % but not <~60 %) */
#define MOTOR_PWM_RES       LEDC_TIMER_12_BIT           /* 0..4095 duty */
#define MOTOR_TIMER         LEDC_TIMER_2                /* free: T0=sensor, T1=servo */
#define MOTOR_BASE_CHAN     LEDC_CHANNEL_4              /* channels 4..7 on T2 */
#define MOTOR_DUTY_MAX      ((1 << 12) - 1)             /* 4095 */
#define MOTOR_TASK_MS       100                         /* control / PID loop */
#define MOTOR_RAMP_STEP     5                           /* soft-start: %/tick ->
                                                        * 0->100% in ~2 s, so
                                                        * simultaneous multi-motor
                                                        * starts don't dump full
                                                        * inrush on a small pack */
#define MOTOR_KICK_TICKS    2                           /* 2 x 100 ms full-duty
                                                        * kick on start: L298N
                                                        * drops ~2 V, so at 50%
                                                        * a gearmotor sits at its
                                                        * breakaway-torque edge */
#define MOTOR_SAMPLE_MS     200                         /* tach sampling window */
#define MOTOR_SAMPLE_EVERY  (MOTOR_SAMPLE_MS / MOTOR_TASK_MS)
#define MOTOR_TELE_MS       2000                        /* telemetry publish */
#define MOTOR_TELE_EVERY    (MOTOR_TELE_MS / MOTOR_TASK_MS)
#define MOTOR_INTEG_MAX     4095                        /* PID windup clamp */

typedef struct {
    int in1, in2, en, spd, ppr;
    ledc_channel_t chan;
    int dir;                          /* last commanded -1/0/1 */
    int inv;                          /* 1 = flip direction (HTSN_MOTOR_Mx_INVERT) */
    int speed;                        /* open-loop 0..100 (target) */
    int ramp;                         /* actual open-loop duty, eases to target */
    int kick;                         /* ticks of full-duty start kick left */
    int target_rpm;                   /* closed-loop target (signed), 0 = open-loop */
    int integ;                        /* PID integrator */
    volatile uint32_t pulses;         /* edge counter (ISR) */
    int rpm;                          /* last measured signed rpm */
} motor_t;

static motor_t g_m[HTSN_MOTOR_MAX];
static int g_count;
static const char *g_device_id;
static htsn_mqtt *g_mq;
static volatile int g_ready;

static void apply(int i) {
    motor_t *m = &g_m[i];
    int duty, d;
    if (m->target_rpm != 0) {
        int t_mag = m->target_rpm > 0 ? m->target_rpm : -m->target_rpm;
        int r_mag = m->rpm > 0 ? m->rpm : -m->rpm;
        int err = t_mag - r_mag;
        m->integ += err;
        if (m->integ > MOTOR_INTEG_MAX)  m->integ = MOTOR_INTEG_MAX;
        if (m->integ < -MOTOR_INTEG_MAX) m->integ = -MOTOR_INTEG_MAX;
        duty = HTSN_MOTOR_KP * err + HTSN_MOTOR_KI * m->integ;
        if (duty < 0) duty = 0;
        if (duty > MOTOR_DUTY_MAX) duty = MOTOR_DUTY_MAX;
        d = (m->target_rpm > 0) ? 1 : -1;
    } else if (m->speed > 0) {
        if (m->kick > 0) {
            /* Kick-start: full duty briefly to break static friction, then
             * drop to the commanded speed (gearmotors stall at low duty). */
            m->kick--;
            m->ramp = m->speed;
            duty = MOTOR_DUTY_MAX;
        } else {
            /* Soft start: actual duty eases toward the commanded speed
             * (MOTOR_RAMP_STEP %/tick). Downs are instant - stopping is
             * a safety function. */
            if (m->ramp < m->speed) {
                m->ramp += MOTOR_RAMP_STEP;
                if (m->ramp > m->speed) m->ramp = m->speed;
            } else {
                m->ramp = m->speed;
            }
            duty = (MOTOR_DUTY_MAX * m->ramp) / 100;
        }
        d = m->dir;
    } else {
        m->ramp = 0;
        m->kick = 0;
        duty = 0;
        d = 0;
    }
    if (m->inv) d = -d;
    if (d > 0) {
        gpio_set_level((gpio_num_t)m->in1, 1);
        gpio_set_level((gpio_num_t)m->in2, 0);
    } else if (d < 0) {
        gpio_set_level((gpio_num_t)m->in1, 0);
        gpio_set_level((gpio_num_t)m->in2, 1);
    } else {
        gpio_set_level((gpio_num_t)m->in1, 0);
        gpio_set_level((gpio_num_t)m->in2, 0);
    }
    ledc_set_duty(LEDC_LOW_SPEED_MODE, m->chan, (uint32_t)duty);
    ledc_update_duty(LEDC_LOW_SPEED_MODE, m->chan);
}

static void IRAM_ATTR speed_pin_isr(void *arg) {
    /* arg = motor index (packed into the pointer). This per-pin ISR is
     * registered via gpio_isr_handler_add(); the driver clears the status. */
    int i = (int)(intptr_t)arg;
    if (i >= 0 && i < HTSN_MOTOR_MAX) g_m[i].pulses++;
}

static void sample_rpm(int i) {
    motor_t *m = &g_m[i];
    if (m->spd < 0) { m->rpm = 0; return; }
    uint32_t p = m->pulses;
    m->pulses = 0;
    int ppr = m->ppr > 0 ? m->ppr : 1;
    int mag = (int)(((int64_t)p * 60000) / ((int64_t)MOTOR_SAMPLE_MS * ppr));
    m->rpm = ((m->dir < 0) ^ (m->inv != 0)) ? -mag : mag; /* tach unidirectional; sign from effective dir */
}

static void publish_telemetry(void) {
    if (!g_mq) return;
    char acc[160];
    int off = 0;
    for (int i = 0; i < g_count; i++) {
        off += snprintf(acc + off, sizeof(acc) - (size_t)off, "\"m%d\":%d%s", i,
                        g_m[i].rpm, (i < g_count - 1) ? "," : "");
    }
    char topic[48];
    snprintf(topic, sizeof(topic), "tsn/motor/%s", g_device_id ? g_device_id : "unknown");
    char payload[176];
    snprintf(payload, sizeof(payload), "{%s}", acc);
    htsn_mqtt_publish(g_mq, topic, payload);
}

static void motor_task(void *arg) {
    (void)arg;
    int n = 0;
    for (;;) {
        for (int i = 0; i < g_count; i++) apply(i);
        vTaskDelay(pdMS_TO_TICKS(MOTOR_TASK_MS));
        n++;
        if (n % MOTOR_SAMPLE_EVERY == 0)
            for (int i = 0; i < g_count; i++) sample_rpm(i);
        if (n % MOTOR_TELE_EVERY == 0) publish_telemetry();
    }
}

void htsn_motor_init(const char *device_id, htsn_mqtt *mq) {
    if (g_ready) return;
    g_device_id = device_id;
    g_mq = mq;

    static const int pinmap[HTSN_MOTOR_MAX][5] = {
        {HTSN_MOTOR_M0_IN1, HTSN_MOTOR_M0_IN2, HTSN_MOTOR_M0_EN, HTSN_MOTOR_M0_SPD, HTSN_MOTOR_M0_PPR},
        {HTSN_MOTOR_M1_IN1, HTSN_MOTOR_M1_IN2, HTSN_MOTOR_M1_EN, HTSN_MOTOR_M1_SPD, HTSN_MOTOR_M1_PPR},
        {HTSN_MOTOR_M2_IN1, HTSN_MOTOR_M2_IN2, HTSN_MOTOR_M2_EN, HTSN_MOTOR_M2_SPD, HTSN_MOTOR_M2_PPR},
        {HTSN_MOTOR_M3_IN1, HTSN_MOTOR_M3_IN2, HTSN_MOTOR_M3_EN, HTSN_MOTOR_M3_SPD, HTSN_MOTOR_M3_PPR},
    };
    static const int invmap[HTSN_MOTOR_MAX] = {
        HTSN_MOTOR_M0_INVERT, HTSN_MOTOR_M1_INVERT,
        HTSN_MOTOR_M2_INVERT, HTSN_MOTOR_M3_INVERT,
    };

    ledc_timer_config_t tc = {
        .duty_resolution = MOTOR_PWM_RES,
        .freq_hz = MOTOR_PWM_FREQ_HZ,
        .speed_mode = LEDC_LOW_SPEED_MODE,
        .timer_num = MOTOR_TIMER,
        .clk_cfg = LEDC_AUTO_CLK,
    };
    if (ledc_timer_config(&tc) != ESP_OK) {
        ESP_LOGE(TAG, "LEDC timer %d config failed", MOTOR_TIMER);
        return;
    }

    uint64_t dir_mask = 0, spd_mask = 0;
    for (int i = 0; i < HTSN_MOTOR_MAX; i++) {
        g_m[i].in1 = pinmap[i][0];
        g_m[i].in2 = pinmap[i][1];
        g_m[i].en  = pinmap[i][2];
        g_m[i].spd = pinmap[i][3];
        g_m[i].ppr = pinmap[i][4];
        if (g_m[i].in1 < 0) continue;        /* disabled motor */
        g_m[i].inv = invmap[i];
        g_m[i].chan = (ledc_channel_t)(MOTOR_BASE_CHAN + i);

        ledc_channel_config_t cc = {
            .channel = g_m[i].chan,
            .duty = 0,
            .gpio_num = (gpio_num_t)g_m[i].en,
            .speed_mode = LEDC_LOW_SPEED_MODE,
            .timer_sel = MOTOR_TIMER,
        };
        ledc_channel_config(&cc);

        dir_mask |= (1ULL << g_m[i].in1) | (1ULL << g_m[i].in2);
        if (g_m[i].spd >= 0) spd_mask |= (1ULL << g_m[i].spd);
        g_count = i + 1;
    }

    if (g_count == 0) {
        ESP_LOGW(TAG, "no motors configured (all IN1 = -1)");
        return;
    }

    gpio_config_t g = {
        .pin_bit_mask = dir_mask,
        .mode = GPIO_MODE_OUTPUT,
        .pull_up_en = GPIO_PULLUP_DISABLE,
        .pull_down_en = GPIO_PULLDOWN_DISABLE,
        .intr_type = GPIO_INTR_DISABLE,
    };
    gpio_config(&g);

    if (spd_mask) {
        gpio_config_t s = {
            .pin_bit_mask = spd_mask,
            .mode = GPIO_MODE_INPUT,
            .pull_up_en = GPIO_PULLUP_ENABLE,      /* LM393 open-collector -> pull high */
            .pull_down_en = GPIO_PULLDOWN_DISABLE,
            .intr_type = GPIO_INTR_DISABLE,
        };
        gpio_config(&s);
        /* The ISR service is installed by htsn_sensor_init() - which only runs
         * on the esp32-01 sensor board. On the motor board nobody installed it,
         * so gpio_isr_handler_add() silently failed and RPM stayed 0 forever.
         * ESP_ERR_INVALID_STATE = already installed (esp32-01) -> fine. */
        esp_err_t isr_err = gpio_install_isr_service(0);
        if (isr_err != ESP_OK && isr_err != ESP_ERR_INVALID_STATE)
            ESP_LOGW(TAG, "gpio ISR service: %s", esp_err_to_name(isr_err));
        for (int i = 0; i < g_count; i++) {
            if (g_m[i].spd < 0) continue;
            gpio_set_intr_type((gpio_num_t)g_m[i].spd, GPIO_INTR_NEGEDGE);
            esp_err_t e = gpio_isr_handler_add((gpio_num_t)g_m[i].spd, speed_pin_isr,
                                               (void *)(intptr_t)i);
            if (e != ESP_OK)
                ESP_LOGE(TAG, "tach m%d GPIO%d ISR add failed: %s",
                         i, g_m[i].spd, esp_err_to_name(e));
            else
                ESP_LOGI(TAG, "tach m%d ISR on GPIO%d (falling edge)", i, g_m[i].spd);
        }
    }

    /* Safe start: everything stopped. */
    for (int i = 0; i < g_count; i++) {
        gpio_set_level((gpio_num_t)g_m[i].in1, 0);
        gpio_set_level((gpio_num_t)g_m[i].in2, 0);
        ledc_set_duty(LEDC_LOW_SPEED_MODE, g_m[i].chan, 0);
        ledc_update_duty(LEDC_LOW_SPEED_MODE, g_m[i].chan);
    }

    xTaskCreate(motor_task, "htsn_motor", 4096, NULL, 5, NULL);
    g_ready = 1;
    ESP_LOGI(TAG, "motor: %d motor(s), %d Hz PWM on TIMER_%d ch%d.., EN stopped",
             g_count, MOTOR_PWM_FREQ_HZ, MOTOR_TIMER, MOTOR_BASE_CHAN);
}

void htsn_motor_set(int idx, int dir, int speed_pct) {
    if (idx < 0 || idx >= g_count) return;
    if (dir > 1) dir = 1;
    if (dir < -1) dir = -1;
    if (speed_pct < 0) speed_pct = 0;
    if (speed_pct > 100) speed_pct = 100;
    if (speed_pct > 0 && dir != 0 && g_m[idx].speed == 0)
        g_m[idx].kick = MOTOR_KICK_TICKS;   /* start from standstill */
    g_m[idx].dir = dir;
    g_m[idx].speed = speed_pct;
    g_m[idx].target_rpm = 0;
    g_m[idx].integ = 0;
}

void htsn_motor_set_rpm(int idx, int target_rpm) {
    if (idx < 0 || idx >= g_count) return;
    g_m[idx].target_rpm = target_rpm;
    g_m[idx].integ = 0;
}

void htsn_motor_stop(int idx) {
    if (idx < 0 || idx >= g_count) return;
    g_m[idx].dir = 0;
    g_m[idx].speed = 0;
    g_m[idx].kick = 0;
    g_m[idx].ramp = 0;
    g_m[idx].target_rpm = 0;
    g_m[idx].integ = 0;
}

void htsn_motor_stop_all(void) {
    for (int i = 0; i < g_count; i++) htsn_motor_stop(i);
}

int htsn_motor_rpm(int idx) {
    return (idx >= 0 && idx < g_count) ? g_m[idx].rpm : 0;
}

int htsn_motor_count(void) {
    return g_count;
}

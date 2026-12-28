#include "esp_log.h"
#include "nvs_flash.h"
#include "esp_wifi.h"
#include "esp_netif.h"
#include "esp_event.h"
#include "esp_system.h"
#include "esp_mac.h"
#include "esp_random.h"
#include "esp_timer.h"
#include "esp_ota_ops.h"
#include "driver/gpio.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "string.h"
#include "stdio.h"

#include "htsn_cfg.h"
#include "htsn_mqtt.h"
#include "htsn_tsn.h"
#include "htsn_ptp.h"
#include "htsn_json.h"
#include "htsn_prov.h"
#include "htsn_sensor.h"
#include "htsn_display.h"
#include "htsn_sonar.h"
#include "htsn_motor.h"
#include "htsn_audio.h"
#include "htsn_mic.h"
#include "htsn_version.h"
#include "htsn_ota.h"
#include "serial_prov.h"

#include "nvs.h"
#include "sntp.h"
#include "mdns.h"
#include <time.h>

/* Base-MAC -> board-role map. A board whose base MAC matches one of these is
 * fixed to that role regardless of what is wired to it. Leave a value empty to
 * disable that entry (falls back to the BME280 probe). Format aa:bb:cc:dd:ee:ff.
 * Set at build time: idf.py build -DHTSN_ESP32_02_MAC=\"aa:bb:cc:dd:ee:ff\" ... */
#ifndef HTSN_ESP32_01_MAC
#define HTSN_ESP32_01_MAC ""
#endif
#ifndef HTSN_ESP32_02_MAC
#define HTSN_ESP32_02_MAC ""
#endif

static const char *TAG = "htsn_main";
static char g_device_id[32] = "esp32-01";
static char g_ip[16] = "0.0.0.0";
static htsn_mqtt *g_mqtt = NULL;
static void ensure_device_id(void);
static void identify_start(void);
static void factory_reset(void);
static void resolve_mqtt_host(char *host, size_t host_sz);
static volatile int g_wifi_ready = 0;   /* declared here so current_rssi() can see it */
static volatile int g_prov_fallback_started = 0;

/* Current STA signal strength (RSSI) in dBm, or 0 if not connected yet. The
 * webgui shows it per device so a weak/faulty antenna is visible from the GUI. */
static int current_rssi(void) {
    if (!g_wifi_ready) return 0;
    wifi_ap_record_t ap = {0};
    if (esp_wifi_sta_get_ap_info(&ap) != ESP_OK) return 0;
    return ap.rssi;
}

/* ------------------------------------------------------------------ */
/* Board role detection: the board with the sensor add-on (BME280 on I2C)
 * becomes esp32-01; any other board is esp32-02. */
static volatile int g_has_sensors = 0;

static void send_ack(bool ok, const char *reason) {
    char buf[128];
    int n = snprintf(buf, sizeof(buf), "{\"id\":\"%s\",\"ok\":%s", g_device_id,
                    ok ? "true" : "false");
    if (!ok && reason && reason[0]) {
        n += snprintf(buf + n, sizeof(buf) - (size_t)n, ",\"err\":\"%s\"", reason);
    }
    snprintf(buf + n, sizeof(buf) - (size_t)n, "}");
    char topic[40];
    snprintf(topic, sizeof(topic), "tsn/ack/%s", g_device_id);
    htsn_mqtt_publish(g_mqtt, topic, buf);
}

static void crate_set_wifi(const char *payload) {
    char ssid[64] = {0};
    char pass[64] = {0};
    htsn_json_get_str(payload, "ssid", ssid, sizeof(ssid));
    bool have_pass = htsn_json_get_str(payload, "pass", pass, sizeof(pass));
    if (ssid[0]) {
        if (!have_pass) {
            /* No new password supplied -> keep whatever is already saved in NVS
             * (the password must never be read back out of the node, so a remote
             * re-point on tsn/cmd/<id>/wifi can simply omit "pass" to change only
             * the SSID without re-sending the secret over plaintext MQTT). */
            char old_pass[96] = {0};
            if (htsn_cfg_get_wifi_pass(old_pass, sizeof(old_pass)) && old_pass[0]) {
                htsn_strlcpy(pass, old_pass, sizeof(pass));
            }
        }
        htsn_cfg_set_wifi(ssid, pass);
        ESP_LOGI(TAG, "set_wifi: %s (restart to connect)", ssid);
        /* Restart will apply the new credentials from NVS on boot. */
        vTaskDelay(pdMS_TO_TICKS(1000));
        esp_restart();
    }
}

static void on_connected(const char *client_id, void *ud) {
    (void)client_id; (void)ud;
    char buf[192];
    snprintf(buf, sizeof(buf),
             "{\"id\":\"%s\",\"fw\":\"%s\",\"ip\":\"%s\",\"kind\":\"esp32\",\"rssi\":%d}",
             g_device_id, HTSN_FW_VERSION, g_ip, current_rssi());
    htsn_mqtt_publish(g_mqtt, "tsn/discover", buf);
    ESP_LOGI(TAG, "published discover for %s (fw %s)", g_device_id, HTSN_FW_VERSION);
}

static void apply_snapshot(const char *payload) {
    if (!payload || !payload[0] || payload[0] != '{') {
        send_ack(false, "bad_json");
        return;
    }
    htsn_config_snapshot cfg;
    memset(&cfg, 0, sizeof(cfg));
    int v;
    bool have_prio = htsn_json_get_int(payload, "priority", &v);
    if (have_prio) cfg.priority = v;
    if (htsn_json_get_int(payload, "traffic_class", &v)) cfg.traffic_class = v;
    if (htsn_json_get_int(payload, "bandwidth_kbps", &v)) cfg.bandwidth_kbps = v;
    if (htsn_json_get_int(payload, "latency_ms", &v)) cfg.latency_ms = v;
    if (htsn_json_get_int(payload, "preemption", &v)) cfg.preemption = v;
    if (htsn_json_get_int(payload, "vlan_id", &v)) cfg.vlan_id = v;
    htsn_json_get_str(payload, "group", cfg.group, sizeof(cfg.group));
    if (htsn_json_get_int(payload, "timesync_mode", &v)) cfg.timesync_mode = v;
    htsn_json_get_str(payload, "grandmaster", cfg.grandmaster, sizeof(cfg.grandmaster));
    int64_t l;
    if (htsn_json_get_i64(payload, "tas_cycle_ns", &l)) cfg.tas_cycle_ns = l;

    /* parse optional GCL array (802.1Qbv gate windows), if present */
    const char *gcl_arr = NULL;
    htsn_json_get_root_array(payload, "gcl", &gcl_arr);
    if (gcl_arr) {
        cfg.gcl_entries = htsn_json_parse_gcl(gcl_arr, cfg.gates, cfg.durations,
                                               HTSN_GCL_MAX);
    }

    if (have_prio && (cfg.priority < 0 || cfg.priority > 7)) {
        send_ack(false, "bad_priority");
        return;
    }
    if (cfg.preemption < 0 || cfg.preemption > 1) {
        send_ack(false, "bad_preemption");
        return;
    }
    if (cfg.timesync_mode < 0 || cfg.timesync_mode > 3) {
        send_ack(false, "bad_timesync_mode");
        return;
    }

    if (htsn_tsn_apply_snapshot(&cfg) == 0) send_ack(true, "");
    else send_ack(false, "apply_failed");
}

static void on_command(const char *topic, const char *payload, void *ud) {
    (void)ud;
    ESP_LOGI(TAG, "cmd %s <- %s", topic, payload);

    /* Motion events (PIR + WiFiVision) from esp32-01 arrive on these shared
     * FX feeds. esp32-02 uses them to trigger the panning sonar sweep. */
    if (strcmp(topic, "tsn/fx/data") == 0 || strcmp(topic, "tsn/sensors/event") == 0) {
        if (strstr(payload, "\"motion\":1") || strstr(payload, "\"wifi_motion\":1")) {
            ESP_LOGI(TAG, "motion event -> sonar sweep"); 
            htsn_sonar_trigger();
            /* actor board: pulse the relay trigger on motion as well */
            if (!g_has_sensors) {
                htsn_sensor_actor_set(7);
            }
        }
        return;
    }

    /* The shared telemetry feed: feed the actor board OLED HUD with
     * esp32-01's temp/hum/press/motion values. */
    if (strcmp(topic, "tsn/sensors") == 0) {
        htsn_display_on_telemetry(topic, payload);
        return;
    }

    if (strstr(topic, "/apply")) { apply_snapshot(payload); return; }

    if (strncmp(topic, "tsn/audio/", 10) == 0) { htsn_audio_stream_b64(payload); return; }

    char *slash = strrchr(topic, '/');
    const char *cmd = slash ? slash + 1 : topic;

    if (strcmp(cmd, "wifi") == 0) {
        /* set_wifi: expects JSON {"ssid":"...","pass":"..."} on tsn/cmd/<id>/wifi */
        crate_set_wifi(payload);
        send_ack(true, "");
    } else if (strcmp(cmd, "add_wifi") == 0) {
        /* add_wifi: append a network to the saved multihome list (keeps the
         * others) so the node auto-connects at any location. JSON
         * {"ssid":"...","pass":"..."}. Does NOT restart - send a separate
         * "reboot" after all adds so the list is re-scanned exactly once. */
        char asid[64] = {0};
        char apass[64] = {0};
        htsn_json_get_str(payload, "ssid", asid, sizeof(asid));
        htsn_json_get_str(payload, "pass", apass, sizeof(apass));
        bool added = false;
        if (asid[0]) added = htsn_cfg_net_add(asid, apass);
        char buf[128];
        snprintf(buf, sizeof(buf),
                 "{\"id\":\"%s\",\"ok\":%s,\"added\":%s,\"nets\":%d}",
                 g_device_id, asid[0] ? "true" : "false",
                 added ? "true" : (asid[0] ? "dup" : "none"),
                 htsn_cfg_net_count());
        char topic[40];
        snprintf(topic, sizeof(topic), "tsn/ack/%s", g_device_id);
        htsn_mqtt_publish(g_mqtt, topic, buf);
        ESP_LOGI(TAG, "add_wifi: '%s' (nets now %d)", asid, htsn_cfg_net_count());
        return;
    } else if (strcmp(cmd, "qos") == 0) {
        int p = atoi(payload);
        htsn_tsn_apply_qos(p, p, 0, 0, 0);
        send_ack(true, "");
    } else if (strcmp(cmd, "vlan") == 0) {
        htsn_tsn_apply_vlan(atoi(payload), "");
        send_ack(true, "");
    } else if (strcmp(cmd, "timesync") == 0) {
        htsn_tsn_apply_timesync(atoi(payload), "");
        send_ack(true, "");
    } else if (strcmp(cmd, "tas") == 0) {
        htsn_tsn_apply_tas((int64_t)atoi(payload), NULL, NULL, 0);
        send_ack(true, "");
    } else if (strcmp(cmd, "stream") == 0) {
        htsn_stream s;
        memset(&s, 0, sizeof(s));
        int v;
        htsn_json_get_str(payload, "stream_id", s.stream_id, sizeof(s.stream_id));
        htsn_json_get_str(payload, "name", s.name, sizeof(s.name));
        htsn_json_get_str(payload, "talker", s.talker, sizeof(s.talker));
        if (htsn_json_get_int(payload, "vlan_id", &v)) s.vlan_id = v;
        int64_t l;
        if (htsn_json_get_i64(payload, "max_latency_ns", &l)) s.max_latency_ns = l;
        if (htsn_json_get_i64(payload, "max_interval_ns", &l)) s.max_interval_ns = l;
        if (htsn_json_get_int(payload, "priority", &v)) s.priority = v;
        if (htsn_json_get_int(payload, "data_frame_prio", &v)) s.data_frame_prio = v;
        const char *arr = NULL;
        if (htsn_json_get_root_array(payload, "listeners", &arr)) {
            s.listener_count = htsn_json_parse_str_array(arr, s.listeners,
                                                        HTSN_STREAM_MAX_LISTENERS);
        }
        if (s.stream_id[0] && htsn_tsn_apply_stream(&s) == 0)
            send_ack(true, "");
        else
            send_ack(false, "stream_invalid");
    } else if (strcmp(cmd, "preemption") == 0) {
        char mode[8] = {0}, emac[32] = {0}, pmac[32] = {0};
        const char *p1 = payload;
        const char *c1 = strchr(p1, ',');
        if (c1) {
            size_t ml = (size_t)(c1 - p1);
            strncpy(mode, p1, ml < sizeof(mode) ? ml : sizeof(mode) - 1);
            const char *p2 = c1 + 1;
            const char *c2 = strchr(p2, ',');
            if (c2) {
                size_t el = (size_t)(c2 - p2);
                strncpy(emac, p2, el < sizeof(emac) ? el : sizeof(emac) - 1);
                htsn_strlcpy(pmac, c2 + 1, sizeof(pmac));
            } else {
                htsn_strlcpy(emac, p2, sizeof(emac));
            }
        } else {
            htsn_strlcpy(mode, p1, sizeof(mode));
        }
        htsn_tsn_apply_preemption(atoi(mode), emac, pmac);
        send_ack(true, "");
    } else if (strcmp(cmd, "status") == 0) {
        htsn_tsn_state *st = htsn_tsn_get_state();
        char buf[256];
        snprintf(buf, sizeof(buf),
                  "{\"id\":\"%s\",\"status\":\"online\",\"prio\":%d,\"vlan\":%d,"
                  "\"preempt\":%d,\"tc\":%d,\"tas_cycle_ns\":%lld,\"gcl_entries\":%d,"
                  "\"timesync_mode\":%d,\"fw\":\"%s\",\"rssi\":%d}",
                  g_device_id, st->priority, st->vlan_id, st->preemption,
                  st->traffic_class, (long long)st->tas_cycle_ns, st->gcl_entries,
                  st->timesync_mode, HTSN_FW_VERSION, current_rssi());
        htsn_mqtt_publish(g_mqtt, "tsn/status", buf);
    } else if (strcmp(cmd, "fx") == 0) {
        char buf[64];
        snprintf(buf, sizeof(buf), "tsn/fx/%s", g_device_id);
        htsn_mqtt_publish(g_mqtt, buf, payload);
    } else if (strcmp(cmd, "actor") == 0) {
        int mode = atoi(payload);
        int prev = htsn_sensor_actor_set(mode);
        char buf[96];
        snprintf(buf, sizeof(buf), "{\"id\":\"%s\",\"ok\":true,\"mode\":%d,\"prev\":%d}",
                 g_device_id, mode, prev);
        char topic[40];
        snprintf(topic, sizeof(topic), "tsn/ack/%s", g_device_id);
        htsn_mqtt_publish(g_mqtt, topic, buf);
        return;
    } else if (strcmp(cmd, "display") == 0) {
        /* SSD1306 OLED text: {"line1":"...","line2":"..."} */
        static char dl1[24], dl2[24];
        htsn_json_get_str(payload, "line1", dl1, sizeof(dl1));
        htsn_json_get_str(payload, "line2", dl2, sizeof(dl2));
        htsn_display_status(dl1[0] ? dl1 : NULL, dl2[0] ? dl2 : NULL);
        char ack[80];
        snprintf(ack, sizeof(ack), "{\"id\":\"%s\",\"ok\":true,\"display\":1}", g_device_id);
        char topic[40];
        snprintf(topic, sizeof(topic), "tsn/ack/%s", g_device_id);
        htsn_mqtt_publish(g_mqtt, topic, ack);
        return;
    } else if (strcmp(cmd, "oled") == 0) {
        /* Panel controller: "sh1106" or "ssd1306" (also "1"/"0").
         * Re-inits the OLED with the matching addressing. */
        bool sh = (strstr(payload, "sh1106") != NULL) || (payload[0] == '1');
        bool on = htsn_display_set_controller(sh);
        char ack[96];
        snprintf(ack, sizeof(ack),
                 "{\"id\":\"%s\",\"ok\":true,\"oled\":\"%s\",\"present\":%d}",
                 g_device_id, sh ? "sh1106" : "ssd1306", on ? 1 : 0);
        char topic[40];
        snprintf(topic, sizeof(topic), "tsn/ack/%s", g_device_id);
        htsn_mqtt_publish(g_mqtt, topic, ack);
        return;
    } else if (strcmp(cmd, "fill") == 0) {
        /* OLED transport test: "on" (0xFF), "off" (0x00), "stripe" (0xAA),
         * "dots" (0x55). Fills the whole panel with the pattern. */
        uint8_t pat = 0xFF;
        if (strcmp(payload, "off") == 0) pat = 0x00;
        else if (strcmp(payload, "stripe") == 0) pat = 0xAA;
        else if (strcmp(payload, "dots") == 0) pat = 0x55;
        htsn_display_fill(pat);
        char ack[96];
        snprintf(ack, sizeof(ack), "{\"id\":\"%s\",\"ok\":true,\"fill\":\"%s\"}",
                 g_device_id, payload);
        char topic[40];
        snprintf(topic, sizeof(topic), "tsn/ack/%s", g_device_id);
        htsn_mqtt_publish(g_mqtt, topic, ack);
        return;
    } else if (strcmp(cmd, "read") == 0) {
        /* OLED GDDRAM readback: fills 0xFF, flushes, reads the panel memory
         * back and logs it (see serial). "ff ff ff ..." = panel stores data;
         * random = panel not receiving our writes. */
        htsn_display_readback();
        char ack[96];
        snprintf(ack, sizeof(ack), "{\"id\":\"%s\",\"ok\":true,\"read\":1}", g_device_id);
        char topic[40];
        snprintf(topic, sizeof(topic), "tsn/ack/%s", g_device_id);
        htsn_mqtt_publish(g_mqtt, topic, ack);
        return;
    } else if (strcmp(cmd, "run") == 0) {
        /* Resume normal OLED rendering (clears a fill/freeze test pattern). */
        htsn_display_freeze(false);
        char ack[96];
        snprintf(ack, sizeof(ack), "{\"id\":\"%s\",\"ok\":true,\"run\":1}", g_device_id);
        char topic[40];
        snprintf(topic, sizeof(topic), "tsn/ack/%s", g_device_id);
        htsn_mqtt_publish(g_mqtt, topic, ack);
        return;
    } else if (strcmp(cmd, "dump") == 0) {
        /* Log the current framebuffer as an ASCII bitmap to the serial console. */
        htsn_display_dump();
        char ack[96];
        snprintf(ack, sizeof(ack), "{\"id\":\"%s\",\"ok\":true,\"dump\":1}", g_device_id);
        char topic[40];
        snprintf(topic, sizeof(topic), "tsn/ack/%s", g_device_id);
        htsn_mqtt_publish(g_mqtt, topic, ack);
        return;
    } else if (strcmp(cmd, "paneldump") == 0) {
        /* Read the panel's own GDDRAM back over I2C and log it as an ASCII bitmap. */
        htsn_display_dump_panel();
        char ack[96];
        snprintf(ack, sizeof(ack), "{\"id\":\"%s\",\"ok\":true,\"paneldump\":1}", g_device_id);
        char topic[40];
        snprintf(topic, sizeof(topic), "tsn/ack/%s", g_device_id);
        htsn_mqtt_publish(g_mqtt, topic, ack);
        return;
    } else if (strcmp(cmd, "quad") == 0) {
        /* Decisive mapping test: 4 solid quadrants (TL+BR lit), frozen. */
        htsn_display_quad();
        char ack[96];
        snprintf(ack, sizeof(ack), "{\"id\":\"%s\",\"ok\":true,\"quad\":1}", g_device_id);
        char topic[40];
        snprintf(topic, sizeof(topic), "tsn/ack/%s", g_device_id);
        htsn_mqtt_publish(g_mqtt, topic, ack);
        return;
    } else if (strcmp(cmd, "bars") == 0) {
        /* Combined row+column mapping test: 4 bars, each left-half lit. */
        htsn_display_bars();
        char ack[96];
        snprintf(ack, sizeof(ack), "{\"id\":\"%s\",\"ok\":true,\"bars\":1}", g_device_id);
        char topic[40];
        snprintf(topic, sizeof(topic), "tsn/ack/%s", g_device_id);
        htsn_mqtt_publish(g_mqtt, topic, ack);
        return;
    } else if (strcmp(cmd, "button") == 0) {
        /* Echo which button(s) to act on: {"k":1} returns the latched level.
         * The physical K1..K4 events are published autonomously on
         * tsn/button/<id>/K* ; this command just ACKs + returns the state. */
        int k = atoi(payload);
        int level = 0;
        if (k >= 1 && k <= 4) level = htsn_display_btn(k);
        char ack[80];
        snprintf(ack, sizeof(ack), "{\"id\":\"%s\",\"ok\":true,\"k\":%d,\"level\":%d}",
                 g_device_id, k, level);
        char topic[40];
        snprintf(topic, sizeof(topic), "tsn/ack/%s", g_device_id);
        htsn_mqtt_publish(g_mqtt, topic, ack);
        return;
    } else if (strcmp(cmd, "servo") == 0) {
        /* manual camera-head test: {"deg":90} = pan (sides), {"tilt":30} =
         * tilt (up/down); both keys may be combined. Neither given -> pan to 90
         * (old behaviour). {"test":1} = full-range corner sweep moving both
         * motors together (non-blocking; see htsn_sonar_test). */
        int deg = -1, tilt = -1, test = 0;
        htsn_json_get_int(payload, "deg", &deg);
        htsn_json_get_int(payload, "tilt", &tilt);
        htsn_json_get_int(payload, "test", &test);
        char ack[128];
        if (test > 0) {
            htsn_sonar_test();
            snprintf(ack, sizeof(ack),
                     "{\"id\":\"%s\",\"ok\":true,\"test\":1}", g_device_id);
        } else {
            if (deg < 0 && tilt < 0) deg = 90;
            if (deg >= 0) htsn_sonar_set_angle(deg);
            if (tilt >= 0) htsn_sonar_set_tilt(tilt);
            snprintf(ack, sizeof(ack),
                     "{\"id\":\"%s\",\"ok\":true,\"deg\":%d,\"tilt\":%d}",
                     g_device_id, deg, tilt);
        }
        char topic[40];
        snprintf(topic, sizeof(topic), "tsn/ack/%s", g_device_id);
        htsn_mqtt_publish(g_mqtt, topic, ack);
        return;
    } else if (strcmp(cmd, "motor") == 0) {
        /* L298N drive / LM393 tach. Payloads:
         *   {"i":N,"dir":-1|0|1,"speed":0..100}  open-loop drive motor N
         *   {"i":N,"rpm":R}                       closed-loop to R rpm (signed)
         *   {"i":N,"stop":1}                      stop motor N
         *   {"stop":1}                            stop all motors
         * Live RPM telemetry publishes on tsn/motor/<id> every 2 s. */
        int i = 0, dir = 0, sp = 0, rpm = 0, stop = 0;
        int has_i = htsn_json_get_int(payload, "i", &i);
        htsn_json_get_int(payload, "dir", &dir);
        htsn_json_get_int(payload, "speed", &sp);
        htsn_json_get_int(payload, "rpm", &rpm);
        htsn_json_get_int(payload, "stop", &stop);
        char m[48];
        if (stop && !has_i) {
            htsn_motor_stop_all();
            snprintf(m, sizeof(m), "motor: all stopped");
        } else if (has_i) {
            if (stop) {
                htsn_motor_stop(i);
                snprintf(m, sizeof(m), "motor m%d stopped", i);
            } else if (rpm != 0) {
                htsn_motor_set_rpm(i, rpm);
                snprintf(m, sizeof(m), "motor m%d -> %d rpm (pid)", i, rpm);
            } else {
                htsn_motor_set(i, dir, sp);
                snprintf(m, sizeof(m), "motor m%d dir=%d speed=%d%%", i, dir, sp);
            }
        } else {
            send_ack(false, "motor: need {i,dir,speed} | {i,rpm} | {stop:1}");
            return;
        }
        send_ack(true, m);
        return;
    } else if (strcmp(cmd, "gpioread") == 0) {
        /* Debug: report current levels on the motor + tach pins so a live
         * chain can be verified without a scope. IN/EN read back the output
         * state; SPD reads the live tach (D0) level. */
        static const int pins[7] = {HTSN_MOTOR_M0_IN1, HTSN_MOTOR_M0_IN2,
                                    HTSN_MOTOR_M0_EN, HTSN_MOTOR_M1_IN1,
                                    HTSN_MOTOR_M1_IN2, HTSN_MOTOR_M1_EN,
                                    HTSN_MOTOR_M1_SPD};
        char ack[128];
        int off = snprintf(ack, sizeof(ack), "{\"id\":\"%s\",\"ok\":true", g_device_id);
        for (int k = 0; k < 7; k++)
            off += snprintf(ack + off, sizeof(ack) - (size_t)off,
                            ",\"p%d\":%d%s", pins[k],
                            (int)gpio_get_level((gpio_num_t)pins[k]),
                            k == 6 ? "" : "");
        off += snprintf(ack + off, sizeof(ack) - (size_t)off, "}");
        char topic[48];
        snprintf(topic, sizeof(topic), "tsn/ack/%s", g_device_id);
        htsn_mqtt_publish(g_mqtt, topic, ack);
        return;
    } else if (strcmp(cmd, "tone") == 0) {
        /* speaker self-test: {"hz":880,"ms":400} -> play a tone on esp32-01 */
        int hz = 880, ms = 400;
        htsn_json_get_int(payload, "hz", &hz);
        htsn_json_get_int(payload, "ms", &ms);
        if (htsn_audio_ready()) { htsn_audio_tone(hz, ms); send_ack(true, "tone"); }
        else send_ack(false, "no_audio");
        return;
    } else if (strcmp(cmd, "audio") == 0) {
        /* play a WAV (TTS) served by the brain: {"url":"http://host:port/x.wav"} */
        char url[256] = {0};
        htsn_json_get_str(payload, "url", url, sizeof(url));
        if (url[0] && htsn_audio_ready()) { htsn_audio_play_url(url); send_ack(true, "audio"); }
        else send_ack(false, "audio_bad");
        return;
    } else if (strcmp(cmd, "listen") == 0) {
        int ms = 3000;
        htsn_json_get_int(payload, "ms", &ms);
        if (htsn_mic_ready()) { htsn_mic_listen(ms); send_ack(true, "listen"); }
        else send_ack(false, "no_mic");
        return;
    } else if (strcmp(cmd, "ping") == 0) {
        /* reply with the device IP so the CNC can show src(PC)->dst(ESP) in the monitor,
         * and blink the LED so the responder is visually identifiable */
        identify_start();
        char ack[160];
        snprintf(ack, sizeof(ack), "{\"id\":\"%s\",\"ok\":true,\"ip\":\"%s\"}", g_device_id, g_ip);
        char topic[40];
        snprintf(topic, sizeof(topic), "tsn/ack/%s", g_device_id);
        htsn_mqtt_publish(g_mqtt, topic, ack);
        return;
    } else if (strcmp(cmd, "identify") == 0) {
        identify_start();
        send_ack(true, "");
        return;
    } else if (strcmp(cmd, "ota") == 0) {
        /* OTA: expects JSON {"url":"http://<host>:<port>/fw/<name>.bin"
         * [,"size":N][,"crc32":"<hex>"]}. Downloads to the other OTA
         * partition; if crc32 is given the image is verified against it
         * before the reboot (mismatch => abort, old app stays active).
         * A bad new app is rolled back automatically by the bootloader. */
        char url[256] = {0};
        char crc[16] = {0};
        htsn_json_get_str(payload, "url", url, sizeof(url));
        htsn_json_get_str(payload, "crc32", crc, sizeof(crc));
        if (url[0] && htsn_ota_start_checked(url, crc[0] ? crc : NULL) == ESP_OK) {
            send_ack(true, "");
            ESP_LOGI(TAG, "OTA started: %s (crc32 %s)", url, crc[0] ? crc : "none");
        } else {
            send_ack(false, "ota_bad_url");
        }
        return;
    } else if (strcmp(cmd, "reset") == 0) {
        /* GUI "delete device" sends tsn/cmd/<id>/reset -> clear the persisted TSN
         * state and the saved WiFi so the node forgets its assignment and can be
         * re-provisioned. ACK first so the GUI sees a clean reply, then reboot. */
        htsn_cfg_net_clear();
        htsn_cfg_set_wifi("", "");
        htsn_tsn_reset_state();
        send_ack(true, "reset_ok");
        ESP_LOGW(TAG, "reset requested -> clearing config, rebooting");
        vTaskDelay(pdMS_TO_TICKS(500));
        esp_restart();
        return;
    } else if (strcmp(cmd, "reboot") == 0) {
        send_ack(true, "reboot");
        ESP_LOGI(TAG, "reboot requested");
        vTaskDelay(pdMS_TO_TICKS(500));
        esp_restart();
        return;
    } else if (strcmp(cmd, "factory") == 0) {
        factory_reset();
        return;   /* never reached (reboots) */
    } else if (strcmp(cmd, "wfm_recal") == 0) {
        /* WiFiVision press-to-recalibrate: restart the "empty room" calibration
         * window so motion thresholds re-learn the current radio floor. */
        htsn_wifimotion_recalibrate();
        send_ack(true, "wfm_recal");
        return;
    }
}

typedef struct {
    char ssid[64];
    char password[64];
    char host[64];
    int  port;
} wifi_ctx_t;

static void set_led(int on);
static bool try_net(int idx);

static wifi_ctx_t g_ctx;

/* Current network being tried (index into the multihome list from NVS). */
static int g_cur_net = 0;
static int g_net_count = 0;
/* Network list preloaded into RAM before wifi starts (the wifi event handler runs on a
 * small stack and must not touch NVS/flash). Index 0 is the highest priority. */
static char g_nets[HTSN_NET_MAX][64];
static char g_pass[HTSN_NET_MAX][64];

/* HTSN_NET_MAX comes from htsn_cfg.h included above. */
static void load_nets(void) {
    g_net_count = htsn_cfg_net_count();
    if (g_net_count > HTSN_NET_MAX) g_net_count = HTSN_NET_MAX;
    for (int i = 0; i < HTSN_NET_MAX; i++) { g_nets[i][0] = 0; g_pass[i][0] = 0; }
    for (int i = 0; i < g_net_count; i++)
        htsn_cfg_net_get(i, g_nets[i], sizeof(g_nets[i]), g_pass[i], sizeof(g_pass[i]));
}

/* After this long without joining a saved WiFi, bring up the provisioning AP. */
#ifndef FALLBACK_PROV_MS
#define FALLBACK_PROV_MS 15000
#endif

/* LED state machine driven by led_task (100 ms tick):
 * 0 = provisioning (fast blink), 1 = connecting (medium blink),
 * 2 = online (slow heartbeat). identify_task overrides temporarily. */
#define LED_STATE_PROV 0
#define LED_STATE_CONN 1
#define LED_STATE_OK   2
static volatile int g_led_state = LED_STATE_PROV;

/* Tracks the last desired steady-state LED (1=wifi connected,0=not) so an
 * identify blink can restore it afterwards. */
static volatile int g_led_steady = 0;
/* 1 while an identify blink task is running; the wifi event handler should not fight it. */
static volatile int g_identifying = 0;
/* 1 once we are connected to WiFi (GOT_IP). Used to decide whether to fall back
 * to the provisioning SoftAP when the saved network cannot be reached. */
static bool g_sntp_started = false;
/* Count of consecutive STA disconnects with no GOT_IP in between. When it climbs
 * past PROV_FALLBACK_DISCONNECTS the device gives up retrying and brings back the
 * HTSN-Setup provisioning SoftAP so it can be re-pointed at a new network. */
static volatile int g_disconnect_streak = 0;
#ifndef PROV_FALLBACK_DISCONNECTS
#define PROV_FALLBACK_DISCONNECTS 6
#endif

/* Immediately bring up the provisioning SoftAP (from the wifi event handler, when we
 * have been flapping without ever getting an IP). Runs in its own task so it does
 * not block the wifi event handler. */
static void prov_fallback_now(void *arg) { (void)arg;
    if (g_prov_fallback_started) { vTaskDelete(NULL); return; }
    g_prov_fallback_started = 1;
    g_led_state = LED_STATE_PROV;
    ESP_LOGW(TAG, "could not stabilise on '%s' -> starting provisioning AP",
             g_ctx.ssid);
    htsn_prov_start_ap();   /* starts AP + portal; user config -> restart */
    vTaskDelete(NULL);
}

/* Fallback: if the device cannot join the saved WiFi within FALLBACK_PROV_MS,
 * start the provisioning SoftAP so the user can re-point it at a new network
 * over the air (no USB flash needed). */
static void prov_fallback_task(void *arg) {
    (void)arg;
    int waited_ms = 0;
    while (waited_ms < FALLBACK_PROV_MS) {
        if (g_wifi_ready) {
            ESP_LOGI(TAG, "wifi connected -> skip fallback AP");
            vTaskDelete(NULL);
            return;
        }
        vTaskDelay(pdMS_TO_TICKS(500));
        waited_ms += 500;
    }
    if (g_wifi_ready) { vTaskDelete(NULL); return; }
    if (!g_prov_fallback_started) {
        g_prov_fallback_started = 1;
        g_led_state = LED_STATE_PROV;
        ESP_LOGW(TAG, "could not join '%s' within %d ms -> starting provisioning AP",
                 g_ctx.ssid, FALLBACK_PROV_MS);
        htsn_prov_start_ap();  /* blocks serving the portal; user config -> restart */
    }
    vTaskDelete(NULL);
}

/* esp32-02 physical button actions (registered as the display button cb).
 *   K1 = toggle relay actor on/off
 *   K2 = publish a status report + beep
 *   K3 = toggle the OLED between HUD (sensor corners) and 2-line status
 *   K4 = identify (LED blink + beep) */
static void display_btn_action(int btn, void *ud) {
    (void)ud;
    if (btn == 1) {
        int cur = htsn_sensor_actor_get();
        int next = cur == 1 ? 0 : 1;   /* manual-on <-> off */
        htsn_sensor_actor_set(next);
        char buf[80];
        snprintf(buf, sizeof(buf), "{\"id\":\"%s\",\"ok\":true,\"mode\":%d}",
                 g_device_id, next);
        char topic[40];
        snprintf(topic, sizeof(topic), "tsn/ack/%s", g_device_id);
        htsn_mqtt_publish(g_mqtt, topic, buf);
        if (htsn_display_present()) htsn_display_status("actor", next ? "ON" : "off");
        ESP_LOGI(TAG, "K1: actor -> %d", next);
    } else if (btn == 2) {
        /* publish current status (like the tsn/cmd/<id>/status handler) */
        char buf[224];
        snprintf(buf, sizeof(buf),
                 "{\"id\":\"%s\",\"status\":\"online\",\"lane\":\"btn\","
                 "\"fw\":\"%s\",\"rssi\":%d,\"ts\":%lld}",
                 g_device_id, HTSN_FW_VERSION, current_rssi(), (long long)time(NULL));
        htsn_mqtt_publish(g_mqtt, "tsn/status", buf);
        htsn_sensor_buzzer_beep(1000, 120);
        ESP_LOGI(TAG, "K2: status published");
    } else if (btn == 3) {
        bool hud = htsn_display_hud();
        htsn_display_set_hud(!hud);
        if (htsn_display_present()) htsn_display_status("view", hud ? "status" : "hud");
        ESP_LOGI(TAG, "K3: display mode -> %s", hud ? "status text" : "HUD");
    } else if (btn == 4) {
        identify_start();
        htsn_sensor_buzzer_beep(1800, 150);
        ESP_LOGI(TAG, "K4: identify");
    }
}

static void event_handler(void *arg, esp_event_base_t base, int32_t id, void *data) {
    (void)arg;
    wifi_ctx_t *ctx = (wifi_ctx_t *)arg;
    if (base == WIFI_EVENT && id == WIFI_EVENT_STA_START) {
        /* STA is ready -> begin trying the saved networks (config already set by try_net) */
        if (g_net_count > 0) try_net(g_cur_net);
    } else if (base == WIFI_EVENT && id == WIFI_EVENT_STA_DISCONNECTED) {
        wifi_event_sta_disconnected_t *e2 = (wifi_event_sta_disconnected_t *)data;
        ESP_LOGW(TAG, "STA disconnected reason=%d", e2 ? e2->reason : -1);
        g_led_steady = 0;
        g_led_state = LED_STATE_CONN;
        /* Drop this network and try the next saved one; if none remain, fall back
         * to retrying the first (in case the user just walked into range of it) or
         * to the provisioning AP after too many failures. */
        if (g_net_count > 1) {
            g_cur_net = (g_cur_net + 1) % g_net_count;
            if (g_cur_net == 0) {
                /* cycled back to start -> give up and go to provisioning */
                if (!g_wifi_ready && !g_prov_fallback_started) {
                    if (++g_disconnect_streak >= PROV_FALLBACK_DISCONNECTS) {
                        xTaskCreatePinnedToCore(&prov_fallback_now, "htsn_reprov", 4096,
                                               NULL, 5, NULL, 1);
                        return;
                    }
                }
            }
            if (try_net(g_cur_net)) return;
        }
        /* single network, or all-networks retry path */
        if (++g_disconnect_streak >= PROV_FALLBACK_DISCONNECTS &&
            !g_wifi_ready && !g_prov_fallback_started) {
            xTaskCreatePinnedToCore(&prov_fallback_now, "htsn_reprov", 4096,
                                   NULL, 5, NULL, 1);
        } else {
            esp_wifi_connect();
        }
    } else if (base == IP_EVENT && id == IP_EVENT_STA_GOT_IP) {
        g_wifi_ready = 1;
        g_disconnect_streak = 0;
        ip_event_got_ip_t *e = (ip_event_got_ip_t *)data;
        ESP_LOGI(TAG, "got ip " IPSTR, IP2STR(&e->ip_info.ip));
        snprintf(g_ip, sizeof(g_ip), IPSTR, IP2STR(&e->ip_info.ip));
        g_led_steady = 1;
        g_led_state = LED_STATE_OK;
        /* Wall-clock time for payload timestamps (best-effort; if the NTP
         * server is unreachable time() simply stays unset). */
        if (!g_sntp_started) {
            g_sntp_started = true;
            sntp_setoperatingmode(SNTP_OPMODE_POLL);
            sntp_setservername(0, "pool.ntp.org");
            sntp_init();
        }
        if (!g_mqtt) {
            char muser[64] = {0}, mpass[64] = {0}, mtls_ca[1024] = {0};
            bool mtls = false, minsec = false;
            htsn_cfg_get_broker_auth(muser, sizeof(muser), mpass, sizeof(mpass),
                                     &mtls, mtls_ca, sizeof(mtls_ca), &minsec);
            char mqtt_host[64];
            snprintf(mqtt_host, sizeof(mqtt_host), "%s", ctx->host);
            resolve_mqtt_host(mqtt_host, sizeof(mqtt_host));
            g_mqtt = htsn_mqtt_create_auth(mqtt_host, ctx->port, g_device_id,
                                           muser[0] ? muser : NULL,
                                           mpass[0] ? mpass : NULL,
                                           mtls, mtls_ca[0] ? mtls_ca : NULL, minsec,
                                           on_command, on_connected, NULL);
            if (g_mqtt) {
                htsn_mqtt_set_device_id(g_mqtt, g_device_id);
                htsn_mqtt_start(g_mqtt);
            }
            htsn_ptp_setup(g_device_id, g_mqtt);
            htsn_ptp_start();
            /* Board role split. esp32-01 = sensor board (BME280/PIR/LED/ADC/
             * buzzer, actor relay, WiFiVision, OLED, buttons, I2S audio+mic).
             * esp32-02 = motor/actor board: 4 L298N DC motors + encoders,
             * pan/tilt servo, and the panning sonar. NO OLED, buttons, or relay. */
            if (g_has_sensors) {
                htsn_sensor_init(g_device_id, g_mqtt);
                htsn_display_set_btn_pins(16, 17, 18, 19);
                htsn_audio_init();   /* MAX98357A I2S speaker (esp32-01) */
                htsn_mic_init();     /* INMP441 I2S mic (esp32-01) */
                htsn_display_init(g_device_id, g_mqtt);
                htsn_display_set_btn_cb(display_btn_action, NULL);
                htsn_display_set_hud(true);   /* 4-corner sensor HUD */
                htsn_display_status(g_device_id, "online");
            } else {
                htsn_sonar_init(g_device_id, g_mqtt);
                htsn_motor_init(g_device_id, g_mqtt);
            }
            ESP_LOGI(TAG, "agent %s broker %s:%d", g_device_id, mqtt_host, ctx->port);
        }
    }
}

/* Onboard status LED pin. On the motor board (esp32-02) GPIO2 is the 4th
 * motor's EN pin (second L298N), so the LED is disabled there via
 * -DHTSN_LED_GPIO=-1 (set automatically by main/CMakeLists.txt). */
#ifndef HTSN_LED_GPIO
#define HTSN_LED_GPIO GPIO_NUM_2
#endif

/* Blink onboard LED 3x at startup so a reboot/flash is visibly confirmed. */
static void set_led(int on) {
    if (HTSN_LED_GPIO < 0) return;
    static bool cfg = false;
    if (!cfg) {
        gpio_config_t io = {0};
        io.pin_bit_mask = (1ULL << HTSN_LED_GPIO);
        io.mode = GPIO_MODE_OUTPUT;
        gpio_config(&io);
        cfg = true;
    }
    gpio_set_level(HTSN_LED_GPIO, on ? 1 : 0);
}

static void blink_led(void) {
    set_led(1);
    vTaskDelay(pdMS_TO_TICKS(250));
    set_led(0);
    vTaskDelay(pdMS_TO_TICKS(250));
    set_led(1);
    vTaskDelay(pdMS_TO_TICKS(250));
    set_led(0);
    vTaskDelay(pdMS_TO_TICKS(250));
    set_led(1);
    vTaskDelay(pdMS_TO_TICKS(250));
    set_led(0);
}

/* identify: blink the onboard LED so the user can tell which physical board is
 * device 1 vs 2 (when the WiFi LED is solid on it is otherwise hard to tell apart).
 * Runs in its own task so it does not block MQTT processing. After blinking restores
 * the steady-state LED. */
static void identify_task(void *arg) {
    (void)arg;
    ESP_LOGI(TAG, "identify: blinking LED");
    for (int i = 0; i < 5; i++) {
        set_led(1);
        vTaskDelay(pdMS_TO_TICKS(120));
        set_led(0);
        vTaskDelay(pdMS_TO_TICKS(120));
    }
    vTaskDelay(pdMS_TO_TICKS(200));
    g_identifying = 0;
    set_led(g_led_steady ? 1 : 0);
    vTaskDelete(NULL);
}

static void identify_start(void) {
    if (g_identifying) return;
    g_identifying = 1;
    xTaskCreatePinnedToCore(&identify_task, "htsn_ident", 2048, NULL, 5, NULL, 1);
}

/* LED blink-code task: provisioning = fast blink, connecting = medium blink,
 * online = slow heartbeat. identify_task takes over the LED temporarily. */
static void led_task(void *arg) {
    (void)arg;
    int tick = 0;
    for (;;) {
        int on = 0;
        if (!g_identifying) {
            if (g_led_state == LED_STATE_PROV)      on = (tick % 3) == 0;
            else if (g_led_state == LED_STATE_CONN) on = (tick % 8) < 4;
            else                                    on = 1; /* online: solid on */
        }
        set_led(on);
        tick++;
        vTaskDelay(pdMS_TO_TICKS(100));
    }
}

/* Long-press factory reset: hold the BOOT button (GPIO0) for FACTORY_HOLD_MS.
 * Erases the whole "htsn" NVS namespace (WiFi + device id + TSN state) and
 * reboots into provisioning mode. */
#define FACTORY_BTN_GPIO GPIO_NUM_0
#define FACTORY_HOLD_MS 3000
/* Shorter hold on the same button = "press-to-recalibrate": re-learns the
 * WiFiVision "empty room" RSSI/CSI floor without erasing config. */
#define WFM_RECAL_HOLD_MS 1200

static void factory_reset(void) {
    nvs_handle_t h;
    if (nvs_open("htsn", NVS_READWRITE, &h) == ESP_OK) {
        nvs_erase_all(h);
        nvs_commit(h);
        nvs_close(h);
    }
    ESP_LOGW(TAG, "factory reset (BOOT held %d ms) - config erased, rebooting",
             FACTORY_HOLD_MS);
    vTaskDelay(pdMS_TO_TICKS(300));
    esp_restart();
}

static void btn_task(void *arg) {
    (void)arg;
    int64_t down_us = 0;
    int wfm_recal_done = 0;
    for (;;) {
        vTaskDelay(pdMS_TO_TICKS(100));
        if (gpio_get_level(FACTORY_BTN_GPIO) == 0) {
            if (!down_us) {
                down_us = esp_timer_get_time();
                wfm_recal_done = 0;
            } else {
                int64_t held = esp_timer_get_time() - down_us;
                if (!wfm_recal_done &&
                    held >= (int64_t)WFM_RECAL_HOLD_MS * 1000 &&
                    held < (int64_t)FACTORY_HOLD_MS * 1000) {
                    /* Press-to-recalibrate: WiFiVision "empty room" floor. Only
                     * once per press; keep holding past FACTORY_HOLD_MS for the
                     * factory reset. */
                    htsn_wifimotion_recalibrate();
                    wfm_recal_done = 1;
                    ESP_LOGI(TAG, "WiFiVision recalibrated (BOOT held ~%d ms)",
                             WFM_RECAL_HOLD_MS);
                } else if (held >= (int64_t)FACTORY_HOLD_MS * 1000) {
                    factory_reset();
                }
            }
        } else {
            down_us = 0;
        }
    }
}

static void btn_led_init(void) {
    gpio_config_t io = {0};
    io.pin_bit_mask = (1ULL << FACTORY_BTN_GPIO);
    io.mode = GPIO_MODE_INPUT;
    io.pull_up_en = GPIO_PULLUP_ENABLE;
    gpio_config(&io);
    xTaskCreatePinnedToCore(btn_task, "htsn_btn", 3072, NULL, 4, NULL, 1);
    if (HTSN_LED_GPIO >= 0)
        xTaskCreatePinnedToCore(led_task, "htsn_led", 3072, NULL, 3, NULL, 1);
}

/* Try the next saved network. Returns false when every saved network has been tried. */
static bool try_net(int idx) {
    if (idx < 0 || idx >= g_net_count || !g_nets[idx][0]) return false;
    char *ssid = g_nets[idx];
    char *pass = g_pass[idx];
    snprintf(g_ctx.ssid, sizeof(g_ctx.ssid), "%s", ssid);
    snprintf(g_ctx.password, sizeof(g_ctx.password), "%s", pass);
    wifi_config_t wc = {
        .sta = {
            .ssid = "",
            .password = "",
            .threshold.authmode = WIFI_AUTH_WPA2_PSK,
        },
    };
    strncpy((char *)wc.sta.ssid, ssid, sizeof(wc.sta.ssid) - 1);
    strncpy((char *)wc.sta.password, pass, sizeof(wc.sta.password) - 1);
    wc.sta.threshold.authmode = WIFI_AUTH_WPA2_PSK;
    ESP_ERROR_CHECK(esp_wifi_set_config(WIFI_IF_STA, &wc));
    ESP_ERROR_CHECK(esp_wifi_connect());
    ESP_LOGI(TAG, "trying network %d/%d: '%s'", idx + 1, g_net_count, ssid);
    return true;
}

/* Resolve a possibly ".local" MQTT broker hostname into an IP string. The
 * lwIP getaddrinfo() path in this IDF setup does not reliably answer .local
 * names even with the mDNS resolver hooked, so we issue an explicit mDNS
 * query (espressif/mdns). The broker daemon on the provisioning PC advertises
 * "htsn-broker.local"; when mDNS is unavailable we leave the configured host in
 * place so lwIP's own resolver (or DHCP search domain) still has a chance to
 * answer - there is no sensible hardcoded IP to fall back to because the PC can
 * be anywhere on the LAN. */
static void resolve_mqtt_host(char *host, size_t host_sz) {
    if (!host || !host[0]) return;
    bool is_local = (strstr(host, ".local") != NULL);
    if (!is_local) return;
    /* mdns_query_a expects the bare hostname WITHOUT the ".local" suffix
     * (mDNS uses the '.local' domain internally). */
    char q[64];
    snprintf(q, sizeof(q), "%s", host);
    size_t ql = strlen(q);
    if (ql > 6 && strcmp(q + ql - 6, ".local") == 0) q[ql - 6] = '\0';
    esp_ip4_addr_t addr = {0};
    esp_err_t err = mdns_query_a(q, 2000, &addr);
    if (err == ESP_OK && addr.addr != 0) {
        snprintf(host, host_sz, IPSTR, IP2STR(&addr));
        ESP_LOGI(TAG, "mDNS resolved %s -> %s", q, host);
        return;
    }
    ESP_LOGW(TAG, "mDNS query for %s failed (%d) - keeping '%s'", q, err, host);
    /* mDNS is often blocked on guest Wi-Fi / firewalls. Fall back to the
     * provisioning PC's well-known broker IP so the node still comes online. */
    if (strstr(host, ".local") != NULL) {
        snprintf(host, host_sz, "192.168.0.149");
        ESP_LOGW(TAG, "using fallback broker IP %s", host);
    }
}

static void wifi_init(const char *ssid, const char *pass) {
    (void)ssid; (void)pass;   /* networks come from NVS multihome list */
    load_nets();
    ESP_ERROR_CHECK(esp_netif_init());
    ESP_ERROR_CHECK(esp_event_loop_create_default());
    esp_netif_create_default_wifi_sta();
    /* Enable the mDNS resolver so ".local" hostnames (e.g. the default
     * htsn-broker.local broker) resolve over the LAN. mdns_init() must run
     * after the STA netif exists and needs to be bound to it so multicast
     * queries go out over WiFi (not only the provisioning AP). */
    ESP_ERROR_CHECK(mdns_init());
    mdns_hostname_set(g_device_id);
    esp_netif_t *nsta = esp_netif_get_handle_from_ifkey("WIFI_STA_DEF");
    if (nsta) mdns_register_netif(nsta);
    wifi_init_config_t cfg = WIFI_INIT_CONFIG_DEFAULT();
    ESP_ERROR_CHECK(esp_wifi_init(&cfg));

    ESP_ERROR_CHECK(esp_event_handler_instance_register(
        WIFI_EVENT, ESP_EVENT_ANY_ID, &event_handler, &g_ctx, NULL));
    ESP_ERROR_CHECK(esp_event_handler_instance_register(
        IP_EVENT, IP_EVENT_STA_GOT_IP, &event_handler, &g_ctx, NULL));

    g_cur_net = 0;
    ESP_ERROR_CHECK(esp_wifi_set_mode(WIFI_MODE_STA));
    ESP_ERROR_CHECK(esp_wifi_start());
}

static void prov_save(const char *ssid, const char *pass,
                      const char *devid, const char *mqtt) {
    htsn_cfg_save(devid && devid[0] ? devid : NULL, ssid, pass, mqtt, 1883);
    htsn_cfg_net_add(ssid, pass);
}

static bool prov_load_id(char *out, size_t sz) {
    return htsn_cfg_load_device_id(out, &sz);
}

void app_main(void) {
    ESP_ERROR_CHECK(nvs_flash_init());
    blink_led();
    btn_led_init();

    /* Confirm this boot to the OTA bootloader: without this, an OTA-updated
     * app stays in the PENDING state and the bootloader rolls it back after a
     * few resets. Reaching this point (chip up, NVS readable) is the app
     * declaring the image good; errors ignored for serial-flashed (already
     * valid) apps. */
    (void)esp_ota_mark_app_valid_cancel_rollback();

    char wifi_ssid[64] = {0};
    char wifi_pass[64] = {0};
    char mqtt_host[64] = {0};
    int mqtt_port = 1883;
    ensure_device_id();
    htsn_prov_init("HTSN Node Setup", "htsn-broker.local", prov_save, prov_load_id);
    htsn_cfg_load(g_device_id, sizeof(g_device_id),
                  wifi_ssid, sizeof(wifi_ssid), wifi_pass, sizeof(wifi_pass),
                  mqtt_host, sizeof(mqtt_host), &mqtt_port);

    /* UART0 serial provisioning (HTSN-INFO / HTSN-PROV): lets the RPi fuse
     * the current WiFi + broker IP into the board when it changes networks.
     * Runs before the "no WiFi" gate so a blank board can be provisioned too. */
    serial_prov_start(g_device_id);

    if (!wifi_ssid[0]) {
        ESP_LOGW(TAG, "no WiFi in NVS -> entering provisioning mode");
        g_led_state = LED_STATE_PROV;
        htsn_prov_start();
        for (;;) vTaskDelay(pdMS_TO_TICKS(1000));
    }
#ifdef HTSN_MQTT_OVERRIDE_HOST
    /* Standalone test build: broker host fused at build time. Plain IP, so no
     * mDNS resolution of htsn-broker.local (no conflicts when several machines
     * advertise that name). WiFi from NVS is untouched. */
    snprintf(mqtt_host, sizeof(mqtt_host), "%s", HTSN_MQTT_OVERRIDE_HOST);
    ESP_LOGI(TAG, "mqtt host fused at build time: %s", mqtt_host);
#endif
    g_led_state = LED_STATE_CONN;

    /* Migrate the legacy single-network entry into the multihome list so previously
     * provisioned devices keep working and can add more networks later. */
    if (htsn_cfg_net_count() == 0) htsn_cfg_net_add(wifi_ssid, wifi_pass);

    snprintf(g_ctx.host, sizeof(g_ctx.host), "%s", mqtt_host);
    g_ctx.port = mqtt_port;

    htsn_tsn_restore();

    wifi_init(wifi_ssid, wifi_pass);

    /* If the saved network is unreachable, start provisioning AP after a timeout. */
    g_wifi_ready = 0;
    g_prov_fallback_started = 0;
    xTaskCreatePinnedToCore(&prov_fallback_task, "htsn_provfb", 4096, NULL, 5, NULL, 1);

    int64_t last_beat = 0;
    while (1) {
        htsn_sensor_tick();
        /* OLED + K1..K4 buttons (both boards): refresh + scan. On the sensor
         * board (esp32-01) this shares the I2C bus with the BME280. */
        htsn_display_tick();
        int btn = htsn_display_btn_last();
        if (btn) {
            /* A physical button was pressed: publish a labelled event and
             * show it on the OLED. Handlers are wired in on_command(). */
            htsn_display_status(g_device_id, "btn pressed");
        }
        /* periodic heartbeat so the webgui can mark offline if we disappear */
        if (g_mqtt && esp_timer_get_time() - last_beat >= 10000000) {
            last_beat = esp_timer_get_time();
            char buf[224];
            snprintf(buf, sizeof(buf),
                    "{\"id\":\"%s\",\"status\":\"online\",\"lane\":\"heartbeat\","
                    "\"ssid\":\"%s\",\"fw\":\"%s\",\"rssi\":%d,\"ts\":%lld}",
                    g_device_id, g_ctx.ssid, HTSN_FW_VERSION, current_rssi(),
                    (long long)time(NULL));
            htsn_mqtt_publish(g_mqtt, "tsn/status", buf);
        }
        vTaskDelay(pdMS_TO_TICKS(500));
    }
}

static void ensure_device_id(void) {
    /* Role is fixed by base MAC when HTSN_ESP32_0X_MAC matches; otherwise it
     * falls back to the hardware probe (BME280 on I2C => esp32-01). This makes
     * the identity stable even if a board is rewired, and keeps esp32-01 (sensors)
     * and esp32-02 (motors) distinct. HTSN_DEVICE_ID (build-time) overrides all. */
#ifdef HTSN_DEVICE_ID
    snprintf(g_device_id, sizeof(g_device_id), "%s", HTSN_DEVICE_ID);
    htsn_cfg_set_device_id(g_device_id);
    g_has_sensors = (strcmp(g_device_id, "esp32-01") == 0);
    ESP_LOGI(TAG, "device id %s (fixed)", g_device_id);
    return;
#endif
    uint8_t mac[6] = {0};
    char macstr[18] = {0};
    bool matched = false;
    if (esp_base_mac_addr_get(mac) == ESP_OK) {
        snprintf(macstr, sizeof(macstr), "%02x:%02x:%02x:%02x:%02x:%02x",
                 mac[0], mac[1], mac[2], mac[3], mac[4], mac[5]);
        if (HTSN_ESP32_02_MAC[0] && strcmp(macstr, HTSN_ESP32_02_MAC) == 0) {
            snprintf(g_device_id, sizeof(g_device_id), "esp32-02");
            matched = true;
        } else if (HTSN_ESP32_01_MAC[0] && strcmp(macstr, HTSN_ESP32_01_MAC) == 0) {
            snprintf(g_device_id, sizeof(g_device_id), "esp32-01");
            matched = true;
        }
    }
    if (!matched) {
        g_has_sensors = htsn_sensor_probe();
        snprintf(g_device_id, sizeof(g_device_id), "%s",
                 g_has_sensors ? "esp32-01" : "esp32-02");
        htsn_cfg_set_device_id(g_device_id);
        ESP_LOGI(TAG, "device id %s (probe, sensors=%d, mac=%s)",
                 g_device_id, (int)g_has_sensors, macstr);
        return;
    }
    g_has_sensors = (strcmp(g_device_id, "esp32-01") == 0);
    htsn_cfg_set_device_id(g_device_id);
    ESP_LOGI(TAG, "device id %s (mac=%s)", g_device_id, macstr);
}

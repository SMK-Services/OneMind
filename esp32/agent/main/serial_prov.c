#include "serial_prov.h"

#include "driver/uart.h"
#include "esp_log.h"
#include "esp_system.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "nvs.h"
#include <stdio.h>
#include <string.h>

#include "htsn_cfg.h"
#include "htsn_json.h"

static const char *TAG = "sprov";

#define SPROV_UART      UART_NUM_0
#define SPROV_BAUD      115200
#define SPROV_LINE_MAX  320
#define SPROV_RX_BUF    2048

static char g_id[32] = "";

static void sprov_reply(const char *s) {
    uart_write_bytes(SPROV_UART, s, strlen(s));
}

static const char *sprov_id(void) {
    return g_id[0] ? g_id : "?";
}

static void sprov_handle(const char *line) {
    if (strncmp(line, "HTSN-INFO", 9) == 0) {
        char dev[32] = {0}, ssid[64] = {0}, mqtt[64] = {0}, pass[64] = {0};
        int port = 1883;
        htsn_cfg_load(dev, sizeof(dev), ssid, sizeof(ssid), pass, sizeof(pass),
                      mqtt, sizeof(mqtt), &port);
        char out[256];
        snprintf(out, sizeof(out),
                 "HTSN-INFO {\"id\":\"%s\",\"ssid\":\"%s\",\"mqtt\":\"%s\"}\n",
                 g_id[0] ? g_id : dev, ssid, mqtt);
        sprov_reply(out);
        return;
    }
    if (strncmp(line, "HTSN-PROV", 9) == 0) {
        const char *js = strchr(line, '{');
        if (!js) {
            sprov_reply("HTSN-PROV ERR no-json\n");
            return;
        }
        char ssid[64] = {0}, pass[64] = {0}, mqtt[64] = {0};
        char muser[64] = {0}, mpass[64] = {0};
        htsn_json_get_str(js, "ssid", ssid, sizeof(ssid));
        if (!ssid[0]) {
            sprov_reply("HTSN-PROV ERR missing-ssid\n");
            return;
        }
        htsn_json_get_str(js, "pass", pass, sizeof(pass));
        bool has_mqtt = htsn_json_get_str(js, "mqtt", mqtt, sizeof(mqtt)) && mqtt[0];
        bool has_muser = htsn_json_get_str(js, "muser", muser, sizeof(muser));
        bool has_mpass = htsn_json_get_str(js, "mpass", mpass, sizeof(mpass));

        /* Optional broker credentials, same NVS keys the portal writes. Only
         * touched when the key was present in the payload. */
        if (has_muser || has_mpass) {
            nvs_handle_t nh;
            if (nvs_open("htsn", NVS_READWRITE, &nh) == ESP_OK) {
                if (muser[0]) nvs_set_str(nh, "muser", muser);
                else nvs_erase_key(nh, "muser");
                if (mpass[0]) nvs_set_str(nh, "mpass", mpass);
                else nvs_erase_key(nh, "mpass");
                nvs_commit(nh);
                nvs_close(nh);
            }
        }
        if (has_mqtt) htsn_cfg_save(NULL, NULL, NULL, mqtt, 1883);
        htsn_cfg_net_promote(ssid, pass);
        ESP_LOGI(TAG, "serial prov: ssid='%s' mqtt='%s' -> reboot",
                 ssid, has_mqtt ? mqtt : "(unchanged)");
        char out[200];
        snprintf(out, sizeof(out),
                 "HTSN-PROV OK {\"id\":\"%s\",\"ssid\":\"%s\"}\n",
                 sprov_id(), ssid);
        sprov_reply(out);
        vTaskDelay(pdMS_TO_TICKS(300));
        esp_restart();
        return;
    }
    /* anything else on the line is ignored (the RPi only speaks the two
     * commands above; stray console typing produces no reply) */
}

static void sprov_task(void *arg) {
    (void)arg;
    uart_config_t uc = {
        .baud_rate   = SPROV_BAUD,
        .data_bits   = UART_DATA_8_BITS,
        .parity      = UART_PARITY_DISABLE,
        .stop_bits   = UART_STOP_BITS_1,
        .flow_ctrl   = UART_HW_FLOWCTRL_DISABLE,
        .source_clk  = UART_SCLK_DEFAULT,
    };
    /* The console already runs UART0 at 115200 8N1 via the ROM output path;
     * installing the driver only adds the RX interrupt + ring buffer, the
     * ESP_LOG output keeps going out unchanged. */
    esp_err_t err = uart_driver_install(SPROV_UART, SPROV_RX_BUF, 0, 0, NULL, 0);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "uart_driver_install failed: %s", esp_err_to_name(err));
        vTaskDelete(NULL);
        return;
    }
    uart_param_config(SPROV_UART, &uc);
    ESP_LOGI(TAG, "serial provisioning ready on UART0 @%d", SPROV_BAUD);

    char line[SPROV_LINE_MAX];
    int len = 0;
    for (;;) {
        uint8_t c;
        int n = uart_read_bytes(SPROV_UART, &c, 1, pdMS_TO_TICKS(400));
        if (n <= 0) { len = 0; continue; }
        if (c == '\r') continue;
        if (c == '\n') {
            line[len] = '\0';
            if (len > 0) sprov_handle(line);
            len = 0;
            continue;
        }
        if (len < SPROV_LINE_MAX - 1) line[len++] = (char)c;
        else len = 0;   /* overlong line: drop it */
    }
}

void serial_prov_start(const char *device_id) {
    snprintf(g_id, sizeof(g_id), "%s", device_id ? device_id : "");
    xTaskCreate(sprov_task, "htsn_sprov", 4096, NULL, 4, NULL);
}

#ifndef HTSN_SERIAL_PROV_H
#define HTSN_SERIAL_PROV_H

/* UART0 serial provisioning — lets a host that has the boards on USB (the
 * Raspberry Pi, or a laptop) fuse the current WiFi network + broker address
 * into an already-flashed board without the SoftAP portal.
 *
 * Line protocol, 115200 8N1, newline-terminated ASCII:
 *
 *   -> HTSN-INFO
 *   <- HTSN-INFO {"id":"esp32-02","ssid":"...","mqtt":"..."}
 *
 *   -> HTSN-PROV {"ssid":"...","pass":"...","mqtt":"192.168.0.183"}
 *                optional: "muser","mpass" (MQTT broker auth; "" clears)
 *   <- HTSN-PROV OK {"id":"esp32-02","ssid":"..."}   then the board reboots
 *   <- HTSN-PROV ERR missing-ssid | no-json
 *
 * The new network is promoted to the front of the multi-WiFi list (older
 * networks stay behind as fallback); "mqtt" sets the broker host. The WiFi
 * password is never echoed back. The handler only reads UART0 and writes its
 * replies there — the normal boot log keeps working.
 */
void serial_prov_start(const char *device_id);

#endif

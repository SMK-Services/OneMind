# OneMind -> Home Assistant: MQTT discovery publisher.
#
# Publishes HA MQTT discovery configs (retained) onto the OneMind mosquitto
# broker so Home Assistant auto-creates entities for the ESP32 nodes:
#
#   esp32-01 (sensor/voice board)
#     sensor        temperature, humidity, pressure, illuminance
#     binary_sensor PIR motion, WiFi motion
#     switch        timer-switch relay (actor mode 0/1)
#     button        relay trigger pulse (mode 7), listen (mic -> Piper), reboot
#   esp32-02 (pan/tilt head)
#     number        head pan / tilt servo angles (JSON command_template)
#
# The process stays alive: if the broker restarts (retained messages lost) the
# configs are re-published on reconnect.
#
# Env: MQTT_HOST, MQTT_USER, MQTT_PASS  (from /etc/htsn/env)

import json
import os
import sys
import time

import paho.mqtt.client as mqtt

MQTT_HOST = os.environ.get("MQTT_HOST", "localhost")
MQTT_PORT = int(os.environ.get("MQTT_PORT", "1883"))
MQTT_USER = os.environ.get("MQTT_USER", "")
MQTT_PASS = os.environ.get("MQTT_PASS", "")

DEV01 = "esp32-01"
DEV02 = "esp32-02"

DEV01_INFO = {
    "identifiers": ["htsn-" + DEV01], "manufacturer": "OneMind",
    "model": "ESP32 Agent", "name": DEV01,
}
DEV02_INFO = {
    "identifiers": ["htsn-" + DEV02], "manufacturer": "OneMind",
    "model": "ESP32 Agent (head)", "name": DEV02,
}

# Each entry: (domain, object_id, config dict). Sensor payloads on
# tsn/sensors/<id>/<name> are JSON: {"sensor_id":..,"value":..,"unit":..}.
ENTITIES = [
    # --- esp32-01 sensors ---
    ("sensor", "om01_temp", {
        "name": "Temperature", "device": DEV01_INFO, "unique_id": "om01_temp",
        "state_topic": f"tsn/sensors/{DEV01}/temp",
        "value_template": "{{ value_json.value }}",
        "device_class": "temperature", "unit_of_measurement": "°C",
    }),
    ("sensor", "om01_hum", {
        "name": "Humidity", "device": DEV01_INFO, "unique_id": "om01_hum",
        "state_topic": f"tsn/sensors/{DEV01}/hum",
        "value_template": "{{ value_json.value }}",
        "device_class": "humidity", "unit_of_measurement": "%",
    }),
    ("sensor", "om01_press", {
        "name": "Pressure", "device": DEV01_INFO, "unique_id": "om01_press",
        "state_topic": f"tsn/sensors/{DEV01}/press",
        "value_template": "{{ value_json.value }}",
        "device_class": "pressure", "unit_of_measurement": "hPa",
    }),
    ("sensor", "om01_light", {
        "name": "Light", "device": DEV01_INFO, "unique_id": "om01_light",
        "state_topic": f"tsn/sensors/{DEV01}/light",
        "value_template": "{{ value_json.value }}",
        "device_class": "illuminance", "unit_of_measurement": "lx",
    }),
    ("binary_sensor", "om01_pir", {
        "name": "Motion (PIR)", "device": DEV01_INFO, "unique_id": "om01_pir",
        "state_topic": f"tsn/sensors/{DEV01}/pir",
        "value_template": "{{ value_json.value == 1 }}",
        "device_class": "motion",
    }),
    ("binary_sensor", "om01_wifimotion", {
        "name": "Motion (WiFi CSI)", "device": DEV01_INFO, "unique_id": "om01_wfm",
        "state_topic": f"tsn/sensors/{DEV01}/wifi_motion",
        "value_template": "{{ value_json.value == 1 }}",
        "device_class": "motion",
    }),
    # --- esp32-01 controls ---
    # "actor" command: plain mode number (1 = relay ON, 0 = OFF, 7 = 300 ms
    # trigger pulse for timer/cyclic relay modules). No state topic, so the
    # switch is optimistic.
    ("switch", "om01_relay", {
        "name": "Timer Switch", "device": DEV01_INFO, "unique_id": "om01_relay",
        "command_topic": f"tsn/cmd/{DEV01}/actor",
        "payload_on": "1", "payload_off": "0",
    }),
    ("button", "om01_relay_pulse", {
        "name": "Relay Trigger Pulse", "device": DEV01_INFO,
        "unique_id": "om01_relay_pulse",
        "command_topic": f"tsn/cmd/{DEV01}/actor", "command": "7",
    }),
    ("button", "om01_listen", {
        "name": "Listen (3 s mic)", "device": DEV01_INFO, "unique_id": "om01_listen",
        "command_topic": f"tsn/cmd/{DEV01}/listen", "command": "{\"ms\":3000}",
    }),
    ("button", "om01_reboot", {
        "name": "Reboot esp32-01", "device": DEV01_INFO, "unique_id": "om01_reboot",
        "command_topic": f"tsn/cmd/{DEV01}/reboot", "command": "",
    }),
    # --- esp32-02 head (pan/tilt servos) ---
    # servo command: {"deg":N} = pan, {"tilt":N} = tilt.
    ("number", "om02_pan", {
        "name": "Head Pan", "device": DEV02_INFO, "unique_id": "om02_pan",
        "command_topic": f"tsn/cmd/{DEV02}/servo",
        "command_template": "{\"deg\": {{ value }}}",
        "min": 0, "max": 180, "step": 1, "mode": "slider",
        "unit_of_measurement": "°",
    }),
    ("number", "om02_tilt", {
        "name": "Head Tilt", "device": DEV02_INFO, "unique_id": "om02_tilt",
        "command_topic": f"tsn/cmd/{DEV02}/servo",
        "command_template": "{\"tilt\": {{ value }}}",
        "min": 0, "max": 180, "step": 1, "mode": "slider",
        "unit_of_measurement": "°",
    }),
]


def make_client():
    # paho v2 requires the callback API version; v1 does not have it.
    try:
        return mqtt.Client(mqtt.CallbackAPIVersion.VERSION1)
    except AttributeError:
        return mqtt.Client()


def publish_all(client):
    for domain, obj_id, cfg in ENTITIES:
        topic = f"homeassistant/{domain}/{obj_id}/config"
        client.publish(topic, json.dumps(cfg), retain=True)
    print(f"[ha-discover] published {len(ENTITIES)} discovery configs "
          f"-> {MQTT_HOST}:{MQTT_PORT}")


def main():
    client = make_client()
    client.on_connect = lambda c, _u, _f, rc, _p=None: (
        print(f"[ha-discover] connected (rc={rc})") if rc == 0
        else print(f"[ha-discover] connection refused (rc={rc})"),
        publish_all(c) if rc == 0 else None)
    if MQTT_USER:
        client.username_pw_set(MQTT_USER, MQTT_PASS)
    client.connect(MQTT_HOST, MQTT_PORT, 60)
    client.loop_start()
    print(f"[ha-discover] running (broker {MQTT_HOST}:{MQTT_PORT}, "
          f"user {MQTT_USER or '<anonymous>'})")
    try:
        while True:
            time.sleep(3600)
    except KeyboardInterrupt:
        client.loop_stop()
        client.disconnect()
    return 0


if __name__ == "__main__":
    sys.exit(main())

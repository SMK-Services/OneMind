# AI Brain (Piper)

**Piper** — the AI brain of OneMind: an assistant *with a body*. It **hears** (INMP441
mic → Whisper STT), **thinks** (Ollama LLM), **speaks** (Piper neural TTS streamed to
the board), **sees** (ESP32-CAM + moondream VLM) and **senses** the room (BME280 / PIR /
light over MQTT). Sarcastic personality, autonomous sensor/vision commentary, and a
little OLED face with buttons.

## Layout
- **`robot-brain/`** — the Python brain on the Raspberry Pi:
  - `brain.py` — MQTT + HTTP `:8080`: `/stt` (faster-whisper), LLM reply, Piper TTS,
    streams audio to the board; wake-word "Piper"; "look / what do you see" via the
    camera VLM; live conversation mirrored to the OLED.
  - `commentator.py` — 30-min sensor report + suggestions, occasional quips,
    PIR/camera (frame-diff) reactions (throttled), all sarcastic.
  - `caption.py` — camera → OLED captioner.
  - `cam_tracker.py` — person tracker: VLM locates a person in the live frame and
    drives the pan (D18) / tilt (D19) camera head on esp32-02 via
    `tsn/cmd/esp32-02/servo {"deg":..,"tilt":..}`; parks home when empty.
  - `esp_keeper.py` — releases DTR/RTS on the CH340 boards (skips the FTDI camera).
- **`rpi-ai/esp_wifi_fuse.py`** — `htsn-wifi-fuse` service (root): reads the Pi's
  current WiFi + IP and fuses them into every ESP32 on USB serial via the UART0
  `HTSN-INFO` / `HTSN-PROV` protocol, so boards follow the Pi when it changes
  network (see `docs/EDGE.md` §7.1).
- **`rpi-ai/`** — C edge-AI services (policy engine, LLM bridge) + systemd units.
- **`../esp32/cam/`** — ESP32-CAM firmware serving `/stream` (MJPEG) and `/jpg` — the
  assistant's eyes. Uses `../esp32/shared/` for WiFi provisioning.

## Device firmware note
The main **sensor + voice board (esp32-01)** runs the **`esp32/agent`** firmware (built
with `-DHTSN_DEVICE_ID=esp32-01`). This part of the repo owns the **AI brain** (Python
+ C services) and the **camera** firmware; the boards talk to the brain over MQTT/HTTP.

## Setup
```
pip install faster-whisper piper-tts requests paho-mqtt pillow
# env: MQTT_HOST/USER/PASS, DEVICE_ID=esp32-01, OLLAMA_URL, LLM_MODEL,
#      WHISPER_MODEL, PIPER_BIN, PIPER_MODEL, CAM_URL, TRACKER_CAM_URL,
#      VLM_MODEL, VLM_URL
# camera: cd ../esp32/cam && idf.py build
```

# OneMind

> **A home assistant with a body, built on Time-Sensitive Networking.**
> One Raspberry Pi 5 is the entire back-end: it runs the **TSN control core**, the
> **AI brain (Piper)**, and the **MQTT broker**. Heterogeneous endpoints join a mixed
> wired + wireless network — **ESP32** sensor/voice/camera boards over **MQTT (WiFi)**
> and an **STM32** wired TSN endpoint over **OPC UA + PTP** (Ethernet). Piper **hears**
> (INMP441 mic → Whisper), **thinks** (Ollama LLM), **speaks** (Piper neural TTS),
> **sees** (ESP32-CAM + VLM) and can **turn its head** to track a person. All AI is
> **local and audited**; devices onboard **zero-touch** and update over the air.

---

## Table of contents

1. [What is OneMind](#what-is-onemind)
2. [System diagram](#system-diagram)
3. [The nodes](#the-nodes)
4. [Two data planes](#two-data-planes)
5. [Piper — the AI brain](#piper--the-ai-brain)
6. [The TSN control core](#the-tsn-control-core)
7. [Firmware & OTA](#firmware--ota)
8. [Quick start](#quick-start)
9. [Raspberry Pi deployment](#raspberry-pi-deployment)
10. [Protocols](#protocols)
11. [Building from source](#building-from-source)
12. [Project layout](#project-layout)
13. [Requirements](#requirements)
14. [Security](#security)
15. [FAQ](#faq)
16. [License](#license)

---

## What is OneMind

OneMind is a self-contained, local-first home assistant with a physical presence. A
single **RPi 5** hosts the control plane and the AI; a set of cheap embedded boards
provide sensing, vision, actuation and voice. The network is **heterogeneous TSN**:
wired devices get real TSN (PTP time-sync, and GCL/TAS on capable switches), while
wireless ESP32 devices get the *management* plane (QoS, VLAN, TAS/gPTP, stream
reservation) pushed over MQTT — the radio layer maps 802.1P onto WMM access categories.

Defining traits:

- **Local-first** — no cloud. STT (faster-whisper), the LLM (Ollama) and TTS (Piper)
  all run on the RPi.
- **A body** — a pan/tilt camera head that tracks people, room sensors (BME280/light/
  PIR/sonar), a microphone, and a relay.
- **Auditable AI** — every autonomous action is validated against an allowlist,
  clamped, and logged with provenance.
- **Zero-touch + OTA** — flash an agent, power it on, and it provisions itself;
  firmware updates over the air with CRC verification and A/B rollback.

The control-plane core is **pure C (C11)**; the assistant's personality is **Python**;
the endpoints are **ESP-IDF** and **Zephyr** firmware. Deep dives live in
[`docs/`](docs/) (`ARCHITECTURE`, `BUILD`, `EDGE`, `boards`, `REAL-MODE`).

---

## System diagram

```
              ┌────────────────────────────  RPi 5 — OneMind core  ────────────────────────────┐
              │                                                                                   │
              │      ┌───────────────────────────────────────────────────────────────────┐        │
              │      │  htsn-cli  —  terminal dashboard (devices · TSN · monitor · AI)   │        │
              │      └────────────────────────────────────┬──────────────────────────────┘        │
              │                                            │                                        │
              │      ┌───────────────────────┐   ┌────────▼──────────────────────────────┐       │
              │      │  C11 control core     │   │  Piper brain (robot-brain/, Python)    │       │
              │      │  rpi-tsn-configurator │   │  hears·thinks·speaks·sees — STT→LLM→   │       │
              │      │  /src/ · SQLite       │   │  TTS, camera VLM, drives the head      │       │
              │      │  QoS·VLAN·TAS·gPTP·   │   └────────┬──────────────────────────────┘       │
              │      │  stream·FXMQTT        │            │ Ollama                                │
              │      └───────────┬───────────┘   ┌────────▼──────────────────────────────┐       │
              │                  │               │  rpi-ai/ edge services (C)            │       │
              │                  │               │  policy · LLM bridge · YOLO vision    │       │
              │                  │               └───────────────────────────────────────┘       │
              │      ┌───────────▼────────┐   ┌───────────────┐   ┌──────────────────────────┐  │
              │      │  mosquitto  :1883  │   │  Ollama :11434│   │  OPC UA :4840 · ptpd GM  │  │
              │      └───────────┬────────┘   └───────────────┘   │  fw-serve :8082 (OTA)    │  │
              │                  │                                └─────────────┬────────────┘  │
              └──────────────────┼──────────────────────────────────────────────┼────────────────┘
                                 │ MQTT (WiFi)                                  │ OPC UA + PTP (eth)
             ┌───────────────────┼───────────────────────────────┐              │
             ▼                   ▼                   ▼           │              ▼
   ┌──────────────────┐  ┌───────────────┐  ┌──────────────┐      │      ┌────────────────┐
   │  esp32-01        │  │  esp32-02     │  │  esp32-cam   │      │      │   STM32        │
   │  sensor + voice  │  │  camera head  │  │  the eyes    │      │      │  TSN endpoint  │
   │  mic·BME280·light│  │  servos D18/  │  │  MJPEG /jpg  │      │      │  PTP slave +   │
   │  ·PIR·sonar·OLED │  │  D19 (pan/tilt)│ │  microSD clips│     │      │  OPC UA client │
   │  relay           │  └───────────────┘  └──────────────┘      │      │  192.168.1.20   │
   │  (esp32/agent)   │           (esp32/agent)    (esp32/cam)     │      (stm32-tsn/Zephyr)│
   └──────────────────┘                                            │      └────────────────┘
```

---

## The nodes

| Node | Hardware | Firmware (source) | Role |
|------|----------|-------------------|------|
| **RPi 5** | Raspberry Pi 5 | Linux (userspace) | The core: C11 control core, Piper brain, MQTT broker, OPC UA server, PTP grandmaster, OTA server |
| **esp32-01** | ESP32 dev board | `esp32/agent` | Sensor + voice: BME280, light, PIR, sonar, INMP441 mic, relay, OLED face |
| **esp32-02** | ESP32 dev board | `esp32/agent` | Camera-head motors: pan (GPIO18) / tilt (GPIO19) servos |
| **esp32-cam** | ESP32-CAM | `esp32/cam` | The eyes: MJPEG `/stream`, `/jpg`, microSD clips — mounted on the head |
| **STM32** | Nucleo-F767ZI | `rpi-tsn-configurator/stm32-tsn` (Zephyr) | Wired TSN endpoint: PTP slave + OPC UA client + sonar/OLED/buzzer/servo |

> The two ESP32 "agent" boards run the same firmware (`esp32/agent`), configured by
> device id. **esp32-01** is the sensing/voice board; **esp32-02** drives the
> pan/tilt head that carries the **esp32-cam**.

---

## Two data planes

| Plane | Nodes | Transport | Time-sync |
|-------|-------|-----------|-----------|
| **Wireless** | esp32-01, esp32-02, esp32-cam | **MQTT** (FXMQTT) over WiFi | software gPTP (best-effort, sub-ms) |
| **Wired TSN** | STM32 endpoint | **OPC UA** (`opc.tcp :4840`) over Ethernet | **PTP / 802.1AS** — RPi grandmaster, endpoint slave |

- The control core and Piper both sit on the RPi and see **both** planes.
- **MQTT** is the single channel for the wireless plane (commands, telemetry, FX, OTA,
  audio/STT, LLM chat).
- **OPC UA** is the single channel for the wired plane (telemetry + `cmd_*`); **PTP**
  carries the shared time base.

> **Heterogeneous, by design.** Ordinary 802.11 can't deliver deterministic TSN, so
> wireless nodes receive the *management plane* (QoS/VLAN/TAS/gPTP/stream) over MQTT,
> while the wired STM32 endpoint does real TSN and locks to the RPi grandmaster.

---

## Piper — the AI brain

`ai-brain/` has two layers, both **local** and **audited**.

### The assistant — `robot-brain/` (Python)

Piper's voice and personality (see [`ai-brain/README.md`](ai-brain/README.md)):

- **`brain.py`** — MQTT + HTTP `:8080`. `/stt` (faster-whisper) → Ollama LLM reply →
  Piper TTS streamed back to the board. Wake word **"Piper"**; "look / what do you see"
  queries the camera VLM; live conversation is mirrored to the OLED.
- **`cam_tracker.py`** — a VLM locates a person in the live frame and drives the
  pan/tilt head on esp32-02; parks home when the room is empty.
- **`commentator.py`** — periodic sensor reports + suggestions, PIR/camera reactions
  (throttled), a bit of sarcasm.
- **`caption.py`** — camera → OLED captioner.
- **`esp_keeper.py`** — releases DTR/RTS on the CH340 boards so they stay booted.

### Autonomous edge services — `rpi-ai/` (C)

One systemd unit each, all logged to the **AI Decisions** table:

| Service | Purpose |
|---------|---------|
| `htsn-policy` | Self-tuning TSN rules (motion→QoS, offset→GM swap, latency→stream), with cooldowns |
| `htsn-llm` | LLM action bridge (Ollama) — actions validated against an allowlist, params clamped (`:8081`) |
| `htsn-ai` | YOLOv4-tiny detection on the ESP32-CAM MJPEG stream |

Every AI-initiated change is recorded with time, source (AI / LLM / user), device,
action, params and reason — so the system is explainable, not a black box.

---

## The TSN control core

- **C11 core** (`rpi-tsn-configurator/src/`) — modular, dependency-injected managers
  over an event bus; all state in **SQLite**; speaks only **MQTT/FXMQTT**.
- **`htsn-cli`** — the terminal dashboard (numbered menus) and, with `--headless`, the
  background controller. Covers every tab below.
- **RPi CNC** (`rpi-tsn-configurator/rpi-tsn/`) — **OPC UA server** (open62541), the
  telemetry poller, and the **ptpd grandmaster**.
- **STM32 endpoint** (`rpi-tsn-configurator/stm32-tsn/`) — Zephyr: **PTP slave** +
  **OPC UA client** + actuators (sonar, OLED, buzzer/servo).

`htsn-cli` tabs:

| Tab | Content |
|-----|---------|
| **HTSN** (live) | servo gauge, PTP status, TSN applied state, relay/buzzer/sonar, MQTT feed |
| **TSN Config** | VLAN, PCP, traffic class, preemption, timesync, stream role, TAS, GCL → `cmd_tsn_config` |
| **Devices** | device list, add/remove, firmware status, discovery |
| **Monitor** | live telemetry, sensor values, network metrics |
| **TSN Endpoint** | servo angle, relay, buzzer, sonar trigger, reboot |
| **Firmware** | OTA upload, version tracking, A/B slot management |
| **Cameras** | ESP32 camera proxy (live stream, last frame, replay) |
| **AI Assistant** | LLM chat (Ollama), policy engine, decisions |
| **Settings** | broker config, OPC UA settings, system parameters |
| **Backend** | MQTT listener status, service health, log viewer |

```bash
./build/htsn-cli --db htsn.db --mqtt-host localhost
./build/htsn-cli --headless --db htsn.db --mqtt-host localhost   # systemd mode
```

---

## Firmware & OTA

- **`esp32/agent/`** — zero-touch provisioning, MQTT commands, sensors, relay, OTA A/B
  (CRC-verified), software gPTP, LWT, SNTP, INMP441 mic.
- **`esp32/cam/`** — MJPEG stream, `/jpg`, microSD clip recording, OTA.
- **`esp32/shared/`** — shared ESP-IDF components (provisioning, OTA, version) used by
  both ESP32 projects.

**OTA flow:** upload a firmware image → its CRC32 is computed and the version derived
from the filename → the device downloads to its **inactive A/B slot**, **verifies the
CRC32**, then reboots; a bad boot **auto-rolls back**. The RPi serves firmware from
`fw-serve` (`:8082`).

**STM32** is flashed via ST-Link (`west flash`) or updated over Ethernet.

---

## Quick start

Everything runs on the RPi 5.

```bash
# dependencies (Debian bookworm, PREEMPT_RT kernel recommended for PTP jitter)
sudo apt update
sudo apt install -y build-essential cmake libsqlite3-dev libmosquitto-dev \
  mosquitto python3-pip

# 1) RPi control core
cmake -S rpi-tsn-configurator -B build -DCMAKE_BUILD_TYPE=Release
cmake --build build -- -j"$(nproc)"
./build/htsn-tests                       # host unit tests
./build/htsn-cli --db htsn.db --mqtt-host localhost

# 2) Piper brain
pip install faster-whisper piper-tts requests paho-mqtt pillow
#    env: MQTT_HOST/USER/PASS, DEVICE_ID=esp32-01, OLLAMA_URL, LLM_MODEL,
#         WHISPER_MODEL, PIPER_BIN, PIPER_MODEL, CAM_URL, TRACKER_CAM_URL,
#         VLM_MODEL, VLM_URL

# 3) ESP32 firmware (needs ESP-IDF v5.3)
. ~/esp/esp-idf/export.sh
( cd esp32/agent && idf.py -DHTSN_DEVICE_ID=esp32-01 build )
( cd esp32/cam   && idf.py build )
```

---

## Raspberry Pi deployment

Everything runs on **one RPi 5** — no PC needed at runtime.

| Service | Unit | Port |
|---------|------|------|
| Terminal dashboard / controller | `htsn-cli` (interactive) / `htsn-cnc.service` | — |
| OPC UA server + poller | `htsn-cnc.service` / `htsn-poller.service` | 4840 |
| MQTT broker | `mosquitto.service` | 1883 |
| PTP grandmaster | `ptpd` (via `htsn-cnc` or standalone) | 319/320 |
| Piper brain | `robot-brain.service` | 8080 |
| Mic listener (continuous STT trigger) | `robot-listener.service` | — |
| Edge AI | `htsn-ai` · `htsn-policy` · `htsn-llm` | 8081 (llm) |
| LLM runtime | `ollama.service` | 11434 |
| OTA firmware server | `fw-serve` | 8082 |
| ESP32 WiFi/broker auto-fuse over USB serial | `htsn-wifi-fuse` | — |
| Auto-update (git pull → rebuild → restart) | `htsn-update.timer` | — |
| Backup (hot DB + configs, 14 d) | `htsn-backup.timer` | — |
| Stable remote address | `tailscaled.service` | — |

Secrets live in **`/etc/htsn/env`** (0600, root-only). Unit files are in
`ai-brain/rpi-ai/systemd/`. For tight PTP jitter (<100 µs) install a PREEMPT_RT kernel:
`sudo bash rpi-tsn-configurator/deploy/enable_preempt_rt.sh`.

**Network:** the wired TSN interface uses static L3 (RPi `192.168.1.10`, STM32
`192.168.1.20`, no DHCP). The wireless/LAN side is DHCP, and the broker is advertised
as `htsn-broker.local` (mDNS) so nodes never depend on a fixed IP.

---

## Protocols

**MQTT** — all wireless traffic under `tsn/#`:

| Topic | Direction | Purpose |
|-------|-----------|---------|
| `tsn/discover/<id>` | node → core | announce (will/alive) |
| `tsn/cmd/<id>/<action>` | core → node | apply, qos, vlan, timesync, tas, stream, servo, ota, listen, … |
| `tsn/sensors/<id>` | node → core | telemetry (1 Hz) |
| `tsn/sensors/event/<id>` | node → core | motion / AI events |
| `tsn/fx/data` | both | FXMQTT field exchange (C2C) |

**OPC UA** — wired TSN link (RPi eth0 ↔ STM32):

- Server at `opc.tcp://192.168.1.10:4840` — telemetry nodes + `cmd_*` variables.
- Node IDs: see `rpi-tsn-configurator/rpi-tsn/htsn_opcua_ids.h`.

**PTP v2** (2-step, domain 0): RPi grandmaster → STM32 slave.

**Legacy UDP 4000/4001**: htsn frame protocol (telemetry, commands) — kept for
backward compatibility alongside the OPC UA FX plane.

---

## Building from source

```bash
# RPi control core (C) + tests + package
cmake -S rpi-tsn-configurator -B build -DCMAKE_BUILD_TYPE=Release -DBUILD_TESTING=ON
cmake --build build -- -j"$(nproc)"
cd build && ctest --output-on-failure && cpack -G TGZ

# STM32 endpoint (Zephyr)
west build -b nucleo_f767zi rpi-tsn-configurator/stm32-tsn && west flash

# ESP32 firmware (ESP-IDF v5.3)
( cd esp32/agent && idf.py build )
( cd esp32/cam   && idf.py build )
```

**CI** (GitHub Actions): `ci.yml` builds/tests the C core (host + ASan/UBSan + cppcheck)
and byte-compiles `robot-brain`; `esp.yml` builds both ESP32 firmwares (agent + cam)
and uploads the `.bin` artifacts.

---

## Project layout

```
rpi-tsn-configurator/   TSN control plane (RPi build + STM32 endpoint)
  CMakeLists.txt          RPi build: htsn-cli, htsn-llm-bridge, htsn-policy, tests
  src/                    C11 control core
    app/                  entry points, terminal menu, tests
    common/               logging, string utils, errors
    db/                   SQLite schema + CRUD
    device/               device model + manager
    qos|vlan|timesync|tas|sensors/   domain services
    stream/               802.1Qcc stream reservation
    mqtt|fxmqtt/          MQTT + FX over MQTT
    radio/                WMM/802.11e mapping (802.1P -> AC)
    config_version/       config snapshots + diff/rollback
  stm32-tsn/              Zephyr STM32 wired TSN endpoint
  rpi-tsn/                RPi wired TSN CNC (OPC UA, poller, ptpd.conf)
  launcher/ deploy/       helpers + enable_preempt_rt.sh
  run.sh run.ps1 deploy_linux.sh
esp32/                    ESP-IDF firmware
  agent/                  ESP32 agent — sensor/voice board (esp32-01) + head motors (esp32-02)
  cam/                    ESP32-CAM — MJPEG stream, clips
  shared/                 shared ESP-IDF components (prov, ota, version)
ai-brain/                 the AI brain (Piper)
  robot-brain/            Python assistant (STT→LLM→TTS, VLM, camera tracking)
  rpi-ai/                 C edge services (policy, LLM bridge, vision) + systemd units
docs/                     ARCHITECTURE, BUILD, EDGE, boards, REAL-MODE
```

---

## Requirements

| What | Version | Purpose |
|------|---------|---------|
| CMake | ≥ 3.16 | Build system (C core) |
| GCC/Clang | C11 | C core compiler |
| SQLite3 | ≥ 3.30 | Database |
| libmosquitto | ≥ 2.0 (dev) | MQTT client |
| Python | ≥ 3.10 | Piper brain (`robot-brain/`) |
| open62541 | 1.5 | OPC UA (`rpi-tsn/`) |
| Zephyr SDK | 1.0+ | STM32 firmware build |
| ESP-IDF | 5.3 | ESP32 firmware build |
| Ollama | latest | Local LLM runtime |
| faster-whisper, piper-tts | latest | STT / TTS |

---

## Security

- **MQTT** — username/password + ACL (mosquitto).
- **OPC UA** — anonymous, LAN-only (eth0 isolated from the WAN).
- **OTA** — CRC32 verification, A/B rollback on bad boot.
- **AI** — allowlist-validated actions, clamped params, full audit trail.
- **Secrets** — `/etc/htsn/env` (0600, root-only).

---

## FAQ

- **Why one RPi?** It is the CNC and the brain — it runs the broker, the control
  core, the OPC UA server, the PTP grandmaster, the dashboard and Piper. No other
  machine is needed at runtime.
- **Is any of it in the cloud?** No. STT, the LLM, TTS, vision and the policy engine
  are all local; Ollama runs a small local model.
- **PTP jitter** — needs a PREEMPT_RT kernel for <100 µs; stock kernel gives ~1 ms.
- **Wireless TSN?** The ESP32 boards don't do hardware TSN — they receive the
  *management plane* over MQTT and map priorities onto WMM access categories.
- **Multiple STM32 endpoints** — set unique MACs via PD2/PG2-to-GND bridges.

---

## License

MIT — see [LICENSE](LICENSE).

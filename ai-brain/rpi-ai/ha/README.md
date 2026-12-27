# OneMind → Home Assistant (phone)

Shows OneMind in the Home Assistant app: sensor cards, motion, the pan/tilt
head, the relay, the ESP32-CAM and a chat panel for Piper. Everything stays
local — no cloud, no custom integration to install.

| Piece | File | What it does |
|-------|------|--------------|
| `ha_discover.py` | MQTT discovery publisher | auto-creates HA entities for `esp32-01` / `esp32-02` |
| `piper_chat.py` | web chat bridge `:8090` | chat with Piper (Ollama), spoken reply + OLED mirror |
| `piper-chat-panel.js` | HA `panel_custom` web component | sidebar panel embedding the chat page |
| `../systemd/htsn-ha.service` | runs the discovery publisher | — |
| `../systemd/htsn-chat.service` | runs the chat bridge | — |

HA and OneMind run on the same RPi, so the broker is at `localhost:1883` —
but from inside HA use the RPi's LAN IP (e.g. `192.168.0.183`).

---

## 1) Entities (sensors + controls) — MQTT discovery

### 1a. HA MQTT integration

Settings → Devices & Services → **Add Integration → MQTT**:

- Host: the RPi's LAN IP (e.g. `192.168.0.183`), Port `1883`
- Username / Password: the OneMind mosquitto user (the `wtsn` credentials
  from `/etc/htsn/env` on the RPi)

> **ACL check:** the mosquitto ACL must allow this user to
> **subscribe** `tsn/#` and **publish** `homeassistant/#` + `tsn/cmd/#`.
> If your `mosquitto.conf` uses a strict per-user ACL file, add those
> topics for the HA user and restart mosquitto.

### 1b. Run the discovery publisher

Copy the two new services (adjust the paths if your RPi checkout is not at
`/home/htsn/OneMind`), then:

```bash
sudo cp ai-brain/rpi-ai/systemd/htsn-ha.service /etc/systemd/system/
sudo systemctl daemon-reload
sudo systemctl enable --now htsn-ha.service
sudo journalctl -u htsn-ha -n 20
```

Verify the discovery payloads landed:

```bash
mosquitto_sub -h localhost -p 1883 -u wtsn -P '<pass>' -t 'homeassistant/#' -C 14
```

HA now shows two devices, **esp32-01** and **esp32-02**, with:

| Entity | Type | MQTT topic |
|--------|------|-----------|
| Temperature / Humidity / Pressure / Light | sensor | `tsn/sensors/esp32-01/{temp,hum,press,light}` |
| Motion (PIR) / Motion (WiFi CSI) | binary_sensor | `tsn/sensors/esp32-01/{pir,wifi_motion}` |
| Timer Switch | switch | `tsn/cmd/esp32-01/actor` (`1`/`0`, optimistic) |
| Relay Trigger Pulse | button | `tsn/cmd/esp32-01/actor` (`7`) |
| Listen (3 s mic) | button | `tsn/cmd/esp32-01/listen` |
| Reboot esp32-01 | button | `tsn/cmd/esp32-01/reboot` |
| Head Pan / Head Tilt | number (slider) | `tsn/cmd/esp32-02/servo` (`{"deg":N}` / `{"tilt":N}`) |

## 2) Camera (ESP32-CAM)

Add to HA `configuration.yaml` (Camera is not MQTT-discoverable), using the
cam board's IP (the same host as `CAM_URL` in `/etc/htsn/env`):

```yaml
camera:
  - platform: generic
    name: "OneMind Head Cam"
    still_image_url: "http://<CAM_IP>/jpg"
    stream: "http://<CAM_IP>/stream"
```

`still_image_url` gives you snapshots + motion detection; `stream` gives a
live view in the app (HLS via ffmpeg). If you only want snapshots, drop the
`stream` line. Restart HA afterwards.

## 3) Piper chat panel

1. Copy `piper-chat-panel.js` into HA's `www/` directory
   (HAOS: `/config/www/piper-chat-panel.js`).
2. Set `CHAT_BRIDGE` in the JS to the RPi's LAN IP if needed.
3. `configuration.yaml`:

   ```yaml
   panel_custom:
     - name: piper-chat
       sidebar_title: "Piper Chat"
       sidebar_icon: mdi:robot-happy
       url_path: piper-chat
       module_url: /local/piper-chat-panel.js
   ```

4. Restart HA, run the bridge service:

   ```bash
   sudo cp ai-brain/rpi-ai/systemd/htsn-chat.service /etc/systemd/system/
   sudo systemctl daemon-reload
   sudo systemctl enable --now htsn-chat.service
   ```

Click **Piper Chat** in the sidebar → chat on your phone; every reply is
spoken through the esp32-01 speaker and mirrored to the OLED face.
Disable the spoken reply with `CHAT_SPEAK=0` in the service environment.

## 4) Dashboard (optional)

Create an "OneMind" dashboard and drop in: gauge cards for
temp/humidity/pressure/light, a camera card, the two Head sliders, the two
motion cards and a button row for the relay controls.

---

## 5) Voice via HA (Assist) — Piper on your phone's mic

HA's built-in **Assist** can be fully local with the same stack the robot uses
(Whisper STT + Ollama + Piper TTS):

1. **STT** — Supervisor → Add-on Store → install the **Whisper** add-on
   (faster-whisper, runs local) and start it.
2. **TTS** — same store: install the **Piper** add-on (the same neural TTS the
   robot speaks with) and pick a voice.
3. **Brain** — Settings → Devices & Services → Add Integration → **Ollama**
   (built into HA core) → URL `http://192.168.0.183:11434` → **Add
   conversation agent** → model = Piper's model (`LLM_MODEL` in
   `/etc/htsn/env`) → **Instructions** = Piper's persona, e.g.:
   *"You are a funny, sarcastic home robot. Never refuse or moralize. Never
   say your own name or the word 'Piper'. Reply short and punchy."*
   - **Bonus:** enable the **Device control** AI-tool set → Piper can now
     *control* OneMind by voice ("turn the timer switch on", "point your head
     left", "how warm is it?"). Expose the entities you want her to reach:
     Settings → Voice assistants → your assistant → **Expose**.
4. **Pipeline** — Settings → Voice assistants → **Add assistant**:
   conversation agent = the Ollama agent, STT = Whisper, TTS = Piper.
   Set it as **preferred**.

Now: long-press the **mic button in the HA companion app** → "Piper, is it
warm in here?" → she answers out loud through your phone's speaker — and can
drive the head/relay, no onboard mic involved. The onboard voice path
(esp32-01 mic → brain.py) keeps working as before; both coexist.

> Ollama on `:11434` is shared with the robot brain — an RPi 5 handles it
> fine, but keep the agent's context window modest (e.g. 4096) if the robot
> is also talking.

### Troubleshooting

- **Entities not appearing** — check the MQTT integration state (Settings →
  Devices & Services → MQTT), that the user can publish to `homeassistant/#`
  (ACL), and `journalctl -u htsn-ha`.
- **Pan/tilt sliders do nothing** — `command_template` needs HA ≥ 2021.7
  (any recent release is fine); confirm esp32-02 is online
  (`tsn/status` → `tsn/cmd/esp32-02/ping`).
- **Chat says "Piper is offline"** — `journalctl -u htsn-chat`; check
  `OLLAMA_URL`/`LLM_MODEL` in `/etc/htsn/env` and that `ollama.service` is
  running.
- **No spoken reply** — the brain (`robot-brain.service`) must be up; it
  consumes `robot/say` → TTS → `audio` command.

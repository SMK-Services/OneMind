#!/usr/bin/env python3
"""Camera tracker — Piper turns her camera head (pan + tilt) toward people.

Every CHECK_INTERVAL s it grabs a live frame from the ESP32-CAM and asks the
VLM where a person is: one of left/center/right + top/middle/bottom. That is
mapped to servo angles and sent to the actor board over MQTT:

    tsn/cmd/esp32-02/servo   {"deg": <pan 0-180>, "tilt": <tilt 0-180>}
        deg  = pan motor   (D18, sides)
        tilt = tilt motor  (D23, up/down)

Closed loop: the next cycle re-checks the (now moved) frame, so the camera
settles onto the person. A command is only published when the target changes,
so a stationary person does not make the motors twitch. When nobody is around
for NO_PERSON_GRACE cycles the head parks back at HOME_PAN/HOME_TILT.

The first sighting of a person is announced sarcastically on robot/say + the
OLED (skip while the human is mid-conversation; disable with TALK=0).

Run on the RPi/PC (same LAN as brain.py):
    pip install requests paho-mqtt
    python3 cam_tracker.py

Environment:
    TRACKER_CAM_URL  default http://192.168.0.170/jpg  (LIVE frame, not /last.jpg)
    VLM_URL          default http://localhost:11434
    VLM_MODEL        default moondream
    ACTOR_ID         default esp32-02  (motor board owning the servo command)
    MQTT_HOST/USER/PASS, DEVICE_ID (OLED target), SAY_TOPIC, OLED_TOPIC
    CHECK_INTERVAL   default 4 (seconds between checks)
    PAN_LEFT / PAN_CENTER / PAN_RIGHT   default 45 / 90 / 135
    TILT_UP / TILT_MID / TILT_DOWN      default 60 / 90 / 120
    HOME_PAN / HOME_TILT                default 90 / 90
    NO_PERSON_GRACE  default 3 (cycles of "no person" before parking home)
    TALK             default 1 (announce the first sighting of a person)
"""
import os
import re
import json
import time
import random
import base64

import requests
import paho.mqtt.client as mqtt

TRACKER_CAM_URL = os.environ.get("TRACKER_CAM_URL", "http://192.168.0.170/jpg")
VLM_URL = os.environ.get("VLM_URL", os.environ.get("OLLAMA_URL", "http://localhost:11434"))
VLM_MODEL = os.environ.get("VLM_MODEL", "moondream")

MQTT_HOST = os.environ.get("MQTT_HOST", "192.168.0.183")
MQTT_USER = os.environ.get("MQTT_USER", "wtsn")
MQTT_PASS = os.environ.get("MQTT_PASS", "")
DEVICE_ID = os.environ.get("DEVICE_ID", "esp32-01")
ACTOR_ID = os.environ.get("ACTOR_ID", "esp32-02")
SAY_TOPIC = os.environ.get("SAY_TOPIC", "robot/say")
OLED_TOPIC = os.environ.get("OLED_TOPIC", f"tsn/cmd/{DEVICE_ID}/display")
SERVO_TOPIC = f"tsn/cmd/{ACTOR_ID}/servo"

CHECK_INTERVAL = float(os.environ.get("CHECK_INTERVAL", "4"))
PAN = {
    "left": int(os.environ.get("PAN_LEFT", "45")),
    "center": int(os.environ.get("PAN_CENTER", "90")),
    "right": int(os.environ.get("PAN_RIGHT", "135")),
}
TILT = {
    "top": int(os.environ.get("TILT_UP", "60")),
    "middle": int(os.environ.get("TILT_MID", "90")),
    "bottom": int(os.environ.get("TILT_DOWN", "120")),
}
HOME_PAN = int(os.environ.get("HOME_PAN", "90"))
HOME_TILT = int(os.environ.get("HOME_TILT", "90"))
NO_PERSON_GRACE = int(os.environ.get("NO_PERSON_GRACE", "3"))
TALK = os.environ.get("TALK", "1") == "1"

PERSON_PROMPT = (
    "Look at this photo. If a person (human) is visible, reply with exactly "
    "three words: PERSON <h> <v>, where <h> is one of left/center/right and "
    "<v> is one of top/middle/bottom, describing where the person is in the "
    "frame. If no person is visible, reply with exactly the one word: NONE.")

SPOTTED = [
    "Oh, it's you. I was starting to think this place was abandoned.",
    "A person. In my house. How novel. Let me... look.",
    "I see you. Try to stay still, my neck is slower than my attitude.",
    "There you are. I've been staring at this empty room for hours.",
    "Someone's home. Don't worry, I'm only half offended.",
]


def grab_frame():
    r = requests.get(TRACKER_CAM_URL, timeout=6)
    r.raise_for_status()
    jpg = r.content
    if not jpg or jpg[0] != 0xFF or jpg[1] != 0xD8:
        raise ValueError("not a JPEG frame")
    return jpg


def locate_person(jpg):
    """Ask the VLM where a person is. Returns (h, v) with
    h in {'left','center','right'}, v in {'top','middle','bottom'},
    or None when no person is (or can be) seen."""
    b64 = base64.b64encode(jpg).decode()
    r = requests.post(f"{VLM_URL}/api/generate", timeout=60, json={
        "model": VLM_MODEL, "prompt": PERSON_PROMPT, "images": [b64],
        "stream": False, "keep_alive": 30, "options": {"num_predict": 8}})
    r.raise_for_status()
    text = r.json().get("response", "").strip()
    words = re.findall(r"[A-Za-z]+", text.lower())
    if not words or words[0] != "person":
        return None
    h = next((w for w in words if w in PAN), "center")
    v = next((w for w in words if w in TILT), "middle")
    return h, v


def two_lines(text, width=16):
    text = text.strip()
    if len(text) <= width:
        return text, ""
    words = text.split()
    l1 = ""
    while words and len((l1 + " " + words[0]).strip()) <= width:
        l1 = (l1 + " " + words.pop(0)).strip()
    return l1[:width], " ".join(words)[:width]


def convo_active():
    try:
        return time.time() - os.path.getmtime("/tmp/convo_active") < 10
    except OSError:
        return False


def send_pos(client, pan, tilt):
    client.publish(SERVO_TOPIC, json.dumps({"deg": pan, "tilt": tilt}))
    print(f"[cam_tracker] -> {SERVO_TOPIC} pan={pan} tilt={tilt}")


def main():
    try:
        client = mqtt.Client(mqtt.CallbackAPIVersion.VERSION2)
    except AttributeError:
        client = mqtt.Client()
    if MQTT_USER:
        client.username_pw_set(MQTT_USER, MQTT_PASS)
    client.connect(MQTT_HOST, 1883, 60)
    client.loop_start()

    print(f"[cam_tracker] {TRACKER_CAM_URL} -> {VLM_MODEL}; servo via "
          f"{SERVO_TOPIC}; check every {CHECK_INTERVAL}s; talk={TALK}")

    last_cmd = None        # last (pan, tilt) published; None = never moved
    had_person = False
    miss = 0
    while True:
        loc = None
        try:
            loc = locate_person(grab_frame())
        except Exception as e:
            print(f"[cam_tracker] frame/vlm err: {e}")

        if loc is not None:
            miss = 0
            pan, tilt = PAN[loc[0]], TILT[loc[1]]
            if (pan, tilt) != last_cmd:
                send_pos(client, pan, tilt)
                last_cmd = (pan, tilt)
            if not had_person and TALK and not convo_active():
                line = random.choice(SPOTTED)
                client.publish(SAY_TOPIC, line)
                l1, l2 = two_lines(line)
                client.publish(OLED_TOPIC, json.dumps({"line1": l1, "line2": l2}))
                print(f"[cam_tracker] spotted person at {loc}: {line}")
            had_person = True
        else:
            miss += 1
            if had_person:
                had_person = False
                if miss >= NO_PERSON_GRACE and last_cmd is not None and \
                        (HOME_PAN, HOME_TILT) != last_cmd:
                    send_pos(client, HOME_PAN, HOME_TILT)
                    last_cmd = (HOME_PAN, HOME_TILT)

        time.sleep(CHECK_INTERVAL)


if __name__ == "__main__":
    main()

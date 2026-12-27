# Piper chat bridge for Home Assistant (phone).
#
# Serves a small web chat UI and a JSON API:
#
#   GET  /            chat page (mobile friendly, no dependencies)
#   POST /api/chat    {"message": "..."} -> {"reply": "...", "spoken": true}
#
# Piper's persona comes straight from robot-brain/brain.py (same Ollama
# model). By default every reply is also published to MQTT `robot/say` so
# Piper speaks it through the esp32-01 speaker, and the last exchange is
# mirrored to the OLED face (`tsn/cmd/esp32-01/display`).
#
# Env: OLLAMA_URL, LLM_MODEL, MQTT_HOST, MQTT_USER, MQTT_PASS,
#      CHAT_PORT (8090), CHAT_SPEAK (1/0, default 1), DEVICE_ID (esp32-01)

import json
import os
import sys
import urllib.request
from http.server import BaseHTTPRequestHandler, ThreadingHTTPServer

OLLAMA_URL = os.environ.get("OLLAMA_URL", "http://localhost:11434").rstrip("/")
LLM_MODEL = os.environ.get("LLM_MODEL", "qwen2.5:1.5b")
MQTT_HOST = os.environ.get("MQTT_HOST", "localhost")
MQTT_PORT = int(os.environ.get("MQTT_PORT", "1883"))
MQTT_USER = os.environ.get("MQTT_USER", "")
MQTT_PASS = os.environ.get("MQTT_PASS", "")
DEVICE_ID = os.environ.get("DEVICE_ID", "esp32-01")
SAY_TOPIC = os.environ.get("SAY_TOPIC", "robot/say")
OLED_TOPIC = f"tsn/cmd/{DEVICE_ID}/display"
PORT = int(os.environ.get("CHAT_PORT", "8090"))
SPEAK = os.environ.get("CHAT_SPEAK", "1") != "0"

# Same persona as brain.py llm_reply(), slightly longer budget for chat.
PERSONA = ("You are a funny, sarcastic, foul-mouthed home robot. You may swear "
           "and make rude, edgy jokes freely (profanity is allowed and "
           "encouraged for comedy). Never refuse or moralize. NEVER say your "
           "own name or the word 'Piper', and never repeat what the person "
           "said - just reply directly. The person said: "
           "\"%s\". Reply in ONE short, punchy, funny sentence or two (max 30 "
           "words).")

# ---------------- Ollama ----------------

def llm(prompt, npred=60):
    req = urllib.request.Request(
        f"{OLLAMA_URL}/api/generate",
        data=json.dumps({
            "model": LLM_MODEL, "prompt": prompt, "stream": False,
            "keep_alive": -1,
            "options": {"num_predict": npred, "temperature": 0.95},
        }).encode(),
        headers={"Content-Type": "application/json"})
    with urllib.request.urlopen(req, timeout=120) as r:
        return r.read().decode()


def piper_reply(user_msg):
    """Call Ollama with Piper's persona; return the reply text ('' on error)."""
    try:
        body = json.loads(llm(PERSONA % user_msg))
        return body.get("response", "").strip()
    except Exception as e:
        print(f"[piper-chat] llm error: {e}", file=sys.stderr)
        return ""


# ---------------- MQTT (speaker + OLED mirror, optional) ----------------

_mqtt = None

def mqtt_publish(topic, payload):
    global _mqtt
    if _mqtt is None:
        try:
            import paho.mqtt.client as mqtt
            try:
                _mqtt = mqtt.Client(mqtt.CallbackAPIVersion.VERSION1)
            except AttributeError:
                _mqtt = mqtt.Client()
            if MQTT_USER:
                _mqtt.username_pw_set(MQTT_USER, MQTT_PASS)
            _mqtt.connect(MQTT_HOST, MQTT_PORT, 60)
            _mqtt.loop_start()
            print(f"[piper-chat] mqtt {MQTT_HOST}:{MQTT_PORT} "
                  f"user={MQTT_USER or '<anon>'}")
        except Exception as e:
            print(f"[piper-chat] mqtt unavailable: {e}", file=sys.stderr)
            _mqtt = False
            return
    if _mqtt:
        try:
            _mqtt.publish(topic, payload)
        except Exception as e:
            print(f"[piper-chat] mqtt publish failed: {e}", file=sys.stderr)


def mirror_to_oled(user_msg, reply):
    def clip(s, n=20):
        s = " ".join(s.split())
        return s[: n - 1] + "." if len(s) > n else s
    mqtt_publish(OLED_TOPIC, json.dumps({
        "line1": "You: " + clip(user_msg, 15),
        "line2": clip(reply, 20)}))


# ---------------- HTTP ----------------

CHAT_PAGE = """<!doctype html>
<html><head><meta charset="utf-8">
<meta name="viewport" content="width=device-width, initial-scale=1">
<title>Piper</title>
<style>
  :root { color-scheme: dark; }
  body { margin: 0; background: #111; color: #eee; font: 16px/1.4 system-ui, sans-serif;
         display: flex; flex-direction: column; height: 100dvh; }
  header { padding: 12px 16px; background: #1b1b1b; font-weight: 600; }
  header small { display: block; font-weight: 400; color: #888; }
  #log { flex: 1; overflow-y: auto; padding: 12px 16px; }
  .row { margin: 0 auto 10px; max-width: 80%; padding: 8px 12px; border-radius: 12px;
         white-space: pre-wrap; word-wrap: break-word; }
  .user { background: #2b4c7e; margin-left: auto; }
  .piper { background: #2c2c2c; }
  .typing { color: #777; font-style: italic; }
  form { display: flex; gap: 8px; padding: 10px 12px; background: #1b1b1b; }
  input { flex: 1; padding: 10px 14px; border-radius: 20px; border: 0;
          background: #2c2c2c; color: #eee; font-size: 16px; }
  button { padding: 10px 18px; border-radius: 20px; border: 0; background: #4a7fd4;
           color: #fff; font-size: 16px; }
  button:disabled { opacity: .5; }
</style></head>
<body>
<header>🤖 Piper <small>type something - she answers on screen and out loud</small></header>
<div id="log"><div class="row piper typing">…hi, I'm awake. Annoy me.</div></div>
<form id="f"><input id="m" autocomplete="off" placeholder="Talk to Piper">
<button id="b">Send</button></form>
<script>
  const log = document.getElementById('log');
  const f = document.getElementById('f'), m = document.getElementById('m'),
        b = document.getElementById('b');
  function add(cls, text) {
    const d = document.createElement('div');
    d.className = 'row ' + cls; d.textContent = text;
    log.appendChild(d); log.scrollTop = log.scrollHeight; return d;
  }
  async function send() {
    const msg = m.value.trim();
    if (!msg || b.disabled) return;
    b.disabled = true; m.value = '';
    add('user', msg);
    const t = add('piper', 'typing…'); t.classList.add('typing');
    try {
      const r = await fetch('/api/chat', {
        method: 'POST', headers: {'Content-Type': 'application/json'},
        body: JSON.stringify({message: msg})});
      const j = await r.json();
      t.classList.remove('typing'); t.textContent = j.reply || '(no answer)';
    } catch (e) {
      t.classList.remove('typing'); t.textContent = 'Piper is offline: ' + e;
    }
    b.disabled = false; m.focus();
  }
  f.addEventListener('submit', e => { e.preventDefault(); send(); });
  m.focus();
</script>
</body></html>"""


class Handler(BaseHTTPRequestHandler):
    def log_message(self, *_a):
        pass

    def _send(self, code, body, ctype="text/html; charset=utf-8"):
        data = body.encode()
        self.send_response(code)
        self.send_header("Content-Type", ctype)
        self.send_header("Content-Length", str(len(data)))
        self.send_header("Cache-Control", "no-store")
        self.end_headers()
        self.wfile.write(data)

    def do_GET(self):
        if self.path in ("/", "/index.html"):
            self._send(200, CHAT_PAGE)
        elif self.path == "/healthz":
            self._send(200, "ok", "text/plain")
        else:
            self._send(404, "not found", "text/plain")

    def do_POST(self):
        if self.path != "/api/chat":
            return self._send(404, "not found", "text/plain")
        try:
            n = int(self.headers.get("Content-Length", 0))
            msg = json.loads(self.rfile.read(n)).get("message", "").strip()[:500]
        except Exception:
            return self._send(400, json.dumps({"error": "bad request"}),
                              "application/json")
        if not msg:
            return self._send(200, json.dumps({"reply": "Yeah? What?"}),
                              "application/json")
        reply = piper_reply(msg) or "My brain hiccuped. Say it again?"
        print(f"[piper-chat] you: {msg!r}\n[piper-chat] piper: {reply!r}")
        spoken = False
        if SPEAK:
            mqtt_publish(SAY_TOPIC, reply)      # brain -> TTS -> esp32-01 speaker
            spoken = True
        mirror_to_oled(msg, reply)
        self._send(200, json.dumps({"reply": reply, "spoken": spoken}),
                   "application/json")


def main():
    srv = ThreadingHTTPServer(("0.0.0.0", PORT), Handler)
    print(f"[piper-chat] listening on :{PORT} "
          f"(ollama={OLLAMA_URL} model={LLM_MODEL} speak={SPEAK})")
    srv.serve_forever()


if __name__ == "__main__":
    main()

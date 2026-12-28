#!/usr/bin/env python3
"""OneMind: fuse the Pi's current WiFi + broker IP into the ESP32s on USB serial.

Runs on the Raspberry Pi (as root: needs the WiFi PSK and the serial ports).
Watches which WiFi network the Pi is connected to and, for every ESP32 board
attached over USB serial (/dev/ttyUSB* / /dev/ttyACM*), makes sure the board
knows that network AND the broker address (the Pi's own IP on it) using the
firmware's UART0 serial provisioning protocol (main/serial_prov.c):

    -> HTSN-INFO
    <- HTSN-INFO {"id":"esp32-02","ssid":"...","mqtt":"..."}

    -> HTSN-PROV {"ssid":"...","pass":"...","mqtt":"192.168.0.183",
                  "muser":"...","mpass":"..."}
    <- HTSN-PROV OK {"id":"esp32-02","ssid":"..."}   (board reboots)

The board's multi-WiFi list keeps all previously fused networks, but the
network the Pi is on right now is promoted to first place so the board boots
straight onto it. When the Pi roams to a different WiFi (SSID or IP changes)
every attached board is re-fused automatically - so moving the whole robot to
a new network only means: teach the Pi the WiFi (nmcli), plug the boards in.

Works with NetworkManager (the EDGE.md setup) and falls back to
wpa_supplicant.conf + iwgetid on older Raspberry Pi OS images.
"""

import configparser
import fcntl
import glob
import json
import os
import re
import select
import struct
import subprocess
import sys
import termios
import time

POLL_S = 10                    # how often to re-check the network / boards
ENV_FILE = "/etc/htsn/env"     # HTSN_USER / HTSN_PASS (MQTT broker auth)
BAUD = 115200
PROBE_TIMEOUT = 1.5
PROV_TIMEOUT = 3.0

TIOCMGET = 0x5415
TIOCMSET = 0x5416
DTR = 0x4
RTS = 0x2


def log(msg):
    print("%s %s" % (time.strftime("%Y-%m-%d %H:%M:%S"), msg), flush=True)


def sh(cmd):
    """Run a command, return stdout ('' on error)."""
    try:
        return subprocess.run(cmd, capture_output=True, text=True,
                              timeout=5).stdout
    except Exception:
        return ""


# --------------------------------------------------------------------------
# Current WiFi: SSID + PSK + interface + IP
# --------------------------------------------------------------------------

def iface_ip(dev):
    if not dev:
        return None
    out = sh(["ip", "-4", "-o", "addr", "show", "dev", dev])
    m = re.search(r"inet (\d+\.\d+\.\d+\.\d+)", out)
    return m.group(1) if m else None


def _nmcli_unescape(s):
    # nmcli -t escapes ':' and '\' as '\:' and '\\'
    return re.sub(r"\\(.)", r"\1", s)


def nm_active_wifi():
    """-> dict(ssid, psk, dev, key_mgmt) from NetworkManager, or None."""
    out = sh(["nmcli", "-t", "-f", "NAME,DEVICE,TYPE", "connection",
              "show", "--active"])
    for line in out.splitlines():
        parts = re.split(r"(?<!\\):", line)
        if len(parts) < 3:
            continue
        name, dev, ctype = (_nmcli_unescape(p) for p in parts[:3])
        if not ctype.startswith("802-11-wireless"):
            continue
        ssid = sh(["nmcli", "-g", "802-11-wireless.ssid", "connection",
                   "show", name]).strip()
        if not ssid:
            continue
        key_mgmt = sh(["nmcli", "-g", "802-11-wireless-security.key-mgmt",
                       "connection", "show", name]).strip()
        psk = ""
        if key_mgmt and key_mgmt != "none":
            # -s shows secrets; works because we run as root
            psk = sh(["nmcli", "-s", "-g", "802-11-wireless-security.psk",
                      "connection", "show", name]).strip()
            if not psk:
                log("WARNING: %s is a secured network (%s) but the PSK could "
                    "not be read - not touching the boards" % (ssid, key_mgmt))
                return None
        return {"ssid": ssid, "psk": psk, "dev": dev, "key_mgmt": key_mgmt}
    return None


def wpa_supplicant_wifi():
    """Fallback for pre-NetworkManager Raspberry Pi OS images."""
    ssid = sh(["iwgetid", "-r"]).strip()
    if not ssid:
        return None
    dev = "wlan0"
    iw = sh(["iwgetid"]).strip()          # e.g. wlan0  ESSID:"name"
    m = re.match(r"(\S+)\s+ESSID", iw)
    if m:
        dev = m.group(1)
    psk = ""
    conf = "/etc/wpa_supplicant/wpa_supplicant.conf"
    if os.path.exists(conf):
        try:
            text = open(conf, encoding="utf-8", errors="replace").read()
        except OSError:
            text = ""
        found = False
        for block in re.findall(r"network\s*=\s*\{([^}]*)\}", text, re.S):
            ms = re.search(r'ssid\s*=\s*"((?:[^"\\]|\\.)*)"', block)
            if not ms or ms.group(1) != ssid:
                continue
            found = True
            mp = re.search(r'psk\s*=\s*"((?:[^"\\]|\\.)*)"', block)
            if mp:
                psk = mp.group(1)
            elif re.search(r"key_mgmt\s*=\s*NONE", block):
                psk = ""                  # open network
            else:
                log("WARNING: no PSK for %r in %s - not touching the boards"
                    % (ssid, conf))
                return None
        if not found:
            return None
    return {"ssid": ssid, "psk": psk, "dev": dev, "key_mgmt": "wpa-psk"}


def current_wifi():
    """-> dict(ssid, psk, dev, ip) or None if not connected / unreadable."""
    net = nm_active_wifi() or wpa_supplicant_wifi()
    if not net:
        return None
    ip = iface_ip(net["dev"])
    if not ip:
        ips = [a for a in sh(["hostname", "-I"]).split() if not a.startswith("127.")]
        ip = ips[0] if ips else None
    if not ip:
        return None
    net["ip"] = ip
    return net


def mqtt_creds():
    """Broker user/pass from /etc/htsn/env (HTSN_USER / HTSN_PASS), if set."""
    creds = {}
    try:
        with open(ENV_FILE, encoding="utf-8", errors="replace") as f:
            for line in f:
                line = line.strip()
                if not line or line.startswith("#") or "=" not in line:
                    continue
                k, v = line.split("=", 1)
                v = v.strip().strip('"').strip("'")
                if k == "HTSN_USER" and v:
                    creds["muser"] = v
                elif k == "HTSN_PASS" and v:
                    creds["mpass"] = v
    except OSError:
        pass
    return creds


# --------------------------------------------------------------------------
# Serial transport (pure stdlib: termios + select; never resets the board)
# --------------------------------------------------------------------------

def set_lines(fd, dtr, rts):
    v = struct.unpack("i", fcntl.ioctl(fd, TIOCMGET, struct.pack("i", 0)))[0]
    v = (v | DTR) if dtr else (v & ~DTR)
    v = (v | RTS) if rts else (v & ~RTS)
    fcntl.ioctl(fd, TIOCMSET, struct.pack("i", v))


def open_port(port):
    try:
        fd = os.open(port, os.O_RDWR | os.O_NOCTTY | os.O_NONBLOCK)
    except OSError:
        return None
    try:
        attrs = termios.tcgetattr(fd)
        attrs[0] &= ~(termios.IGNBRK | termios.BRKINT | termios.PARMRK |
                      termios.ISTRIP | termios.INLCR | termios.IGNCR |
                      termios.ICRNL | termios.IXON | termios.IXOFF)
        attrs[1] &= ~termios.OPOST
        attrs[2] &= ~(termios.CSIZE | termios.PARENB | termios.CSTOPB)
        attrs[2] |= termios.CS8 | termios.CREAD | termios.CLOCAL
        attrs[3] &= ~(termios.ECHO | termios.ECHONL | termios.ICANON |
                      termios.ISIG | termios.IEXTEN)
        attrs[4] = termios.B115200
        attrs[5] = termios.B115200
        attrs[6][termios.VMIN] = 0
        attrs[6][termios.VTIME] = 0
        termios.tcsetattr(fd, termios.TCSANOW, attrs)
        termios.tcflush(fd, termios.TCIFLUSH)
        # Keep DTR/RTS released, like esp_keeper does - never reset the board.
        try:
            set_lines(fd, False, False)
        except OSError:
            pass                          # adapter without modem lines (pty etc.)
    except Exception:
        os.close(fd)
        return None
    return fd


def read_reply(fd, prefix, timeout):
    """Read the UART0 stream (board log lines are interleaved on it) until a
    line containing `prefix` is complete (newline seen). Return the text after
    the prefix, or None on timeout."""
    buf = b""
    pb = prefix.encode()
    end = time.time() + timeout
    while time.time() < end:
        r, _, _ = select.select([fd], [], [], 0.1)
        if not r:
            continue
        try:
            chunk = os.read(fd, 4096)
        except BlockingIOError:
            continue
        except OSError:
            break
        if not chunk:
            continue
        buf += chunk
        i = buf.find(pb)
        if i >= 0 and b"\n" in buf[i:]:
            tail = buf[i + len(pb):].split(b"\n", 1)[0]
            return tail.decode("utf-8", "replace").strip("\r\x00 ")
    return None


def probe(port):
    """Send HTSN-INFO; return the parsed dict or None if no HTSN board answers."""
    fd = open_port(port)
    if fd is None:
        return None
    try:
        os.write(fd, b"HTSN-INFO\n")
        rest = read_reply(fd, "HTSN-INFO ", PROBE_TIMEOUT)
    except OSError:
        rest = None
    finally:
        try:
            os.close(fd)
        except OSError:
            pass
    if not rest or not rest.startswith("{"):
        return None
    try:
        return json.loads(rest)
    except ValueError:
        return None


def provision(port, net, creds):
    """Fuse the network into the board. Returns True on HTSN-PROV OK."""
    payload = {"ssid": net["ssid"], "pass": net["psk"], "mqtt": net["ip"]}
    payload.update(creds)
    # The firmware's JSON reader is minimal (no escapes) - refuse values it
    # could not parse rather than writing a corrupted credential.
    for k, v in payload.items():
        if '"' in v or "\\" in v or any(ord(c) < 32 for c in v):
            log("ERROR: %s contains characters the board parser cannot take - "
                "skipping %s" % (k, port))
            return False
    line = "HTSN-PROV " + json.dumps(payload, separators=(",", ":")) + "\n"
    fd = open_port(port)
    if fd is None:
        return False
    try:
        os.write(fd, line.encode())
        rest = read_reply(fd, "HTSN-PROV ", PROV_TIMEOUT)
    except OSError:
        rest = None
    finally:
        try:
            os.close(fd)
        except OSError:
            pass
    if rest is None:
        return False
    if rest.startswith("ERR"):
        log("board refused provisioning: %s" % rest)
        return False
    return rest.startswith("OK")


# --------------------------------------------------------------------------
# Port scanning
# --------------------------------------------------------------------------

def port_busy(port):
    """True if another process (esptool, monitor, ...) holds the port open.
    esp_keeper.py is ignored - it permanently holds the lines released."""
    real = os.path.realpath(port)
    me = os.getpid()
    for fdpath in glob.glob("/proc/[0-9]*/fd/*"):
        pid = fdpath.split("/")[2]
        if int(pid) == me:
            continue
        try:
            if os.readlink(fdpath) != real:
                continue
            cmd = open("/proc/%s/cmdline" % pid, "rb").read()
            cmd = cmd.replace(b"\0", b" ").decode("utf-8", "replace")
            if "esp_keeper" in cmd:
                continue
            return True
        except (OSError, ValueError):
            continue
    return False


def serial_ports():
    ports = sorted(glob.glob("/dev/ttyUSB*") + glob.glob("/dev/ttyACM*"))
    return [p for p in ports if not port_busy(p)]


# --------------------------------------------------------------------------
# Main loop
# --------------------------------------------------------------------------

def sync_once(creds):
    net = current_wifi()
    if not net:
        log("no active WiFi (or credentials unreadable) - waiting")
        return
    for port in serial_ports():
        info = probe(port)
        if not info:
            continue                      # not an HTSN board / busy
        if info.get("ssid") == net["ssid"] and info.get("mqtt") == net["ip"]:
            continue                      # already in sync
        log("%s (%s): ssid %r mqtt %r -> fusing %r @ %s" % (
            port, info.get("id", "?"), info.get("ssid"), info.get("mqtt"),
            net["ssid"], net["ip"]))
        if provision(port, net, creds):
            log("%s: fused OK - board rebooting" % port)
        else:
            log("%s: fuse FAILED (no HTSN-PROV OK)" % port)


def main():
    once = "--once" in sys.argv[1:]
    log("esp_wifi_fuse: watching WiFi + ESP32 USB serial ports"
        + (" (single pass)" if once else ""))
    while True:
        try:
            sync_once(mqtt_creds())
        except Exception as e:            # never die on a transient error
            log("sync error: %r" % (e,))
        if once:
            return
        time.sleep(POLL_S)


if __name__ == "__main__":
    main()

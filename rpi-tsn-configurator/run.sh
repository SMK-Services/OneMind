#!/usr/bin/env bash
set -e

# ============================================================
#  HTSN Configurator - one launcher for everything
#  MQTT broker + web GUI + browser (+ optional flash)
# ============================================================

PROJ_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
ESP_DIR="$PROJ_DIR/../esp32/agent"
# ESP-IDF: use $IDF_PATH if set, else common install locations
if [ -z "$IDF_PATH" ]; then
    for d in "$HOME/esp/esp-idf" "$HOME/esp/eim_workspace/v5.3/esp-idf" "/opt/esp-idf"; do
        if [ -f "$d/export.sh" ]; then IDF_PATH="$d"; break; fi
    done
fi
MQTT_PORT=1883
GUI_PORT=8000
GUI_LOG=/tmp/webgui.log

# detect current LAN IP (first non-loopback); the broker runs on THIS PC so the
# ESP32 nodes must reach it at this IP (or via the mDNS name "htsn-broker.local").
LAN_IP=$(ip -4 addr show 2>/dev/null | grep -oE "inet [0-9.]+" | grep -v "127.0.0.1" | head -1 | sed 's/inet //')
[ -z "$LAN_IP" ] && LAN_IP="127.0.0.1"

log() { echo -e "\033[1;36m[htsn]\033[0m $*"; }

get_lan_ip() {
    local ip=$(ip -4 addr show 2>/dev/null | grep -oE "inet [0-9.]+" | grep -v "^inet 127" | head -1 | sed 's/inet //')
    [ -z "$ip" ] && ip="127.0.0.1"
    echo "$ip"
}

# ---------------- 1) MQTT broker ----------------
# mDNS: advertise this PC as "htsn-broker.local" so ESP32 nodes can find the
# broker by name instead of by a hardcoded IP that goes stale when this PC changes
# network / gets a new DHCP address.
ensure_mdns() {
    if ! command -v avahi-publish >/dev/null 2>&1; then
        log "avahi-publish not found - nodes must use a static broker IP"
        return
    fi
    avahi-publish-address htsn-broker.local "$LAN_IP" >/dev/null 2>&1 &
    PUB_PID=$!
    # keep the A-record in sync with the current IP (kill+re-publish on change)
    ( while kill -0 $PUB_PID 2>/dev/null; do
          cur=$(ip -4 addr show 2>/dev/null | grep -oE "inet [0-9.]+" | grep -v "127.0.0.1" | head -1 | sed 's/inet //')
          if [ -n "$cur" ] && [ "$cur" != "$LAN_IP" ]; then
              LAN_IP="$cur"
              kill $PUB_PID 2>/dev/null
              avahi-publish-address htsn-broker.local "$LAN_IP" >/dev/null 2>&1 &
              PUB_PID=$!
          fi
          sleep 5
      done ) </dev/null & disown
    log "advertising broker on LAN as htsn-broker.local ($LAN_IP)"
}

ensure_broker() {
    # make sure mosquitto listens on 0.0.0.0 (reachable from ESP32).
    # NOTE: this needs sudo. If you are not root, run these once manually:
    #   sudo tee /etc/mosquitto/conf.d/htsn.conf <<EOF
    #   listener 1883 0.0.0.0
    #   allow_anonymous true
    #   EOF
    #   sudo systemctl restart mosquitto
    if ! grep -q "listener $MQTT_PORT 0.0.0.0" /etc/mosquitto/conf.d/htsn.conf 2>/dev/null; then
        log "broker config missing -> needs sudo. Run these manually:"
        log "  echo 'listener 1883 0.0.0.0' | sudo tee /etc/mosquitto/conf.d/htsn.conf"
        log "  echo 'allow_anonymous true' | sudo tee -a /etc/mosquitto/conf.d/htsn.conf"
        log "  sudo systemctl restart mosquitto"
        return 1
    fi

    if pgrep -x mosquitto >/dev/null 2>&1; then
        log "broker already running"
    else
        # run as the current user (needs port > 1024 config already in place)
        if [ "$(id -u)" = "0" ]; then
            mosquitto -c /etc/mosquitto/mosquitto.conf -d
        else
            log "starting mosquitto (may ask for sudo password if it aborts)..."
            mosquitto -c /etc/mosquitto/mosquitto.conf -d 2>/dev/null || \
                (echo "sudo prompt needed"; sudo -n mosquitto -c /etc/mosquitto/mosquitto.conf -d 2>/dev/null || \
                 log "could not auto-start broker - start it manually")
        fi
        sleep 2
    fi

    if ss -tlnp 2>/dev/null | grep -q ":$MQTT_PORT "; then
        log "MQTT broker OK on 0.0.0.0:$MQTT_PORT (ESP32 connects to $LAN_IP:$MQTT_PORT)"
    else
        log "WARNING: broker not listening on $MQTT_PORT"
    fi
}

# ---------------- 2) web GUI ----------------
gui_pid=""
start_gui() {
    cd "$PROJ_DIR"
    # webgui.py does not take --mqtt-host; the broker address is passed by env.
    HTSN_BROKER="$LAN_IP:$MQTT_PORT" python3 webgui.py --host 127.0.0.1 \
         < /dev/null > "$GUI_LOG" 2>&1 &
    gui_pid=$!
    disown
}

# monitor: if the server stops responding (frozen), restart it.
monitor_gui() {
    local stale=0
    while true; do
        sleep 4
        # HTTP health check; 000 = connection refused/timeout (frozen or down)
        if ! curl -fsS -m 3 "http://127.0.0.1:$GUI_PORT/" >/dev/null 2>&1; then
            stale=$((stale + 1))
            echo "$(date '+%H:%M:%S') [htsn] GUI unhealthy, attempt $stale/2" >> /tmp/htsn_mon.log
            if [ $stale -ge 2 ]; then
                echo "$(date '+%H:%M:%S') [htsn] RESTARTING GUI" >> /tmp/htsn_mon.log
                pkill -9 -f "webgui.py" 2>/dev/null || true
                sleep 1
                start_gui
                stale=0
            fi
        else
            stale=0
        fi
    done
}

ensure_gui() {
    # kill any stale webgui from previous runs so it never hangs on old state
    pkill -f "webgui.py" 2>/dev/null || true
    # wait for the port to actually be released by the old process
    for i in $(seq 1 15); do
        if ! ss -tln 2>/dev/null | grep -q ":$GUI_PORT "; then break; fi
        if ! pgrep -f "webgui.py" >/dev/null 2>&1; then break; fi
        sleep 1
    done
    start_gui
    # poll up to 10s for the GUI to start
    for i in $(seq 1 10); do
        if ss -tln 2>/dev/null | grep -q ":$GUI_PORT "; then break; fi
        sleep 1
    done
    if ss -tln 2>/dev/null | grep -q ":$GUI_PORT "; then
        log "web GUI OK on http://127.0.0.1:$GUI_PORT"
    else
        log "ERROR: web GUI failed to start - see $GUI_LOG"
        sed -n '1,20p' "$GUI_LOG"
    fi
    # start the health monitor as a detached loop
    ( monitor_gui ) < /dev/null & disown
}

# ---------------- 3) browser ----------------
open_browser() { xdg-open "http://127.0.0.1:$GUI_PORT" >/dev/null 2>&1 & }

# ---------------- 4) provisioning helper in a new terminal ----------------
PROV_SCRIPT="/tmp/htsn_prov_helper.sh"
write_prov_script() {
    MASTER_IP="$LAN_IP"
    cat > "$PROV_SCRIPT" <<EOF
#!/usr/bin/env bash
sleep 1
echo '============================================'
echo ' HTSN ESP32 WiFi provisioning'
echo '============================================'
echo
echo '1. Connect this machine to the ESP SoftAP:'
echo '   SSID:   HTSN-Setup'
echo '   (no password)'
echo
echo '2. Then open in the browser:'
echo '   http://192.168.4.1/'
echo
echo '3. Enter your WiFi SSID/password and MQTT broker:'
echo "   ${MASTER_IP}  (this PC)"
echo
echo '4. Save - ESP32 reboots, blinks LED 3x and joins your WiFi,'
echo '   then announces itself on MQTT.'
echo
echo 'TIP: many routers isolate WiFi client multicast, so for PTP'
echo '  between two ESP32 nodes use an AP without client isolation.'
exec bash
EOF
    chmod +x "$PROV_SCRIPT"
}
open_prov_terminal() {
    write_prov_script
    local term=""
    for t in gnome-terminal konsole xfce4-terminal x-terminal-emulator; do
        if command -v "$t" >/dev/null 2>&1; then term="$t"; break; fi
    done
    if [ -n "$term" ]; then
        log "opening provisioning helper in a new terminal ($term)"
        case "$term" in
            gnome-terminal)   nohup gnome-terminal -- bash "$PROV_SCRIPT" >/dev/null 2>&1 & ;;
            konsole)         nohup konsole -e bash "$PROV_SCRIPT" >/dev/null 2>&1 & ;;
            xfce4-terminal)  nohup xfce4-terminal -e bash "$PROV_SCRIPT" >/dev/null 2>&1 & ;;
            x-terminal-emulator) nohup "$term" -e bash "$PROV_SCRIPT" >/dev/null 2>&1 & ;;
        esac
    else
        log "no graphical terminal found; run provisioning manually:"
        log "   iwctl station wlan0 connect HTSN-Setup   (or NetworkManager GUI)"
        log "   then open http://192.168.4.1/"
    fi
}

# ---------------- 5) optional flash ----------------
do_flash() {
    if [ -z "$IDF_PATH" ] || [ ! -f "$IDF_PATH/export.sh" ]; then
        log "ESP-IDF not found - install it or set IDF_PATH=/path/to/esp-idf"
        return 1
    fi
    if [ ! -f "$ESP_DIR/build/htsn_esp32_agent.bin" ]; then
        log "firmware not built - building ..."
        bash -c "source $IDF_PATH/export.sh >/dev/null 2>&1 && cd $ESP_DIR && idf.py build"
    fi
    PORT_UART=$(ls /dev/ttyUSB* /dev/ttyACM* 2>/dev/null | head -1)
    [ -z "$PORT_UART" ] && PORT_UART="/dev/ttyUSB0"
    log "flashing to $PORT_UART ..."
    bash -c "source $IDF_PATH/export.sh >/dev/null 2>&1 && cd $ESP_DIR && idf.py -p $PORT_UART flash"
    log "firmware flashed. ESP32 restarts."
    log "If WiFi is NOT stored in NVS, it starts the HTSN-Setup SoftAP provisioning portal."
    xdg-open "http://192.168.4.1/" >/dev/null 2>&1 &
    log "Connect to WiFi 'HTSN-Setup' and open http://192.168.4.1/ to enter your WiFi details."
}

# ---------------- TSN endpoint CNC (RPi) ----------------
# Starts when HTSN_TSN=1 (on the RPi; never on the dev PC). The RPi is the CNC:
#   - ptpd grandmaster: the STM32 PTP slave (tsn/ptp.c) syncs to this (PTP v2).
#   - cnc_opcua server : the WIRED data plane. The STM32 is an OPC UA CLIENT that
#     writes telemetry and monitors cmd_* variables on this server (opc.tcp :4840).
#     The GUI/SCADA also talk OPC UA to it. The ESP32 (wireless) uses MQTT only.
start_tsn_cnc() {
    if [ ! -f "$PROJ_DIR/rpi-tsn/cnc_opcua.c" ]; then
        log "rpi-tsn/ not present - skipping TSN CNC"
        return 0
    fi
    # PTP GM wants a PREEMPT_RT kernel for tight jitter (optional but recommended).
    if ! uname -v 2>/dev/null | grep -qiE 'preempt[-_ ]?rt'; then
        log "note: not on a PREEMPT_RT kernel - for lower PTP jitter run:  sudo bash $PROJ_DIR/deploy/enable_preempt_rt.sh"
    fi
    if command -v ptpd >/dev/null 2>&1 && [ -n "$HTSN_TSN_IFACE" ]; then
        if pgrep -x ptpd >/dev/null 2>&1; then
            log "ptpd grandmaster already running"
        elif ptpd -i "$HTSN_TSN_IFACE" -f "$PROJ_DIR/rpi-tsn/ptpd.conf" 2>/dev/null; then
            log "ptpd grandmaster on $HTSN_TSN_IFACE"
        else
            log "ptpd failed to start (needs root:  sudo ptpd -i $HTSN_TSN_IFACE -f $PROJ_DIR/rpi-tsn/ptpd.conf)"
        fi
    else
        log "ptpd not started (set HTSN_TSN_IFACE=<wired-nic> and install linuxptp to enable the GM)"
    fi

    local bin="$PROJ_DIR/rpi-tsn/cnc_opcua"
    local poller="$PROJ_DIR/rpi-tsn/tsn_opcua_link"
    if [ ! -x "$bin" ]; then
        log "cnc_opcua not built - build on the RPi:  cd rpi-tsn && make PFX=\$HTSN_O62541_PFX   (open62541 v1.5, -DUA_ENABLE_SUBSCRIBERS=ON -DUA_ENABLE_PUBSUB=ON)"
    else
        # OPC UA FX PubSub plane (the RPi<->STM32 data plane). The server
        # PUBLISHES the command dataset to the endpoint and SUBSCRIBES its
        # telemetry back into the same OPC UA nodes the poller/GUI read. All
        # values are env-overridable; HTSN_PUBSUB_PUB_ADDR must be the STM32's
        # TSN-LAN address (the endpoint listens for commands on :8899 there).
        export HTSN_PUBSUB_ENABLE="${HTSN_PUBSUB_ENABLE:-1}"
        export HTSN_PUBSUB_PUB_ADDR="${HTSN_PUBSUB_PUB_ADDR:-opc.udp://192.168.1.11:8899/}"
        export HTSN_PUBSUB_SUB_PORT="${HTSN_PUBSUB_SUB_PORT:-8898}"
        export HTSN_PUBSUB_IFACE="${HTSN_PUBSUB_IFACE:-${HTSN_TSN_IFACE:-}}"
        pkill -x cnc_opcua 2>/dev/null || true
        "$bin" < /dev/null > /tmp/htsn_tsn_cnc.log 2>&1 &
        disown
        log "TSN CNC OPC UA server on opc.tcp://$LAN_IP:4840 (log /tmp/htsn_tsn_cnc.log)"
        log "OPC UA FX PubSub plane: cmd -> $HTSN_PUBSUB_PUB_ADDR, telem <- :$HTSN_PUBSUB_SUB_PORT"
        # Poller: one persistent OPC UA client -> JSON file the GUI reads
        # (rpi-tsn/tsn_opcua_link). Default out/url match the GUI's defaults.
        if [ -x "$poller" ]; then
            pkill -x tsn_opcua_link 2>/dev/null || true
            "$poller" < /dev/null > /tmp/htsn_tsn_poller.log 2>&1 &
            disown
            log "TSN OPC UA poller -> ${HTSN_OPCUA_OUT:-/tmp/htsn_tsn_opcua.json} (log /tmp/htsn_tsn_poller.log)"
        fi
        # Bridge: LEGACY raw-UDP data plane (htsn_frame protocol). The OPC UA FX
        # PubSub plane above supersedes it once the STM32 firmware speaks PubSub.
        # Kept for now: it is inert without a UDP peer, uses different ports
        # (:4000/:4001 vs :8898/:8899), and coexists safely with PubSub. It writes
        # endpoint telemetry (from UDP :4001) into the OPC UA nodes and forwards
        # command-node changes (incl. TSN config) back to the endpoint (UDP :4000).
        # Remove this block once the endpoint runs the PubSub firmware.
        local bridge="$PROJ_DIR/rpi-tsn/tsn_opcua_bridge"
        if [ -x "$bridge" ]; then
            pkill -x tsn_opcua_bridge 2>/dev/null || true
            "$bridge" < /dev/null > /tmp/htsn_tsn_bridge.log 2>&1 &
            disown
            log "TSN UDP<->OPC UA bridge on :4001 (log /tmp/htsn_tsn_bridge.log)"
        fi
    fi
}

main() {
    LAN_IP="$(get_lan_ip)"
    local cli_mode=0
    for arg in "$@"; do
        [ "$arg" = "--cli" ] && cli_mode=1
    done
    if [ "$cli_mode" = "1" ]; then
        ensure_mdns
        ensure_broker || log "broker not configured - starting terminal dashboard without live MQTT"
        if [ "$HTSN_TSN" = "1" ]; then start_tsn_cnc; fi
        local cli_bin="$PROJ_DIR/build/htsn-cli"
        if [ ! -x "$cli_bin" ] || [ "$PROJ_DIR/src/app/menu.c" -nt "$cli_bin" ] || \
           [ "$PROJ_DIR/src/app/app.c" -nt "$cli_bin" ]; then
            log "building htsn-cli..."
            cmake -S "$PROJ_DIR" -B "$PROJ_DIR/build" >/dev/null
            cmake --build "$PROJ_DIR/build" --target htsn-cli -j"$(nproc)" || exit 1
        fi
        log "starting C terminal dashboard (Ctrl-C returns to shell)"
        exec "$cli_bin" --menu \
            --db "${HTSN_DB:-$PROJ_DIR/build/htsn.db}" \
            --mqtt-host "$LAN_IP" --mqtt-port "$MQTT_PORT"
    fi
    ensure_mdns
    ensure_broker
    ensure_gui
    if [ "$HTSN_TSN" = "1" ]; then
        start_tsn_cnc
    fi
    log "Done. Broker=$LAN_IP:$MQTT_PORT  GUI=http://127.0.0.1:$GUI_PORT"
    if [ "$1" != "--headless" ]; then
        open_browser
        open_prov_terminal
        log "ESP32: switch web GUI to REAL, add device id=esp32-01, then Deploy."
        log "New terminal opened with WiFi provisioning helper for the ESP32."
    else
        log "headless: auto-start services only (broker + GUI + mDNS)."
    fi
    if [ "$1" = "--flash" ]; then do_flash; fi
}

main "$@"
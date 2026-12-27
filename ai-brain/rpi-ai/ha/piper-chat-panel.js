/**
 * OneMind Piper Chat panel for Home Assistant (panel_custom).
 *
 * Thin web component: embeds the Piper chat bridge (piper_chat.py, port 8090)
 * in an iframe. Copy this file to the HA config dir as www/piper-chat-panel.js
 * and register it under panel_custom (see ha/README.md).
 *
 * Set CHAT_BRIDGE below to the RPi's address if the panel can't reach the
 * bridge on localhost (e.g. when HA runs in a container without host net).
 */
const CHAT_BRIDGE = "http://192.168.0.183:8090";

class PiperChatPanel extends HTMLElement {
  connectedCallback() {
    const root = this.attachShadow({ mode: "open" });
    root.innerHTML = `
      <style>
        :host { display: block; height: 100%; background: #111; }
        iframe { border: 0; width: 100%; height: 100%; display: block; }
      </style>
      <iframe src="${CHAT_BRIDGE}" allow="microphone"></iframe>`;
  }
}

customElements.define("piper-chat-panel", PiperChatPanel);

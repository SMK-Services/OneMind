# htsn-shared

Shared firmware components used by the HTSN device projects (the TSN/infra repo
and the `ai-home-assistant` robot repo). Consumed as a **git submodule**:

```
git submodule add https://github.com/Dom1n1k9/htsn-shared.git shared
```

## Contents

- `htsn_prov/` — SoftAP provisioning portal (WiFi + MQTT creds + device id) used
  by the esp32-agent and esp32-cam firmwares.
- `htsn_ota/`  — OTA helpers.
- `htsn_version/` — firmware version string/helpers.

Each ESP32 project picks these up via:

```cmake
set(EXTRA_COMPONENT_DIRS "${CMAKE_CURRENT_LIST_DIR}/../shared")
```

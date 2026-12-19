# Shared firmware components

Common ESP-IDF components vendored into the device firmware projects
(`esp32-agent`, `esp32-cam`).

## Contents

- `htsn_prov/` — SoftAP provisioning portal (WiFi + MQTT creds + device id).
- `htsn_ota/`  — OTA helpers.
- `htsn_version/` — firmware version string/helpers.

Picked up by each ESP-IDF project via:

```cmake
set(EXTRA_COMPONENT_DIRS "${CMAKE_CURRENT_LIST_DIR}/../shared")
```

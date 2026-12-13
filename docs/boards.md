# Boards / devices

| Board | Role | Hardware | MAC |
|---|---|---|---|
| **esp32-01** | sensor **+ voice** board | BME280 + SSD1306 128x64 OLED (I2C 21/22), INMP441 mic, MAX98357A speaker, K1-K4 buttons, PIR, light | (esp32-01)  |
| **esp32-02** | **actor / motor-control** board | HC-SR04 + SG90 pan servo (TRIG=GPIO13, ECHO=GPIO14 via 1k/2k divider, SERVO=GPIO18); TB6612 motors to be added | **20:50:0d:da:e5:8c** |
| esp32-cam | vision board | OV2640 + 4MB PSRAM, `/stream` + `/jpg` | 1c:c3:ab:fa:ea:48 |

Notes
- Build per board (device id is fixed at build time):
  - esp32-01: `idf.py -B build -DHTSN_DEVICE_ID=esp32-01 build`
  - esp32-02: `idf.py -B build-esp32-02 -DHTSN_DEVICE_ID=esp32-02 build`
- esp32-02 firmware only runs the sonar/servo/motor code when built as `esp32-02`
  (`g_has_sensors=0`). The board with the BME280 must be built as `esp32-01`.
- esp32-02 is the board **without** the BME280; it is the actor/motor board.

# ESP32 companion

`ms_esp32_pan_live/` is the firmware for a classic **ESP32-WROOM-32** that brings live data from your phone's hotspot to ModernShell over Bluetooth PAN (TCP port 8097).

| File | What |
|---|---|
| `ms_esp32_pan_live/` | ESP-IDF project: build with `idf.py build` in the `espressif/idf` container |
| `hotspot.sh` | stores your hotspot name and password in the ESP32 over USB (asks for the password, stores nothing on the computer) |
| `spotify_login.py` | one-time Spotify login on your computer; prints the three `spotify_…=` lines to type into the ESP32's console |
| `sim_esp.py` | plays the ESP32 with made-up data for the 4NSF dev kit's emulator |

- Setup, pairing and the console commands: [docs/install.md, part 2](../docs/install.md#part-2-the-esp32-optional)
- Building and flashing: [docs/building.md](../docs/building.md#esp32-firmware)
- Protocol and Bluetooth findings: [docs/architecture.md](../docs/architecture.md#the-esp32-link)

Your hotspot password and API keys are typed into the ESP32 and stay in its flash. Never put them into files in this repository.

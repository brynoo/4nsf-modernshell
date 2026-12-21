# ModernShell for the Garmin 4NSF dash unit

**A new, CarPlay-like home screen for the old Garmin / Navigon "4NSF" dash unit**: VW up! "maps + more", SEAT "Portable System", Skoda "Move&Fun".

ModernShell replaces the unit's stock menu with a clean dark (or light) interface: a dock on the left, big cards, album covers, a phone app, live car data and its own offline navigation. An optional **ESP32** board brings the internet from your phone's hotspot into the car: album covers, song texts, traffic, fuel prices, address search.

![ModernShell home screen](docs/img/home.png)

> [!IMPORTANT]
> **Hobby project, use at your own risk.** It was built for and tested on **one** unit: a SEAT Portable System in a **SEAT Ibiza 6J (2013)**. The VW and Skoda versions run the same Garmin software and *should* work, but nobody has tried them yet. Always make a full backup first (the [install guide](docs/install.md) shows how). The screens are in **German** for now.

## What it looks like

| | |
|---|---|
| ![Music with album cover](docs/img/music.png) **Music** from your phone over Bluetooth, with the album cover (cover via ESP32) | ![Karaoke](docs/img/karaoke.png) **Karaoke**: the song text, word by word, in time with the music (ESP32) |
| ![Phone](docs/img/phone.png) **Phone**: recent calls, contacts, keypad | ![Incoming call](docs/img/call.png) **Calls** in full screen, with mute, keypad and hands-free |
| ![Search](docs/img/search.png) **Search** addresses and places (ESP32, or offline in your own map) | ![Traffic](docs/img/traffic.png) **Traffic** on your way (ESP32 + TomTom key) |
| ![Fuel prices](docs/img/fuel.png) **Fuel prices** nearby (ESP32 + Tankerkönig key, Germany) | ![Fuel-saving trainer](docs/img/car-eco.png) **Car data** and a fuel-saving trainer |
| ![Doors](docs/img/doors.png) **Open doors** and boot, from the car | ![Parking sensors](docs/img/parking.png) **Parking sensors** (if the car has them) |
| ![Bluetooth](docs/img/bluetooth.png) **Bluetooth**: pair, connect, forget phones | ![Settings](docs/img/settings.png) **Settings**, grouped |

All pictures come from the built-in preview (`make preview`) with made-up names, numbers and songs.

## Features

- **Home screen** like CarPlay: clock, dock with Navi / Music / Phone / Apps, cards for navigation, music, weather and range.
- **Music** from the phone over Bluetooth (A2DP/AVRCP): title, artist, play/pause/skip, progress. Covers and song texts come from the ESP32.
- **Phone**: hands-free calls through the unit, contacts from the phone, recent calls, keypad.
- **Car**: speed, RPM, consumption, range, temperatures, trip log, a fuel-saving trainer with tips, door and parking-sensor pop-ups, standby when the ignition goes off. The data comes from the car radio over the dock, as with the stock software.
- **Navigation** (own, offline): your own OpenStreetMap map on the SD card, recent and favourite destinations, route search, turn arrows, lanes, motorway exits, speed limits, spoken prompts, re-routing. Optional fixed speed cameras from OSM (**off by default**, see safety notes).
- **Light and dark look**, automatic after sunset.
- **With the ESP32 (optional)**: time, weather, address search, traffic, fuel prices, album covers (Spotify or iTunes), synced song texts (lrclib.net), and a small web page on your iPhone to send a destination or skip a song.

## Which units?

| Unit | Car | Status |
|---|---|---|
| SEAT Portable System | SEAT Ibiza 6J (2013) | ✅ in daily use since December 2026 (one unit) |
| SEAT Portable System | SEAT Mii, other SEATs | 🟡 should work, untested |
| VW "maps + more" | VW up! and others | 🟡 should work, untested (texts still say "SEAT") |
| Skoda "Move&Fun" | Skoda Citigo and others | 🟡 should work, untested (texts still say "SEAT") |
| Navigon-label units (V1) | – | ❓ unknown, probably not |

The unit must run the Garmin software 7.16.x (the last official one). If you try another unit, please open an issue and tell us what worked.

## The ESP32: internet in the car (optional)

The 4NSF has no Wi-Fi. A cheap **ESP32-WROOM-32** board (about 5-10 €) connects to your phone's hotspot and talks to the unit over **Bluetooth PAN**:

```mermaid
flowchart LR
    phone["📱 Phone<br/>hotspot + music"] -- "Wi-Fi" --> esp["ESP32-WROOM-32<br/>(USB power in the car)"]
    esp -- "Bluetooth PAN<br/>TCP port 8097" --> unit["4NSF unit<br/>ModernShell"]
    phone -- "Bluetooth<br/>calls + music" --> unit
    esp -- "HTTPS" --> net["Spotify / iTunes · Open-Meteo · Photon<br/>TomTom · Tankerkönig · lrclib.net"]
```

- It needs a small change to one program on the unit (`PhoneApplication.exe`), which the script `tools/patch_phoneapp.py` makes in **your own copy**. Without it, the unit drops the Bluetooth link to the ESP32 after a second.
- The link is slow (about 1 KB/s), so covers are small and sent ahead. Web radio over this link does not work.
- Wi-Fi password and API keys are typed into the ESP32 over USB and stay only in its flash.

Details: [install guide, part 2](docs/install.md#part-2-the-esp32-optional) and [how it works](docs/architecture.md#the-esp32-link).

## Safety and legal notes

- **Don't operate the screen while driving.** Set the destination before you leave. The driver is responsible, not the software.
- **Speed cameras:** In Germany (§ 23 Abs. 1c StVO), Austria, Switzerland and other countries, drivers must not use speed-camera warnings. The warning is **off by default**; only switch it on where it is legal.
- The optional **blitzer.de** query in the ESP32 uses blitzer.de's public map in an unofficial way that its terms do not allow. It is **off** in this repository (`bl=1` on the ESP32 console switches it on, at your own responsibility).
- Changing the unit's software can leave it in a state you have to repair over USB. The [install guide](docs/install.md) shows the way back. Keep your backup.
- This project is not affiliated with Garmin, Navigon, Volkswagen, SEAT or Skoda. All trademarks belong to their owners. **No Garmin, Navigon or VW software is included** in this repository, and none must be added.

## Quick start

1. **Back up** the whole unit over USB (it shows up as a drive called `NAVIGON`). → [install.md, step 2](docs/install.md#2-back-up-the-whole-unit)
2. **Download** `ModernShell-v0.5.0.zip` from the [latest release](https://github.com/brynoo/4nsf-modernshell/releases/latest) and unzip it (or build it yourself: [building.md](docs/building.md)).
3. **Copy** the folder `ModernShell/` to `NAVIGON/Apps/ModernShell/`. Start it from the stock menu under "more".
4. Happy? **Make it the main screen** by changing one file on the unit (and keep the original). → [install.md, step 6](docs/install.md#6-optional-make-modernshell-the-main-screen)
5. Optional: **maps**, **voice prompts** and the **ESP32**. → [install.md](docs/install.md)

The [releases](https://github.com/brynoo/4nsf-modernshell/releases) have the ready-made program and the ESP32 firmware. Maps and voice prompts you make yourself.

## Documentation

| Document | What's in it |
|---|---|
| [docs/install.md](docs/install.md) | Step by step: backup, install, make it the main screen, undo, maps, voice, ESP32 |
| [docs/building.md](docs/building.md) | Build the unit program, the preview, the tests, the ESP32 firmware, maps and voice prompts |
| [docs/architecture.md](docs/architecture.md) | How it works: modules, how it replaces the stock menu, the ESP32 protocol, the Bluetooth PAN findings |
| [docs/troubleshooting.md](docs/troubleshooting.md) | Common problems and what to check |

ModernShell stands on the shoulders of the **[4NSF dev kit](https://github.com/mrnfrancesco/4nsf-devkit)** (emulator, compiler container, and the documentation of the unit and its car link). It is included as a Git submodule in `vendor/4nsf-devkit`.

## Building from source (short)

```sh
git clone --recursive https://github.com/brynoo/4nsf-modernshell.git
cd 4nsf-modernshell
make test      # unit tests on your computer (macOS or Linux)
make preview   # renders every screen to preview/*.png (needs ffmpeg)
make package   # the unit program in Docker -> build/ModernShell/
```

## Licence

ModernShell's own code, scripts, pictures and documentation: **[PolyForm Noncommercial 1.0.0](LICENSE)**. You may use, study, change and share it for non-commercial purposes, as long as the licence and the notice below come with it. **Selling it, or using it (or a changed version) in a commercial product or service, is not allowed.**

Required Notice: Copyright 2026 brynoo (https://github.com/brynoo/4nsf-modernshell)

Third-party parts keep their own licences (stb, Inter font, Helix MP3 decoder, Espressif example code, the dev kit): see [NOTICE.md](NOTICE.md).

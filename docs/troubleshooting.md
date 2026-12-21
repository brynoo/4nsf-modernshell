# Troubleshooting

First rule: **nothing here needs more than USB mode.** If the unit misbehaves, connect it to the computer at power-on, and you can put any file back (see [Undo everything](install.md#undo-everything)).

## Where to look

- **`NAVIGON/Apps/ModernShell/debug.txt`**: ModernShell's log (start, Bluetooth, ESP32, map, sound). The previous run is kept as `debug-vorher.txt`.
- **`boot.txt`**: how far the last start got.
- **Einstellungen → System → Diagnose aufzeichnen**: writes more detail to `diag.log` (max. 512 KB).
- **ESP32**: its serial console at 115200 baud (`show`, `test`).

> These logs can contain phone names, contacts' names, places and positions. **Read them before you share them**, and remove what is private.

## The unit does not start ModernShell / restarts again and again

- Started from "more" and nothing happens: check that the folder is exactly `NAVIGON/Apps/ModernShell/` with `ModernShell.exe`, `NgAppInfo.xml` and the `fonts/` folder inside.
- After switching to shell mode the unit restarts every ~30 s: the watchdog does not get the "alive" signals. Check the three `Name = ModernShell…ThreadAlive` lines and `Arguments=-ShellMode` in `Watchdog_VwUserShell.ini` ([install step 6](install.md#6-optional-make-modernshell-the-main-screen)). Or put the `.orig` back.
- Reboot loops **also with the stock software** are often a worn-out battery of the unit, not the software.

## The stock menu is not in the app list

The stock menu scans `Apps/` only when it starts. Restart the unit after copying.

## No sound from Bluetooth music

- Wait a few seconds after pressing play: the unit first asks the car radio for the audio channel.
- In `debug.txt`, look for `bt music volume 80` and `bt a2dp stream 1`. The stock phone program keeps its own music volume, which starts at 0; ModernShell sets it to 80 when the phone connects and before each play.

## Music speeds up or stutters

Probably the unit's processor is busy drawing the map while the Bluetooth module streams music 🟡. Zooming out less or using the 2D map may help. With the ESP32: `sleep=1` (default) leaves more radio time for the music.

## Phone: contacts don't appear

Allow contact access on the phone when it asks (iPhone: Settings → Bluetooth → (i) next to the unit → Sync contacts). Contacts are downloaded after each connection; large phone books take a minute.

## Touch is off by a few pixels

The touchscreen is resistive and gets less exact with age. ModernShell filters rough taps (`touchfix.c`). If taps land wrong everywhere, the screen may need to be re-seated or calibrated.

## Navigation: "Keine Karte installiert" (no map)

ModernShell found no map. Put `karte.msz` in the root of the SD card (or `karte.msm` in `Apps/ModernShell/`), see [building.md → maps](building.md#navigation-maps). `debug.txt` may show `map: position outside the map area (no map)`.

## No spoken prompts

Check that `Apps/ModernShell/voice/` contains the MP3 files, and that **Einstellungen → Navigation → Sprachansagen** is on.

## ESP32

| Symptom | Check |
|---|---|
| LED blinks fast | no hotspot: name / password (`show`), phone hotspot on, iPhone: "Maximize Compatibility" on |
| LED blinks slowly | Wi-Fi is fine, the unit has not connected: is it paired? Is **Einstellungen → ESP32 → Benutzen** on? Is `PhoneApplication.exe` patched? |
| ESP32 page says "verbunden, wartet auf Daten" (connected, waiting for data) | the PAN link stands, TCP does not: wait ~45 s after power-on; restart the unit |
| Link drops after a second | `PhoneApplication.exe` is not patched (or the patch did not apply): see [install part 2, step 1](install.md#1-patch-phoneapplicationexe-on-the-unit) |
| Pairing refused | the ESP32 only accepts the first unit it ever paired with. Erase its flash and set it up again |
| No covers | `test` on the console shows what the ESP32 gets. Without Spotify keys, covers come from an iTunes search and can be missing or wrong |
| Covers are slow | normal for the first song: a small one comes first, the sharp one a few seconds later. With Spotify, the next songs' covers are sent ahead |
| "Strom schwach" (weak power) on the ESP32 page | the USB adapter in the car gives too little current: use a better one (1 A or more) |
| Web radio does not play | expected: the Bluetooth link to the unit is too slow for it |

## Reporting a problem

Open an issue with: your unit (brand, car, software version), what you did, what happened, and the relevant lines of `debug.txt` **with personal data removed**. Never attach API keys, Wi-Fi passwords, backups of your unit, or files from Garmin/VW.

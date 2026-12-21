# Install guide

This guide puts ModernShell on a Garmin / Navigon 4NSF unit (VW "maps + more", SEAT "Portable System", Skoda "Move&Fun"). Take your time and do the steps in order. **Step 2, the backup, is not optional.**

- [Part 1: ModernShell on the unit](#part-1-modernshell-on-the-unit)
- [Part 2: the ESP32 (optional)](#part-2-the-esp32-optional)
- [Undo everything](#undo-everything)

Tested on one SEAT Portable System (SEAT Ibiza 6J, 2013). Other units: see the table in the [README](../README.md#which-units).

---

## Part 1: ModernShell on the unit

### What you need

- the unit and its **USB cable**, and power for the unit (the car dock, or the unit's own battery)
- a computer (macOS, Linux or Windows) with about **5 GB free** for the backup
- for building ModernShell: macOS or Linux with Docker (see [building.md](building.md))
- optional: a **microSD card** for a big navigation map

### 1. Check your unit

- Check the software version in the unit's settings / info screen. It should be a **Garmin**-label unit with software **7.16.x**: the last official version, and the one the [dev kit](https://github.com/mrnfrancesco/4nsf-devkit) studied.
- The brand does not matter much: VW, SEAT and Skoda units run the same programs. Only SEAT has been tested.
- If your unit says **Navigon** and an older version (V1), stop here: nobody knows if it works.

### 2. Back up the whole unit

The unit's flash shows up as a normal drive on the computer. A full copy lets you put everything back later.

1. Switch the unit on (in the dock, or on its battery).
2. Connect it to the computer with the USB cable. The unit restarts into USB mode, and a drive named **`NAVIGON`** appears.
3. Copy **everything** on `NAVIGON` into a new folder on your computer, for example `4nsf-backup-2026-12-21`.
   - macOS / Linux, in a terminal:
     ```sh
     mkdir -p ~/4nsf-backup && cp -R /Volumes/NAVIGON/. ~/4nsf-backup/   # Linux: the drive is under /media/<you>/NAVIGON
     ```
   - Windows: select all files on the drive in Explorer, copy, paste into the new folder.
4. Compare the sizes: the backup folder must be as big as the used space on `NAVIGON` (several GB).
5. Keep it safe and **private**. It holds your contacts, paired phones, the car's data and the original Garmin/VW software. Never upload it anywhere, never add it to a Git repository.

> The SD card (if any) is a separate drive, `NAVIGONSD`. Back it up the same way if it holds something you want to keep.

### 3. Get ModernShell

Download **`ModernShell-v0.5.0.zip`** from the [latest release](https://github.com/brynoo/4nsf-modernshell/releases/latest) and unzip it. You get the folder `ModernShell/`.

Or build it yourself with one command in a Docker container (see [building.md](building.md)); the result is in `build/ModernShell/`:

```sh
git clone --recursive https://github.com/brynoo/4nsf-modernshell.git
cd 4nsf-modernshell
make package
```

Either way, the folder looks like this:

```
ModernShell/
├── ModernShell.exe      the program
├── NgAppInfo.xml        its entry in the stock menu
├── ModernShell.png      its icon
└── fonts/               Inter font files + licence
```

### 4. Copy it to the unit

1. Connect the unit over USB again (step 2.1-2.2).
2. Copy the folder `ModernShell` into `NAVIGON/Apps/`, so that you get `NAVIGON/Apps/ModernShell/ModernShell.exe`.
3. **Eject** the drive in Finder / Explorer first, *then* unplug the cable.

### 5. First try: start it from the stock menu

Nothing in the system has changed yet. ModernShell is just an app now.

1. Put the unit back into the car and switch it on.
2. In the stock menu, open **"more"** and tap **"Modern Shell"** (German units: "Neue Oberfläche").
3. Look around. **Einstellungen → System → Zur SEAT-Oberfläche** brings you back to the stock menu.

Try a few drives like this. If something is wrong, delete `NAVIGON/Apps/ModernShell/` and the unit is as before.

### 6. Optional: make ModernShell the main screen

The unit's watchdog starts the stock menu (`VwUserShell.exe`) at every start and restarts it if it stops. One small text file tells it what to start. Point it at ModernShell, and the stock menu is no longer started at all (its files stay on the unit).

1. Connect the unit over USB.
2. In the root of the drive there is **`NAVIGON/Watchdog_VwUserShell.ini`**.
3. Make a copy **on the unit** next to it: `Watchdog_VwUserShell.ini.orig`. Also keep one in your backup.
4. Open `Watchdog_VwUserShell.ini` in a plain text editor (TextEdit in plain-text mode, Notepad, nano). Change **only these five lines**. Leave everything else as it is:

   | Line before | Line after |
   |---|---|
   | `PathtoExe=\My Flash Disk\VWUserShell\VwUserShell.exe` | `PathtoExe=\My Flash Disk\Apps\ModernShell\ModernShell.exe` |
   | `Arguments=-ShowWindow=1` | `Arguments=-ShellMode` |
   | `Name = VwUshAppThreadAlive` | `Name = ModernShellAppThreadAlive` |
   | `Name = VwUshCommandThreadAlive` | `Name = ModernShellCommandThreadAlive` |
   | `Name = VwUshEventThreadAlive` | `Name = ModernShellEventThreadAlive` |

   The three `Name` lines are the "I am alive" signals the watchdog waits for. ModernShell sends exactly these three in shell mode.
5. Save, eject, unplug, and start the unit in the car. ModernShell now comes up instead of the stock menu.

> **If the unit does not come up properly**, don't panic. Go to [Undo everything](#undo-everything): USB mode always works, because it starts before any of these programs.

### 7. First start

- **Pair your phone:** Apps → **Bluetooth** → **Neues Gerät** (new device), pick your phone, confirm the code on both sides. Allow contacts on the phone.
- **Music:** play something on the phone; the music screen shows the title. Covers and song texts need the ESP32 (part 2).
- **Sound:** the unit asks the car radio for the audio channel like the stock software does. If you hear nothing, see [troubleshooting](troubleshooting.md#no-sound-from-bluetooth-music).
- **Settings:** Einstellungen (settings) is grouped into Navigation, Fahren & Auto (driving and car), Telefon (phone), ESP32 and System. The switch **"Darstellung"** picks dark, light, or automatic.

### 8. Optional: navigation map

ModernShell's own navigation needs a map file that you build from OpenStreetMap data ([building.md → maps](building.md#navigation-maps)).

- Put **`karte.msz`** (packed map) in the root of the **SD card**, or a small `karte.msm` in `NAVIGON/Apps/ModernShell/`. The SD card is checked first.
- Optional: **`blitzer.bin`** (fixed speed cameras from OSM) next to the map. The warning stays **off** until you switch it on in the settings. Only do so where the law allows it.

### 9. Optional: spoken prompts

Prompts are MP3 files in **`NAVIGON/Apps/ModernShell/voice/`** (`<id>.mp3`, about 240 files). They are not in this repository: make them yourself in a few minutes on a Mac with its built-in German voice ([building.md → voice prompts](building.md#voice-prompts)). Then switch on **Einstellungen → Navigation → Sprachansagen**.

### 10. Optional: favourite destinations

The navigation keeps your last destinations by itself. To add fixed favourites (home, work, …), write them into the plain text file (UTF-8) **`NAVIGON/Apps/ModernShell/ziele.txt`**, one per line as `Name|address`:

```
Zuhause|Musterstraße 1 12345 Musterstadt
Arbeit|Hauptbahnhof Musterstadt
```

They are shown first in the navigation's list of destinations and on the ESP32's phone page. ModernShell looks up each address in your map once and then writes the file back in its own longer form (lines starting with `F|` and `R|`); that is normal.

ModernShell also writes some files there: `settings.txt` (your settings), `fahrten.txt` (trip log), `debug.txt` (log for troubleshooting). They can hold personal data (places, phone names): **never post them publicly without reading them first.**

---

## Part 2: the ESP32 (optional)

The ESP32 brings live data into the car: covers, song texts, weather, traffic, fuel prices, address search. It uses your phone's hotspot and talks to the unit over Bluetooth PAN. Everything in part 1 works without it.

### What you need

- an **ESP32-WROOM-32** development board ("ESP32 DevKitC", "ESP32 Dev Module", about 5-10 €). It **must be the classic ESP32**: the ESP32-S2, S3, C3, C6 and H2 have no Classic Bluetooth and cannot talk to the unit.
- a USB cable for it, and a **USB power adapter in the car** (the board needs about 0.5 A)
- a phone with a **personal hotspot** (tested with an iPhone)
- Docker on your computer to build the firmware ([building.md → ESP32](building.md#esp32-firmware))
- Python 3 (for the patch script)

### 1. Patch `PhoneApplication.exe` on the unit

The unit's stock phone program (`PhoneApplication.exe`) keeps running next to ModernShell. It drops every Bluetooth PAN connection that does not come from the paired phone, so the ESP32 would be thrown out after a second. The script `tools/patch_phoneapp.py` changes 9 instructions in **your own copy** of the program, so that it leaves PAN connections alone (and no longer stops the phone-book download). The script checks the program first and refuses if it is not the expected version. It never overwrites a file.

1. Connect the unit over USB.
2. Copy `NAVIGON/BT/PhoneApplication.exe` to your computer (it is also in your backup from step 2).
3. Run:
   ```sh
   python3 tools/patch_phoneapp.py PhoneApplication.exe PhoneApplication-patched.exe
   ```
   Expected: `PhoneApplication-patched.exe: 9 words changed`. If it says *not the expected program*, stop: your unit has another version, and the ESP32 link will not work with this patch.
4. On the unit, rename `NAVIGON/BT/PhoneApplication.exe` to `PhoneApplication.exe.orig`.
5. Copy `PhoneApplication-patched.exe` to `NAVIGON/BT/` and rename it to `PhoneApplication.exe`.
6. Eject, unplug, start the unit. Check that phone calls still work.

Undo: delete the patched file and rename `PhoneApplication.exe.orig` back.

> Never share the patched (or the original) `PhoneApplication.exe`: it is Garmin's copyrighted program. Share only the script.

### 2. Build and flash the ESP32 firmware

Download **`ModernShell-ESP32-v0.5.0.zip`** from the [latest release](https://github.com/brynoo/4nsf-modernshell/releases/latest), unzip it, and follow `FLASH.txt` inside (one `esptool` command). Or build it yourself, see [building.md → ESP32 firmware](building.md#esp32-firmware). In short, with the board on USB:

```sh
cd esp32/ms_esp32_pan_live
docker run --rm -v "$PWD":/project -w /project espressif/idf:v6.2-beta1 idf.py build
cd build
esptool --chip esp32 -p /dev/cu.usbserial-XXXX -b 460800 write-flash @flash_args    # pip install esptool
```

The first flash writes the bootloader, the partition table and the app. Later updates only need the app at `0x10000`. **Don't erase the whole flash for an update**: that also erases the pairing and your settings.

### 3. Hotspot and keys

The ESP32 keeps its settings in its own flash (NVS). Nothing is stored in this repository or on your computer.

**Hotspot** (macOS / Linux, board on USB, serial monitor closed):

```sh
bash esp32/hotspot.sh "NAME OF YOUR HOTSPOT"
```

It asks for the password without showing it.

**Or by hand** in any serial monitor at **115200 baud**, line ending "newline". Type one line at a time:

| Command | What it sets |
|---|---|
| `ssid=NAME` | hotspot name |
| `pass=PASSWORD` | hotspot password |
| `tk=KEY` | optional: [Tankerkönig](https://creativecommons.tankerkoenig.de/) API key, fuel prices (Germany only, free) |
| `tt=KEY` | optional: [TomTom](https://developer.tomtom.com/) API key, traffic (free tier; the ESP32 stays under 2300 requests a month) |
| `spotify_id=…`, `spotify_secret=…`, `spotify_refresh=…` | optional: Spotify, for exact covers of what you play. Run `python3 esp32/spotify_login.py` once on your computer: it walks you through creating your own Spotify app and prints these three lines. Without Spotify, covers come from an iTunes search |
| `bl=0` / `bl=1` | blitzer.de hazards (**default off**, unofficial use, see the README's safety notes) |
| `sleep=0` / `sleep=1` | let the Bluetooth link sleep between data (default on, leaves more radio time for the music) |
| `show` | shows all settings; passwords and keys only as "gesetzt" (set) |
| `test` | asks Spotify / iTunes for the current song right away and shows the timings |

> Treat these keys like passwords. Don't paste them into issues, screenshots or commits.

On the phone, open the hotspot settings and allow others to join. On an iPhone also switch on **"Maximize Compatibility"** (2.4 GHz). Keep that page open the first time.

### 4. Pair the ESP32 with the unit

1. Power the ESP32 in the car (USB adapter).
2. On the unit: **Einstellungen → ESP32**. Switch on **"Benutzen"** (use), then tap **"Koppeln"** (pair).
3. Pick **`MS-ESP32`** in the list and confirm the code.
4. The page shows the steps: paired → connected → data arrives → Wi-Fi → internet. A green dot next to the Bluetooth sign in the dock means *online*.

The ESP32 accepts **only the first unit** it pairs with. To pair it with another unit, erase its flash completely (`esptool --chip esp32 -p PORT erase-flash`) and set it up again.

**The LED on the ESP32:**

| LED | Meaning |
|---|---|
| fast blinking | no hotspot found |
| slow blinking | Wi-Fi ok, waiting for the unit |
| double flash | unit connected, but no internet |
| on | everything works |

### 5. The page for your phone

While the phone's hotspot is on, the ESP32 serves a small web page. Its address is shown on the unit's ESP32 page ("iPhone-Seite", something like `http://172.20.10.x`). Open it in Safari: music buttons, favourites, send a destination to the navigation, end the route, switch screens. Tip: "Add to Home Screen".

---

## Undo everything

**USB mode always works**, even if ModernShell or the system does not start: the unit's ROM switches to USB mode when a computer is connected at power-on, before any program on the flash runs.

1. Connect the unit to the computer and switch it on. Wait for the `NAVIGON` drive.
2. Put the original files back:
   - `Watchdog_VwUserShell.ini.orig` → rename back to `Watchdog_VwUserShell.ini` (or copy it from your backup)
   - `BT/PhoneApplication.exe.orig` → rename back to `PhoneApplication.exe` (if you patched it)
3. Delete `Apps/ModernShell/` if you want ModernShell gone completely.
4. Eject, unplug, restart. The stock menu is back.

If anything else is broken, copy the files from your full backup (step 2) back onto the drive.

**Stuck in a reboot loop even with the stock software?** On these units this is often a worn-out battery, not the software (reported by other 4NSF owners).

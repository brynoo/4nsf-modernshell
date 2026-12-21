# How ModernShell works

This page explains the parts of ModernShell, how it takes over from the stock menu, and how the ESP32 link works. Marks: ✅ seen on a real unit · 🟡 inferred, not proven · ❓ unknown.

How the unit itself works (boot, watchdog, AppCom messages, shared memory, the car link, BAP) is documented in the **[4NSF dev kit](https://github.com/mrnfrancesco/4nsf-devkit/blob/main/docs/architecture.md)**. This page links there instead of repeating it.

## The unit in one picture

```mermaid
flowchart TB
    subgraph unit["4NSF unit (Windows CE 6)"]
        wd["WatchdogPuppy<br/>starts and watches the programs"]
        ms["<b>ModernShell</b><br/>(instead of VwUserShell)"]
        vwcom["VwCommunicationExe<br/>car link"]
        bt["BTCore + nfBT.dll<br/>Bluetooth module"]
        phoneapp["PhoneApplication<br/>(stock, keeps running)"]
        navigon["navigon<br/>(stock navigation, GPS)"]
        shm[("shared memory<br/>car data")]
    end
    radio["car radio (dock, serial)"] <--> vwcom
    vwcom <--> shm
    shm --> ms
    wd --> ms & vwcom & bt & phoneapp & navigon
    ms <-- "AppCom (UDP on 127.0.0.1)" --> phoneapp & navigon
    ms <-- "window messages" --> bt
    phone["📱 phone"] <-- "Bluetooth: HFP, A2DP, AVRCP, PBAP" --> bt
    esp["ESP32"] <-- "Bluetooth PAN, TCP 8097" --> bt
```

## Two ways to run

1. **As an app** (`NAVIGON/Apps/ModernShell/`): the stock menu lists it under "more" (`package/NgAppInfo.xml`). The stock menu keeps running behind it; ModernShell comes back to the front after the stock pop-ups (call, doors, parking).
2. **As the shell** (`-ShellMode`, started by the watchdog through `Watchdog_VwUserShell.ini`): ModernShell does the stock menu's invisible jobs itself (`src/shellsvc.c`, `src/audiosm.c`, `src/carpop.c`):
   - sets three named "alive" events for the watchdog (`ModernShellAppThreadAlive`, `…CommandThreadAlive`, `…EventThreadAlive`) ✅
   - decides who owns the screen (calls, doors, parking sensors, warnings) and tells the other programs (AppCom message 31) ✅
   - asks the car radio for the audio channel when something plays (AppCom 29 → requests in shared memory → BAP from VwCommunicationExe) ✅
   - standby after ignition off, battery warnings, the power key ✅
   - owns a hidden window named `VwUserShell`, so no other program starts the stock menu again ✅

## Source files

| File | What it does |
|---|---|
| `src/ui.c`, `ui.h` | every screen and all touch handling; platform independent |
| `src/gfx.c` | software renderer: shapes, gradients, rounded pictures, icons, TrueType text (stb_truetype), anti-aliasing |
| `src/platform_ce.c` | the Windows CE program: window, touch, timers, settings, files, shell mode, logs |
| `src/preview_mac.c` | the same UI on your computer with fake data, writes PNGs (`make preview`) |
| `src/bt.c`, `bt_ce.c` | phone model (connect, reconnect, contacts, calls, pairing, music) and the link to `nfBT.dll` |
| `src/audio_ce.c`, `audiosm.c`, `radiosrc.c`, `carradio.c` | sound output, the stock shell's sound manager rebuilt, radio source and remote |
| `src/shellsvc.c`, `carpop.c`, `touchfix.c` | shell-mode duties, door / parking pop-ups, touch filtering |
| `src/car.c`, `appcom.c`, `drive.c` | car data from shared memory, AppCom messages, trip log, hints, places, fuel-saving trainer |
| `src/map.c`, `inflate.c`, `voice.c` | own navigation: map drawing, route search, guidance, packed maps, spoken prompts |
| `src/media.c`, `player.c` | MP3 (Helix, fixed point), ID3 tags and covers; a player for MP3s on the SD card (switched off in this version: music comes from the phone) |
| `src/esplink.c`, `espcover.c`, `espnet_ce.c`, `espbt.c` | the ESP32 link: protocol, covers, PAN + TCP transport, connection attempts |
| `src/webradio.c`, `webradio_ce.c` | web radio through the ESP32 (works in tests, too slow over the real link) |
| `esp32/ms_esp32_pan_live/main/` | ESP32 firmware: Bluetooth PAN (`main.c`, `pan_netif.c`), Wi-Fi / HTTPS / settings (`net.c`), all messages and web services (`proto.c`), covers (`cover.c`), phone web page (`web.c`) |

## The ESP32 link

### Transport

```
phone hotspot ──Wi-Fi──> ESP32 ──Bluetooth PAN (BNEP)──> unit
                         192.168.100.1   DHCP        192.168.100.2   TCP port 8097
```

- The ESP32 is a PAN access point (NAP) with its own small DHCP server. The unit connects to it as a PAN user (PANU) through its own Bluetooth module ✅.
- ModernShell opens a TCP connection to port 8097 and speaks the line protocol below ✅.
- The ESP32 accepts only bonded peers, and only the first device it ever pairs with.

### Line protocol

Text lines in the style of NMEA, readable in any terminal:

```
$TYPE,field,field,...*CS\n        CS = XOR of all bytes between '$' and '*', two hex digits
```

- Fields are UTF-8. A comma, `*`, `$` or `%` inside a text is written as `%2C`, `%2A`, `%24`, `%25`.
- At most 240 bytes per line. Lines with a wrong checksum are dropped.
- Positions in degrees with 4-5 decimals.
- Both sides use the same code for this: `esp32/ms_esp32_pan_live/main/msline.h` (ESP32) and `src/esplink.c` (unit); `make test` checks that both build identical lines.

**Unit → ESP32**

| Line | Meaning |
|---|---|
| `$HELLO,ms,VERSION` | ModernShell greets after connecting. From 0.6 it understands packed lines, `$PIC` and `$COV`; from 0.7 covers up to 12 KB |
| `$POS,lat,lon,kmh,course` | position from the unit's GPS, every 5 s (15 s while phone music plays) |
| `$PING` | keep-alive |
| `$DEST,lat,lon` / `$DEST,-` | destination set / none: traffic is looked for along the way |
| `$RTE,part,parts,fresh,lat,lon,…` | points along the route, for traffic on the route |
| `$FIND,id,text` | address / place search near the position |
| `$FUEL,id,type` | fuel prices nearby (`e5`, `e10`, `diesel`) |
| `$TRACK,artist,title,album` | what the phone plays (from AVRCP) |
| `$MUS` | "what does Spotify play right now?" |
| `$HAVE,key,…` / `$NEED,key` | covers the unit still has / a cover it is missing |
| `$LYR,id,artist,title,seconds` | song text please (karaoke page open) |
| `$PARK,…` | where the car was parked |
| `$FAV,…` / `$INFO,…` | favourite destinations and route state for the phone web page |
| `$PLAIN` | packed lines could not be read: start again |
| `$RESET` | restart the ESP32 |

**ESP32 → unit**

| Line | Meaning |
|---|---|
| `$ESP,version,wifi,internet[,rssi,uptime,reset reason,ip]` | state, on every change and as the answer to `$PING` |
| `$TIME,unix` | the time (NTP) |
| `$WX,temp,code,text` | weather at the position (Open-Meteo) |
| `$HIT,id,n,of,lat,lon,name,extra` | search hit n of `of` (`of` = 0: nothing found) |
| `$TRF,n,of,lat,lon,kind,delay_min,road,text,lat2,lon2,length_m` | traffic item; the list replaces the previous one |
| `$PRICE,id,n,of,lat,lon,price,name,open` | a fuel station |
| `$NOW,id,artist,title,album,playing,pos_ms,len_ms` | now playing (Spotify, or the phone's title) |
| `$PIC,key,offset,bytes,size[,title]` + raw bytes | a piece of a cover, see below |
| `$COV,key,title` | this song has a cover the unit already has |
| `$LYR,id,n,start_ms,end_ms,text,words` … `$LYR,id,0,count,kind` | song text, line by line, with word timings |
| `$KEY,…`, `$GOTO,…` | from the phone web page: a button, a destination |
| `$LOG,text` | a diagnosis line for the unit's `debug.txt` |
| `$ERR,id,text` | a request failed (no internet, service down) |

`$IMG` (base64 JPEG lines) is the older cover format, still understood for old firmware.

### Making the most of a slow link

The Bluetooth PAN link carries only about **1 KB/s** ✅ (measured: 0.85-0.96 KB/s). The cause is probably flow control inside the Bluetooth module: the module sends PAN data through a "fast pipe" that expects credits back, and the unit's host program only logs that it should send them 🟡. So ModernShell saves bytes:

- **Packed lines** (`linepack.h`): after `$HELLO,ms,0.6`, lines go as `0x01, length, packed text, check byte`, compressed with a small adaptive model that both sides prime with the same sample text. Length 0 = both restart.
- **Own cover format** (`coverpack.h`): a 56-pixel preview first, then 200 × 200 pixels, a few KB each, sent in pieces of up to 1000 bytes. The unit keeps the last 24 covers and lists them after reconnecting, so known covers are never sent twice. The covers of the next two Spotify songs go ahead of time.
- Fewer keep-alives and position updates while phone music plays, and the Bluetooth link may sleep between data (`sleep=1`), leaving radio time for the music.
- **Web radio** needs about 24 KB/s and does **not** work over this link.

### Bluetooth findings (static analysis of the stock programs, tested on one unit)

| Way | Result |
|---|---|
| Serial Port Profile (SPP) | ✗ The Bluetooth module offers no SPP server; RFCOMM channels 1-2 are hands-free only ✅ |
| Dial-up networking (DUN) | ✗ the module ignores the profile ids for it ✅ |
| **PAN** | ✅ connects and gets an IP address by DHCP, **after** patching `PhoneApplication.exe` |
| Why the patch | The stock `PhoneApplication.exe` gets every new Bluetooth connection reported and disconnects any PAN peer that is not the connected phone ✅. `tools/patch_phoneapp.py` makes its disconnect function return at once for profile 15 (PAN), and stops it from cancelling a phone-book download that it did not start itself |
| Phone + ESP32 at once | ✅ phone music and the PAN link run side by side; calls with the ESP32 connected 🟡 not checked on their own |
| Timing | Connection requests in the first ~45 s after power-on are lost (the module is still initialising); ModernShell waits for it ✅ |

More about the unit's Bluetooth stack: the dev kit's [bluetooth.md](https://github.com/mrnfrancesco/4nsf-devkit/blob/main/docs/system/bluetooth.md).

### Web services used by the ESP32

| Service | For | Key |
|---|---|---|
| [Open-Meteo](https://open-meteo.com/) | weather | none |
| [Photon](https://photon.komoot.io/) (komoot, OSM data) | address and place search | none (fair use) |
| [Tankerkönig](https://creativecommons.tankerkoenig.de/) | fuel prices in Germany | your own, free |
| [TomTom Traffic](https://developer.tomtom.com/) | traffic incidents | your own, free tier; the ESP32 limits itself to 120 a day and 2300 a month |
| [Spotify Web API](https://developer.spotify.com/) | now playing, exact covers, the next songs | your own app (`esp32/spotify_login.py`) |
| [iTunes Search](https://performance-partners.apple.com/search-api) | covers when Spotify is not used | none |
| [lrclib.net](https://lrclib.net/) | synced song texts (shown live, never stored) | none |
| blitzer.de | mobile speed cameras and hazards | none, **unofficial, off by default** |

## Files on the unit

ModernShell lives in `\My Flash Disk\Apps\ModernShell\` (= `NAVIGON/Apps/ModernShell/` over USB) and writes only there:

| File | Content |
|---|---|
| `ModernShell.exe`, `NgAppInfo.xml`, `ModernShell.png`, `fonts/` | the program |
| `settings.txt` | settings (written by the settings screens) |
| `ziele.txt` | your favourite and recent destinations (favourites may be typed by hand) |
| `fahrten.txt`, `tempo.txt` | trip log, own speed limits |
| `voice/*.mp3` | spoken prompts (you make them) |
| `debug.txt`, `boot.txt`, `diag.log`, `starts.txt` | logs for troubleshooting |
| `karte.msz` / `karte.msm`, `blitzer.bin` | map and fixed speed cameras (SD card root first, then here) |

The other files on the unit are not changed, except `Watchdog_VwUserShell.ini` (shell mode) and `BT/PhoneApplication.exe` (ESP32 link), and only if you do it by hand following the [install guide](install.md).

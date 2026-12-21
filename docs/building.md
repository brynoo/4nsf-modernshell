# Building

Everything is built from this repository. Nothing from Garmin, Navigon or VW is needed for building, and nothing of theirs ends up in the output.

| What | Command | Runs on |
|---|---|---|
| Unit tests | `make test` | your computer (macOS or Linux) |
| Screenshots of every screen | `make preview` | your computer, needs `ffmpeg` |
| The program for the unit | `make device` / `make package` | Docker (Windows CE cross-compiler) |
| ESP32 firmware | `idf.py build` | Docker (ESP-IDF) |
| Navigation map | `map/build_germany.sh` or `map/build_nav.py` | your computer + the dev kit's container |
| Voice prompts | `voice/make_voice_mac.py` | a Mac |

## Get the code

```sh
git clone --recursive https://github.com/brynoo/4nsf-modernshell.git
cd 4nsf-modernshell
```

`--recursive` also fetches the [4NSF dev kit](https://github.com/mrnfrancesco/4nsf-devkit) into `vendor/4nsf-devkit`. ModernShell uses its shared-memory header (`apps/include/vwshm.h`), its AppCom test capture, and its container for map building. Forgot `--recursive`? Run `git submodule update --init`.

## Requirements

- a C compiler (`cc`: Xcode command line tools on macOS, `gcc` or `clang` on Linux), `make`, zlib
- `ffmpeg` for `make preview` (it makes a small fake music library: sine tones with made-up names)
- **Docker** for the unit program and the ESP32 firmware. On a Mac with Apple Silicon, Docker Desktop or Colima with x86-64 emulation works (the compiler image is x86-64). Podman: `make device DOCKER=podman`.
- Python 3 for the scripts in `map/`, `voice/`, `tools/` and `esp32/` (standard library only, unless noted)

## Tests and preview

```sh
make test       # about 20 test programs; each prints "ok" or the failed check
make preview    # every screen as preview/NAME.png and NAME@2x.png
```

The preview build (`src/preview_mac.c`) runs the real UI code with a fake phone, fake car data and a fake ESP32, and taps through the screens. The navigation screens need a map: put a small map as `build/bremen.msm` (see [maps](#navigation-maps)); without it they are skipped.

## The program for the unit

```sh
make device     # -> build/ce/ModernShell.exe
make package    # -> build/ModernShell/ (exe, NgAppInfo.xml, icon, fonts): copy it to NAVIGON/Apps/
```

This runs `arm-mingw32ce-gcc` from the image `ghcr.io/enlyze/windows-ce-build-environment-arm` ([enlyze/cegcc-build](https://github.com/enlyze/cegcc-build)). The first run downloads the image (about 1 GB).

**Try it in the emulator first.** The dev kit runs the unit's own software in QEMU on your computer, with a simulated car. You need its one-time setup (downloads the official VW update package, about 3.5 GB). Then install ModernShell like any app:

```sh
cd vendor/4nsf-devkit
make setup && make run
```

and copy `build/ModernShell/` into the emulator's `\My Flash Disk\Apps\ModernShell\` with the dev kit's deploy agent (see its [building-apps guide](https://github.com/mrnfrancesco/4nsf-devkit/blob/main/docs/apps/building-apps.md)). The emulator has no Bluetooth and the radio does not answer audio requests, so phone, music sound and the ESP32 link can only be tested in the car.

## ESP32 firmware

The firmware is a normal ESP-IDF project in `esp32/ms_esp32_pan_live/`, for the classic **ESP32** (WROOM-32, 4 MB flash).

```sh
cd esp32/ms_esp32_pan_live
docker run --rm -v "$PWD":/project -w /project espressif/idf:v6.2-beta1 idf.py build
```

Output: `build/ms_esp32_pan_live.bin` (the app), plus bootloader and partition table. It uses `bt_app_core_utils` from the ESP-IDF examples (found through `IDF_PATH` inside the container).

**Flash** from the host (Docker on macOS cannot reach USB devices), with [esptool](https://github.com/espressif/esptool) (`pip install esptool`):

```sh
cd build
# first time: bootloader, partition table and app
esptool --chip esp32 -p /dev/cu.usbserial-XXXX -b 460800 write-flash @flash_args
# updates: only the app (keeps the pairing, hotspot and keys)
esptool --chip esp32 -p /dev/cu.usbserial-XXXX -b 460800 write-flash 0x10000 ms_esp32_pan_live.bin
```

Linux: the port is usually `/dev/ttyUSB0`. If the board does not answer, hold its **BOOT** button while the flashing starts. Older esptool versions write `esptool.py` and `write_flash`.

**Partitions** (`partitions.csv`): NVS (settings, pairing) at `0x9000`, app at `0x10000` (3 MB), a small SPIFFS and a core-dump partition.

**Memory:** the WROOM-32 has no PSRAM. Bluetooth Classic, Wi-Fi and HTTPS share about 300 KB, so `sdkconfig.defaults` keeps the Wi-Fi and TLS buffers small. If you change them, test HTTPS (Spotify, TomTom) with the unit connected.

**Serial console:** 115200 baud. Commands: see [install.md](install.md#3-hotspot-and-keys). The firmware's messages are in German.

**Without the unit:** `esp32/sim_esp.py` plays the ESP32 side for the dev kit's emulator (file mode, `esp_port=file`), and `make test` runs the ESP32's protocol code (`proto.c`) against the unit's side (`esplink.c`) on your computer.

## Navigation maps

ModernShell reads its own map format: `.msm` (plain) or `.msz` (the same, packed in 32 KB pages). You build it from [OpenStreetMap](https://www.openstreetmap.org/) data (© OpenStreetMap contributors, ODbL). The map you build stays under the ODbL.

You need the dev kit's container for `osmium` (built on first use, about 1 GB):

```sh
vendor/4nsf-devkit/sdk/run osmium --version
```

### A small region (a city, for testing)

1. Download a region from [Geofabrik](https://download.geofabrik.de/), for example `bremen-latest.osm.pbf`, into `build/`.
2. Filter and export it (the tag list is `FILTER` in `map/build_germany.sh`):
   ```sh
   FILTER=$(sed -n "s/^FILTER='\(.*\)'$/\1/p" map/build_germany.sh)
   vendor/4nsf-devkit/sdk/run sh -c "osmium tags-filter -O -o build/region-f.osm.pbf build/bremen-latest.osm.pbf $FILTER && \
     osmium export -O -f geojsonseq -a type,id -o build/region.geojsonseq build/region-f.osm.pbf"
   ```
3. Build the map:
   ```sh
   python3 -I map/build_nav.py build/region.geojsonseq build/karte.msm
   python3 -I map/pack_map.py build/karte.msm build/karte.msz      # optional: packed, for the SD card
   ```

### All of Germany

`map/build_germany.sh` downloads the 16 German states one by one, filters them, and builds `karte.msz` plus `blitzer.bin` (fixed speed cameras from OSM). It can resume after a failure and stops before your disk runs full. It needs the faster C builder:

```sh
cc -O2 -o build/build_nav map/build_nav.c -lm
mkdir -p build/de-work
map/build_germany.sh build/de-work build/deutschland.msm      # several hours, ~25 GB of free disk at the peak, 3-4 GB RAM
```

Other countries: change the download list in the script (Geofabrik region names). The address search and the spoken prompts are made for German addresses and German text.

Copy `karte.msz` (and `blitzer.bin`) to the root of the unit's SD card.

## Voice prompts

All spoken sentences are listed in `voice/phrases.py` (German). Two ways to turn them into MP3 files:

```sh
# a Mac: the built-in German voice, no internet, no key (needs ffmpeg)
python3 -I voice/make_voice_mac.py build/voice --voice Anna

# Google Gemini text-to-speech with YOUR OWN API key in a file (never commit it)
python3 -I voice/make_voice.py ~/gemini.key build/voice
```

Copy the folder `build/voice/` to `NAVIGON/Apps/ModernShell/voice/`. Generated voices may have their own terms of use: keep them for yourself and don't commit them (`*.mp3` is ignored by Git).

## Project layout

```
src/            ModernShell (C99): UI, graphics, Bluetooth, car, audio, navigation, ESP32 link; *_ce.c = Windows CE only
test/           unit tests (make test) and test data (made-up pictures)
esp32/          ESP32 firmware (ESP-IDF) + helper scripts (hotspot, Spotify login, emulator stand-in)
map/            map builders (OSM -> .msm / .msz, speed cameras -> blitzer.bin)
voice/          the spoken sentences and the scripts that record them
tools/          patch_phoneapp.py (for the ESP32 link), make_sample_music.sh (preview)
package/        NgAppInfo.xml: the app's entry in the stock menu
third_party/    stb, Helix MP3 decoder, Inter font subset (licences inside)
vendor/         the 4NSF dev kit (Git submodule)
docs/           this documentation and its pictures
```

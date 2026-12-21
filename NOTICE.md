# Licences, third-party parts and credits

## This project

ModernShell's own code, scripts, test pictures and documentation are licensed under the **PolyForm Noncommercial License 1.0.0** ([LICENSE](LICENSE), also at <https://polyformproject.org/licenses/noncommercial/1.0.0>).

Required Notice: Copyright 2026 brynoo (https://github.com/brynoo/4nsf-modernshell)

In short (the licence text is what counts): you may use, copy, change and share ModernShell for any **non-commercial** purpose, as long as you pass on the licence and the line above. You may not sell it or use it, changed or not, for commercial purposes.

The third-party parts below are **not** covered by that licence. They keep their own licences, which also allow commercial use.

## Third-party code and fonts in this repository

| Path | What | Author | Licence |
|---|---|---|---|
| `third_party/stb_image.h`, `stb_image_write.h`, `stb_truetype.h` | image loading / writing, TrueType rendering | Sean Barrett and contributors ([nothings/stb](https://github.com/nothings/stb)) | public domain or MIT (your choice), see the end of each file |
| `third_party/helix-mp3/` | Helix fixed-point MP3 decoder, from [earlephilhower/ESP8266Audio](https://github.com/earlephilhower/ESP8266Audio) (commit in `SOURCE.txt`); changed: `pgmspace.h` shim, an `#undef` block in `assembly.h` | RealNetworks, Inc. | RealNetworks Public Source License 1.0 (RPSL) / RealNetworks Community Source License (RCSL), see `LICENSE.txt`, `RPSL.txt`, `RCSL.txt` in that folder |
| `third_party/inter-subset/` | Inter typeface (Regular, Medium, SemiBold, Bold), reduced to the characters ModernShell uses | The Inter Project Authors ([rsms/inter](https://github.com/rsms/inter)) | SIL Open Font License 1.1, see `LICENSE.txt` (the subset is a Modified Version under the OFL) |
| `esp32/ms_esp32_pan_live/main/main.c`, `pan_netif.c`, `pan_netif.h` | Bluetooth PAN access point, based on Espressif's `bt_pan_nap` example, much changed | Espressif Systems and this project | Unlicense OR CC0-1.0 (the example's licence, kept for these files) |

## Used at build or run time, not stored here

- **[4NSF dev kit](https://github.com/mrnfrancesco/4nsf-devkit)** (Git submodule in `vendor/4nsf-devkit`): code MPL-2.0, documentation CC BY-SA 4.0. ModernShell includes its shared-memory header `apps/include/vwshm.h` at build time, uses an anonymised AppCom capture from it in `make test`, and its container for map building. ModernShell's knowledge of the unit (boot, watchdog, AppCom, shared memory, car link, Bluetooth host program) comes from the dev kit's documentation.
- **CeGCC** Windows CE cross-compiler image `ghcr.io/enlyze/windows-ce-build-environment-arm` ([enlyze/cegcc-build](https://github.com/enlyze/cegcc-build)).
- **ESP-IDF** (Espressif, Apache-2.0) in the image `espressif/idf`, including its example component `bt_app_core_utils`; the ESP32 ROM's JPEG decoder (TJpgDec by ChaN).
- **OpenStreetMap** data (© OpenStreetMap contributors, [ODbL 1.0](https://opendatacommons.org/licenses/odbl/)) from [Geofabrik](https://download.geofabrik.de/), for the maps you build. Maps built from it stay under the ODbL. The same holds for `blitzer.bin` (OSM speed-camera nodes).
- **Web services** called by the ESP32 with your own accounts where needed (Open-Meteo, Photon/komoot, Tankerkönig, TomTom, Spotify, iTunes Search, lrclib.net, optionally blitzer.de). Their terms apply to you as the user. Song texts and covers are shown live and not stored by ModernShell.
- **Voice prompts** you generate (macOS voices, Google Gemini TTS) are subject to the terms of those voices; they are not part of this repository.

## Not included, on purpose

- No Garmin, Navigon or Volkswagen software, firmware, pictures or sounds, and no file extracted from them, original or patched. `tools/patch_phoneapp.py` only holds addresses and a few instruction words to check and change your own copy of `PhoneApplication.exe`.
- No real album covers or song texts: the test pictures (`test/*.jpg`) are self-made, and the preview uses made-up songs, names and numbers.
- No personal data, keys or passwords.

## Credits

- [mrnfrancesco/4nsf-devkit](https://github.com/mrnfrancesco/4nsf-devkit): the emulator, the cross-compiler setup and the reverse-engineered documentation ModernShell is built on.
- [jilleb/4nsf-toolbox](https://github.com/jilleb/4nsf-toolbox) and [smn/4nsf-toolbox](https://github.com/smn/4nsf-toolbox): the community tools and the emulator approach the dev kit builds on.
- [hupog/seat-portable-system-revival](https://github.com/hupog/seat-portable-system-revival): Navit with OpenStreetMap on the unit, and the hint that reboot loops are usually the battery.
- [somansch/blitzer](https://github.com/somansch/blitzer) (MIT): showed how blitzer.de's public map is read.

## Trademarks

Garmin, Navigon, Volkswagen, VW, SEAT, Skoda, CarPlay, iPhone, Spotify, TomTom and the other names are trademarks of their owners. This project is not affiliated with or endorsed by any of them.

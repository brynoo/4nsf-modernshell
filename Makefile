# ModernShell for Garmin/Navigon 4NSF units. Host: make test, make preview. Unit: make device, make package.
# Preview of the shell on the host (macOS or Linux): renders every screen to preview/*.png
CC      ?= cc
CFLAGS  ?= -O2 -Wall -Wextra -Wno-unused-function -Wno-unknown-pragmas -std=c99
HELIX    = $(wildcard third_party/helix-mp3/*.c)
SRC      = src/gfx.c src/ui.c src/car.c src/appcom.c src/bt.c src/player.c src/media.c src/shellsvc.c src/audiosm.c src/radiosrc.c src/touchfix.c src/webradio.c src/carradio.c src/carpop.c src/esplink.c src/espcover.c src/espbt.c src/map.c src/inflate.c src/voice.c src/drive.c $(HELIX)
INC      = -Isrc -Ivendor/4nsf-devkit/apps/include -Ithird_party/helix-mp3 -DARDUINO
HDR      = src/gfx.h src/ui.h src/car.h src/appcom.h src/bt.h src/player.h src/media.h src/platform_file.h src/shellsvc.h src/audiosm.h src/radiosrc.h src/touchfix.h src/webradio.h src/carradio.h src/esplink.h src/espcover.h src/espnet.h src/map.h src/inflate.h src/voice.h src/drive.h esp32/ms_esp32_pan_live/main/coverpack.h esp32/ms_esp32_pan_live/main/linepack.h

preview: build/preview build/sample-music
	mkdir -p preview
	rm -f build/library.idx build/resume.txt
	./build/preview third_party/inter-subset build/sample-music preview

build/sample-music: tools/make_sample_music.sh
	tools/make_sample_music.sh build/sample-music

build/preview: $(SRC) src/preview_mac.c $(HDR)
	mkdir -p build
	$(CC) $(CFLAGS) -Wno-unused-parameter -Wno-sign-compare -DPREVIEW $(INC) -o $@ $(SRC) src/preview_mac.c -lm

# Tests: AppCom decoder against a real-unit capture, fast vs exact rounded rectangles
test: build/radiosrc_test build/appcom_test build/inflate_test build/gfx_test build/shellsvc_test build/audiosm_test build/esplink_test build/espbt_test build/btplay_test build/espcover_test build/panproto_test build/touchfix_test build/webradio_test build/carradio_test build/carpop_test build/drive_test build/navidns_test
	./build/gfx_test
	./build/inflate_test $(wildcard build/bremen4.msz)
	./build/shellsvc_test > build/shellsvc_test.txt && echo "shellsvc: ok"
	./build/audiosm_test | tail -1
	./build/radiosrc_test
	./build/touchfix_test
	./build/webradio_test
	./build/carradio_test
	./build/carpop_test
	./build/drive_test
	./build/esplink_test
	./build/espbt_test
	./build/panproto_test
	./build/navidns_test
	./build/btplay_test
	./build/espcover_test
	./build/appcom_test vendor/4nsf-devkit/tools/samples/appcom-unit-capture.txt | tail -20

# a simulated drive on a real map: spoken prompts, arrival time, new routes, drawing time
build/nav_test: $(SRC) src/preview_mac.c test/nav_test.c $(HDR)
	mkdir -p build
	$(CC) $(CFLAGS) -Wno-unused-parameter -Wno-sign-compare -DPREVIEW -DNAV_TEST $(INC) -o $@ $(SRC) src/preview_mac.c test/nav_test.c -lm

# the same without a route: are the speed cameras on the way announced?
build/free_test: $(SRC) src/preview_mac.c test/free_test.c $(HDR)
	mkdir -p build
	$(CC) $(CFLAGS) -Wno-unused-parameter -Wno-sign-compare -DPREVIEW -DNAV_TEST $(INC) -o $@ $(SRC) src/preview_mac.c test/free_test.c -lm

build/drive_test: src/drive.c test/drive_test.c src/drive.h src/ui.h
	mkdir -p build
	$(CC) $(CFLAGS) $(INC) -o $@ src/drive.c test/drive_test.c

build/inflate_test: src/inflate.c test/inflate_test.c src/inflate.h
	mkdir -p build
	$(CC) $(CFLAGS) -Isrc -o $@ src/inflate.c test/inflate_test.c -lz

build/appcom_test: src/appcom.c src/car.c test/appcom_test.c src/appcom.h src/ui.h
	mkdir -p build
	$(CC) $(CFLAGS) $(INC) -o $@ src/appcom.c src/car.c test/appcom_test.c -lm

build/shellsvc_test: src/shellsvc.c test/shellsvc_test.c src/shellsvc.h
	mkdir -p build
	$(CC) $(CFLAGS) $(INC) -o $@ src/shellsvc.c test/shellsvc_test.c

build/audiosm_test: src/audiosm.c test/audiosm_test.c src/audiosm.h
	mkdir -p build
	$(CC) $(CFLAGS) -Isrc -o $@ src/audiosm.c test/audiosm_test.c

build/radiosrc_test: src/radiosrc.c test/radiosrc_test.c src/radiosrc.h
	mkdir -p build
	$(CC) $(CFLAGS) -Isrc -o $@ src/radiosrc.c test/radiosrc_test.c

build/esplink_test: src/esplink.c test/esplink_test.c src/esplink.h
	mkdir -p build
	$(CC) $(CFLAGS) -Isrc -o $@ src/esplink.c test/esplink_test.c

STB = ./third_party
PANLIVE = esp32/ms_esp32_pan_live/main
build/panproto_test: src/esplink.c $(PANLIVE)/proto.c test/panproto_test.c src/esplink.h $(PANLIVE)/proto.h $(PANLIVE)/msline.h $(PANLIVE)/cover.c $(PANLIVE)/cover.h $(PANLIVE)/coverpack.h $(PANLIVE)/linepack.h
	mkdir -p build
	$(CC) $(CFLAGS) -Isrc -I$(PANLIVE) -I$(STB) -o $@ src/esplink.c $(PANLIVE)/proto.c $(PANLIVE)/cover.c test/panproto_test.c -lm

build/btplay_test: src/bt.c src/espbt.c test/btplay_test.c src/bt.h src/espbt.h
	mkdir -p build
	$(CC) $(CFLAGS) -Isrc -Wl,-undefined,dynamic_lookup -o $@ src/bt.c src/espbt.c test/btplay_test.c

build/espbt_test: src/espbt.c src/esplink.c test/espbt_test.c src/espbt.h src/esplink.h esp32/ms_esp32_pan_live/main/msline.h
	mkdir -p build
	$(CC) $(CFLAGS) -Isrc -o $@ src/espbt.c src/esplink.c test/espbt_test.c

build/espcover_test: src/espcover.c src/esplink.c src/media.c src/gfx.c test/espcover_test.c src/espcover.h src/esplink.h $(PANLIVE)/coverpack.h test/data/cover300.jpg
	mkdir -p build
	$(CC) $(CFLAGS) -Wno-unused-parameter -Wno-sign-compare $(INC) -o $@ src/espcover.c src/esplink.c src/media.c src/gfx.c $(HELIX) test/espcover_test.c -lm

build/gfx_test: src/gfx.c test/gfx_test.c src/gfx.h
	mkdir -p build
	$(CC) $(CFLAGS) -DGFX_REFERENCE -o $@ src/gfx.c test/gfx_test.c -lm

clean:
	rm -rf build preview

.PHONY: preview test clean

# ---- The unit (Windows CE 6, ARM), built in the CeGCC compiler container ------------------
CE_IMAGE = ghcr.io/enlyze/windows-ce-build-environment-arm:latest
DOCKER  ?= docker
CE_RUN   = $(DOCKER) run --rm --platform linux/amd64 -v "$(CURDIR)":/w -w /w $(CE_IMAGE)
CE_FLAGS = -O2 -Wall -Wno-unused-function -fno-builtin-floor -fno-builtin-ceil -fno-builtin-sqrt -fno-builtin-cos -fno-builtin-sin -D_WIN32_WCE=0x600 -DUNICODE -D_UNICODE
CE_LINK  = -static -s -Wl,--image-base,0x10000,--major-subsystem-version,6,--minor-subsystem-version,0

device: build/ce/ModernShell.exe

CE_SRC = $(SRC) src/platform_ce.c src/bt_ce.c src/espnet_ce.c src/audio_ce.c src/webradio_ce.c

build/ce/ModernShell.exe: $(CE_SRC) $(HDR)
	mkdir -p build/ce
	$(CE_RUN) arm-mingw32ce-gcc $(CE_FLAGS) -DNDEBUG -Wno-unknown-pragmas $(INC) $(CE_LINK) -o $@ $(CE_SRC) -lws2 -lmmtimer -lm

.PHONY: device

# The folder that goes to \My Flash Disk\Apps\ModernShell\ on the unit: build/ModernShell/
package: device preview
	rm -rf build/ModernShell
	mkdir -p build/ModernShell/fonts
	cp build/ce/ModernShell.exe package/NgAppInfo.xml preview/ModernShell.png build/ModernShell/
	cp third_party/inter-subset/Inter-Regular.ttf third_party/inter-subset/Inter-Medium.ttf \
	   third_party/inter-subset/Inter-SemiBold.ttf third_party/inter-subset/Inter-Bold.ttf \
	   third_party/inter-subset/LICENSE.txt build/ModernShell/fonts/

.PHONY: package

build/turns_test: $(SRC) src/preview_mac.c test/turns_test.c $(HDR)
	$(CC) $(CFLAGS) -Wno-unused-parameter -Wno-sign-compare -DPREVIEW -DNAV_TEST -DTURN_TEST $(INC) -o $@ $(SRC) src/preview_mac.c test/turns_test.c -lm

build/shots_test: $(SRC) src/preview_mac.c test/shots_test.c $(HDR)
	$(CC) $(CFLAGS) -Wno-unused-parameter -Wno-sign-compare -DPREVIEW -DNAV_TEST $(INC) -o $@ $(SRC) src/preview_mac.c test/shots_test.c -lm

build/around_test: $(SRC) src/preview_mac.c test/around_test.c $(HDR)
	$(CC) $(CFLAGS) -Wno-unused-parameter -Wno-sign-compare -DPREVIEW -DNAV_TEST $(INC) -o $@ $(SRC) src/preview_mac.c test/around_test.c -lm

build/touchfix_test: src/touchfix.c test/touchfix_test.c src/touchfix.h
	$(CC) $(CFLAGS) -o $@ src/touchfix.c test/touchfix_test.c

# "build/webradio_test live" plays from the real stations through the ESP32's own relay code
build/webradio_test: src/webradio.c src/media.c test/webradio_test.c esp32/ms_esp32_pan_live/main/radio.c src/webradio.h src/media.h $(HELIX)
	$(CC) $(CFLAGS) -std=gnu99 $(INC) -o $@ src/webradio.c src/media.c test/webradio_test.c esp32/ms_esp32_pan_live/main/radio.c $(HELIX) -lm -lpthread

build/carpop_test: src/carpop.c src/audiosm.c test/carpop_test.c src/carpop.h src/audiosm.h src/ui.h
	$(CC) $(CFLAGS) $(INC) -o $@ src/carpop.c src/audiosm.c test/carpop_test.c

build/carradio_test: src/carradio.c src/audiosm.c test/carradio_test.c src/carradio.h src/audiosm.h
	$(CC) $(CFLAGS) -Isrc -o $@ src/carradio.c src/audiosm.c test/carradio_test.c

build/navidns_test: test/navidns_test.c $(PANLIVE)/navidns.h
	@mkdir -p build
	$(CC) $(CFLAGS) -o $@ test/navidns_test.c

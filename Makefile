VERSION = 0.1.0
CC = x86_64-w64-mingw32-gcc
F = build/ffmpeg
CFLAGS = -O2 -Wall -Wextra -std=gnu17 -I$(F)/include
LIBS = -L$(F)/lib -lavfilter -lavformat -lavcodec -lswscale -lswresample -lavutil \
       -lole32 -luuid -lbcrypt -lws2_32 -lsecur32 -luser32 -static

all: build/AVProVideoWinRT.dll

$(F)/lib/libavformat.a:
	tools/build-ffmpeg.sh

build/AVProVideoWinRT.dll: src/plugin.c $(F)/lib/libavformat.a
	$(CC) $(CFLAGS) -shared -s -o $@ $< $(LIBS)

.PHONY: all

build/test.exe: tests/test.c
	$(CC) -O1 -Wall -municode -o $@ $< -ld3d11 -lole32 -luuid

build/stress.exe: tests/stress.c
	$(CC) -O1 -Wall -municode -o $@ $< -ld3d11 -lole32 -luuid

build/media/master.m3u8: tests/make-media.sh
	tests/make-media.sh build/media

check: build/AVProVideoWinRT.dll build/test.exe build/media/master.m3u8
	WINEPREFIX=$(CURDIR)/build/wine WINEDEBUG=-all DXVK_LOG_LEVEL=none WINEDLLOVERRIDES="mscoree=;mshtml=" \
	  timeout 60 wine build/test.exe build/AVProVideoWinRT.dll build/media/master.m3u8 > build/test.out 2>&1; \
	  r=$$?; grep -E '^(ok|FAIL|all|[0-9]+ FAILED|     )' build/test.out; exit $$r

stress: build/AVProVideoWinRT.dll build/stress.exe build/media/master.m3u8
	WINEPREFIX=$(CURDIR)/build/wine WINEDEBUG=-all DXVK_LOG_LEVEL=none WINEDLLOVERRIDES="mscoree=;mshtml=" \
	  timeout 60 wine build/stress.exe build/AVProVideoWinRT.dll build/media/master.m3u8 > build/stress.out 2>&1; \
	  r=$$?; grep -E '^(round|all|[0-9]+ FAILED)' build/stress.out; exit $$r

.PHONY: check stress

# The files that a release offers: the script and the plugin it downloads, and both in a zip.
NAME = ldtmi-proton-fix-$(VERSION)
dist: build/AVProVideoWinRT.dll
	rm -rf dist && mkdir -p dist/$(NAME)
	cp $< ldtmi-proton-fix README.md CHANGELOG.md LICENSE dist/$(NAME)/
	cp $< ldtmi-proton-fix dist/
	cd dist && zip -qr $(NAME).zip $(NAME) && sha256sum $(NAME).zip AVProVideoWinRT.dll ldtmi-proton-fix > SHA256SUMS

.PHONY: dist

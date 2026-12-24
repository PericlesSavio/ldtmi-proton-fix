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

# $(call run,name): runs a test program. It passes only if it says so at the end; a test that stops midway fails.
RUN = WINEPREFIX=$(CURDIR)/build/wine WINEDEBUG=-all DXVK_LOG_LEVEL=none WINEDLLOVERRIDES="mscoree=;mshtml=" timeout 60 wine
run = $(RUN) build/$(1).exe build/AVProVideoWinRT.dll build/media/master.m3u8 > build/$(1).out 2> build/$(1).err; \
	  r=$$?; cat build/$(1).out; [ $$r = 0 ] && grep -aq '^all passed' build/$(1).out

check: build/AVProVideoWinRT.dll build/test.exe build/media/master.m3u8
	@$(call run,test)

stress: build/AVProVideoWinRT.dll build/stress.exe build/media/master.m3u8
	@$(call run,stress)

.PHONY: check stress

# The files that a release offers: the script and the plugin it downloads, and both in a zip.
NAME = ldtmi-proton-fix-$(VERSION)
dist: build/AVProVideoWinRT.dll
	rm -rf dist && mkdir -p dist/$(NAME)
	cp $< ldtmi-proton-fix README.md CHANGELOG.md LICENSE dist/$(NAME)/
	cp $< ldtmi-proton-fix dist/
	cd dist && zip -qr $(NAME).zip $(NAME) && sha256sum $(NAME).zip AVProVideoWinRT.dll ldtmi-proton-fix > SHA256SUMS

.PHONY: dist

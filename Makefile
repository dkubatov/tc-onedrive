# Makefile-обёртка над build.sh (Linux, mingw-w64). На Windows используйте build.sh в MSYS/WSL
# или команду из skills/onedrive-wfx-build/SKILL.md.
CC      ?= x86_64-w64-mingw32-gcc
CFLAGS  ?= -O2 -Wall -DUNICODE -D_UNICODE -D_WIN32_WINNT=0x0602 -DCJSON_HIDE_SYMBOLS -Iinc -Isrc -Wl,--kill-at,--enable-stdcall-fixup,--exclude-all-symbols -shared -static-libgcc -s
LIBS     = -lwinhttp -lshell32 -ladvapi32 -lcrypt32 -luser32 -lgdi32 -lole32
SRC      = src/main.c src/setup.c src/graph.c src/auth.c src/util.c src/cJSON.c

all: build/onedrive-x64.wfx build/onedrive-x86.wfx

build/onedrive-x64.wfx: $(SRC) src/od.h inc/fsplugin.h src/onedrive.def
	@mkdir -p build
	$(CC) $(CFLAGS) $(SRC) src/onedrive.def -o $@ $(LIBS)

build/onedrive-x86.wfx: $(SRC) src/od.h inc/fsplugin.h src/onedrive.def
	@mkdir -p build
	i686-w64-mingw32-gcc $(CFLAGS) $(SRC) src/onedrive.def -o $@ $(LIBS)

release: all
	cd build && zip -q ../onedrive_wfx.zip onedrive-x64.wfx onedrive-x86.wfx ../README.md

clean:
	rm -rf build onedrive_wfx.zip

.PHONY: all release clean

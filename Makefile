# OC Camera Tuner - Creator 5 (Ingenic X2600E, MIPS32r2 LE)
#
#   make clean && make zig                                              # Zig, no toolchain needed
#   make clean && make CROSS_COMPILE=/path/to/mips-xburst2-linux-gnu-   # Ingenic toolchain
#
# Output: scripts/oc-camera-tuner

CROSS_COMPILE ?= mips-xburst2-linux-gnu-
ifeq ($(origin CC),default)
CC      := $(CROSS_COMPILE)gcc
endif
STRIP   ?= $(CROSS_COMPILE)strip
ARCH    ?= -mips32r2 -mhard-float -mnan=2008
CFLAGS  ?= -Os -std=gnu99 -Wall -Wextra -ffunction-sections -fdata-sections -pthread
LDFLAGS ?= -static -Wl,--gc-sections -pthread

TARGET  := scripts/oc-camera-tuner
SRC     := src/main.c src/camera.c src/gc200.c src/json.c src/util.c

all: $(TARGET)

$(TARGET): $(SRC) $(wildcard src/*.h)
	$(CC) $(ARCH) $(CFLAGS) $(LDFLAGS) -o $@ $(SRC) -lm
	$(STRIP) $@
	chmod 755 $@
	@ls -l $@

# pip install ziglang==0.17.1   (or ZIG=/path/to/zig)
ZIG ?= python3 -m ziglang
zig:
	$(MAKE) CC="$(ZIG) cc -target mipsel-linux-musleabihf" ARCH="-mcpu=mips32r2+nan2008+fp64" \
		LDFLAGS="-static -s -Wl,--gc-sections -pthread" STRIP=true

clean:
	rm -f $(TARGET)

# Native host build (for syntax checks and local testing without cross-compiler)
host: $(SRC) $(wildcard src/*.h)
	gcc -Os -std=gnu99 -Wall -Wextra -pthread -o scripts/oc-camera-tuner-host $(SRC) -lm
	chmod 755 scripts/oc-camera-tuner-host
	@ls -l scripts/oc-camera-tuner-host

.PHONY: all zig host clean

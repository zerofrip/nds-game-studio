# make: ir_probe.3dsx, started from the Homebrew Launcher. Needs devkitARM and libctru (DEVKITPRO).
DEVKITPRO ?= /opt/devkitpro
CC := $(DEVKITPRO)/devkitARM/bin/arm-none-eabi-gcc
ARCH := -march=armv6k -mtune=mpcore -mfloat-abi=hard -mtp=soft -D__3DS__
OUT ?= .

$(OUT)/ir_probe.3dsx: main.c ../../nitro-pc/os_ir.c
	$(CC) $(ARCH) -std=gnu11 -O2 -Wall -I$(DEVKITPRO)/libctru/include -specs=3dsx.specs $^ -L$(DEVKITPRO)/libctru/lib -lctru -lm -o $(OUT)/ir_probe.elf
	$(DEVKITPRO)/tools/bin/3dsxtool $(OUT)/ir_probe.elf $@

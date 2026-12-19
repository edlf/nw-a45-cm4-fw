# MT8590 CM4 low-power playback firmware.
# make            -> build/mt8590-cm4.bin (raw image, loads at CM4 address 0)
# make dis        -> build/mt8590-cm4.dis

TOOLS ?= $(abspath ../build/buildroot/host/bin)
CROSS ?= $(TOOLS)/arm-linux-

CC := $(CROSS)gcc
OBJCOPY := $(CROSS)objcopy
OBJDUMP := $(CROSS)objdump
SIZE := $(CROSS)size

CFLAGS := -mcpu=cortex-m4 -mthumb -mfloat-abi=soft -Os -g \
	  -ffreestanding -fno-builtin -fno-common -ffunction-sections \
	  -fdata-sections -fno-pic -fno-stack-protector -std=gnu11 \
	  -Wall -Wextra -Wundef -Wshadow -Werror
LDFLAGS := -nostdlib -nostartfiles -static -Wl,--gc-sections \
	   -Wl,-T,link.ld -Wl,-Map,build/mt8590-cm4.map -Wl,--no-warn-rwx-segments

SRCS := src/start.c src/hw.c src/main.c
OBJS := $(SRCS:src/%.c=build/%.o)

all: build/mt8590-cm4.bin

build/%.o: src/%.c src/*.h | build
	$(CC) $(CFLAGS) -c -o $@ $<

build/mt8590-cm4.elf: $(OBJS) link.ld
	$(CC) $(CFLAGS) $(LDFLAGS) -o $@ $(OBJS)
	$(SIZE) $@

build/mt8590-cm4.bin: build/mt8590-cm4.elf
	$(OBJCOPY) -O binary -j .text $< $@

dis: build/mt8590-cm4.elf
	$(OBJDUMP) -d $< > build/mt8590-cm4.dis

build:
	mkdir -p build

clean:
	rm -rf build

.PHONY: all dis clean

# Linux build of the ARM programs (static, so they run on any ZedBoard Linux incl. the 2012 demo image).
# Toolchain: sudo apt install gcc-arm-linux-gnueabihf
CROSS  ?= arm-linux-gnueabihf-
CC      = $(CROSS)gcc
CFLAGS ?= -O2 -Wall -Wextra -mcpu=cortex-a9 -mfpu=neon -mfloat-abi=hard
BUILD  ?= build

all: $(BUILD)/eml_search_demo

$(BUILD)/eml_search_demo: eml_search_demo.c eml_regs.h
	@mkdir -p $(BUILD)
	$(CC) $(CFLAGS) -static -o $@ $<

clean:
	rm -rf $(BUILD)

.PHONY: all clean

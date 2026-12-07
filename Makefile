# Waveglass Station build. It needs Waveglass Core (the driver) checked out next to it:
#
#   git clone https://github.com/ErikThiart/waveglass-core ../waveglass-core
#   make                 builds build/waveglass-station (and the driver's static library)
#   make test            runs the simulator smoke test
#   make lint            checks the repository rules and that the docs match the code
#   make CORE=/path/to/waveglass-core    if the driver is somewhere else

CORE    ?= ../waveglass-core
CC      ?= cc
CFLAGS  ?= -O2 -g
USB_CFLAGS := $(shell pkg-config --cflags libusb-1.0)
USB_LIBS   := $(shell pkg-config --libs libusb-1.0)
WARN    := -Wall -Wextra -Wshadow -Wstrict-prototypes -Wmissing-prototypes
BUILD   := build
CORE_LIB := $(CORE)/build/libmsi2500.a
BIN     := $(BUILD)/waveglass-station

all: $(BIN)

$(CORE_LIB): FORCE
	@test -f $(CORE)/include/msi2500.h || { echo "Waveglass Core not found at $(CORE). Clone https://github.com/ErikThiart/waveglass-core there, or pass CORE=..."; exit 1; }
	$(MAKE) -C $(CORE) build/libmsi2500.a

$(BIN): $(wildcard src/*.c) $(wildcard src/*.h) $(wildcard web/*) $(CORE_LIB)
	mkdir -p $(BUILD)
	$(CC) -std=c11 $(WARN) -I$(CORE)/include $(USB_CFLAGS) $(CFLAGS) -DWEB_DIR='"web"' \
	  $(LDFLAGS) -o $@ $(wildcard src/*.c) $(CORE_LIB) $(USB_LIBS) -lpthread -lm -ldl

test: $(BIN)
	tests/smoke.sh $(BIN)

lint:
	tests/lint.py

clean:
	rm -rf $(BUILD)

FORCE:
.PHONY: all test lint clean FORCE

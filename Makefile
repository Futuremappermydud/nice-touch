CXX ?= c++
CLANGXX ?= clang++
CXXFLAGS ?= -O2 -g
CXXFLAGS += -std=c++17 -Wall -Wextra -Werror -pthread
# A checkout can carry development headers when the host's system image is read-only.
ifneq ($(wildcard .build-include/nlohmann/json.hpp),)
CPPFLAGS += -isystem .build-include
endif
BUILD := build
RADIO_LIBS := -lcrypto
GTK_FLAGS = $(shell pkg-config --cflags --libs gtk4)
HEADERS := $(wildcard app/*.h) steamvr/src/shared_state.h steamvr/src/exposure_tap.h
FIRMWARE := --target=arm-none-eabi -mcpu=cortex-m4 -mthumb -ffreestanding -fno-builtin -fno-exceptions -fno-rtti -fno-unwind-tables -fno-asynchronous-unwind-tables -Wall -Wextra -Werror -nostdlib -fuse-ld=lld
HOST_FLAGS := $(FIRMWARE) -mfloat-abi=hard -mfpu=fpv4-sp-d16 -fno-math-errno -O2 -Wl,-T,roy/host.ld

.PHONY: all app driver clean check
all: app driver
app: $(addprefix $(BUILD)/,nice-touch nice-touch-service nice-touch-ctl nice-touch-vr nice-touch-pair nice-touch-bindings host.elf host-spi.elf listen.elf stock-wake.elf)
driver:
	$(MAKE) -C steamvr
$(BUILD):
	mkdir -p $@
$(BUILD)/nice-touch-service: app/service.cpp app/control.cpp app/frame.cpp app/modes.cpp app/pairing.cpp app/phase.cpp app/radio.cpp app/stream.cpp app/wake_radio.cpp $(HEADERS) | $(BUILD)
	$(CXX) $(CPPFLAGS) $(CXXFLAGS) -o $@ $(filter %.cpp,$^) $(RADIO_LIBS) -lz
$(BUILD)/nice-touch: ui/app.cpp $(HEADERS) | $(BUILD)
	$(CXX) $(CPPFLAGS) $(CXXFLAGS) -o $@ $< $(GTK_FLAGS)
$(BUILD)/nice-touch-vr: app/vr.cpp $(HEADERS) | $(BUILD)
	$(CXX) $(CPPFLAGS) $(CXXFLAGS) -o $@ $< -ldl
$(BUILD)/nice-touch-ctl: app/ctl.cpp $(HEADERS) | $(BUILD)
	$(CXX) $(CPPFLAGS) $(CXXFLAGS) -o $@ $<
$(BUILD)/nice-touch-pair: app/pair.cpp app/pairing.cpp app/radio.cpp $(HEADERS) | $(BUILD)
	$(CXX) $(CPPFLAGS) $(CXXFLAGS) -o $@ $(filter %.cpp,$^) $(RADIO_LIBS)
$(BUILD)/nice-touch-bindings: app/bindings.cpp $(HEADERS) | $(BUILD)
	$(CXX) $(CPPFLAGS) $(CXXFLAGS) -o $@ $<
$(BUILD)/host.elf: roy/host.cpp roy/host.ld Makefile | $(BUILD)
	$(CLANGXX) $(HOST_FLAGS) $< -o $@
$(BUILD)/host-spi.elf: roy/host.cpp roy/host.ld Makefile | $(BUILD)
	$(CLANGXX) $(HOST_FLAGS) -DROY_SPI_FRAMES $< -o $@
$(BUILD)/listen.elf: roy/listen.cpp roy/listen.ld Makefile | $(BUILD)
	$(CLANGXX) $(FIRMWARE) -Oz -Wl,-T,roy/listen.ld $< -o $@
$(BUILD)/stock-wake.elf: roy/stock_probe.cpp roy/stock_probe.ld Makefile | $(BUILD)
	$(CLANGXX) $(FIRMWARE) -Os -Wl,-T,roy/stock_probe.ld $< -o $@
clean:
	rm -rf $(BUILD)
	$(MAKE) -C steamvr clean

$(BUILD)/test-modes: tests/modes.cpp app/modes.cpp $(HEADERS) | $(BUILD)
	$(CXX) $(CPPFLAGS) $(CXXFLAGS) -UNDEBUG -o $@ $(filter %.cpp,$^)
$(BUILD)/test-update: tests/update.cpp app/update.h | $(BUILD)
	$(CXX) $(CPPFLAGS) $(CXXFLAGS) -UNDEBUG -o $@ $<
check: $(BUILD)/test-modes $(BUILD)/test-update
	./$(BUILD)/test-modes
	./$(BUILD)/test-update

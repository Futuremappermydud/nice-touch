CXX ?= c++
CLANGXX ?= clang++
CLANG ?= clang
CC ?= cc
# The MX Ink OpenXR layer also builds for Lepton's Android containers: make android-layer ANDROID_NDK=<ndk dir>
ANDROID_NDK ?=
ANDROID_CC = $(ANDROID_NDK)/toolchains/llvm/prebuilt/linux-x86_64/bin/aarch64-linux-android30-clang
LAYER_FLAGS := -std=c11 -O2 -fPIC -shared -fvisibility=hidden -Wall -Wextra -Werror -Ithird_party/openxr/include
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

.PHONY: all app driver clean check android-layer
all: app driver
app: $(addprefix $(BUILD)/,nice-touch nice-touch-service nice-touch-ctl nice-touch-vr nice-touch-pair nice-touch-bindings evpr-run evpr-capture host.elf host-spi.elf listen.elf stock-wake.elf libXrApiLayer_nicetouch_mx_ink.so)
driver:
	$(MAKE) -C steamvr
$(BUILD):
	mkdir -p $@
$(BUILD)/nice-touch-service: app/service.cpp app/control.cpp app/frame.cpp app/modes.cpp app/pairing.cpp app/phase.cpp app/radio.cpp app/stream.cpp app/wake_radio.cpp tracking/csid_vc.h $(HEADERS) | $(BUILD)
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
# Meta's EVPR model on the CPU and optionally on the Frame's CDSP through hexecutord's HXB1
# Unix-socket protocol (evpr/npu.cpp; no external SDK or static library needed).
EVPR_SRC := evpr/evpr.cpp evpr/hxfg.cpp evpr/npu.cpp
$(BUILD)/evpr-run: evpr/evpr_run.cpp
$(BUILD)/evpr-capture: tracking/evpr_capture.cpp tracking/csid_vc.h evpr/live.h evpr/tracking.h
$(BUILD)/evpr-run $(BUILD)/evpr-capture: $(EVPR_SRC) evpr/evpr.h evpr/hxfg.h evpr/npu.h Makefile | $(BUILD)
	$(CXX) $(CPPFLAGS) $(CXXFLAGS) -O3 -o $@ $(filter %.cpp,$^)
$(BUILD)/host.elf: roy/host.cpp roy/imu_format.h roy/host.ld Makefile | $(BUILD)
	$(CLANGXX) $(HOST_FLAGS) $< -o $@
$(BUILD)/host-spi.elf: roy/host.cpp roy/imu_format.h roy/host.ld Makefile | $(BUILD)
	$(CLANGXX) $(HOST_FLAGS) -DROY_SPI_FRAMES $< -o $@
$(BUILD)/listen.elf: roy/listen.cpp roy/listen.ld Makefile | $(BUILD)
	$(CLANGXX) $(FIRMWARE) -Oz -Wl,-T,roy/listen.ld $< -o $@
$(BUILD)/stock-wake.elf: roy/stock_probe.c roy/stock_probe.ld Makefile | $(BUILD)
	$(CLANG) $(FIRMWARE) -std=c11 -Os -fropi -Wl,-T,roy/stock_probe.ld $< -o $@
$(BUILD)/libXrApiLayer_nicetouch_mx_ink.so: openxr/mx_ink_layer.c Makefile | $(BUILD)
	$(CC) $(LAYER_FLAGS) -o $@ $< -pthread -lm
android-layer: $(BUILD)/android/libXrApiLayer_nicetouch_mx_ink.so
$(BUILD)/android/libXrApiLayer_nicetouch_mx_ink.so: openxr/mx_ink_layer.c Makefile
	@test -n "$(ANDROID_NDK)" || { echo "set ANDROID_NDK to an Android NDK directory" >&2; exit 1; }
	mkdir -p $(dir $@)
	$(ANDROID_CC) $(LAYER_FLAGS) -Wl,-z,max-page-size=16384 -o $@ $< -llog -lm
clean:
	rm -rf $(BUILD)
	$(MAKE) -C steamvr clean

$(BUILD)/test-modes: tests/modes.cpp app/modes.cpp $(HEADERS) | $(BUILD)
	$(CXX) $(CPPFLAGS) $(CXXFLAGS) -UNDEBUG -o $@ $(filter %.cpp,$^)
$(BUILD)/test-update: tests/update.cpp app/update.h | $(BUILD)
	$(CXX) $(CPPFLAGS) $(CXXFLAGS) -UNDEBUG -o $@ $<
$(BUILD)/test-stock-image: tests/stock_image.cpp app/stock_image.h app/common.h | $(BUILD)
	$(CXX) $(CPPFLAGS) $(CXXFLAGS) -UNDEBUG -o $@ $<
$(BUILD)/test-issue4: tests/issue4.cpp app/cadence.h app/firmware.h roy/imu_format.h steamvr/src/shared_state.h | $(BUILD)
	$(CXX) $(CPPFLAGS) $(CXXFLAGS) -UNDEBUG -o $@ $<
$(BUILD)/test-roy-packets: tests/roy_packets.cpp roy/host.cpp roy/imu_format.h | $(BUILD)
	$(CXX) $(CPPFLAGS) $(CXXFLAGS) -UNDEBUG -o $@ $<
$(BUILD)/test-camera-fix: tests/camera_fix.cpp steamvr/src/camera_fix.h steamvr/src/xr_feed.h | $(BUILD)
	$(CXX) $(CPPFLAGS) $(CXXFLAGS) -UNDEBUG -o $@ $<
$(BUILD)/test-csid-vc: tests/csid_vc.cpp tracking/csid_vc.h | $(BUILD)
	$(CXX) $(CPPFLAGS) $(CXXFLAGS) -UNDEBUG -o $@ $<
$(BUILD)/test-evpr-align: tests/evpr_align.cpp evpr/evpr.cpp evpr/evpr.h | $(BUILD)
	$(CXX) $(CPPFLAGS) $(CXXFLAGS) -UNDEBUG -o $@ $(filter %.cpp,$^)
$(BUILD)/test-evpr-live: tests/evpr_live.cpp evpr/evpr.h evpr/live.h evpr/tracking.h steamvr/src/input_profile.h | $(BUILD)
	$(CXX) $(CPPFLAGS) $(CXXFLAGS) -UNDEBUG -o $@ $<
# Valve's Roy images aren't in the repository: they are checked when quest-extract/ has them.
check: $(BUILD)/test-roy-packets $(BUILD)/test-evpr-live $(BUILD)/test-modes $(BUILD)/test-update $(BUILD)/test-stock-image $(BUILD)/test-issue4 $(BUILD)/test-camera-fix $(BUILD)/test-csid-vc $(BUILD)/test-evpr-align
	./$(BUILD)/test-modes
	./$(BUILD)/test-update
	./$(BUILD)/test-issue4
	./$(BUILD)/test-roy-packets
	./$(BUILD)/test-camera-fix
	./$(BUILD)/test-csid-vc
	./$(BUILD)/test-evpr-align
	./$(BUILD)/test-evpr-live
	./$(BUILD)/test-stock-image $(wildcard quest-extract/frame/roy_dongle_fw*.bin quest-extract/frame/*/roy_dongle_fw*.bin quest-extract/frame/*/roy_dongle_fw*.hex)

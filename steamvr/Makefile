# Build on the Frame: make -C steamvr
OPENVR_INCLUDE ?= /opt/steamvr/tools/hellovr_vulkan_linux/src/openvr/headers
OUT := nice_touch/bin/linuxarm64/driver_nice_touch.so
# A checkout can carry development headers when the host's system image is read-only.
ifneq ($(wildcard ../.build-include/nlohmann/json.hpp),)
CPPFLAGS += -isystem ../.build-include
endif

$(OUT): ../app/steamlink.h ../steamlink/sha256.h src/driver.cpp src/qtap.cpp src/qtap.h src/queue_share.cpp src/queue_share.h src/xr_feed.cpp src/xr_feed.h src/camera_fix.h src/input_profile.h ../evpr/tracking.h src/exposure_tap.cpp src/exposure_tap.h src/shared_state.h
	mkdir -p $(dir $@)
	$(CXX) -std=c++17 -O2 -Wall -Wextra -Werror -fPIC -shared -fvisibility=hidden \
		$(CPPFLAGS) -isystem $(OPENVR_INCLUDE) -o $@ src/driver.cpp src/qtap.cpp src/queue_share.cpp src/xr_feed.cpp src/exposure_tap.cpp -pthread -ldl

clean:
	rm -f $(OUT)

.PHONY: clean

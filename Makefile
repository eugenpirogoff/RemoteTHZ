# RemoteTHZ build (arduino-cli, esp32 core 3.x, libs: M5Cardputer, ArduinoJson)
SKETCH  := firmware/RemoteTHZ
FQBN    := esp32:esp32:m5stack_cardputer:FlashSize=8M,PartitionScheme=default_8MB,CDCOnBoot=cdc,USBMode=hwcdc
# THZ_5_5_ECO selects the THZ branch of wp_core's mapper.cpp (error/program
# codes, shared by all THZ models). Model tables are chosen at runtime.
FLAGS   := -DTHZ_5_5_ECO -std=gnu++2a
PORT    ?= $(shell ls /dev/cu.usbmodem* 2>/dev/null | head -1)
BUILD   := build
# The bundled ctags is x86-only; use Homebrew universal-ctags on Apple silicon.
CTAGS_DIR ?= $(dir $(shell which ctags))

.PHONY: ota build upload monitor sync clean test presets

presets:
	python3 tools/embed_presets.py

build: presets
	arduino-cli compile --fqbn $(FQBN) --build-path $(BUILD) \
	  --build-property "compiler.cpp.extra_flags=$(FLAGS)" \
	  --build-property "tools.ctags.path=$(CTAGS_DIR)" $(SKETCH)

upload: build
	arduino-cli upload --fqbn $(FQBN) --input-dir $(BUILD) -p $(PORT) $(SKETCH)

# Firmware update over WiFi: make ota IP=192.168.20.95 TOKEN=<token from the screen>
ota: build
	@test -n "$(IP)" -a -n "$(TOKEN)" || (echo "usage: make ota IP=<ip> TOKEN=<token>"; exit 1)
	curl --fail-with-body -sS -H "Authorization: Bearer $(TOKEN)" -H "Content-Type: application/octet-stream" \
	  --data-binary @$(BUILD)/RemoteTHZ.ino.bin http://$(IP)/api/firmware; echo

monitor:
	arduino-cli monitor -p $(PORT) -c baudrate=115200

sync:
	tools/sync_upstream.sh

clean:
	rm -rf $(BUILD)

# Host-side protocol/table tests (no hardware needed)
test: presets
	mkdir -p $(BUILD)/host
	clang++ -std=c++20 -DTHZ_5_5_ECO -Wall -o $(BUILD)/host/host_test tests/host_test.cpp \
	  $(SKETCH)/src/thz/protocol.cpp $(SKETCH)/src/wp_core/type.cpp \
	  $(SKETCH)/src/wp_core/mapper.cpp $(SKETCH)/src/wp_core/property.cpp
	$(BUILD)/host/host_test
	clang++ -std=c++20 -DTHZ_5_5_ECO -Wall -Itests/stubs -o $(BUILD)/host/store_test tests/store_test.cpp \
	  $(SKETCH)/src/thz/store.cpp $(SKETCH)/src/thz/protocol.cpp $(SKETCH)/src/wp_core/type.cpp \
	  $(SKETCH)/src/wp_core/mapper.cpp $(SKETCH)/src/wp_core/property.cpp
	$(BUILD)/host/store_test

# Build / flash / monitor the CYD from the command line (needs arduino-cli).
PORT  ?= $(shell arduino-cli board list | awk '/usbserial|usbmodem/ {print $$1; exit}')
FQBN  := esp32:esp32:esp32:UploadSpeed=460800
PANEL ?= st7789
EXTRA := $(if $(filter st7789,$(PANEL)),-DCYD_PANEL_ST7789,)

.PHONY: build upload monitor run setup clean
build:
	arduino-cli compile --fqbn $(FQBN) --build-property "build.extra_flags=$(EXTRA)" --build-path build .
upload: build
	arduino-cli upload --fqbn $(FQBN) -p $(PORT) --input-dir build .
monitor:
	arduino-cli monitor -p $(PORT) -c baudrate=115200
run: upload monitor
setup:
	arduino-cli config add board_manager.additional_urls https://espressif.github.io/arduino-esp32/package_esp32_index.json
	arduino-cli core update-index
	arduino-cli core install esp32:esp32
	arduino-cli lib install LovyanGFX
clean:
	rm -rf build

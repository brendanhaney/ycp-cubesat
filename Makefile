ifeq ($(origin CC),default)
CC = arm-none-eabi-gcc
endif
CC ?= arm-none-eabi-gcc
OBJCOPY ?= arm-none-eabi-objcopy
PLANTUML ?= plantuml

.DEFAULT_GOAL := all
.DELETE_ON_ERROR:

CFLAGS ?= -O2 -Wall
LDFLAGS ?= -Wl,--gc-sections --specs=nosys.specs -Wl,--defsym=end=_end
BUILD ?= ./build
H7_BUILD ?= $(BUILD)/stm32h7
N6_BUILD ?= $(BUILD)/stm32n6
RENODE_BUILD ?= $(BUILD)/renode
NUCLEO_BUILD ?= $(BUILD)/nucleo-h753zi
UML_BUILD ?= $(BUILD)/uml
PAYLOAD_BOARD ?= NUCLEO-N657X0-Q
RESC_DIR = ./venv

FIRMWARE_CFLAGS = $(filter-out -mcpu=% -march=% -mfpu=% -mfloat-abi=% -mcmse -mno-cmse -mthumb -marm,$(CFLAGS))
stm32h7_FLAGS = -mcpu=cortex-m7 -mthumb -mfloat-abi=soft -DCUBESAT_STM32H7
COMMON_SOURCES = src/drivers/uart.c src/drivers/spi.c src/drivers/payload_spi.c \
                 src/drivers/payload_spi_dma_h7.c \
                 $(wildcard src/utils/*.c) src/drivers/startup.c
stm32h7_SOURCES = src/drivers/i2c.c src/drivers/tmp117.c src/drivers/ms5611.c \
                  src/drivers/bmi270.c src/drivers/bosch/bmi2.c src/drivers/bosch/bmi270.c \
                  $(wildcard src/core/*.c)
HEADERS = $(wildcard include/*.h src/drivers/*.h src/drivers/bosch/*.h src/utils/*.h src/core/*.h)

define firmware
$(3)/$(1).ld: linker/linker.ld.S include/config.h Makefile FORCE
	@mkdir -p $$(@D)
	$(CC) $(CPPFLAGS) -Iinclude $(FIRMWARE_CFLAGS) $$($(2)_FLAGS) $(4) \
		-E -P -x c $$< -o $$@

$(3)/$(1).elf: $(COMMON_SOURCES) $$($(2)_SOURCES) $(wildcard src/stm32/$(1)/*.c) linker/startup.S $(3)/$(1).ld $(HEADERS) Makefile FORCE
	@mkdir -p $$(@D)
	$(CC) $(CPPFLAGS) -Iinclude -Isrc $(FIRMWARE_CFLAGS) $$($(2)_FLAGS) $(4) \
		-ffunction-sections -fdata-sections -nostartfiles $(COMMON_SOURCES) $$($(2)_SOURCES) \
		$(wildcard src/stm32/$(1)/*.c) linker/startup.S \
		$(LDFLAGS) -T$(3)/$(1).ld -Wl,-Map,$(3)/$(1).map $(LDLIBS) -o $$@

$(3)/$(1).rom: $(3)/$(1).elf
	$(OBJCOPY) -O binary $$< $$@
endef

$(eval $(call firmware,avionics,stm32h7,$(H7_BUILD)))
$(eval $(call firmware,radio,stm32h7,$(H7_BUILD)))
$(foreach module,avionics radio,$(eval $(call firmware,$(module),stm32h7,$(RENODE_BUILD))))
$(eval $(call firmware,avionics,stm32h7,$(NUCLEO_BUILD),-DCUBESAT_NUCLEO_H753ZI -DCUBESAT_AVIONICS_SPI_SLAVE))
$(eval $(call firmware,radio,stm32h7,$(NUCLEO_BUILD),-DCUBESAT_NUCLEO_H753ZI))

.PHONY: all avionics radio payload renode renode-avionics renode-radio renode-payload clean FORCE
.PHONY: nucleo-avionics nucleo-radio nucleo-payload
.PHONY: sim sim-headless sim-avionics sim-radio sim-payload test test-build test-platform
.PHONY: uml

uml:
	@mkdir -p "$(UML_BUILD)"
	$(PLANTUML) -charset UTF-8 -tsvg -nometadata -failfast2 -o "$(abspath $(UML_BUILD))" $(wildcard docs/*.puml)

$(N6_BUILD)/payload.elf: FORCE
	$(MAKE) -f scripts/payload.mk BUILD="$(N6_BUILD)" PAYLOAD_BOARD="$(PAYLOAD_BOARD)" "$@"

$(N6_BUILD)/payload.rom: $(N6_BUILD)/payload.elf
	$(OBJCOPY) -O binary $< $@

all: avionics radio payload
avionics: $(H7_BUILD)/avionics.rom
radio: $(H7_BUILD)/radio.rom
payload: $(N6_BUILD)/payload.rom
renode: renode-avionics renode-radio renode-payload
renode-avionics: $(RENODE_BUILD)/avionics.rom
renode-radio: $(RENODE_BUILD)/radio.rom
renode-payload: payload
	python3 -B tests/test_payload_renode.py --build $(RENODE_BUILD)/payload-renode
nucleo-avionics: $(NUCLEO_BUILD)/avionics.rom
nucleo-radio: $(NUCLEO_BUILD)/radio.rom
nucleo-payload: payload
FORCE:

clean:
	rm -rf $(BUILD)

HOST_CC ?= cc
RENODE_API ?= /opt/renode/tools/external_control_client
HOST_CFLAGS = -std=c11 -D_DEFAULT_SOURCE -O2 -Wall -Wextra -Werror -fno-strict-aliasing -pthread
SPI_MODEL = $(RESC_DIR)/peripherals/spi_model.c
SPI_ADAPTER = $(RESC_DIR)/peripherals/spi_renode.c
SPI_HEADERS = $(RESC_DIR)/peripherals/spi_model.h $(RESC_DIR)/peripherals/spi_renode.h
API_SOURCES = $(RENODE_API)/lib/renode_api.c $(RENODE_API)/lib/connection.c
API_HEADERS = $(wildcard $(RENODE_API)/include/*.h $(RENODE_API)/lib/*.h)
HOST_INCLUDES = -I$(RESC_DIR)/peripherals -I$(RENODE_API)/include

$(RENODE_BUILD)/spi-renode: $(SPI_MODEL) $(SPI_ADAPTER) $(SPI_HEADERS) $(API_SOURCES) $(API_HEADERS)
	@mkdir -p $(RENODE_BUILD)
	$(HOST_CC) $(HOST_CFLAGS) $(HOST_INCLUDES) $(SPI_MODEL) $(SPI_ADAPTER) $(API_SOURCES) -o $@

$(RENODE_BUILD)/spi-integration: $(SPI_MODEL) $(SPI_ADAPTER) $(SPI_HEADERS) $(API_SOURCES) $(API_HEADERS) tests/spi_assertions.c
	@mkdir -p $(RENODE_BUILD)
	$(HOST_CC) $(HOST_CFLAGS) $(HOST_INCLUDES) -DSPI_INTEGRATION_TEST $(SPI_MODEL) $(SPI_ADAPTER) $(API_SOURCES) tests/spi_assertions.c -o $@

$(BUILD)/test-spi-model: $(SPI_MODEL) $(RESC_DIR)/peripherals/spi_model.h tests/test_spi_model.c
	@mkdir -p $(BUILD)
	$(HOST_CC) $(HOST_CFLAGS) -I$(RESC_DIR)/peripherals $(SPI_MODEL) tests/test_spi_model.c -o $@

sim: renode-avionics renode-radio payload $(RENODE_BUILD)/spi-renode
	python3 $(RESC_DIR)/run_spi.py --build $(RENODE_BUILD)

sim-headless: renode-avionics renode-radio payload $(RENODE_BUILD)/spi-renode
	python3 $(RESC_DIR)/run_spi.py --build $(RENODE_BUILD) --headless

sim-avionics: renode-avionics $(RENODE_BUILD)/spi-renode
	python3 $(RESC_DIR)/run_spi.py --build $(RENODE_BUILD) --module avionics

sim-radio: renode-radio $(RENODE_BUILD)/spi-renode
	python3 $(RESC_DIR)/run_spi.py --build $(RENODE_BUILD) --module radio

sim-payload: renode-payload

test: all test-build test-config test-platform test-uart test-i2c test-thermometer test-barometer test-imu test-payload $(BUILD)/test-spi-model
	$(BUILD)/test-spi-model

test-build:
	CC="$(CC)" OBJCOPY="$(OBJCOPY)" python3 -B tests/test_build.py

test-platform:
	python3 -B tests/test_stm32n6.py

.PHONY: test-config
test-config:
	python3 -B tests/test_config.py

H7_FLASH_TOOL ?= st-flash
H7_FLASH_FLAGS ?=
H7_FLASH_ADDR ?= 0x08000000
STM32_PROGRAMMER_BIN ?= $(HOME)/STMicroelectronics/STM32Cube/STM32CubeProgrammer/bin
STM32_PROGRAMMER ?= $(or $(shell command -v STM32_Programmer_CLI 2>/dev/null),$(STM32_PROGRAMMER_BIN)/STM32_Programmer_CLI)
STM32_PROGRAMMER_DIR ?= $(shell dirname "$$(command -v "$(STM32_PROGRAMMER)" 2>/dev/null)")/
STM32_SIGNING_TOOL ?= $(or $(shell command -v STM32_SigningTool_CLI 2>/dev/null),$(STM32_PROGRAMMER_DIR)STM32_SigningTool_CLI)
N6_EXTERNAL_LOADER ?= $(STM32_PROGRAMMER_DIR)ExternalLoader/MX25UM51245G_STM32N6570-NUCLEO.stldr
N6_FLASH_ADDR ?= 0x70000000
N6_HEADER_VERSION ?= 2.3
N6_SIGN_ALIGN ?= -align
N6_PROGRAMMER_ARGS ?= -c port=SWD mode=HOTPLUG ap=1
PAYLOAD_CAPTURE_OUTPUT ?= $(BUILD)/captures
PAYLOAD_CAPTURE_COUNT ?= 1
PAYLOAD_CAPTURE_TIMEOUT ?= 30
PAYLOAD_CAPTURE_ARGS ?=

.PHONY: signed-payload flash-avionics flash-radio flash-payload flash-payload-external run-payload capture-payload n6-help uart-listen uart-view
.PHONY: test-uart test-i2c test-thermometer test-barometer test-imu

$(N6_BUILD)/payload.bin: $(N6_BUILD)/payload.elf
	$(OBJCOPY) -O binary $< $@

signed-payload: payload $(N6_BUILD)/payload.bin
	@command -v "$(STM32_SIGNING_TOOL)" >/dev/null || { echo "Install STM32CubeProgrammer and set STM32_SIGNING_TOOL to its signing executable." >&2; exit 1; }
	"$(STM32_SIGNING_TOOL)" -s -bin "$(N6_BUILD)/payload.bin" -nk -of 0x80000000 -t fsbl \
		-hv $(N6_HEADER_VERSION) $(N6_SIGN_ALIGN) -o "$(N6_BUILD)/payload-trusted.bin"

flash-avionics: nucleo-avionics
	$(H7_FLASH_TOOL) $(H7_FLASH_FLAGS) --reset write $(NUCLEO_BUILD)/avionics.rom $(H7_FLASH_ADDR)

flash-radio: nucleo-radio
	$(H7_FLASH_TOOL) $(H7_FLASH_FLAGS) --reset write $(NUCLEO_BUILD)/radio.rom $(H7_FLASH_ADDR)

flash-payload: run-payload

run-payload: payload
	@command -v "$(STM32_PROGRAMMER)" >/dev/null || { echo "Install STM32CubeProgrammer and set STM32_PROGRAMMER to its CLI executable." >&2; exit 1; }
	python3 -B scripts/run_payload.py --programmer "$(STM32_PROGRAMMER)" --elf "$(N6_BUILD)/payload.elf" --board "$(PAYLOAD_BOARD)" -- $(N6_PROGRAMMER_ARGS)

capture-payload: payload
	@command -v "$(STM32_PROGRAMMER)" >/dev/null || { echo "Install STM32CubeProgrammer and set STM32_PROGRAMMER to its CLI executable." >&2; exit 1; }
	python3 -B scripts/capture_payload.py --programmer "$(STM32_PROGRAMMER)" \
		--elf "$(N6_BUILD)/payload.elf" --board "$(PAYLOAD_BOARD)" \
		--output "$(PAYLOAD_CAPTURE_OUTPUT)" --count "$(PAYLOAD_CAPTURE_COUNT)" \
		--timeout "$(PAYLOAD_CAPTURE_TIMEOUT)" $(PAYLOAD_CAPTURE_ARGS) -- $(N6_PROGRAMMER_ARGS)

flash-payload-external: signed-payload
	@command -v "$(STM32_PROGRAMMER)" >/dev/null || { echo "Install STM32CubeProgrammer and set STM32_PROGRAMMER to its CLI executable." >&2; exit 1; }
	@test -f "$(N6_EXTERNAL_LOADER)" || { echo "Set N6_EXTERNAL_LOADER to MX25UM51245G_STM32N6570-NUCLEO.stldr from STM32CubeProgrammer." >&2; exit 1; }
	"$(STM32_PROGRAMMER)" $(N6_PROGRAMMER_ARGS) -el "$(N6_EXTERNAL_LOADER)" \
		-w "$(N6_BUILD)/payload-trusted.bin" $(N6_FLASH_ADDR) -v

n6-help:
	@echo "make payload: build the SRAM executable at $(N6_BUILD)/payload.elf."
	@echo "make run-payload (or make flash-payload): load, verify and start the payload in SRAM over ST-LINK."
	@echo "Repeat run-payload after reset or power loss. No signing tool or external loader is needed for SRAM."
	@echo "make capture-payload: request a capture, check its SD save, and download the JPEG into $(PAYLOAD_CAPTURE_OUTPUT)."
	@echo "Set PAYLOAD_CAPTURE_COUNT to repeat captures and PAYLOAD_CAPTURE_TIMEOUT to change the wait limit."
	@echo "make signed-payload: create $(N6_BUILD)/payload-trusted.bin with STM32CubeProgrammer's signing tool."
	@echo "make flash-payload-external: program persistent external flash; standalone boot requires BOOT0=0 and BOOT1=0."
	@echo "N6_SIGN_ALIGN=-align is required for CubeProgrammer 2.21+; use N6_SIGN_ALIGN= with older versions."
	@echo "N6_HEADER_VERSION defaults to 2.3; select the header version required by your silicon revision."

uart-listen:
	python3 scripts/listen_uart.py $(UART_ARGS)

uart-view:
	python3 scripts/view_avionics.py $(UART_ARGS)

.PHONY: images-view test-images
images-view:
	python3 scripts/view_images.py $(UART_ARGS)

test-images:
	python3 -B tests/test_image_protocol.py
	python3 -B tests/test_view_images.py

test-uart:
	python3 -B tests/test_uart.py
	python3 -B tests/test_listen_uart.py
	python3 -B tests/test_view_avionics.py

test-i2c:
	python3 -B tests/test_i2c.py

test-thermometer:
	python3 -B tests/test_tmp117.py
	python3 -B tests/test_avionics.py

test-barometer:
	python3 -B tests/test_ms5611.py

.PHONY: test-payload test-payload-drivers test-payload-launcher test-capture-payload

test-payload: payload test-payload-drivers test-payload-launcher test-capture-payload
	python3 -B tests/test_payload_layout.py --elf $(N6_BUILD)/payload.elf --board $(PAYLOAD_BOARD)
	python3 -B tests/test_payload_renode.py --build $(RENODE_BUILD)/payload-renode

test-payload-drivers:
	python3 -B tests/test_image_protocol.py
	python3 -B tests/test_payload_spi_link.py
	python3 -B tests/test_radio_shared_spi.py
	python3 -B tests/test_camera_conversion.py
	python3 -B tests/test_payload_storage.py

test-payload-launcher:
	python3 -B tests/test_run_payload.py

test-capture-payload:
	python3 -B tests/test_capture_payload.py

test-imu:
	python3 -B tests/test_bmi270.py

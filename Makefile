CARGO ?= cargo
DEVKITPRO ?= /opt/devkitpro
export DEVKITPRO
CROSS := $(DEVKITPRO)/devkitA64/bin/aarch64-none-elf-gcc
TOOLS := $(DEVKITPRO)/tools/bin
OUNCE := $(DEVKITPRO)/libounce
NX2PORT := $(DEVKITPRO)/portlibs/switch2
PORTLIBS := $(DEVKITPRO)/portlibs/switch
TARGET := aarch64-unknown-none
ARCH := -mcpu=cortex-a78c+crypto -mtp=soft -fPIE

.PHONY: switch2
switch2:
	RUSTFLAGS="-C relocation-model=pic" $(CARGO) build --release --locked --target $(TARGET)
	$(CROSS) -D__SWITCH__ -D__SWITCH2__ -I$(OUNCE)/include -I$(NX2PORT)/include -I$(PORTLIBS)/include -I$(PORTLIBS)/include/freetype2 -Ivendor/cjson $(ARCH) -O2 -Wall -Wextra -Werror -specs=$(OUNCE)/switch.specs nx.c frame.c gpu.c hud.c ui.c sound.c online.c native.c websocket.c vendor/cjson/cJSON.c target/$(TARGET)/release/libparsec_direct.a -L$(NX2PORT)/lib -L$(PORTLIBS)/lib -L$(OUNCE)/lib -Wl,-Map,target/parsec-direct.map -Wl,--start-group -lEGL -lcurl -lfreetype -lharfbuzz -lpng -lbz2 -lz -lzstd -lnx -Wl,--end-group -o target/parsec-direct.elf
	$(TOOLS)/nacptool --create "Parsec Direct" "acronmd" "1.0.0" target/parsec-direct.nacp
	python3 scripts/notices.py
	$(TOOLS)/elf2nro target/parsec-direct.elf target/parsec-direct.nro --nacp=target/parsec-direct.nacp --icon=icon.jpg --romfsdir=target/notices


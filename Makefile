# YT3D build. Requires devkitARM, libctru, citro2d/citro3d, libjpeg-turbo (3ds-libjpeg-turbo).
# Producing a CIA additionally needs makerom and bannertool on PATH and Python 3.

# Host side targets (test, clean) need no 3DS toolchain.
ifeq ($(MAKECMDGOALS),test)
HOST_ONLY := 1
endif
ifeq ($(MAKECMDGOALS),clean)
HOST_ONLY := 1
endif

ifndef HOST_ONLY
ifeq ($(strip $(DEVKITARM)),)
$(error Set DEVKITARM, for example export DEVKITARM=$$DEVKITPRO/devkitARM)
endif
ifeq ($(strip $(DEVKITPRO)),)
$(error Set DEVKITPRO, for example export DEVKITPRO=/opt/devkitpro)
endif
endif

TARGET          := YT3D
APP_TITLE       := YT3D
APP_DESCRIPTION := Watch videos on your 3DS
APP_AUTHOR      := meerok
VERSION_MAJOR   := 1
VERSION_MINOR   := 0
VERSION_MICRO   := 0
PRODUCT_CODE    := CTR-P-YT3D
UNIQUE_ID       := 0xF8D31

BUILD := build
OUT   := output
META  := $(BUILD)/meta

CC      := $(DEVKITARM)/bin/arm-none-eabi-gcc
TOOLS   := $(DEVKITPRO)/tools/bin
LIBDIRS := $(DEVKITPRO)/libctru $(DEVKITPRO)/portlibs/3ds $(DEVKITPRO)/portlibs/armv6k

ARCH    := -march=armv6k -mtune=mpcore -mfloat-abi=hard -mtp=soft
CFLAGS  := -std=gnu11 -g -Wall -Wextra -O2 -mword-relocations -ffunction-sections \
           -fdata-sections $(ARCH) -D__3DS__ -Isource \
           $(foreach d,$(LIBDIRS),-I$(d)/include)
LDFLAGS := -specs=3dsx.specs -g $(ARCH) -Wl,--gc-sections \
           $(foreach d,$(LIBDIRS),-L$(d)/lib)
LIBS    := -lcitro2d -lcitro3d -ljpeg -lctru -lm

SRCS := $(wildcard source/*.c)
OBJS := $(patsubst source/%.c,$(BUILD)/%.o,$(SRCS))

MAKEROM_FLAGS := -rsf app.rsf -target t -exefslogo \
  -icon $(META)/icon.icn -banner $(META)/banner.bnr \
  -major $(VERSION_MAJOR) -minor $(VERSION_MINOR) -micro $(VERSION_MICRO) \
  -DAPP_TITLE="$(APP_TITLE)" -DAPP_PRODUCT_CODE="$(PRODUCT_CODE)" \
  -DAPP_UNIQUE_ID="$(UNIQUE_ID)" -DAPP_SYSTEM_MODE="64MB" \
  -DAPP_SYSTEM_MODE_EXT="Legacy" -DAPP_CATEGORY="Application" \
  -DAPP_USE_ON_SD="true" -DAPP_MEMORY_TYPE="Application" \
  -DAPP_CPU_SPEED="804MHz" -DAPP_ENABLE_L2_CACHE="true" \
  -DAPP_VERSION_MAJOR="$(VERSION_MAJOR)" -DAPP_ENCRYPTED="false"

.PHONY: all 3dsx cia test clean

all: 3dsx cia
3dsx: $(OUT)/$(TARGET).3dsx
cia: $(OUT)/$(TARGET).cia

$(BUILD) $(OUT) $(META):
	@mkdir -p $@

$(BUILD)/%.o: source/%.c | $(BUILD)
	$(CC) -MMD -MP $(CFLAGS) -c $< -o $@

$(BUILD)/$(TARGET).elf: $(OBJS)
	$(CC) $(LDFLAGS) $(OBJS) $(LIBS) -o $@

$(META)/icon.png $(META)/banner.png $(META)/audio.wav: tools/make_assets.py | $(META)
	python3 tools/make_assets.py $(META)

$(BUILD)/$(TARGET).smdh: $(META)/icon.png
	$(TOOLS)/smdhtool --create "$(APP_TITLE)" "$(APP_DESCRIPTION)" "$(APP_AUTHOR)" $< $@

$(OUT)/$(TARGET).3dsx: $(BUILD)/$(TARGET).elf $(BUILD)/$(TARGET).smdh | $(OUT)
	$(TOOLS)/3dsxtool $< $@ --smdh=$(BUILD)/$(TARGET).smdh

$(META)/icon.icn: $(META)/icon.png
	bannertool makesmdh -s "$(APP_TITLE)" -l "$(APP_TITLE): $(APP_DESCRIPTION)" -p "$(APP_AUTHOR)" -i $< -o $@

$(META)/banner.bnr: $(META)/banner.png $(META)/audio.wav
	bannertool makebanner -i $(META)/banner.png -a $(META)/audio.wav -o $@

$(OUT)/$(TARGET).cia: $(BUILD)/$(TARGET).elf $(META)/icon.icn $(META)/banner.bnr app.rsf | $(OUT)
	makerom -f cia -o $@ -elf $< $(MAKEROM_FLAGS)

# Host side tests for the pure modules (no 3DS toolchain needed).
test:
	$(MAKE) -C tests run

clean:
	rm -rf $(BUILD) $(OUT)

-include $(OBJS:.o=.d)

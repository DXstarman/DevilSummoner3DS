# Local build (same settings as .github/workflows/build-3ds.yml).
# Standard:  make
# New 3DS:   make TARGET=ds3ds_new3ds EXTRA=-DDS_ENHANCED BDIR=build_new
.RECIPEPREFIX := >
DEVKITPRO ?= /opt/devkitpro
CTRULIB   ?= $(DEVKITPRO)/libctru
PATH      := $(DEVKITPRO)/devkitARM/bin:$(DEVKITPRO)/tools/bin:$(PATH)
export PATH
CC     := arm-none-eabi-gcc
TARGET := ds3ds
ARCH   := -march=armv6k -mtune=mpcore -mfloat-abi=hard -mtp=soft
CFLAGS := -g -Wall -O2 -std=gnu11 -mword-relocations -ffunction-sections $(ARCH) -I$(CTRULIB)/include -D__3DS__
LDFLAGS := -specs=3dsx.specs -g $(ARCH) -L$(CTRULIB)/lib
CFILES := $(wildcard source/*.c)
EXTRA  ?=
BDIR   ?= build
OFILES := $(CFILES:source/%.c=$(BDIR)/%.o)
all: $(TARGET).3dsx
$(BDIR)/%.o: source/%.c
> @mkdir -p $(BDIR)
> $(CC) $(CFLAGS) $(EXTRA) -c $< -o $@
$(TARGET).elf: $(OFILES)
> $(CC) $(LDFLAGS) $(OFILES) -lctru -lm -o $@
# Name, text and icon shown in the Homebrew Launcher (icon.png is original art, made by tools/make_icon.py)
APP_TITLE  ?= Devil Summoner 3DS$(if $(findstring DS_ENHANCED,$(EXTRA)), (New 3DS),)
APP_DESC   ?= Unofficial fan engine. Needs your own disc image in sdmc:/3ds/ds
APP_AUTHOR ?= DXstarman
$(BDIR)/$(TARGET).smdh: icon.png
> @mkdir -p $(BDIR)
> smdhtool --create "$(APP_TITLE)" "$(APP_DESC)" "$(APP_AUTHOR)" $< $@
$(TARGET).3dsx: $(TARGET).elf $(BDIR)/$(TARGET).smdh
> 3dsxtool $< $@ --smdh=$(BDIR)/$(TARGET).smdh
# "make cia": the same program as an installable title. Needs makerom (github.com/3DSGuy/Project_CTR) on the PATH or in MAKEROM.
MAKEROM ?= makerom
ifneq ($(findstring DS_ENHANCED,$(EXTRA)),)
CIA_SET := -DAPP_TITLE="Devil Summoner New" -DAPP_CODE=CTR-P-DSN1 -DAPP_UID=0xD5A11 -DAPP_MODE=124MB -DAPP_CPU=804MHz -DAPP_L2=true -DAPP_CORE2=true
else
CIA_SET := -DAPP_TITLE="Devil Summoner" -DAPP_CODE=CTR-P-DSO1 -DAPP_UID=0xD5A10 -DAPP_MODE=Legacy -DAPP_CPU=268MHz -DAPP_L2=false -DAPP_CORE2=false
endif
cia: $(TARGET).cia
# The HOME Menu banner: banner.png is original art, made by tools/make_banner.ps1. Needs bannertool (github.com/carstene1ns/3ds-bannertool).
BANNERTOOL ?= bannertool
$(BDIR)/banner.bnr: banner.png silence.wav
> @mkdir -p $(BDIR)
> $(BANNERTOOL) makebanner -i banner.png -a silence.wav -o $@
$(TARGET).cia: $(TARGET).elf $(BDIR)/$(TARGET).smdh $(BDIR)/banner.bnr cia.rsf
> $(MAKEROM) -f cia -target t -exefslogo -elf $< -rsf cia.rsf -icon $(BDIR)/$(TARGET).smdh -banner $(BDIR)/banner.bnr $(CIA_SET) -DAPP_REM=0 -major 1 -minor 5 -micro 2 -o $@
clean:
> rm -rf build build_new *.elf *.3dsx *.cia

#---------------------------------------------------------------------------------
.SUFFIXES:
#---------------------------------------------------------------------------------

ifeq ($(strip $(DEVKITPRO)),)
$(error "Please set DEVKITPRO in your environment. export DEVKITPRO=<path to>/devkitpro")
endif

TOPDIR ?= $(CURDIR)
include $(DEVKITPRO)/libnx/switch_rules

TARGET		:=	SwitchPresence-Sys
BUILD		:=	build
SOURCES		:=	source
INCLUDES	:=	source ../include
CONFIG_JSON	:=	config.json

ARCH		:=	-march=armv8-a+crc+crypto -mtune=cortex-a57 -mtp=soft -fPIE

CFLAGS		:=	-Wall -Wno-unused-parameter -Os -ffunction-sections -fdata-sections \
				-fno-asynchronous-unwind-tables -fno-unwind-tables \
				$(ARCH) $(DEFINES) $(INCLUDE) -D__SWITCH__

CXXFLAGS	:=	$(CFLAGS) -std=gnu++17 -fno-rtti -fno-exceptions
ASFLAGS		:=	$(ARCH)
LDFLAGS		:=	-specs=$(DEVKITPRO)/libnx/switch.specs $(ARCH) -Wl,--gc-sections -Wl,-Map,$(notdir $*.map)

# Ultra-enxuto: usa socket + ssl nativos do libnx (sem libcurl/mbedtls/zlib) -> ~380 KB total no HOS 20-22!
LIBS		:=	-lnx
LIBDIRS		:=	$(LIBNX)

ifneq ($(BUILD),$(notdir $(CURDIR)))

export OUTPUT	:=	$(CURDIR)/$(TARGET)
export TOPDIR	:=	$(CURDIR)
export APP_JSON	:=	$(CURDIR)/$(CONFIG_JSON)

export VPATH	:=	$(CURDIR)/source:$(CURDIR)/../source
export DEPSDIR	:=	$(CURDIR)/$(BUILD)

CPPFILES	:=	$(notdir $(wildcard source/*.cpp)) config.cpp cardsnx_scanner.cpp game_detector.cpp
export LD	:=	$(CXX)
export OFILES	:=	$(CPPFILES:.cpp=.o)
export INCLUDE	:=	$(foreach dir,$(INCLUDES),-I$(CURDIR)/$(dir)) \
					$(foreach dir,$(LIBDIRS),-I$(dir)/include) \
					-I$(CURDIR)/$(BUILD)
export LIBPATHS	:=	$(foreach dir,$(LIBDIRS),-L$(dir)/lib)

.PHONY: $(BUILD) clean all

all: $(BUILD)

$(BUILD):
	@[ -d $@ ] || mkdir -p $@
	@$(MAKE) --no-print-directory -C $(BUILD) -f $(CURDIR)/Makefile

clean:
	@echo clean ...
	@rm -fr $(BUILD) $(TARGET).nsp $(TARGET).nso $(TARGET).npdm $(TARGET).elf exefs.nsp

else

.PHONY: all

DEPENDS	:=	$(OFILES:.o=.d)

all: $(OUTPUT).nsp

$(OUTPUT).nsp: $(OUTPUT).nso $(OUTPUT).npdm

$(OUTPUT).nso: $(OUTPUT).elf

$(OUTPUT).elf: $(OFILES)

-include $(DEPENDS)

endif

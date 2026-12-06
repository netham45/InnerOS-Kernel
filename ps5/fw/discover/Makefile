ROOT := $(abspath ../../..)
ifeq ($(HOST),1)
override CFLAGS += -DDISCOVER_HOST
else
ifndef PS5_PAYLOAD_SDK
$(error PS5_PAYLOAD_SDK is required)
endif
include $(PS5_PAYLOAD_SDK)/toolchain/prospero.mk
endif
override CFLAGS += -std=c11 -O2 -Wall -Wextra -I$(ROOT)/ps5/fwscan -I$(ROOT)/ps5/fw/discover -I$(ROOT)/core/target/ps5
SOURCES := $(ROOT)/ps5/fwscan/fwscan.c $(ROOT)/ps5/fw/discover/fwcache.c \
           $(ROOT)/ps5/fw/discover/discover.c $(EMBEDDED)
all: $(OUTPUT)
$(OUTPUT): $(SOURCES)
	$(CC) $(CFLAGS) -o $@ $(SOURCES)
.PHONY: all

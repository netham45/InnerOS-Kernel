CC ?= cc
CFLAGS ?= -O2
CPPFLAGS ?=

.PHONY: all clean
all: build/ps5-fwscan

build/ps5-fwscan: main.c fwscan.c fwscan.h ../fw/table/cfi_gated_landing.h
	@mkdir -p build
	$(CC) $(CPPFLAGS) $(CFLAGS) -std=c11 -Wall -Wextra -Werror -o $@ main.c fwscan.c

clean:
	rm -f build/ps5-fwscan

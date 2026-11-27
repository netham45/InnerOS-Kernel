CC ?= cc
CFLAGS ?= -O2 -g
CFLAGS += -std=gnu11 -Wall -Wextra -Werror

all: lkl-ifacetest
lkl-ifacetest: lkl-ifacetest.c iface_hook_trigger.c iface_hook_trigger.h ../../kmod/lkl_ifacetest/iface_protocol.h ../../kmod/lkl_ifacetest/iface_catalog.h ../../kmod/lkl_ifacetest/iface_control_protocol.h ../../kmod/lkl_ifacetest/iface_hook_protocol.h
	$(CC) $(CFLAGS) -pthread lkl-ifacetest.c iface_hook_trigger.c -o $@
iface-regress: iface-regress.c ../../kmod/lkl_ifacetest/iface_protocol.h ../../kmod/lkl_ifacetest/iface_control_protocol.h ../../kmod/lkl_ifacetest/iface_catalog.h
	$(CC) $(CFLAGS) iface-regress.c -o $@
clean:
	rm -f lkl-ifacetest iface-regress
.PHONY: all clean

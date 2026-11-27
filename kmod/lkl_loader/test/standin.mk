# GNU make, from repository root. Loader isolation only, not K0 qualification.
OUT ?= build/core-standin
CC ?= gcc
LD ?= ld
CFLAGS = -O2 -std=gnu11 -ffreestanding -fno-builtin -fno-stack-protector \
 -fno-tree-loop-distribute-patterns -fvisibility=hidden -fPIC -mno-red-zone \
 -mno-mmx -mno-sse -mno-sse2 -mno-avx -msoft-float \
 -fno-asynchronous-unwind-tables -fno-unwind-tables -Icore/include
all: $(OUT)/lkl-core.bin
$(OUT)/standin.o: kmod/lkl_loader/test/standin.c $(wildcard core/include/*.h)
	mkdir -p $(OUT)
	$(CC) $(CFLAGS) -c $< -o $@
$(OUT)/lkl-core.elf: $(OUT)/standin.o core/build/blob.lds
	$(LD) -pie -static --no-dynamic-linker --no-undefined -Bsymbolic \
	 -z notext -z noexecstack -T core/build/blob.lds -o $@ $<
$(OUT)/lkl-core.bin: $(OUT)/lkl-core.elf core/build/pack.py
	python3 core/build/pack.py $< $@ --core-test 1
.PHONY: all

# SPDX-License-Identifier: GPL-2.0
obj-y += uaccess.o
obj-y += mm.o
obj-y += ldt.o
obj-y += entry.o
obj-y += process.o
obj-y += ptrace.o
obj-y += signal.o
obj-y += xstate.o
obj-y += vdso.o
obj-y += vdso-image-64.o
obj-$(CONFIG_COMPAT) += ia32.o ia32_signal.o vdso-image-32.o

include $(srctree)/lib/vdso/Makefile

vdso-vobjs := $(obj)/vdso-note.o $(obj)/vdso-clock.o $(obj)/vdso-getcpu.o
targets += vdso.lds $(notdir $(vdso-vobjs))
targets += vdso64.so vdso64.so.dbg vdso-image-64.c

CPPFLAGS_vdso.lds += -P -C
VDSO_LDFLAGS_vdso.lds = -m elf_x86_64 -soname linux-vdso.so.1 \
	--no-undefined -z max-page-size=4096
VDSO_LDFLAGS = -shared --hash-style=both --build-id=sha1 \
	$(call ld-option, --eh-frame-hdr) -Bsymbolic -z noexecstack

quiet_cmd_lkl_vdso = VDSO    $@
      cmd_lkl_vdso = $(LD) -o $@ $(VDSO_LDFLAGS) \
	$(VDSO_LDFLAGS_$(filter %.lds,$(^F))) -T $(filter %.lds,$^) \
	$(filter %.o,$^) && sh $(srctree)/arch/x86/entry/vdso/checkundef.sh \
	'$(NM)' '$@' && $(cmd_vdso_check)

$(obj)/vdso64.so.dbg: $(obj)/vdso.lds $(vdso-vobjs) FORCE
	$(call if_changed,lkl_vdso)

$(obj)/vdso64.so: OBJCOPYFLAGS := -S --remove-section __ex_table
$(obj)/vdso64.so: $(obj)/vdso64.so.dbg FORCE
	$(call if_changed,objcopy)

HOST_EXTRACFLAGS += -I$(objtree)/arch/lkl/include/generated/uapi \
	-I$(srctree)/tools/include -I$(srctree)/include/uapi \
	-I$(srctree)/arch/x86/include/uapi
hostprogs += vdso2c

quiet_cmd_lkl_vdso2c = VDSO2C  $@
      cmd_lkl_vdso2c = $(obj)/vdso2c $< $(<:%.dbg=%) $@

$(obj)/vdso-image-64.c: $(obj)/vdso64.so.dbg $(obj)/vdso64.so \
			      $(obj)/vdso2c FORCE
	$(call if_changed,lkl_vdso2c)

LKL_VDSO_CFLAGS := -mcmodel=small -fPIC -O2 -fasynchronous-unwind-tables \
	-m64 -fno-stack-protector -fno-omit-frame-pointer \
	-foptimize-sibling-calls -DDISABLE_BRANCH_PROFILING -DBUILD_VDSO \
	-DCONFIG_X86_64
$(vdso-vobjs): KBUILD_CFLAGS := \
	$(filter-out $(CC_FLAGS_LTO) $(CC_FLAGS_CFI) $(RANDSTRUCT_CFLAGS) \
	$(GCC_PLUGINS_CFLAGS),$(KBUILD_CFLAGS)) $(LKL_VDSO_CFLAGS)
$(obj)/vdso-note.o: KBUILD_AFLAGS += -DBUILD_VDSO

CFLAGS_REMOVE_vdso-clock.o = -pg
CFLAGS_REMOVE_vdso-getcpu.o = -pg

syscall64 := $(srctree)/arch/x86/entry/syscalls/syscall_64.tbl
syscalltbl := $(srctree)/scripts/syscalltbl.sh

quiet_cmd_lkl_ext_syscalltbl = SYSHDR  $@
      cmd_lkl_ext_syscalltbl = $(CONFIG_SHELL) $(syscalltbl) \
		--abis common,64 $(syscall64) $@

$(obj)/syscall_table.h: $(syscall64) $(syscalltbl) FORCE
	$(call if_changed,lkl_ext_syscalltbl)

$(obj)/entry.o: $(obj)/syscall_table.h
targets += syscall_table.h

syscall32 := $(srctree)/arch/x86/entry/syscalls/syscall_32.tbl
quiet_cmd_lkl_ext_syscalltbl32 = SYSHDR  $@
      cmd_lkl_ext_syscalltbl32 = $(CONFIG_SHELL) $(syscalltbl) \
		--abis i386 $(syscall32) $@
$(obj)/syscall_table_32.h: $(syscall32) $(syscalltbl) FORCE
	$(call if_changed,lkl_ext_syscalltbl32)
$(obj)/ia32.o: $(obj)/syscall_table_32.h
targets += syscall_table_32.h

targets += vdso32.o vdso32-clock.o vdso32.lds vdso32.so.dbg vdso32.so vdso-image-32.c
CPPFLAGS_vdso32.lds += -P -C
AFLAGS_vdso32.o += -m32
$(obj)/vdso32-clock.o: KBUILD_CFLAGS := \
	$(filter-out -m64 -mcmodel=% $(CC_FLAGS_LTO) $(CC_FLAGS_CFI) \
	$(RANDSTRUCT_CFLAGS) $(GCC_PLUGINS_CFLAGS),$(KBUILD_CFLAGS)) \
	-m32 -msoft-float -mregparm=0 -fPIC -O2 -fno-stack-protector \
	-DDISABLE_BRANCH_PROFILING -DBUILD_VDSO -DBUILD_VDSO32 -DBUILD_VDSO32_64
CFLAGS_REMOVE_vdso32-clock.o = -pg
VDSO_LDFLAGS_vdso32.lds = -m elf_i386 -soname linux-gate.so.1 \
	--no-undefined -z max-page-size=4096
$(obj)/vdso32.so.dbg: $(obj)/vdso32.lds $(obj)/vdso32.o $(obj)/vdso32-clock.o FORCE
	$(call if_changed,lkl_vdso)
$(obj)/vdso32.so: OBJCOPYFLAGS := -S
$(obj)/vdso32.so: $(obj)/vdso32.so.dbg FORCE
	$(call if_changed,objcopy)
$(obj)/vdso-image-32.c: $(obj)/vdso32.so.dbg $(obj)/vdso32.so \
			      $(obj)/vdso2c FORCE
	$(call if_changed,lkl_vdso2c)

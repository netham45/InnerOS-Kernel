# Build inside the matching FreeBSD 11.0, 11.4 or 14.4 source environment.
KMOD= lkl_ifacetest
.PATH: ${.CURDIR}/../lkl_loader
SRCS= iface_main.c iface_isolation.c iface_imports_a.c iface_imports_b.c \
      iface_layout.c iface_inline.c iface_hooks.c iface_symbol.c \
      iface_loader.c iface_declarations.c iface_control.c \
      iface_entry_layouts.c iface_hostvec_layouts.c iface_jmp.c \
      iface_native_fault.c iface_vm_cases.c iface_fsync_case.c \
      iface_blob_cases.c iface_lifecycle.c iface_native_coverage.c \
      iface_vfs_case.c iface_gpu_layout.c iface_snd_layout.c \
      iface_jmp_witness.S host_jmp.S lkl_tables.c vnode_if.h
LKL_CORE?= ${.CURDIR}/../../core
.PATH: ${LKL_CORE}/host
CFLAGS+= -I${LKL_CORE}/include -I${LKL_CORE}/vec -I${LKL_CORE}/host
CFLAGS+= -I${.CURDIR}/../../kernel/arch/lkl/include
CFLAGS+= -DM_LKL=M_IFACETEST -Dlkl_native_tables=iface_native_tables
CFLAGS+= -Dlkl_native_malloc=iface_native_malloc
CFLAGS+= -DLKL_IFACETEST_NATIVE
CFLAGS.iface_gpu_layout.c+= -I${.CURDIR}/shim
CFLAGS.iface_snd_layout.c+= -I${.CURDIR}/shim
LKL_CORE_TEST?= 0
CFLAGS+= -DLKL_CORE_TEST=${LKL_CORE_TEST}

.include <bsd.kmod.mk>

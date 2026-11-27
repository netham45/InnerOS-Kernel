# FreeBSD kmod: fills struct lkl_kimports / struct lkl_kabi exactly as the native loader does (lkl_native_tables) and exposes
# them as JSON in sysctl debug.lkl_table_dump, for tools/ps5-table-check.py (the format example / template).  Build and load
# on the target release (11.4 for the template):  make && kldload ./lkl_table_dump.ko && sysctl -n debug.lkl_table_dump
KMOD= lkl_table_dump
.PATH: ${.CURDIR}/../../kmod/lkl_loader
SRCS= dump_native_tables.c lkl_tables.c
CFLAGS+= -I${.CURDIR}/../../kmod/lkl_loader -I${.CURDIR}/../../core/include -DLKL_CORE_TEST=0

.include <bsd.kmod.mk>

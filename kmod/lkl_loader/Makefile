# Build inside the matching FreeBSD release's source environment.
KMOD= lkl_loader
SRCS= lkl_loader.c lkl_tables.c lkl_hostbe.c lkl_hostfs.c vnode_if.h
LKL_CORE_INCLUDE?= ${.CURDIR}/../../core/include
CFLAGS+= -I${LKL_CORE_INCLUDE}
LKL_CORE_TEST?= 0
CFLAGS+= -DLKL_CORE_TEST=${LKL_CORE_TEST}
LKL_LOADER_TEST_ACCESS?= 0
CFLAGS+= -DLKL_LOADER_TEST_ACCESS=${LKL_LOADER_TEST_ACCESS}

.include <bsd.kmod.mk>

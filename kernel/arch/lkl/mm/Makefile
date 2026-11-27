
KASAN_SANITIZE_kasan.o := n

obj-y = bootmem.o
obj-$(CONFIG_KASAN) += kasan.o
obj-$(CONFIG_MMU) += mmu_mem.o
ifeq ($(CONFIG_MMU),y)
obj-$(CONFIG_LKL_HOST_FREEBSD_KERNEL) += mmap.o
endif
obj-$(CONFIG_LKL_MMU_KUNIT_TEST) += mmu_test.o

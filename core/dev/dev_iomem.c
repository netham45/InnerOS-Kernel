/*
 * dev_iomem.c - MMIO region registry behind the ioremap/iomem_access host ops.
 * Region i occupies [i << 24, (i << 24) + size): the same address scheme as
 * LKL's tools/lkl/lib/iomem.c, so the " virtio_mmio.device=" command-line
 * entries keep their meaning.
 */
#include "dev_internal.h"

#define IOMEM_OFFSET_BITS  24
#define MAX_IOMEM_REGIONS  64

struct iomem_region {
    void *data;
    int size;
    const struct dev_iomem_ops *ops;
};
static struct iomem_region regions[MAX_IOMEM_REGIONS];

#define ADDR_TO_INDEX(a)  (((unsigned long)(a)) >> IOMEM_OFFSET_BITS)
#define ADDR_TO_OFFSET(a) (((unsigned long)(a)) & ((1UL << IOMEM_OFFSET_BITS) - 1))

void *
dev_iomem_register(void *data, int size, const struct dev_iomem_ops *ops)
{
    int i;

    if (size <= 0 || size > (1 << IOMEM_OFFSET_BITS) - 1)
        return NULL;
    for (i = 1; i < MAX_IOMEM_REGIONS; i++)
        if (regions[i].ops == NULL)
            break;
    if (i >= MAX_IOMEM_REGIONS)
        return NULL;
    regions[i].data = data;
    regions[i].size = size;
    regions[i].ops = ops;
    return (void *)((unsigned long)i << IOMEM_OFFSET_BITS);
}

void
dev_iomem_unregister(void *base)
{
    unsigned long i = ADDR_TO_INDEX(base);

    if (i == 0 || i >= MAX_IOMEM_REGIONS)
        return;
    regions[i].data = NULL;
    regions[i].size = 0;
    regions[i].ops = NULL;
}

void
dev_iomem_reset(void)
{
    dev_memset(regions, 0, sizeof(regions));
}

void *
lkl_dev_ioremap(long addr, int size)
{
    unsigned long i = ADDR_TO_INDEX(addr);
    unsigned long off = ADDR_TO_OFFSET(addr);

    if (i == 0 || i >= MAX_IOMEM_REGIONS || size < 0)
        return NULL;
    if (regions[i].ops != NULL && off + (unsigned long)size <= (unsigned long)regions[i].size)
        return (void *)addr;
    return NULL;
}

int
lkl_dev_iomem_access(const volatile void *addr, void *val, int size, int write)
{
    unsigned long i = ADDR_TO_INDEX(addr);
    unsigned long off = ADDR_TO_OFFSET(addr);
    struct iomem_region *r;

    if (i == 0 || i >= MAX_IOMEM_REGIONS || size <= 0)
        return -1;
    r = &regions[i];
    if (r->ops == NULL || off + (unsigned long)size > (unsigned long)r->size)
        return -1;
    return write ? r->ops->write(r->data, (int)off, val, size)
                 : r->ops->read(r->data, (int)off, val, size);
}

/*
 * dev_env.c - imports/host-ops binding, allocation, lifecycle of core/dev.
 */
#include "dev_internal.h"
#include "lkl_mem.h"
#include "lkl_target.h"

const struct lkl_kimports *dev_ki;
const struct lkl_kabi *dev_kabi;
struct lkl_host_operations *dev_ops;
static lkl_thread_t (*dev_worker_create)(void (*f)(void *), void *arg);

void
lkl_dev_set_worker_create(lkl_thread_t (*create)(void (*f)(void *), void *arg))
{
    dev_worker_create = create;
}

lkl_thread_t
dev_thread_create(void (*f)(void *), void *arg)
{
    return dev_worker_create != NULL ? dev_worker_create(f, arg) : dev_ops->thread_create(f, arg);
}
struct lkl_dev_stats dev_stats;

static int dev_inited;

char lkl_dev_virtio_devs[LKL_DEV_VIRTIO_DEVS_SIZE];

#ifdef LKL_DEV_TEST
void *(*dev_test_curthread)(void);
void *
dev_curthread(void)
{
    return dev_test_curthread();
}
#else
static unsigned long dev_pc_curthread_off;
void *
dev_curthread(void)
{
    void *td;

    __asm__ volatile("movq %%gs:(%1), %0" : "=r"(td) : "r"(dev_pc_curthread_off));
    return td;
}
#endif

void *
dev_alloc(unsigned long size)
{
    void *p = dev_ops->mem_alloc(size);

    if (p != NULL)
        dev_memset(p, 0, size);
    return p;
}

void
dev_free(void *p)
{
    if (p != NULL)
        dev_ops->mem_free(p);
}

void
dev_memset(void *p, int c, unsigned long n)
{
    volatile unsigned char *d = p;

    if (LKL_TARGET_MEM_FAST) {         /* PS5: size-dispatched (core/target/ps5/ps5_mem.c): the 8 MiB scanout copy was 5.05 ms as a byte loop, 0.58 ms with rep movsq */
        lkl_target_mem_set_dev(p, c, n);
        return;
    }

    while (n--)
        *d++ = (unsigned char)c;
}

void
dev_memcpy(void *d, const void *s, unsigned long n)
{
    unsigned char *dp = d;
    const unsigned char *sp = s;

    if (LKL_TARGET_MEM_FAST) {
        (void)lkl_target_mem_cpy(d, s, n);
        return;
    }

    while (n--)
        *dp++ = *sp++;
}

void
dev_cfg_read(void *d, const void *s, unsigned long n)
{
    unsigned char *dp = d;
    const unsigned char *sp = s;

    while (n--)
        *dp++ = __atomic_load_n(sp++, __ATOMIC_RELAXED);
}

int
lkl_dev_init(const struct lkl_kimports *ki, const struct lkl_kabi *kabi,
             struct lkl_host_operations *ops)
{
    if (ki == NULL || kabi == NULL || ops == NULL)
        return LKL_EINVAL;
    if (ki->magic != LKL_KIMPORTS_MAGIC || ki->version != LKL_KIMPORTS_VERSION ||
        kabi->magic != LKL_KABI_MAGIC || kabi->version != LKL_KABI_VERSION)
        return LKL_EINVAL;
    if (dev_inited)
        return LKL_EALREADY;
    if (ops->mem_alloc == NULL || ops->mem_free == NULL ||
        ops->mutex_alloc == NULL || ops->mutex_free == NULL ||
        ops->mutex_lock == NULL || ops->mutex_unlock == NULL ||
        ops->sem_alloc == NULL || ops->sem_free == NULL ||
        ops->sem_up == NULL || ops->sem_down == NULL ||
        ops->thread_create == NULL || ops->thread_join == NULL ||
        ops->panic == NULL)
        return LKL_EINVAL;
    dev_ki = ki;
    dev_kabi = kabi;
    dev_ops = ops;
#ifndef LKL_DEV_TEST
    dev_pc_curthread_off = kabi->pcpu_pc_curthread;
#endif
    dev_memset(&dev_stats, 0, sizeof(dev_stats));
    dev_memset(lkl_dev_virtio_devs, 0, sizeof(lkl_dev_virtio_devs));
    dev_virtio_registry_reset();
    dev_iomem_reset();
    ops->ioremap = lkl_dev_ioremap;
    ops->iomem_access = lkl_dev_iomem_access;
    ops->virtio_devices = lkl_dev_virtio_devs;
    ops->pci_ops = dev_vpci_pci_ops();
    dev_inited = 1;
    return 0;
}

void
lkl_dev_fini(void)
{
    if (!dev_inited)
        return;
    dev_blk_fini();
    dev_net_fini();
    dev_balloon_fini();
    dev_gpu_fini();
    dev_input_fini();
    dev_rawhid_fini();
    dev_snd_fini();
    dev_virtio_registry_reset();
    dev_iomem_reset();
    dev_ops->ioremap = NULL;
    dev_ops->iomem_access = NULL;
    dev_ops->virtio_devices = NULL;
    dev_ops->pci_ops = NULL;
    dev_memset(lkl_dev_virtio_devs, 0, sizeof(lkl_dev_virtio_devs));
    dev_inited = 0;
}

void
lkl_dev_stats(struct lkl_dev_stats *out)
{
    if (out != NULL) {
        out->blk_read_ops = DEV_ATOMIC_LOAD(&dev_stats.blk_read_ops);
        out->blk_read_bytes = DEV_ATOMIC_LOAD(&dev_stats.blk_read_bytes);
        out->blk_write_ops = DEV_ATOMIC_LOAD(&dev_stats.blk_write_ops);
        out->blk_write_bytes = DEV_ATOMIC_LOAD(&dev_stats.blk_write_bytes);
        out->blk_flush_ops = DEV_ATOMIC_LOAD(&dev_stats.blk_flush_ops);
        out->blk_errors = DEV_ATOMIC_LOAD(&dev_stats.blk_errors);
        out->blk_partial = DEV_ATOMIC_LOAD(&dev_stats.blk_partial);
        out->blk_last_errno = DEV_ATOMIC_LOAD(&dev_stats.blk_last_errno);
        out->ndevices = (u32)dev_virtio_ndevices();
        out->nworkers = DEV_ATOMIC_LOAD(&dev_stats.nworkers);
        out->nirq_src = DEV_ATOMIC_LOAD(&dev_stats.nirq_src);
        out->net_tx_packets = DEV_ATOMIC_LOAD(&dev_stats.net_tx_packets);
        out->net_tx_bytes = DEV_ATOMIC_LOAD(&dev_stats.net_tx_bytes);
        out->reserved[0] = out->reserved[1] = out->reserved[2] = out->reserved[3] = 0;
    }
}

extra-y := vmlinux.lds
extra-y += vmlinux-fuzzing-postlink.lds

KASAN_SANITIZE_init.o := n
KASAN_SANITIZE_stacktrace.o := n

obj-y = setup.o threads.o irq.o time.o syscalls.o external_tasks.o misc.o \
	console.o syscalls_32.o cpu.o init.o stacktrace.o host_socket.o host_socket_proc.o host_socket_diag.o host_view.o bridge.o hostshm.o vcpu.o vcpu_proc.o sigstat.o
obj-$(CONFIG_LKL_SMP) += smp.o
obj-$(CONFIG_FUTEX) += futex_fast.o
obj-y += wq_acct.o
obj-y += hostfs.o
obj-y += wait_track.o
obj-$(CONFIG_LKL_OBSERVABILITY) += observability.o observability_syscalls.o
obj-$(CONFIG_LKL_USBIP) += usbip_host.o
obj-y += ext_user/

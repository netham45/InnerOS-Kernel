# InnerOS Kernel

![InnerOS Banner](https://i.imgur.com/dEPe7Hf.png)

---

## About InnerOS

[InnerOS](https://netham45.org/inneros.html) runs unmodified x86-64 Linux distributions and applications on PlayStation 5 without replacing GameOS. A modified Linux Kernel Library (LKL) provides Linux syscalls, process semantics, and memory management while GameOS handles scheduling and hardware access. Linux code executes directly on the console's x86-64 processor.

The PS5 configuration runs as a foreground game session, with a Linux desktop, graphics, audio, input, storage, and networking provided through the InnerOS components. FreeBSD is also supported as a development host. InnerOS releases are free; [Patreon](https://www.patreon.com/InnerOS) is an optional way to support development.


---

## About This Repo

**InnerOS-Kernel** contains the cooperative Linux kernel core. It integrates a heavily modified Linux Kernel Library (LKL) with native host-kernel interfaces so unmodified Linux programs execute as host-scheduled processes with Linux syscall and process semantics.

The kernel maintains Linux task state and memory mappings while using host kernel facilities for execution, scheduling, memory resources, and device access. Linux syscall instructions enter through a per-process syscall vector; Linux memory mappings are projected into the corresponding host address spaces. The core also provides virtual block, network, input, graphics, and audio devices for Linux userspace.

This repository builds the **FreeBSD kernel core** used for development and the **PS5 core blob** used by InnerOS. Its release pipeline also builds the PS5 production loader from the pinned source in [InnerOS-Loader](https://github.com/netham45/InnerOS-Loader), with the patches and configuration required for InnerOS.

---

## Technical Usage

### Build the FreeBSD core

Builds use a pinned LKL source revision (`kernel/.upstream`) and the toolchain specified by the build configuration.

```sh
make core-blobs
make lklctl
```

The production and test blobs are written under `build/`. In a supported FreeBSD development environment, build the native loader module and controller:

```sh
make -C kmod/lkl_loader
make -C tools/lklctl
```

The FreeBSD loader reads the core from `/boot/modules/lkl-core.bin`. A typical native test session uses:

```sh
install -m 600 lkl-core.bin /boot/modules/lkl-core.bin
kldload ./kmod/lkl_loader/lkl_loader.ko
lklctl init
lklctl boot --ram-mib 512 --disk-rw root.ext4 \
  --mount-root --root-disk 0 --init /sbin/init
```

With `--netdev` the guest has a network card, `eth0`, behind a router in the
core (10.0.2.2; DHCP gives the guest 10.0.2.15 and two resolvers). Every guest
socket is Linux's own, so network namespaces, container networks, firewalls
and VPNs work as on any Linux; what leaves `eth0` leaves the host from the
host's address.
A TCP port the guest listens on, or a UDP port it binds by number, on the
wildcard address or `eth0`'s, is opened on the host with the same number: stock
guest SSH is on TCP 22 of the host if nothing there has the port. Use a trusted
network, a guest firewall rule, or configure the guest service not to listen.
UDP ports 67, 68, 546, and 547 stay on the guest network.
The guest's loopback is its own, and the host's is out of its reach. With
`--merge-loopback` a guest connection to 127.0.0.1 or ::1 that nothing in the
guest answers goes to the host's.

See [`docs/KERNEL_LKL_PLAN.md`](docs/KERNEL_LKL_PLAN.md) and [`scripts/kvm-kmod/README.md`](scripts/kvm-kmod/README.md) for the FreeBSD runtime design and VM test environment.

### Build the PS5 core

The PS5 build uses the configuration in [`ps5/release/core.env`](ps5/release/core.env) and a checkout of LKL at the revision in `kernel/.upstream`. From the pinned build environment:

```sh
LKL_SOURCE=/path/to/lkl/linux ps5/release/build-core.sh inneros-local
```

This produces `build/inneros-local/lkl-core-ps5.blob`. The [core release workflow](.github/workflows/core.yml) validates and publishes the PS5 blob and runs the [loader release workflow](.github/workflows/loader.yml) to build `loader.elf` from the pinned loader source. Both artifacts are consumed by [InnerOS-Launcher](https://github.com/netham45/InnerOS-Launcher).

Every release has the core in two build profiles: `INNEROS_PROFILE=profiled` (the
default) with recorders, traces and counters, and `INNEROS_PROFILE=release` without
any of them. See [`docs/BUILD_PROFILES.md`](docs/BUILD_PROFILES.md).

Production builds use `-O2` and omit DWARF; the core and PS5 loader also use
`NDEBUG`. Stack unwinding and stack-initialization hardening remain available,
in the profiled build guest syscall tracing too. `CORE_DIAG=1` keeps DWARF and the
guest scheduler and slab diagnostics for a diagnostic core build.
The profiled build keeps fault, lease, futex and device counters; per-entry timing
and detailed lease stamps require BOOT `--perf` or a `CORE_DIAG=1` build.

The production launcher stages the core at `/data/inneros/core/lkl-core-ps5.blob` and the loader at `/data/inneros/bin/loader.elf`. See [`ps5/README.md`](ps5/README.md) for PS5-specific build, testing, and console procedures.

### Source layout

| Directory | Contents |
| --- | --- |
| `kernel/` | LKL changes and kernel integration |
| `core/` | Freestanding runtime, host interfaces, process model, memory manager, devices, and syscall vectors |
| `kmod/lkl_loader/` | Native FreeBSD core loader |
| `tools/lklctl/` | Control and diagnostic utility |
| `ps5/` | PS5 backend, build recipes, loader integration, and console tooling |
| `tests/`, `fixtures/`, `scripts/` | Tests, fixtures, and development automation |

---

## Credits

Based on the [Linux kernel](https://github.com/torvalds/linux) and the [Linux Kernel Library (LKL)](https://github.com/lkl/linux), with contributions and supporting components from their respective upstream projects.

The modified Linux/LKL kernel is licensed under **GPL-2.0-only**. See the upstream kernel copyright notices and source headers for license details on other components.


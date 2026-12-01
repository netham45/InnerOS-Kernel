# Ubuntu userspace parity for the in-kernel LKL

## Contract and evidence baseline

This is the v16.3-onwards parity track, not a claim that matching configuration bits establishes working Ubuntu semantics. No missing surface is dismissed as "not needed". A feature moves to supported only after the effective configuration and an actual guest operation prove it, including error handling and host isolation. Native testing is on the disposable FreeBSD 14.4/11.4 tiers; nothing runs on the PS5.

The comparison is between:

- Ubuntu 24.04 noble-updates amd64 generic, package `linux-modules-6.8.0-149-generic` version `6.8.0-149.149`.
- Its exact `boot/config-6.8.0-149-generic`: 12,423 lines, SHA256 `1addff02f85a47fb16c401618d47523421c655e9b458f675d07d9f61b7b26753`. Package SHA256 `5bc3ca74124d8da40206a21221d088d5a2505ae7facb593bab87ca42fda91063`.
- Effective LKL 6.12 configuration from the production mmap-layout candidate, `build/blobbuild-mmap-layout-v162b/bundle/lkl.config`, not merely the requested fragment. The pinned upstream is `d0f76a77`; overlay changes are authoritative.

The detailed symbol values, source locations and exclusions are banked in:

- `artifacts/ubuntu2404-kernel-config-audit-baseline.json`
- `artifacts/ubuntu2404-kernel-api-audit.txt`
- `artifacts/ubuntu2404-kernel-fs-network-audit.txt`

Ubuntu `m` means available there. LKL cannot load an Ubuntu module: an adopted software facility must be built into the matching LKL image unless a separate module-loader design is implemented. Symbol renames and split options between 6.8 and 6.12 are not counted as independent missing implementations.

### Three classes

- **A — configuration-only candidate:** upstream software exists and no missing architecture/backend operation was established. Enable its complete dependency set, then prove the named guest behavior. A failure is investigated and reclassified B; it is not hidden by a fallback or a weakened test.
- **B — backend, architecture, build or core integration:** name the missing mechanism and its existing integration owner. Owners below identify file/domain responsibility, not a claim that a task has already been accepted.
- **C — intentional under the current architecture/security contract:** each entry states a concrete incompatibility or isolation requirement. These are not permanent scope exclusions. A compatible virtualized replacement belongs in B; directly enabling a host-facing implementation is not acceptable.

AppArmor policy loading is **not** a C exclusion. Snapd uses AppArmor and seccomp, so loading and enforcing a real profile is a first-priority A qualification. Existing native browser success with stock launch options does not establish complete LSM or snap-confinement parity.

## v16.2 boundary and the usermode-helper prerequisite

Only core-dump support from this audit is assigned to v16.2. Other flags and HZ remain unchanged until v16.2 seals.

`CONFIG_COREDUMP=y` and `CONFIG_ELF_CORE=y` are pinned in the fragment and required policy. The native-host ELF ABI uses the existing Linux general/FP/XSAVE regsets. On production blob `3505231097f73b52118184fb00bc2d6578631f06b0611f82df44a2825e4696c9`, FreeBSD 11.4 generated a 438,272-byte x86-64 ELF core from `fixtures/elf_core_dump.c`; GDB exited 0 and recovered the intended RIP/R12, XMM0, anonymous stack bytes and backtrace. Evidence: `artifacts/coredump-v162c-native11/`.

The direct-file proof is not pipe-helper support. The first stock `systemd-coredump` pipe trial on 14.4 put the core into contained DEAD (reason 3); native FreeBSD stayed alive. `kernel_execve` from `call_usermodehelper_exec_async` reached ELF `padzero`, then `__clear_user` selected the raw native `memset` path for an unbound helper and faulted at Linux VA `0x3555e040`. Evidence: `artifacts/coredump-pipe-native14/` and its failure/snapshot receipts. Contract owns the complete fix and reruns `tests/elf_core_pipe_guest.py`; avoiding the raw fault but returning EPIPE is not a successful pipe gate. This is a v16.2 prerequisite, not silently deferred to a later parity batch.

The generic helper bridge must preserve Linux credentials, namespaces, files (including stdin's core pipe), executable arguments, PID/wait/completion semantics and endpoint lifetime. It must execute arbitrary supported helpers, not special-case apport or systemd-coredump. The same mechanism matters to request-key and other kernel-initiated userspace execution.

Contract subsequently qualified the stock systemd-coredump pipe helper on
both native tiers with the shared KABI10 pre-seal production blob: the
intentional crashing process exited -11 and coredumpctl/journal evidence
qualified. Evidence: `artifacts/contract-umh/pipe-slot5-14b/result.json`
and `artifacts/contract-umh/pipe-slot5-11b-driver.out`. These are Contract's
executed results; sealed-version qualification is a separate gate.

## A: ordered configuration batches and guest acceptance

Configuration ownership is BlobBuild; domain owners join when a guest check finds native integration work. Every batch records its exact source/blob/config hashes, keeps the closure gate green, adds required-option coverage, and runs its guest checks on both native tiers. Existing K5/K6 and affected K4 memory/permission gates remain regression gates. No batch begins enabling flags before v16.2 seals.

### A1. Boot security, service policy and ordinary application APIs

Order these ahead of optional protocols and legacy formats: snapd and systemd consume them at boot; browsers, sandbox launchers and desktop services exercise them in normal use.

| Missing surface and symbols | Guest proof before qualification |
|---|---|
| LSM framework/securityfs/AppArmor: `SECURITY`, `SECURITYFS`, `SECURITY_PATH`, `SECURITY_APPARMOR` and their generic dependencies; use an explicit Ubuntu-compatible LSM selection | Mount securityfs; query the actual AppArmor feature ABI; load and replace a profile with the stock parser; prove allow/deny of a controlled file operation and exec as an ordinary user; run snapd profile loading and an actual confined snap. Check mmap/mprotect, namespace and ptrace mediation rather than only parser success. |
| Landlock: `SECURITY_LANDLOCK` | Query ABI version, create a ruleset, restrict self, and prove permitted/denied filesystem and supported network operations; inheritance survives fork/exec. |
| Yama: `SECURITY_YAMA` | Exercise the real `kernel.yama.ptrace_scope` knob and allowed/denied parent/non-parent ptrace relationships without disabling the policy to pass. |
| SafeSetID: `SECURITY_SAFESETID` | Install policy through securityfs and prove both accepted and rejected set-ID transitions. |
| Fanotify: `FANOTIFY`, `FANOTIFY_ACCESS_PERMISSIONS` | Mark a mount/filesystem, observe actual events, answer permission events, and prove the denied operation fails. This requires the security dependency, not only the syscall symbol. |
| Anonymous VMA names: `ANON_VMA_NAME` | Use `PR_SET_VMA_ANON_NAME`, inspect maps/smaps, rename/unname it, and check invalid range/name errors. |
| Process connector: `CONNECTOR`, `PROC_EVENTS` | Subscribe through connector netlink and correlate fork/exec/exit/UID/GID events to real children; test privilege boundaries and loss reporting. |
| Configfs: `CONFIGFS_FS` | Mount configfs and use an actual enabled subsystem to create/configure/remove an object, checking lifetime and permission failures. Mount success alone is insufficient. |

AppArmor and Landlock must mediate LKL operations, not BSD identities. If any native endpoint, user-memory mapping or fast-path bypass escapes the intended Linux checks, that finding becomes B under Contract/HostOps before the feature is qualified. Seccomp/filter and native namespaces are already configured; retain their existing guest enforcement tests.

Initial 14.4 v16.3 A1 observation (the pre-instrumentation KABI10 blob
`ef3294c7…`): 49/49 baseline checks, SafeSetID in an alternate active-LSM
boot, and independent Landlock/Yama checks passed. Full A1 qualification
failed on AppArmor's denied IPv4 stream socket, fanotify permission denial,
anonymous VMA naming, and configfs netconsole attribute readback. The
transcript is `artifacts/guest-checks-6-14-ef3294c7-a1-20261113T235736Z-801755/guest-checks.txt`;
separate passing ledgers are under the matching `safesetid-20261114T000058Z-814006`
and `independent-20261114T000347Z-823828` directories. The expanded
Landlock network probe and the instrumented HZ100 blob still require native
requalification; no 11.4 result is implied by these 14.4 runs.

### A2. Container, VPN and host-style software networking

Docker and Podman need the already configured overlay filesystem plus real veth, bridge and firewall/NAT datapaths. Prioritize this batch before uncommon socket families. Network owner: CoreSkeleton (`core/net`); device/host integration owner: HostOps.

| Missing surface and symbol groups | Guest proof |
|---|---|
| Netfilter/nftables parent and dependency families: `NETFILTER`, `NF_TABLES`, `NF_CONNTRACK`, `NF_NAT`, `NF_CT_NETLINK`, `NETFILTER_NETLINK_QUEUE`, `NETFILTER_NETLINK_LOG`; Ubuntu-selected inet/netdev/IPv4/IPv6/ARP/bridge expressions and targets | Install rules, allow/drop real packets, perform NAT and verify conntrack state/events. Exercise NFQUEUE/NFLOG consumers and malformed/unauthorized requests. Run actual container networking, not just rule listing. |
| Legacy firewall/set interfaces: `NETFILTER_XTABLES`, `IP_NF_IPTABLES`, `IP6_NF_IPTABLES`, `IP_SET`, Ubuntu-selected matches/targets | Execute representative iptables/ip6tables and ipset operations and packet effects; include compatibility frontend behavior. |
| Namespace/container links: `VETH`, `BRIDGE`, `BRIDGE_VLAN_FILTERING`, `BRIDGE_IGMP_SNOOPING`, `VLAN_8021Q` | Link two network namespaces, bridge them, test isolated/forwarded traffic and VLAN separation, then delete namespaces/links with no residual device or packet ownership. |
| Bridge filtering: `BRIDGE_NETFILTER`, `NF_TABLES_BRIDGE`, `BRIDGE_NF_EBTABLES` | Verify bridge hooks, their sysctls and a real bridge-family filtering decision. |
| TUN/TAP and simple virtual links: `TUN`, `DUMMY`, `MACVLAN`, `IPVLAN`, `MACVTAP`, `IPVTAP`, `IPVLAN_L3S` | Create/configure devices through the real ioctl/netlink interfaces; exchange packets, verify namespaces and teardown. Test L3S only with its netfilter dependencies. |
| VRF: `NET_L3_MASTER_DEV`, `NET_VRF`; `NLMON` | Prove separate routing domains and capture real netlink traffic. |
| BPF network links/stream parser: `NETKIT`, `BPF_STREAM_PARSER` | Load verifier-accepted programs and prove their packet/socket effects and denial cases; interpreter support already exists, JIT assumptions require B review. |
| Traffic-control framework: `NET_CLS_ACT`, `NET_EMATCH`, `NET_CLS_BASIC/ROUTE4/FW/U32/FLOW/CGROUP/BPF/FLOWER/MATCHALL`, `NET_ACT_*` police/gact/mirred/sample/nat/pedit/skbedit/csum/mpls/vlan/bpf/connmark/ctinfo/skbmod/tunnel_key/ct/gate | Show real filtering, policing, redirect/edit/sample and conntrack/tunnel actions. Test classifier/action cleanup and permission errors. Do not equate netlink object creation with a working datapath. |
| Qdiscs: `NET_SCH_HTB/HFSC/PRIO/MULTIQ/RED/SFB/SFQ/TEQL/TBF/CBS/ETF/TAPRIO/GRED/NETEM/DRR/MQPRIO/SKBPRIO/CHOKE/QFQ/CODEL/FQ_CODEL/CAKE/HHF/PIE/FQ_PIE/PLUG/ETS/INGRESS`; `IFB` | Measure shaping/drop/delay behavior with actual traffic and verify stats/teardown. Software paths are A candidates; hardware-offload/queue-specific capabilities require B and must not be advertised without a backend. |
| Legacy cgroup network controls: `CGROUP_NET_PRIO`, `CGROUP_NET_CLASSID` | Verify v1 files and traffic classifications without claiming they are cgroup-v2 equivalents. |

The critical whole-workload gate is an actual Docker/Podman container with overlay, namespace networking, DNS, egress/NAT and teardown. A BPF/TC or device failure is investigated rather than bypassed with host networking or disabled security.

### A3. Process, memory, accounting and service diagnostics

| Missing surface | Symbols and guest proof |
|---|---|
| Userfaultfd | `USERFAULTFD`: create/register the fd, deliver a real missing-page event, resolve it from another thread, verify contents and cancellation/exit. Native projection and fault-delivery uncertainty must be resolved by this test; WP/minor capabilities are separate B items until ported. |
| Process accounting | `BSD_PROCESS_ACCT`, `BSD_PROCESS_ACCT_V3`: record exits into a controlled accounting file, inspect UID/PID/status and CPU-time fields, disable accounting and check permissions. |
| Checkpoint/restore process extensions | `CHECKPOINT_RESTORE`, `PROC_CHILDREN`: test `ns_last_pid`, `/proc/PID/timers`, task children, `PR_SET_MM_MAP[_SIZE]` and `PR_GET_TID_ADDRESS`, including namespace and privilege rules. KCMP and map_files already exist; do not claim they were absent. |
| Memory observation/reclaim options | `KSM`, `IDLE_PAGE_TRACKING`, `LRU_GEN`, `LRU_GEN_ENABLED`: exercise merging/unmerging with correct private-page behavior, idle bitmap against LKL-owned pages, and MGLRU controls under pressure. Native accessed/dirty/projection integration failures become B; do not describe LKL pages as host physical RAM. |
| Legacy memory/freezer cgroups | `MEMCG_V1`, `CGROUP_FREEZER`: validate v1 accounting and freezer state transitions. `MEMCG_V1` is a 6.12 split of an older facility. Existing v2 memory accounting and `cgroup.freeze` are not missing. |
| Scheduler diagnostics/session groups | `SCHED_AUTOGROUP`, `SCHEDSTATS`, `LATENCYTOP`: inspect/change their actual proc/sysctl files and provoke observable group/stat/latency updates. `/proc/PID/schedstat` already exists through SCHED_INFO. |
| Optional generic resource controllers | `CGROUP_MISC`, `BLK_CGROUP_IOCOST`, `BLK_CGROUP_IOPRIO`, `BLK_WBT`, `BLK_WBT_MQ`: prove a real resource producer or block queue responds. Empty generic controller files alone are not resource-enforcement proof. |
| Dynamic diagnostics | `DYNAMIC_DEBUG`, `IKHEADERS`, `DETECT_HUNG_TASK`: query/use the real control file, inspect matching exported headers, and provoke/recover a deliberately blocked guest task. Keep normal steady state free of native printf and do not enable destructive panic policy. |
| Legacy sysfs syscall | `SYSFS_SYSCALL`: exercise the x86-64 ABI's filesystem-type queries and errors. This does not control sysfs mounts or `/sys`. |

### A4. Filesystem security, formats and network filesystems

Storage owner: CoreSkeleton for guest VFS/lifecycle; HostOps for block/backend integration. All compression formats required by Ubuntu squashfs and EROFS are already enabled.

| Missing surface/symbols | Required guest behavior |
|---|---|
| `FS_ENCRYPTION`, `FS_ENCRYPTION_ALGS` and CTS/XTS crypto dependencies | Real fscrypt policy/key ioctls on a controlled ext4 image, correct unlocked contents, locked access denial, rename and remount behavior. |
| `FS_VERITY`, `FS_VERITY_BUILTIN_SIGNATURES` and system-data-verification dependencies | Enable/measure/read verity metadata, reject altered data and test signature trust explicitly. No assumed Canonical/host trust roots. |
| `XFS_QUOTA`, `XFS_RT`, `QFMT_V1`, `TMPFS_QUOTA` | Exercise actual quota enforcement/administration, XFS realtime allocation on a supplied extra block image, legacy quota files and tmpfs quota mount options. |
| `UNICODE`, eCryptfs (`ECRYPT_FS`, `ECRYPT_FS_MESSAGING`) | Validate ext4 casefold name behavior and eCryptfs mounts/key messaging, not just configuration visibility. |
| Squashfs per-mount decompressor selection: `SQUASHFS_CHOICE_DECOMP_BY_MOUNT`, `SQUASHFS_MOUNT_DECOMP_THREADS` | Mount/use supported decompression modes and `threads=` options. Single-CPU performance is measured rather than inferred from a feature bit. |
| Local/image formats: `REISERFS_FS`, `JFS_FS`, `NILFS2_FS`, `F2FS_FS` plus xattr/ACL/security/compression options, `BCACHEFS_FS`, `ISO9660_FS/JOLIET/ZISOFS`, `UDF_FS`, `MSDOS_FS`, `EXFAT_FS`, `NTFS3_FS` plus its compression/ACL options | Mount controlled images and check each implementation's supported read/write/metadata operations, corruption/error handling and unmount. Reiserfs is deprecated and bcachefs experimental; enablement requires explicit risk review, not omission from the inventory. `NTFS_FS` is a compatibility selector for NTFS3 in the pinned source, not another driver. |
| Additional image formats: `ADFS_FS`, `AFFS_FS`, `HFS_FS`, `HFSPLUS_FS`, `BEFS_FS`, `BFS_FS`, `EFS_FS`, `CRAMFS`, `VXFS_FS`, `MINIX_FS`, `OMFS_FS`, `HPFS_FS`, `QNX4FS_FS`, `QNX6FS_FS`, `ROMFS_FS`, `SYSV_FS`, `UFS_FS` | Use block-backed fixtures and test documented format semantics. Read-only implementations must remain read-only; no promise of write support absent upstream. Physical historical hardware is not required to test an image format. |
| Cluster filesystems: `GFS2_FS` with optional DLM, `OCFS2_FS` with O2CB/userspace stacks | First prove GFS2's real local/nolock mode. Cluster modes require their userspace peers, configfs/DLM/network dependencies and an actual multi-peer fixture. Those fixtures are prerequisites, not substitutes with a local mount. |
| Network filesystems: `NFS_FS` with Ubuntu v2/v3/v4/ACL/v4.1/v4.2/pNFS selections, `NFSD`, `CIFS`, `SMB_SERVER`, `CEPH_FS`, `CODA_FS`, `AFS_FS`, `ORANGEFS_FS`, `9P_FS/NET_9P` | Use controlled real servers/clients and exercise mounts, read/write, locking/credentials, reconnect and teardown. 9P fd/socket transport is software; virtio/RDMA/Xen transports require B backends. SMB-direct/RDMA is not a prerequisite for ordinary TCP SMB. |
| Persistent network caching: `NETFS_SUPPORT`, `FSCACHE`, `CACHEFILES` | Demonstrate a real network filesystem cache hit/miss/invalidation path and cachefiles-daemon ownership. `SMBFS` is a derived aggregate, not a second SMB implementation. |

FUSE, CUSE, overlayfs, ext4/XFS/btrfs ACLs, tmpfs ACL/xattrs and EROFS xattr/ACL/security are already configured. Their runtime semantics still need application-specific tests, but they must not be reported as absent options.

### A5. Remaining software network protocols and diagnostics

After the container/boot-critical datapaths, qualify these as grouped protocols with real peer traffic, socket/ioctl/netlink behavior and teardown:

- Socket diagnostics: `PACKET_DIAG`, `UNIX_DIAG`, `NETLINK_DIAG`, `INET_UDP_DIAG`, `INET_RAW_DIAG`, `INET_DIAG_DESTROY`; TCP diagnostics already exist. Exercise enumeration and authorized/unauthorized destruction.
- Software kTLS (`TLS`); native IPsec control (`XFRM_USER`, `NET_KEY`, `XFRM_INTERFACE`) and IPv4/IPv6 AH/ESP/IPCOMP transforms. Test encryption/decryption against a peer. Device offload is B.
- Multipath TCP (`MPTCP`, `MPTCP_IPV6`, `INET_MPTCP_DIAG`), TCP AO/MD5 (`TCP_AO`, `TCP_MD5SIG`), SYN cookies (`SYN_COOKIES`) and additional `TCP_CONG_*` HSTCP/HYBLA/VEGAS/NV/SCALABLE/LP/VENO/YEAH/ILLINOIS/DCTCP/CDG algorithms. Prove protocol effects, selected algorithms and sysctls; BIC/CUBIC/WESTWOOD/HTCP/BBR already exist.
- Multicast routing (`IP_MROUTE`, `IPV6_MROUTE`), IPv6 router preference/source routing (`IPV6_ROUTER_PREF`, `IPV6_SUBTREES`), SRv6/IOAM6 (`IPV6_SEG6_LWTUNNEL/HMAC/BPF`, `IPV6_IOAM6_LWTUNNEL`, `LWTUNNEL`). Multicast reception is already available.
- DCCP/SCTP/RDS-TCP/TIPC/RxRPC/KCM (`IP_DCCP`, `IP_SCTP`, `RDS`, `TIPC`, `AF_RXRPC`, `AF_KCM`), with corresponding usable diagnostics. RDMA transports are B.
- Software link aggregation/overlays: `BONDING`, `NET_TEAM`, `VXLAN`, `GENEVE`, `BAREUDP`, `GTP`, `AMT`, `MACSEC`, `WIREGUARD`, `NET_IPIP`, `NET_IPGRE_DEMUX/NET_IPGRE`, `NET_IPVTI`, `NET_FOU/NET_FOU_IP_TUNNELS`, `IPV6_TUNNEL/VTI/GRE/FOU/FOU_TUNNEL`, `IPV6_SIT_6RD`, `L2TP/L2TP_V3/L2TP_IP/L2TP_ETH`, `MPLS/MPLS_ROUTING/MPLS_IPTUNNEL`, `NET_NSH`, `BATMAN_ADV`, `HSR`. Supply the required lower links/control-plane peer rather than claiming hardware is intrinsic to all of them.
- PPP families (`PPP`, `PPPOE`, `PPPOL2TP`) and `SLIP`: packet-backed variants are A candidates; serial/TTY-dependent modes require an actual usable TTY backend and move to B if missing.
- Virtual CAN (`CAN`, `CAN_VCAN`, `CAN_VXCAN`), isolated from physical CAN hardware support.
- IPVS (`IP_VS` and Ubuntu-selected protocols/schedulers), Open vSwitch (`OPENVSWITCH` and GRE/VXLAN/GENEVE integrations): userspace control software must drive a real kernel datapath.
- `IP_FIB_TRIE_STATS`: prove the additional counters, not the false claim that all of `fib_triestat` was absent.

### A6. Additional security/key mechanisms and default differences

- `WATCH_QUEUE`, `KEY_NOTIFICATIONS`: notification-pipe and `KEYCTL_WATCH_KEY` events, overflow/close and credential checks.
- `ENCRYPTED_KEYS`, `USER_DECRYPTED_DATA`, `KEY_DH_OPERATIONS`, `ASYMMETRIC_KEY_TYPE`, `ASYMMETRIC_PUBLIC_KEY_SUBTYPE`: real key creation/derivation/verification/revocation operations with correct permissions. Encrypted keys can use an ordinary user key as master; a TPM is not inherently required.
- Generic trust/revocation keyring mechanisms (`SYSTEM_TRUSTED_KEYRING`, `SECONDARY_TRUSTED_KEYRING`, `SYSTEM_BLACKLIST_KEYRING`, `SYSTEM_REVOCATION_LIST`) require explicit guest trust policy. Do not copy certificate payloads and call them host attestation.
- Alternative compiled LSM capabilities (`SECURITY_SELINUX`, `SECURITY_SMACK`, `SECURITY_TOMOYO`, `SECURITY_LOCKDOWN_LSM`) and integrity mechanisms (`INTEGRITY`, `IMA`, `IMA_APPRAISE`, `EVM`) are software A candidates with their dependencies. Keep Ubuntu's default active-LSM policy distinct from alternatives; actually measure/appraise/deny controlled files and validate labels. TPM/PCR/secure-boot-backed trust requires B.
- Defaults, not missing implementations: `TMPFS_INODE64`, `OVERLAY_FS_XINO_AUTO`, `NLS_DEFAULT` (Ubuntu utf8 versus LKL iso8859-1), `SECURITY_DMESG_RESTRICT`. Verify option overrides and access-control/default behavior before adopting the Ubuntu default. `NLS_UTF8` already exists.
- An Ubuntu-specific `SECURITY_PERF_EVENTS_RESTRICT` symbol is not blindly copied into upstream 6.12: compare actual `perf_event_paranoid` semantics when the B perf port exists.

## B: concrete integration work and owners

| Surface | Missing mechanism / required work | Integration owner |
|---|---|---|
| Kernel usermode helpers, including pipe core dumps | Correct managed-mm uaccess before ELF loading; convert kernel-created helper into a real native endpoint; preserve credentials/ns/files/exec/completion/wait semantics. The first raw padzero failure is observed; later execution remains to be proved. | Contract (core vec/proc and current fix), CoreSkeleton (kernel lifecycle) |
| RSEQ (`RSEQ`, `HAVE_RSEQ`) and RSEQ/sync-core membarrier operations | Define the virtual CPU, native execution/deschedule/migration/return-to-user abort points and memory ordering. Merely calling disabled rseq hooks is not support. Preserve basic existing MEMBARRIER. | Contract + CoreSkeleton, HostOps for native scheduling hooks |
| Secret memory (`SECRETMEM`, `ARCH_HAS_SET_DIRECT_MAP`) | A genuine no-unintended-alias/direct-map isolation implementation for LKL pages and native projections. Ordinary memfd is not a substitute. | HostOps + Contract (mm) |
| Soft dirty and enhanced userfaultfd WP/minor capabilities (`MEM_SOFT_DIRTY`, architecture helpers) | PTE/software dirty state, native protection/fault forwarding and consistent clear_refs/pagemap/notification semantics. Basic userfaultfd is tested in A first. | HostOps + Contract (mm/uaccess) |
| Hardware-young-dependent MGLRU walks | Native accessed/young propagation to authoritative Linux PTEs; generic MGLRU without that facility is an A candidate. | HostOps |
| HugeTLB/hugepage cgroups (`HUGETLBFS`, `HUGETLB_PAGE`, `CGROUP_HUGETLB`) and DAX | Huge-page allocation, mapping/demotion/accounting with LKL4KiB versus native16KiB granularity; DAX additionally needs a real safe device-memory backend and PTE-devmap/hotplug prerequisites. No direct host physical mappings. | HostOps + Contract (mm) |
| perf software events and cgroup perf (`PERF_EVENTS`, `HAVE_PERF_EVENTS`, `CGROUP_PERF`) | Architecture event/scheduling/clock hooks covering native user execution, not only time spent holding the Linux lease. Hardware PMU access needs a separate mediated backend. | CoreSkeleton + HostOps |
| BPF JIT, BPF events/LSM and tracing probes (`BPF_JIT*`, `BPF_EVENTS`, `BPF_LSM`, KPROBES/UPROBES and events) | Appropriate LKL architecture code generation/trampolines/register access and safe executable-memory lifecycle; preserve the existing interpreter and verifier. UP-only/no-UPROBES is a current architecture restriction, not proof these APIs are unnecessary. | CoreSkeleton + Contract, HostOps for executable memory |
| Function/user/synthetic/histogram tracing (`FUNCTION_TRACER`, `USER_EVENTS`, `SYNTH_EVENTS`, `HIST_TRIGGERS`) | Architecture register/return-site and NMI-safe atomic prerequisites; tracefs consumer ABI, overflow and native-user event coverage. | CoreSkeleton + Contract |
| Syscall/path audit (`AUDITSYSCALL`, `HAVE_ARCH_AUDITSYSCALL`) | Complete x86-64 audit classification/context hooks and correct fast-path refusal when audit applies. AUDIT alone and compiled-out entry calls are insufficient. | Contract + CoreSkeleton |
| BTF (`DEBUG_INFO_BTF`) | Install/record compatible pahole, generate and retain matching BTF through the lkl.o/PIC-blob build, and prove `/sys/kernel/btf/vmlinux` describes this image. Current PAHOLE_VERSION0 is a build prerequisite gap, not missing CPU hardware. | BlobBuild |
| Utilization clamps (`UCLAMP_TASK`, `UCLAMP_TASK_GROUP`) | Resolve schedutil/cpufreq dependencies and define enforcement for native user execution; test attributes and cgroup/sysctl behavior, not empty controls. | CoreSkeleton + HostOps |
| AF_XDP (`XDP_SOCKETS`, diagnostics) | Software family is an A compile candidate; actual copy-mode or zero-copy requires compatible net-device/XDP ownership and frame lifetime. Do not advertise zero-copy from a flag. | CoreSkeleton + HostOps |
| AF_VSOCK (`VSOCKETS` and transports) | Loopback is a software A candidate; host communication requires an explicit compatible transport/backend and isolation boundary. | CoreSkeleton + HostOps |
| virtio-fs, zoned storage, pstore | Supply and qualify virtio-fs host service, zoned-device behavior, or persistent backend respectively. Their filesystem frontend is not the missing backend. | HostOps + CoreSkeleton |
| RDMA/SMC, SMB-direct and trusted-key hardware backends | Supply actual transport/device-memory/TPM-or-other-trust operations or a clearly identified guest virtual backend; test its security claims. Ordinary TCP SMB/RDS remains A. | HostOps + CoreSkeleton |
| Serial PPP/SLIP and physical network devices | Usable TTY/physical device mediation with correct ioctl/interrupt/DMA semantics; do not mistake all software virtual links for hardware drivers. | HostOps + CoreSkeleton |
| Magic SysRq (`MAGIC_SYSRQ`) | Audit and adapt every advertised operation to the guest domain, including panic/reboot/dump behavior. Prove containment rather than exposing a potentially host-affecting handler or silently dropping commands. | CoreSkeleton + HostOps |
| General i386 ABI, legacy i386 signal-mask calls, `XFRM_USER_COMPAT` | K8 compat sysent/ELF32/register/structure port. Current special Wine int0x80 entries are not a general32bit Linux ABI. | Contract + CoreSkeleton |
| Linux module loading | Trusted module relocation/symbol/executable-memory/lifetime design consistent with one-core-image closure and native host isolation. Ubuntu binary modules cannot be loaded into this LKL. Built-ins are the present path for A batches. | BlobBuild + CoreSkeleton + HostOps |
| Guest-only virtual firmware/topology/PMU interfaces | Define a guest backend and authority model before exposing firmware variables, multiple NUMA/CPU nodes or counters; never proxy raw host resources by accident. | HostOps + CoreSkeleton |

Any A guest failure exposing these mechanisms is moved into this table with the exact failing artifact and its owner before the batch is declared complete.

### Syscall tracing

The PS5 and FreeBSD cores provide `events/syscalls` and `events/raw_syscalls`
under tracefs. Named events use the external x86-64 syscall table, not the
LKL host-call ABI. Use raw events for IA32, whose syscall numbers and argument
registers differ. With no subscribers, external-user syscalls only test the
syscall-work bit; lease-free vector fast paths already test the same bit and
fall back to the normal entry while syscall tracing is active.

For example, as guest root in `/sys/kernel/tracing`:

```sh
echo 'ret == -11' > events/syscalls/sys_exit_futex/filter
echo 1 > events/syscalls/sys_exit_futex/enable
# Run the workload, then read trace or trace_pipe.
```

The pinned Linux tree has no separate `events/futex` tracepoint group. Use
`sys_enter_futex` and `sys_exit_futex` for operation and return-value filters.

Kprobes and uprobes remain off. On PS5 the 16 MiB SMP code region is mapped
RX without a writable text alias, and the core's `pcb_onfault` recovery does
not receive supervisor breakpoints. Neither patching RX text nor routing a
breakpoint through the guest's user signal hook would work.

FreeBSD's executable loader allocation is writable, but that is only the
text-patching half of kprobes. The native DTrace `dtrace_invop` dispatcher
walks its subscriber list without locking; `dtrace_invop_remove` frees the
unlinked entry immediately. An unloadable loader cannot safely unregister
that callback while another CPU could be handling a host DTrace breakpoint.
See FreeBSD 14.4's [invop implementation][freebsd-invop].

One FreeBSD option is an aligned, compiler-reserved function-entry slot and
an atomic text patch to call an LKL register-saving trampoline. It would
support entry probes without a native exception hook, but not arbitrary
instruction offsets or return probes. It would still need a writable alias,
instruction-cache synchronization and safe reset/teardown; that does not
solve PS5's RX-only placement. Uprobes need native-user breakpoint routing
and instruction displacement, separate from kernel probes. These tracefs
events do not require `PERF_EVENTS` or expose host PMU access.

[freebsd-invop]: https://github.com/freebsd/freebsd-src/blob/releng/14.4/sys/cddl/dev/dtrace/amd64/dtrace_subr.c#L65-L122

## C: current architectural/isolation decisions, not blanket exclusions

| Exact surface | Why the unmodified Ubuntu option/interface cannot simply be enabled here | Route for compatible behavior |
|---|---|---|
| SMP-only cpusets/proc cpuset, RPS/XPS/flow-limit, SMT core scheduling | LKL is deliberately UP with one authoritative Linux CPU lease/current/interrupt state. Enabling SMP-dependent interfaces without implementing additional virtual CPUs creates a false topology and invalid scheduling/accounting assumptions. Absence matches an actual UP Linux machine, not a claim that cpusets are unimportant. | A virtual-SMP/topology redesign is B; until then preserve honest single-CPU behavior. |
| Raw host `/dev/mem`, PFNMAP and unfiltered host-kernel `/proc/kcore`/vmcore | Guest Linux has authority over its own pages, not FreeBSD physical memory or arbitrary kernel VA. Opaque frame handles and STRICT_DEVMEM are deliberate boundaries. A generic host-memory dump/mapping would cross that boundary. | A filtered guest-only core/memory interface requires a B design; existing Linux process core files and typed core snapshots are separate, supported mechanisms. |
| Direct host EFI variables/secure-boot/MOK/TPM trust, PCI/MMIO and PMU programming | The native kernel owns hardware/firmware and its trust policy. LKL was not booted as that firmware's Linux kernel and has no authority to program host devices/counters or present Canonical certificates as host attestation. | Explicit guest virtual backends or authorized native adapters are B, with per-operation isolation and capability tests. |
| Legacy-only syscall numbers absent from x86-64 | SGETMASK/SSETMASK-style i386 ABI calls are not part of the declared native x86-64 syscall ABI. Enabling a generic symbol does not create the correct compat entry/argument ABI. | General compat execution belongs to the B/K8 port; modern native signal-mask APIs already exist. |
| Native hardware offload advertised without a device/backend | A software virtio/host-relay datapath cannot truthfully advertise unsupported NIC queues, timestamp, DAX, zero-copy or RDMA guarantees. Fabricating success would violate semantics and page ownership. | Keep software paths in A where supported; add actual backend capabilities and tests in B before advertising them. |

There is no C decision to omit AppArmor, Landlock, fanotify, container networking, ordinary network filesystems or uncommon image filesystems merely because current tests do not need them.

## HZ: measured decision after v16.2

The v16.2 fragment asked for 1000 while the promptless effective value was 100; Ubuntu generic uses 1000. The v16.3 LKL kernel-mode menu is selectable. Native comparison has measured both choices; 100 remains the shipped baseline until the timings and Ubuntu behavior are reviewed. This is an effective-policy decision, not evidence that POSIX/high-resolution timers are absent.

BlobBuild owns the v16.3 experiment:

1. Keep HZ genuinely selectable in `arch/lkl/Kconfig` for kernel mode while preserving the non-kernel library default of 100. Keep the decision separate from unrelated parity flags.
2. Build two production blobs from the same frozen source/toolchain/native SDK, differing only in effective HZ100 versus1000 and derived tick constants. Record both complete effective configs, cache/source/blob hashes and closure results. Do not compare binaries with unrelated ongoing changes.
3. On each native tier, alternate both variants on fresh equivalent VMs/root images with identical vCPU/RAM/backend resources, boot flags, stock services and workload. Keep NO_HZ_IDLE and instrumentation identical. Record warmup and repeated trials, not a single selected run.
4. Collect tick-origin CPU-lease acquisitions and total/maximum hold time, idle timer/IRQ/host wakeups, and IRQ/busy versus true-idle wall time. Use the existing typed accounting where sufficient; any missing attribution needs a default-off diagnostic producer and owner review, not guessed tick counts.
5. Run the unchanged `lease_wait_latency`, `wake_stress` and `getppid` benchmarks with their actual sample sizes. Report p50/p90/p99/tails and whole-run counts; include systemd startup and idle/steady-state workload cost so a microbenchmark does not justify a regression.
6. Publish per-tier/per-variant raw artifacts and a comparison with tick lease ns/s, idle wakeups/s, lease-wait latency, wake-stress throughput/latency and getppid percentiles. Verify HALT/RESET/unload and zero outstanding native allocations after every trial.
7. Choose the shipped HZ only after these numbers and Ubuntu timing behavior are reviewed. If HZ1000 is selected, enforce the integer effective value in build/host policy as well as the boolean facilities; merely retaining CONFIG_HZ_1000 text in an unsupported fragment is not a check.

Eight accepted native 11.4/14.4 HZ comparison trials (two fresh VMs per tier/variant) have been measured after both the cross-CPU TSC-skew and vDSO fractional-rebase corrections. The comparison and per-trial exit statuses are `artifacts/parity-a1-hzbothfix-native-comparison-slot4.json` and `artifacts/parity-a1-hzbothfix-slot4-trials.json`; policy is unchanged from 100.

The v16.3 core exposes the existing per-softirq and per-hardirq TSC
counts/sums/maxima, IRQ-exit and deferred-IRQ totals, and host clockevent
arm/callout/run counts through `lklctl snapshot irq-timer`. Snapshot kind
11 is read-only and returns zero while the core is not RUNNING. Its
producers already run in v16.2; the new path adds no event-side writes,
allocations, logging, or timer scheduling. Count deltas between snapshots
for each equivalent workload and use the CPU-acct lease counter alongside
them; this does not itself choose a shipped HZ.

The v16.3 measurement runner, `scripts/core-guest-checks.sh --parity-a1
--hz-measure SLOT TIER BLOB`, records the complete A1 verdict and a separate
`hz-measure/measurement.json` per unique run directory. It brackets a ten-second
warm idle interval and the unchanged K6 `getppid` (200,000 calls),
`lease_wait_latency 10 4 100000` and `wake_stress 60 2 0xff 1000`
workloads with native `snapshot cpu` and `snapshot irq-timer` readings.
The raw records retain every SSH command exit, guest binary digest and
benchmark output; the CPU-accounting IRQ hold-kind is index 3 and TIMER
softirq is index 1. High-water marks remain raw before/after values, not
subtracted interval maxima. Repeat each tier/variant on fresh VMs before
making a policy decision; a single interval is not a comparative result.

For a frozen ABI while the live loader evolves, pass the blob's corresponding
`--native-source build/blobbuild-v163-hzbothfix-hz100-kabi10/src` (or
`...hz1000-kabi10/src`) to copy its matching loader/controller into a private
worktree; the blob's sibling bundle supplies its own ABI.

After at least two fresh trials for each of the four tier/HZ pairs,
`scripts/parity-hz-compare.py --output UNIQUE.json TRIAL_DIR...` checks the
exact blob identities and complete guest inventories, then records every
raw trial plus per-tier medians for IRQ-lease time, host timer callbacks,
guest timer softirqs, wake throughput/tails and getppid/lease latencies.
It refuses an incomplete comparison instead of selecting an HZ.

The accepted HZ100 and HZ1000 production-packed blobs are built from frozen
sources differing only in `config/lkl-systemd.config`; their effective kernel
configs differ only in `CONFIG_HZ_100`, `CONFIG_HZ_1000` and `CONFIG_HZ`. Both
packed headers report KABI 10 and flags 0; closure and all 135 required
options pass. The source/config/cache/blob identities and verified archives
are in `artifacts/parity-a1-hzbothfix-variant-builds.json`. Earlier clamp-only
blobs and trials do not enter the comparison: both variants include the
cross-CPU TSC delta guards and no-rebase calibrated vDSO line. Each accepted
variant separately passed more than 15 million monotonic-clock samples with
zero >1 s jumps and an eight-mode wake test with zero lost wakes or >1 s
stalls (`artifacts/blobbuild2-hzboth-proof-hz1000-long-20261114T0322Z/proof.json`,
`artifacts/blobbuild2-hzboth-proof-hz100-20261114T0310Z/proof.json`).

The same two blob SHAs independently passed all four `clk_bracket` clocks at
boot and after ten minutes, plus boot and post-soak `timeout_early` with zero
early timeouts (`artifacts/contract-vdso/hz1000-both/proof.out`,
`artifacts/contract-vdso/hz100-both/proof.out`).

The eight accepted A1 native trials all passed the 49+3+4 guest-check
inventory and all four timing phases, with HALT, unload and slot reset
successful each time. On 11.4, median idle timer callouts rose from
120.10/s at HZ100 to 1130.84/s at HZ1000, while lease-wait p99 fell from
11.95 to 4.81 ms; on 14.4 they rose from 122.15 to 1168.54/s and fell
from 11.69 to 4.67 ms. Full p50/p90/p99 tails, IRQ-lease occupancy,
wake throughput and raw trial paths are in the comparison receipt and
`docs/KERNEL_LKL_TIMING_QUANTA.md` §3.1. No HZ policy has been selected.

With `LKL_HOST_FREEBSD_KERNEL=n`, the same source's `olddefconfig`
retains `CONFIG_HZ=100`. The variant/config hashes and the actual
three-line diff are recorded in
`artifacts/parity-hz-config-variants-host.json`.

## Coverage, non-gaps and completion accounting

Already configured, not missing: SYSVIPC, POSIX mqueues, CROSS_MEMORY_ATTACH/process_vm, POSIX/high-resolution timers, futex/PI, epoll/signalfd/timerfd/eventfd, AIO/io_uring, advice syscalls, KCMP, base membarrier, native namespaces including time namespaces, seccomp/filter, taskstats/delay/xacct/I/O accounting, PSI, ordinary/persistent keyrings, BPF syscall/cgroup interpreter paths, main cgroup-v2 memory/CPU/PID/device facilities, FUSE/CUSE/overlay and the filesystem ACL/xattr/compression features identified above. This is configuration evidence, not exhaustive runtime certification. Pidfd has no established missing CONFIG_PIDFD switch in this audit.

The audit covers the named software process/proc/sysctl/security/filesystem/network surfaces, not every Ubuntu hardware-driver identifier or every ioctl behavior. Physical device families require a concrete B backend inventory; they are not erased from scope. Derived symbols such as SMBFS/NET_HANDSHAKE and internal EROFS worker choices are attached to their parent capability, not counted as separate missing APIs. DAMON, RT_GROUP_SCHED and BLK_CGROUP_IOLATENCY were disabled in Ubuntu too and are not differences to restore.

For each accepted batch, update the required effective policy, host regression coverage, guest checks and this classification with actual evidence. Preserve failed attempts and distinguish compile-only feasibility, runtime success, backend absence and architectural policy. The criterion is working Ubuntu semantics without guest workarounds, while retaining native host isolation.

## First parity batch

The A1 policy pins the Ubuntu active-LSM string as well as the selected
feature booleans. Bare required-option names mean `=y`; an explicit
`CONFIG_X=value` requires that exact effective value. The kernel cache key
includes this policy, preventing an old cached build from evading a changed
requirement. SafeSetID is compiled but is not active in Ubuntu's default list;
it uses a separate, explicitly recorded `lsm=` qualification boot. Lockdown
and integrity names in the active list do not by themselves enable their
later A6 capabilities.

With the matching blob and sibling bundle on an exclusively assigned slot,
run `scripts/core-guest-checks.sh --parity-a1 SLOT TIER /absolute/blob/path`
and `scripts/core-guest-checks.sh --parity-safesetid SLOT TIER /absolute/blob/path`
on each of the 14.4 and 11.4 tiers, down/resetting between runs. The runner
uploads owned fixture helpers and requires K5, successful SSH transport and
cleanup, and a complete guest inventory. A1 runs baseline checks plus
AppArmor/Landlock/Yama and fanotify/anonymous-VMA-name/process-connector/
configfs. The alternate boot checks baseline plus SafeSetID UID/GID
enforcement. Missing, duplicate, skipped, failed, or inconsistent checks
are not accepted.

On the smaps-fixed HZ100 candidate, default-list A1 guest content passed on
both native tiers: 49 baseline, three security and four event checks each.
The 11.4 full runner, native K5 cleanup and slot reset exited zero
(`artifacts/parity-a1-smaps-native11-closure.json`). On 14.4, content and
network/package passed but HALT returned EBUSY with the idle swapper holding
the CPU lease; unload and reset succeeded, so the full runner exited one
(`artifacts/parity-a1-smaps-native14-closure.json`). That cleanup bug is
separate from the guest-content verdict and remains with HostOps.
SafeSetID's alternate-list run on this rebuilt candidate still needs its
own native checks; an earlier candidate's SafeSetID evidence does not
transfer to these exact blob bytes.

The guest runner mounts securityfs only if absent and unmounts only an owned
mount. The configfs client is a dynamic netconsole target, never enabled to
transmit console data. Connector subscriptions are explicitly removed after
senders terminate. Host regressions cover orchestration and failure
accounting but are not guest enforcement evidence.

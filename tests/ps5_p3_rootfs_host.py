#!/usr/bin/env python3
"""Host test of the P3 root image tool (tools/ps5-p3-rootfs.py) and of the two freestanding init ELFs.

Builds the images into build/ps5core-p3/ and checks: e2fsck -fn clean, /sbin/init is byte-identical to the compiled static ELF (EXEC, no
INTERP, no dynamic section, < 8 KiB), directory modes, size a multiple of 512, two builds give the same sha256, the --init faults image.
Then it RUNS p3_init and p3_faults natively, only inside `unshare --user --map-root-user --pid --fork` (a new PID namespace: the program
is its init, so getpid()==1, and reboot(POWER_OFF) only ends that namespace's init; it never reaches the host).  Never run as real root
(refused), skipped with a message if the unshare probe fails.  Exit status 0 = all checks passed.
"""
import os
import re
import subprocess
import sys
import time
from pathlib import Path

ROOT = Path(__file__).resolve().parents[1]
OUT = ROOT / 'build/ps5core-p3'
TOOL = ROOT / 'tools/ps5-p3-rootfs.py'
failures = []


def check(cond, msg):
    print(('ok   ' if cond else 'FAIL ') + msg)
    if not cond:
        failures.append(msg)


def sh(cmd, **kw):
    return subprocess.run(cmd, capture_output=True, text=True, **kw)


def build(extra):
    r = sh(['nice', '-n', '19', sys.executable, str(TOOL), *extra])
    check(r.returncode == 0, 'tool %s exits 0' % ' '.join(extra))
    if r.returncode != 0:
        print(r.stdout + r.stderr)
        return None
    m = re.search(r'^image (\S+) init=(\S+) size=(\d+) sha256=([0-9a-f]{64})$', r.stdout, re.M)
    check(m is not None, 'tool prints the image line')
    return (Path(m.group(1)), int(m.group(3)), m.group(4)) if m else None


def elf_checks(path):
    h = sh(['readelf', '-h', str(path)]).stdout
    l = sh(['readelf', '-lW', str(path)]).stdout
    d = sh(['readelf', '-d', str(path)])
    check('Type:' in h and 'EXEC (Executable file)' in h, '%s is ET_EXEC' % path.name)
    check('INTERP' not in l and 'DYNAMIC' not in l, '%s has no INTERP/DYNAMIC segment' % path.name)
    check('There is no dynamic section' in d.stdout + d.stderr and 'NEEDED' not in d.stdout, '%s: readelf -d shows no dynamic section / NEEDED' % path.name)
    check(path.stat().st_size < 8192, '%s is < 8 KiB (%d bytes)' % (path.name, path.stat().st_size))


def image_checks(img, size, init_elf):
    fsck = sh(['e2fsck', '-fn', str(img)])
    check(fsck.returncode == 0, 'e2fsck -fn clean: ' + img.name)
    check(size % 512 == 0 and size == img.stat().st_size, 'image size %d is a multiple of 512' % size)
    dump = OUT / (img.name + '.init.dump')
    if dump.exists():
        dump.unlink()
    sh(['debugfs', '-R', 'dump /sbin/init %s' % dump, str(img)])
    check(dump.exists() and dump.read_bytes() == init_elf.read_bytes(), '/sbin/init in %s equals %s' % (img.name, init_elf.name))
    elf_checks(dump)
    dump.unlink()
    root_ls = sh(['debugfs', '-R', 'ls -l /', str(img)]).stdout
    for name, mode in (('dev', '40755'), ('proc', '40555'), ('sys', '40555'), ('tmp', '41777'), ('run', '40755'), ('root', '40700'), ('mnt', '40755'), ('sbin', '40755')):
        check(re.search(r'\s%s\s+\(2\)\s+0\s+0\s.*\s%s\s*$' % (mode, name), root_ls, re.M) is not None, '/%s is %s owner 0:0' % (name, mode))
    sbin_ls = sh(['debugfs', '-R', 'ls -l /sbin', str(img)]).stdout
    check(re.search(r'\s100755\s+\(1\)\s+0\s+0\s+\d+\s.*\sinit\s*$', sbin_ls, re.M) is not None, '/sbin/init is 100755 0:0')
    label = sh(['dumpe2fs', '-h', str(img)]).stdout
    check('Filesystem volume name:   PS5P3' in label, 'label PS5P3')
    check('has_journal' not in label, 'no journal')

def spawn_image_checks(img, hello_elf):
    dump = OUT / (img.name + '.hello.dump')
    if dump.exists():
        dump.unlink()
    r = sh(['debugfs', '-R', 'dump /sbin/p3_hello %s' % dump, str(img)])
    check(r.returncode == 0 and dump.exists() and dump.read_bytes() == hello_elf.read_bytes(),
          '/sbin/p3_hello in %s equals %s' % (img.name, hello_elf.name))
    if dump.exists():
        elf_checks(dump)
        dump.unlink()
    sbin_ls = sh(['debugfs', '-R', 'ls -l /sbin', str(img)]).stdout
    check(re.search(r'\s100755\s+\(1\)\s+0\s+0\s+\d+\s.*\s+p3_hello\s*$', sbin_ls, re.M) is not None,
          '/sbin/p3_hello is 100755 0:0')


def run_native_hello(elf):
    tmp = OUT / 'host-tmp'
    tmp.mkdir(exist_ok=True)
    env = dict(os.environ, P3_TMPDIR=str(tmp))
    r = sh(['nice', '-n', '19', 'unshare', '--user', '--map-root-user', '--pid', '--fork', str(elf), 'proof'],
           env=env, timeout=30)
    check(r.returncode == 7, 'p3_hello exits 7 (got %d)' % r.returncode)
    check(r.stdout.splitlines() == ['P3S: hello argc=2 argv1=proof uid=0'], 'p3_hello prints greeting to stdout')
    check(r.stderr.splitlines() == ['P3S: hello argc=2 argv1=proof uid=0'], 'p3_hello prints greeting to stderr')
    check(not (tmp / 'p3_hello.txt').exists(), 'p3_hello removes its readback file')


def run_native(elf, expect):
    """Run elf as init of a fresh user+pid namespace; returns (returncode, stdout+stderr)."""
    tmp = OUT / 'host-tmp'
    tmp.mkdir(exist_ok=True)
    env = dict(os.environ, P3_TMPDIR=str(tmp), P3_HOST='1')   # P3_HOST: if reboot() ever returns, exit instead of sleeping for ever
    p = subprocess.Popen(['unshare', '--user', '--map-root-user', '--pid', '--fork', str(elf)], stdout=subprocess.PIPE, stderr=subprocess.STDOUT,
                         text=True, env=env, start_new_session=True)
    try:
        out, _ = p.communicate(timeout=30)
    except subprocess.TimeoutExpired:
        p.kill()                                          # exact pid; the namespace init dies with its unshare parent's pid-ns teardown
        out, _ = p.communicate()
        check(False, '%s finished within 30 s' % elf.name)
        return None, out
    lines = out.splitlines()
    missing = [x for x in expect if x not in lines]
    check(not missing, '%s output has every expected line%s' % (elf.name, (' (missing: %s)' % missing) if missing else ''))
    check(not any('FAIL(' in x and 'reboot' not in x for x in lines), '%s: no FAIL line (except reboot)' % elf.name)
    if any('reboot FAIL' in x for x in lines):
        print('note %s: reboot() returned an error in this namespace (%s); exit path via P3_HOST' % (elf.name, [x for x in lines if 'reboot' in x][0]))
        check(p.returncode == 0, '%s exits 0 after a failed reboot with P3_HOST=1' % elf.name)
    else:
        check(p.returncode in (-2, 130), '%s leaves through reboot(POWER_OFF): namespace init ended by SIGINT (rc %s)' % (elf.name, p.returncode))
    return p.returncode, out


def main():
    OUT.mkdir(parents=True, exist_ok=True)
    b1 = build([])
    if not b1:
        return 1
    time.sleep(1.2)
    b2 = build(['--image', 'root-b.img'])
    b3 = build(['--init', 'faults'])
    b4 = build(['--init', 'spawn'])
    b5 = build(['--init', 'spawn', '--image', 'root-spawn-b.img'])
    if not (b2 and b3 and b4 and b5):
        return 1
    img1, size1, sha1 = b1
    img2, size2, sha2 = b2
    img3, size3, sha3 = b3
    img4, size4, sha4 = b4
    img5, size5, sha5 = b5
    print('root.img         size=%d sha256=%s' % (size1, sha1))
    print('root-faults.img  size=%d sha256=%s' % (size3, sha3))
    print('root-spawn.img   size=%d sha256=%s' % (size4, sha4))
    check(sha1 == sha2 and size1 == size2, 'two builds give the same sha256 (%s)' % sha1[:16])
    check(sha1 != sha3, 'faults image differs from the init image')
    check(sha4 == sha5 and size4 == size5, 'two spawn builds give the same sha256 (%s)' % sha4[:16])
    check(sha4 != sha1, 'spawn image differs from init image')
    battery = build(['--init', 'battery', '--image', 'root-battery-hostcheck.img'])
    battery_copy = build(['--init', 'battery', '--image', 'root-battery-b.img'])
    if not (battery and battery_copy):
        return 1
    bat_img, bat_size, bat_sha = battery
    check(bat_size == 192 << 20, 'battery root image defaults to 192 MiB')
    check(bat_sha == battery_copy[2], 'two battery images byte-identical')
    check(all(sh(['sha256sum', str(p)]).stdout.split()[0] == original
              for p, original in ((img1, sha1), (img3, sha3), (img4, sha4))),
          'existing three root images stay byte-identical')
    battery_copy[0].unlink()
    check(sh(['e2fsck', '-fn', str(bat_img)]).returncode == 0, 'battery ext4 e2fsck clean')
    bat_ls = sh(['debugfs', '-R', 'ls -l /bat/bin', str(bat_img)]).stdout
    check('linux_cases' in bat_ls and 'p3_faults' in bat_ls and 'fault_runner' in bat_ls,
          'battery includes static helpers and fault fixture')
    bin_ls = sh(['debugfs', '-R', 'ls -l /bin', str(bat_img)]).stdout
    check('busybox' in bin_ls and 'sh' in bin_ls and 'timeout' in bin_ls,
          'battery includes static BusyBox and shell applets')
    for inside in ('bin/true', 'lib64/ld-linux-x86-64.so.2', 'lib/x86_64-linux-gnu/libc.so.6'):
        extracted = OUT / ('battery-' + inside.replace('/', '-') + '.dump')
        copied = OUT / 'stage-battery' / inside
        cmd = sh(['debugfs', '-R', 'dump /%s %s' % (inside, extracted), str(bat_img)])
        check(cmd.returncode == 0 and extracted.is_file() and extracted.read_bytes() == copied.read_bytes(),
              '/' + inside + ' in image matches pinned staged dynamic exec dependency')
        if extracted.is_file():
            extracted.unlink()
    init_dump = OUT / 'battery-init.dump'
    sh(['debugfs', '-R', 'dump /sbin/init %s' % init_dump, str(bat_img)])
    check(init_dump.is_file() and b'INTERP' not in sh(['readelf', '-lW', str(init_dump)]).stdout.encode(),
          'battery init is static ELF')
    init_dump.unlink()
    img5.unlink()
    img2.unlink()
    init_elf, faults_elf = OUT / 'p3_init', OUT / 'p3_faults'
    elf_checks(init_elf)
    elf_checks(faults_elf)
    spawn_init_elf, hello_elf = OUT / 'p3_spawn_init', OUT / 'p3_hello'
    elf_checks(spawn_init_elf)
    elf_checks(hello_elf)
    image_checks(img1, size1, init_elf)
    image_checks(img3, size3, faults_elf)
    image_checks(img4, size4, spawn_init_elf)
    spawn_image_checks(img4, hello_elf)
    print('p3_init   size=%d' % init_elf.stat().st_size)
    print('p3_faults size=%d' % faults_elf.stat().st_size)
    print('p3_spawn_init size=%d' % spawn_init_elf.stat().st_size)
    print('p3_hello      size=%d' % hello_elf.stat().st_size)

    if os.geteuid() == 0:
        print('skip native run: refusing to run the init programs as real root')
    else:
        probe = sh(['unshare', '--user', '--map-root-user', '--pid', '--fork', 'true'])
        if probe.returncode != 0:
            print('skip native run: unshare --user --map-root-user --pid --fork is not available here: ' + probe.stderr.strip())
        else:
            run_native(init_elf, ['P3: BEGIN', 'P3: getpid ok', 'P3: mmap ok', 'P3: mprotect ok', 'P3: munmap ok', 'P3: clock ok', 'P3: fork ok',
                                  'P3: tmpfile ok', 'P3: DONE'])
            _, fout = run_native(faults_elf, ['P3F: BEGIN', 'P3F: sigaction SIGSEGV ok', 'P3F: sigaction SIGBUS ok', 'P3F: sigaltstack ok',
                                              'P3F: segv_unmapped ok', 'P3F: segv_accerr ok', 'P3F: fpe_idiv0 ok', 'P3F: ill_ud2 ok',
                                              'P3F: trap_int3 ok', 'P3F: gp_noncanon ok', 'P3F: usr1_self ok', 'P3F: ss_noncanon ok',
                                              'P3F: single_step ok', 'P3F: x87_div0 ok', 'P3F: sse_div0 ok', 'P3F: sigbus_eof ok', 'P3F: DONE'])
            flines = fout.splitlines()
            check(any(re.fullmatch(r'P3F: int80 (ok|served eax=0x[0-9a-f]+)', x) for x in flines), 'p3_faults: int80 is ok (SIGSEGV) or served (documented)')
            check(any(re.fullmatch(r'P3F: SIGSEGV signo=11 code=1 addr=0x[0-9a-f]+ trapno=14 err=0x4 cr2=0x[0-9a-f]+ rip=0x[0-9a-f]+ resume=0x[0-9a-f]+', x) for x in flines),
                  'p3_faults: segv_unmapped handler line carries trapno=14 err=0x4 cr2')
            check(any(re.fullmatch(r'P3F: SIGFPE signo=8 code=3 addr=0x[0-9a-f]+ trapno=(16|19) err=0x[0-9a-f]+ cr2=0x[0-9a-f]+ rip=0x[0-9a-f]+ resume=0x[0-9a-f]+', x) for x in flines),
                  'p3_faults: x87/SSE handler lines carry code=3 and trapno 16/19')
            run_native_hello(hello_elf)
    if failures:
        print('FAILED: %d check(s)' % len(failures))
        return 1
    print('PASS')
    return 0


if __name__ == '__main__':
    sys.exit(main())

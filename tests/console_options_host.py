#!/usr/bin/env python3
"""The FreeBSD build of the core is the console's test build: it must take every option the console's build takes, or name it here as one only Sony's kernel can run.

Both builds' options are what the compiler sees: core/include/lkl_target.h preprocessed with the flags core/build/core.mk gives each build (the PS5 one with the release
recipe, ps5/release/core.env), and the make variables that choose the guest kernel, in both build profiles.  A difference that is not in CONSOLE_ONLY fails: give the test build the console's value
(core/include/lkl_target.h, or core/build/core.mk for the kernel side), or add it below with what of Sony's it needs."""
import os
from pathlib import Path
import re
import shlex
import subprocess
import unittest

ROOT = Path(__file__).resolve().parents[1]

LAYOUT = "the image and memory layout of Sony's kernel (16 KiB pages, its own blob container)"
ABI = "Sony's struct thread / proc layout, read from the firmware tables"
PMAP = "needs Sony's pmap, direct memory donated by the app, or its shared-memory objects"
RECORDER = "the console's recorder or stats lines (core/target/ps5), which read Sony's kernel"
PRIORITY = "Sony's scheduler priorities (core/target/ps5/ps5_pri.c)"
CONSOLE_ONLY = {
    # the target itself and its layout
    'LKL_TARGET_PS5': 'the target', 'LKL_TARGET_FREEBSD': 'the target', 'LKL_TARGET_ID': 'the target', 'PS5_CORE_STAGES': 'the PS5 blob container',
    'LKL_TARGET_BLOB_ALIGN': LAYOUT, 'LKL_TARGET_PMAP_GRANULE': LAYOUT, 'LKL_TARGET_KSTACK_UNIT': LAYOUT,
    'LKL_TARGET_KTHREAD_PAGES': LAYOUT + '; the same bytes on both', 'LKL_TARGET_WINDOW_NATIVE_PAGES': LAYOUT + '; the same bytes on both',
    'LKL_TARGET_PCB_RSP_OFF': ABI, 'LKL_TARGET_TDS_RUNNING': ABI, 'LKL_TARGET_TD_SCHED_PROBE': ABI, 'LKL_TARGET_TD_PRI_OFF': ABI, 'LKL_TARGET_TD_BASE_OFF': ABI,
    'LKL_TARGET_TD_CLASS_OFF': ABI, 'LKL_TARGET_TD_USER_OFF': ABI, 'LKL_TARGET_TD_SELCPU_OFF': ABI, 'LKL_PS5_I386': "Sony's descriptor tables",
    # Sony's memory
    'LKL_TARGET_RAM_DONATION': PMAP, 'LKL_TARGET_KMAP': PMAP, 'LKL_TARGET_PGOWN': PMAP + ' (the ledger of the donated pages)', 'LKL_TARGET_SHM_MAP_NOWAIT': PMAP,
    'LKL_TARGET_HOST_D0': "Sony's page counters and their sleepers",
    # Sony's process, boot and CPU rules
    'LKL_TARGET_ENDPOINT_CRED_FROM_BOOT': "Sony's credentials: the console's endpoints cannot take the BOOT caller's",
    'LKL_TARGET_REMOTE_XSTATE': "Sony's FPU save/restore is verified for the current thread only",
    'LKL_TARGET_BOOT_NEEDS_PREPARE': "Sony's app cannot create the kernel process from BOOT (scripts/core-prepared.py and tests/core_entry_host.py run PREPARE)",
    'LKL_TARGET_FIXED_CPU_SET': "Sony's CPU sets; the test build boots the same number of CPUs (tools/lklctl)",
    'LKL_TARGET_AMPR_DIAG': "Sony's memory controller", 'LKL_TARGET_G0_PROBE': "a probe of Sony's page tables",
    'LKL_PRI_BORN': PRIORITY, 'LKL_PRI_GUEST': PRIORITY, 'LKL_PRI_GUEST_RR': PRIORITY, 'LKL_PRI_CEILING': PRIORITY, 'LKL_PRI_HALT_BOOST': PRIORITY,
    'LKL_PRI_EPT_NAMES': PRIORITY,
    # what only the console's recorder reads
    'LKL_TARGET_LEASE_STACKS': RECORDER, 'LKL_TARGET_SMP_WATCHDOG_STATS': RECORDER, 'LKL_TARGET_STATS_PERIOD_NS': RECORDER, 'LKL_PF': RECORDER, 'LKL_TARGET_PF': RECORDER,
    'LKL_BOOT_LEDGER': RECORDER, 'LKL_TARGET_BOOT_LEDGER': RECORDER, 'LKL_GPU_TIMELINE': RECORDER, 'LKL_TARGET_GPU_TIMELINE': RECORDER, 'LKL_CENSUS': RECORDER,
    'LKL_TARGET_CENSUS': RECORDER, 'LKL_TARGET_PROF_MM': RECORDER, 'LKL_TARGET_PROF_SEMUP': RECORDER, 'LKL_TARGET_PROF_MEM': RECORDER, 'LKL_TARGET_PROF_BLK': RECORDER,
    'LKL_PROF_GROUPS': RECORDER + ': the release asks for 63, the test build has all but the sampler (16) and stack (32) groups',
    'LKL_TARGET_PROF_SAMPLER': RECORDER, 'LKL_TARGET_PROF_STACKS': RECORDER,
}
# make variables of core/build/core.mk that both builds must agree on (they choose the guest kernel)
MAKE_VARS = ('CORE_SMP', 'CORE_CONTAINERS', 'CORE_USBIP', 'CORE_PS5_KERNEL', 'CORE_THP', 'CORE_DIAG', 'CONSOLE_KCFLAGS')


def recipe(profile):
    """The release recipe's own values (sourced, as ps5/release/build-core.sh does)."""
    names = ('PS5_EXTRA_CFLAGS', 'KCFLAGS', 'CORE_SMP', 'CORE_CONTAINERS', 'CORE_USBIP', 'PS5_CORE_STAGES', 'LKL_CORE_TEST')
    script = '. ps5/release/core.env; ' + '; '.join(f'printf "%s\\0" "${name}"' for name in names)
    out = subprocess.run(['sh', '-c', script], cwd=ROOT, env={'PATH': os.environ['PATH'], 'INNEROS_PROFILE': profile}, check=True, capture_output=True, text=True).stdout
    return dict(zip(names, out.split('\0')), INNEROS_PROFILE=profile)


def make_values(variables):
    names = ('CORE_CFLAGS',) + MAKE_VARS
    target = 'console-options:\n\t@:' + ''.join(f'$(info {name}=$({name}))' for name in names)
    out = subprocess.run(['make', '-s', '--no-print-directory', '-f', 'core/build/core.mk', f'--eval={target}', 'console-options',
                          *(f'{key}={value}' for key, value in variables.items())], cwd=ROOT, check=True, capture_output=True, text=True,
                         env={'PATH': os.environ['PATH'], 'HOME': os.environ.get('HOME', '/')}).stdout
    return dict(line.split('=', 1) for line in out.splitlines() if '=' in line)


def value_of(name, macros):
    """What `#if name` and code see: macros expanded, integer expressions evaluated, an undefined macro 0."""
    text = macros.get(name, '0')
    for _ in range(8):
        text = re.sub(r'\bLKL_\w+\b', lambda m: macros.get(m[0], m[0]), text)
    try:
        return int(eval(re.sub(r'(?<=[0-9a-fA-F])[uUlL]+\b', '', text), {'__builtins__': {}}))
    except (SyntaxError, NameError, TypeError):
        return text


def defines(flags):
    """The LKL_ macros (and PS5_CORE_STAGES) the core's sources see with `flags`: lkl_target.h's and the command line's."""
    flags = [f for f in shlex.split(flags) if f.startswith(('-D', '-I'))]
    out = subprocess.run(['cc', '-std=gnu11', '-E', '-dM', *flags, '-Icore/include', '-Icore/target/ps5', '-x', 'c', 'core/include/lkl_target.h'],
                         cwd=ROOT, check=True, capture_output=True, text=True).stdout
    found = {}
    for line in out.splitlines():
        name, _, value = line.removeprefix('#define ').partition(' ')
        if (name.startswith('LKL_') or name == 'PS5_CORE_STAGES') and '(' not in name and not name.endswith('_H'):
            found[name] = value
    return found


class ConsoleOptions(unittest.TestCase):
    profile = 'profiled'

    @classmethod
    def setUpClass(cls):
        console = recipe(cls.profile)
        cls.ps5 = make_values(dict(LKL_TARGET='ps5', **console))
        cls.test = make_values(dict(LKL_TARGET='freebsd', CORE_SMP='1', LKL_CORE_TEST='1', INNEROS_PROFILE=cls.profile))
        cls.console_kcflags = console['KCFLAGS']

    def test_core_options(self):
        ps5, test = defines(self.ps5['CORE_CFLAGS']), defines(self.test['CORE_CFLAGS'])
        differ = {name for name in ps5.keys() | test.keys() if value_of(name, ps5) != value_of(name, test)}
        differ -= {'LKL_CORE_TEST'}                     # the test blob's own switch
        missing = sorted(differ - CONSOLE_ONLY.keys())
        self.assertFalse(missing, 'console options the FreeBSD test build does not take:\n' +
                         '\n'.join(f'  {name}: console {value_of(name, ps5)!r}, test build {value_of(name, test)!r}' for name in missing))

    def test_guest_kernel_options(self):
        for name in MAKE_VARS:
            if name != 'CONSOLE_KCFLAGS':
                self.assertEqual(self.test[name].split(), self.ps5[name].split(), name)
        # core.mk CONSOLE_KCFLAGS holds what the recipe puts into the kernel; LKL_PF is the recorder
        kernel = {f for f in shlex.split(self.console_kcflags) if not f.startswith(('-DLKL_PF=', '-DPF_'))}
        self.assertLessEqual(kernel, set(self.test['CONSOLE_KCFLAGS'].split()), 'kernel flags of the release recipe the test build lacks')


class ReleaseProfile(ConsoleOptions):
    profile = 'release'

    def test_nothing_is_recorded(self):
        for flags in (self.ps5['CORE_CFLAGS'], self.test['CORE_CFLAGS']):
            macros = defines(flags)
            on = [name for name in macros if re.search(r'TRACE$|PROF_|PROFILING$|_PF$|GPU_PIPE$|TIMELINE$|CENSUS$|LEDGER$|PROC_STEPS$|SLOW_JOB$|REGION_STATS$|PRI_BORN$', name)
                  and value_of(name, macros) not in (0, False)]
            self.assertFalse(on)
        self.assertNotIn('-D', self.ps5['CONSOLE_KCFLAGS'] + self.console_kcflags)


if __name__ == '__main__':
    unittest.main()

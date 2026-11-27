#!/usr/bin/env python3
"""Host-only structural gates; never invokes a PS5 syscall or claims console proof."""
import importlib.util
import json
from pathlib import Path
import subprocess
import sys
import tempfile
import unittest

ROOT = Path(__file__).resolve().parents[1]
sys.path.insert(0, str(ROOT / 'ps5'))
import build_module_loader as bml  # noqa: E402

USER_LOADER = bml.DEFAULT_SOURCE  # the user's standalone loader; only read, never modified
PATCH = ROOT / 'ps5/loader-patches/standalone-20-iface-test-mode.patch'
OLD_PATCH = ROOT / 'ps5/loader-patches/interface-test-mode.patch'  # old-loader history, cited by the bindings
HEADER = ROOT / 'ps5/iface/runtime/clone_extension.h'


class CloneExtensionHost(unittest.TestCase):
    def test_patch_owns_extension_before_publication_and_pins_on_timeout(self):
        if not (USER_LOADER / 'phase3_runtime1060.c').is_file():
            self.skipTest('user loader source not installed on this host')
        work = ROOT / 'build/ps5loader-tests/clone-extension'
        work.mkdir(parents=True, exist_ok=True)
        src, _lock = bml.stage_source(USER_LOADER, work)
        bml.apply_patches(src, ['00-build-knobs', '10-ack-channel', '20-iface-test-mode'])  # applies cleanly
        pristine, _lock = bml.stage_source(USER_LOADER, work / 'pristine')
        source = (pristine / 'phase3_runtime1060.c').read_text()
        support = (pristine / 'loader_runtime_support1060.inc').read_text()
        patch = PATCH.read_text()
        header = HEADER.read_text()
        # every line the old-loader patch added is carried by the standalone patch (bindings evidence stays valid)
        added = lambda text: {line[1:] for line in text.splitlines() if line.startswith('+') and not line.startswith('+++')}
        self.assertLessEqual(added(OLD_PATCH.read_text()), added(patch))
        self.assertIn('ATTACH_VECTOR_OFFSET 0x1000ULL', support)
        self.assertIn('ATTACH_TABLE_OFFSET 0x2000ULL', support)
        self.assertIn('.sysentvec_size = 0x200U', (pristine / 'firmware_profile1060.c').read_text())
        self.assertLess(source.index('copy_kernel_region(cv,ov,g_fw1060_profile.sysentvec_size)'),
                        source.index('kernel_copyin(&cv,proc+g_fw1060_profile.proc_p_sysent_offset,8)'))
        self.assertLess(patch.index('kernel_copyin(&extension,cv+IFACE_CLONE_EXTENSION_OFFSET'),
                        patch.index('if(iface_result==1)'))
        self.assertIn('#define IFACE_CLONE_EXTENSION_OFFSET 0x200u', header)
        self.assertIn('#define IFACE_CLONE_OWNER_OFFSET 0x208u', header)
        self.assertIn('#define IFACE_CLONE_ACTIVE_OFFSET 0x210u', header)
        self.assertIn('#define IFACE_CLONE_SENDSIG_ORIGINAL_OFFSET 0x218u', header)
        self.assertIn('#define IFACE_CLONE_NATIVE_SENDSIG_FIELD_OFFSET 0x30u', header)
        self.assertIn('#define IFACE_CLONE_SYSCALL_ORIGINAL_OFFSET 0x220u', header)
        self.assertIn('#define IFACE_CLONE_FETCH_ORIGINAL_OFFSET 0x228u', header)
        self.assertIn('#define IFACE_CLONE_SET_ORIGINAL_OFFSET 0x230u', header)
        self.assertIn('#define IFACE_CLONE_TRAP_ORIGINAL_OFFSET 0x238u', header)
        self.assertIn('sizeof(struct iface_clone_extension_v1) == 64', header)
        self.assertIn('g_fw1060_profile.sysentvec_size+sizeof(struct iface_clone_extension_v1)',
                      patch)
        self.assertLess(patch.index('committed=1; /* phase2_attach_commit already succeeded'),
                        patch.index('kernel_copyout(ov+IFACE_CLONE_NATIVE_SENDSIG_FIELD_OFFSET'))
        self.assertLess(patch.index('kernel_copyout(ov+IFACE_CLONE_NATIVE_SENDSIG_FIELD_OFFSET'),
                        patch.index('kernel_copyin(&extension,cv+IFACE_CLONE_EXTENSION_OFFSET'))
        self.assertIn('(extension.sendsig_original>>48)!=0xffff', patch)
        self.assertIn('memcmp(&extension,&observed_extension,sizeof(extension))', patch)
        self.assertIn('m->quarantined=1;g->quarantined=1;', patch)
        self.assertIn('return -1;', patch[patch.index('if(iface_result==1)'):])

    def test_same_thread_base_witness_matches_independent_target_sysarch_proof(self):
        root = ROOT / 'ps5/iface'
        helpers = json.loads((root / 'ps5_bindings.json').read_text())['helpers']
        user = (root / 'runtime_witness_user.h').read_text()
        header = (root / 'runtime_witness.h').read_text()
        for helper, operation, pcb in (
            ('runtime_fsbase_get', 0x80, 0x40),
            ('runtime_gsbase_get', 0x82, 0x48),
        ):
            binding = helpers[helper]
            self.assertEqual(binding['status'], 'proven')
            self.assertEqual(binding['value'], 165)
            self.assertEqual(binding['resolution']['suboperation'], operation)
            self.assertEqual(binding['resolution']['pcb_offset'], pcb)
        self.assertIn('#define IFACE_WITNESS_SYSARCH_SYSCALL 165u', header)
        self.assertIn('#define IFACE_WITNESS_SYSARCH_GET_FSBASE 0x80u', header)
        self.assertIn('#define IFACE_WITNESS_SYSARCH_GET_GSBASE 0x82u', header)
        self.assertIn('sizeof(struct iface_runtime_extra_v1) == 48', header)
        self.assertIn('IFACE_WITNESS_SYSCALL(IFACE_WITNESS_SYSARCH_SYSCALL,', user)
        self.assertIn('out->flags |= requested & (IFACE_WITNESS_FSBASE | IFACE_WITNESS_GSBASE)', user)

    def test_fault_sibling_is_joined_before_finish_reenters_module(self):
        runtime = (ROOT / 'ps5/iface_runtime_mode.h').read_text()
        witness = (ROOT / 'ps5/iface/runtime_witness.h').read_text()
        start = runtime.index('if (stage == IFACE_CALLBACK_STAGE_FINISH && sibling_fault)')
        joined = runtime.index('iface_join_bounded(sibling, 30000)', start)
        publish = runtime.index('callback->reserved = IFACE_CALLBACK_TRIGGER_JOINED;', joined)
        finish = runtime.index('callback->stage = stage;', publish)
        dispatch = runtime.index('iface_execute_504(client, &work, m, ma, &dispatch_calls)', finish)
        self.assertLess(start, joined)
        self.assertLess(joined, publish)
        self.assertLess(publish, finish)
        self.assertLess(finish, dispatch)
        self.assertIn('#define IFACE_CALLBACK_TRIGGER_JOINED 1u', witness)
        self.assertIn('pthread_sigmask(SIG_BLOCK, &parked_mask, &original_mask)', runtime)

    def test_rx_module_rejects_real_mutable_global_before_discard(self):
        spec = importlib.util.spec_from_file_location(
            'build_iface_module', ROOT / 'ps5/build_iface_module.py')
        builder = importlib.util.module_from_spec(spec)
        spec.loader.exec_module(builder)
        with tempfile.TemporaryDirectory(prefix='ps5-clone-section-') as temp:
            temp = Path(temp)
            source = temp / 'section.c'
            obj = temp / 'section.o'
            source.write_text('static volatile unsigned long counter; '
                              'unsigned long probe(void) { return ++counter; }\n')
            subprocess.run(['cc', '-c', str(source), '-o', str(obj)], check=True)
            with self.assertRaisesRegex(ValueError, 'writable section .bss'):
                builder.reject_writable_sections(obj)
            source.write_text('static const unsigned long constant = 42; '
                              'const unsigned long *probe(void) { return &constant; }\n')
            subprocess.run(['cc', '-c', str(source), '-o', str(obj)], check=True)
            builder.reject_writable_sections(obj)


if __name__ == '__main__':
    unittest.main()

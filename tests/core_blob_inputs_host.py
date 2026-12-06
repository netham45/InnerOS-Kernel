#!/usr/bin/env python3
"""Host unit coverage for native SDK build inputs and private source copies."""
import importlib.util
import json
from pathlib import Path
import sys
import tempfile
import unittest
from unittest import mock

BUILD = Path(__file__).resolve().parents[1] / 'core/build'
sys.path.insert(0, str(BUILD))
import includes

SPEC = importlib.util.spec_from_file_location('private_inputs', BUILD / 'private.py')
private = importlib.util.module_from_spec(SPEC)
SPEC.loader.exec_module(private)


class ControllerInputsTests(unittest.TestCase):
    def setUp(self):
        self.directory = tempfile.TemporaryDirectory(prefix='core-sdk-inputs-')
        self.root = Path(self.directory.name) / 'project'
        for name in ('core', 'kernel', 'kmod', 'include', 'config', 'ps5/fw/table'):
            (self.root / name).mkdir(parents=True, exist_ok=True)
        self.file('Makefile', 'all: core-blobs\n')
        self.file('sources.lock.json', '{}\n')
        self.file('include/abi.h', 'struct sample { int value; };\n')
        self.file('ps5/fw/table/ps5_fw_table.h', '/* firmware table input */\n')
        self.file('tools/lklctl/main.c', '#include "abi.h"\nint main(void) { return 0; }\n')
        self.file('host/freebsd/presenter.c', '#include "presenter.h"\nint present(void) { return 1; }\n')
        self.file('host/freebsd/presenter.h', 'int present(void);\n')
        self.file('host/freebsd/assets.S', '.incbin "vendor/xterm/main.js"\n')
        self.file('vendor/xterm/main.js', 'console.log("asset");\n')
        self.makefile = self.file('tools/lklctl/Makefile',
            'CPPFLAGS = -I../../include\n'
            'SOURCES = main.c ../../host/freebsd/presenter.c\n'
            'HEADERS = ../../include/abi.h\n'
            'all: cli\n'
            'cli: $(SOURCES) $(HEADERS) assets.o\n'
            'assets.o: ../../host/freebsd/assets.S ../../vendor/xterm/main.js\n')

    def tearDown(self):
        self.directory.cleanup()

    def file(self, name, text):
        path = self.root / name
        path.parent.mkdir(parents=True, exist_ok=True)
        path.write_text(text)
        return path

    def selected(self):
        return includes.closure(self.root, includes.controller_inputs(self.root),
                                includes.controller_roots(self.root))[0]

    def test_sources_headers_transitive_headers_and_incbin_assets_are_selected(self):
        selected = set(self.selected())
        self.assertTrue({Path(name) for name in (
            'tools/lklctl/Makefile', 'tools/lklctl/main.c', 'include/abi.h',
            'host/freebsd/presenter.c', 'host/freebsd/presenter.h',
            'host/freebsd/assets.S', 'vendor/xterm/main.js')} <= selected)

    def test_compiler_headers_in_native_public_header_are_external_not_missing_project_files(self):
        self.file('host/freebsd/presenter.h', '#include <stdarg.h>\n#include <limits.h>\n')
        selected, sdk = includes.closure(self.root, includes.controller_inputs(self.root),
                                         includes.controller_roots(self.root))
        self.assertIn(Path('host/freebsd/presenter.h'), selected)
        self.assertTrue({'stdarg.h', 'limits.h'} <= set(sdk))
        self.file('host/freebsd/presenter.h', '#include <missing_project_header.h>\n')
        with self.assertRaisesRegex(ValueError, 'unresolved bundled include'):
            self.selected()

    def test_missing_declared_source_fails_instead_of_sealing_partial_sdk(self):
        (self.root / 'host/freebsd/presenter.c').unlink()
        with self.assertRaisesRegex(ValueError, 'unresolved native controller input'):
            includes.controller_inputs(self.root)

    def test_missing_transitive_project_header_fails(self):
        (self.root / 'host/freebsd/presenter.h').unlink()
        with self.assertRaisesRegex(ValueError, 'unresolved bundled include'):
            self.selected()

    def test_controller_source_cannot_escape_source_root(self):
        self.makefile.write_text(self.makefile.read_text().replace(
            '../../host/freebsd/presenter.c', '../../../outside.c'))
        with self.assertRaisesRegex(ValueError, 'escapes source tree'):
            includes.controller_inputs(self.root)

    def test_literal_include_flags_and_asset_variables_are_resolved(self):
        self.makefile.write_text(
            'INCLUDES = -I../../include -I../../host/freebsd\n'
            'CPPFLAGS += $(INCLUDES)\n'
            'SOURCES = main.c ../../host/freebsd/presenter.c\n'
            'HEADERS = ../../include/abi.h\n'
            'ASSETS = ../../host/freebsd/assets.S ../../vendor/xterm/main.js\n'
            'assets.o: $(ASSETS)\n')
        self.assertIn(Path('vendor/xterm/main.js'), self.selected())
        self.assertEqual(includes.controller_roots(self.root), ['include', 'host/freebsd'])

    def test_ps5_target_header_closure_includes_firmware_inputs(self):
        self.file('core/include/lkl_target.h', '#include "ps5_fw.h"\n')
        self.file('core/target/ps5/ps5_fw.h',
                  '#include "ps5_abi.h"\n#include "ps5_fw_ids.h"\n')
        self.file('core/target/ps5/ps5_abi.h', 'typedef unsigned long ps5_u64;\n')
        self.file('core/target/ps5/ps5_fw_ids.h', '#define PS5_FW_COUNT 2\n')
        selected, _ = includes.closure(
            self.root, [Path('core/include/lkl_target.h')],
            includes.controller_roots(self.root) + ['core/target/ps5'])
        self.assertEqual(set(selected), {Path(name) for name in (
            'core/include/lkl_target.h', 'core/target/ps5/ps5_fw.h',
            'core/target/ps5/ps5_abi.h', 'core/target/ps5/ps5_fw_ids.h')})

    def test_private_copy_contains_and_hashes_every_external_build_input(self):
        def git(*args):
            if args == ('rev-parse', 'HEAD'):
                return b'1111111111111111111111111111111111111111\n'
            if args == ('rev-parse', '--show-object-format'):
                return b'sha1\n'
            if args[:1] == ('ls-tree',):
                return b''
            raise AssertionError(args)

        destination = Path(self.directory.name) / 'snapshot'
        with mock.patch.object(private, 'ROOT', self.root), mock.patch.object(private, 'git', git):
            record = private.snapshot(destination)
        frozen = json.loads((destination / '.private-source.json').read_text())
        self.assertIn('ps5/fw/table', record['scopes'])
        self.assertEqual(record, frozen)
        for name in ('ps5/fw/table/ps5_fw_table.h', 'host/freebsd/presenter.c',
                     'host/freebsd/presenter.h', 'host/freebsd/assets.S',
                     'vendor/xterm/main.js'):
            if not name.startswith('ps5/fw/table/'):
                self.assertIn(name, record['scopes'])
            self.assertEqual((destination / name).read_bytes(), (self.root / name).read_bytes())
            self.assertTrue(any(row['path'] == name and row['copy_sha256']
                                for row in record['changes']))


if __name__ == '__main__':
    unittest.main()

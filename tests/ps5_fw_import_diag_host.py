#!/usr/bin/env python3
"""Import an actual golden image in the launcher's diagnostics tar layout."""
import hashlib
import io
import json
from pathlib import Path
import shutil
import struct
import subprocess
import tarfile
import tempfile
import unittest
from ps5_fw_corpus import require_image

ROOT = Path(__file__).resolve().parents[1]
TOOL = ROOT / 'tools/ps5-fw-import-diag.py'
CORPUS = json.loads((ROOT / 'ps5/fw/corpus.json').read_text())['images'][0]
PAGE = 4096


def add_bytes(archive, name, data):
    info = tarfile.TarInfo(name)
    info.size = len(data)
    info.mode = 0o600
    archive.addfile(info, io.BytesIO(data))


def make_elf(image, output, base, text_end, gaps=False):
    """Use the launcher's ET_CORE header and PT_LOAD arrangement."""
    size = image.stat().st_size
    header = bytearray(PAGE)
    header[:16] = b'\x7fELF\x02\x01\x01' + bytes(9)
    struct.pack_into('<HHIQQQIHHHHHH', header, 16, 4, 62, 1, 0, 64, 0, 0,
                     64, 56, 2, 0, 0, 0)
    data_offset = text_end + (PAGE if gaps else 0)
    struct.pack_into('<IIQQQQQQ', header, 64, 1, 5, PAGE, base, 0,
                     text_end, text_end, PAGE)
    struct.pack_into('<IIQQQQQQ', header, 120, 1, 6, PAGE + text_end,
                     base + data_offset, 0, size - text_end, size - text_end, PAGE)
    with output.open('wb') as stream, image.open('rb') as source:
        stream.write(header)
        shutil.copyfileobj(source, stream)
    with image.open('rb') as source:
        text_hash = hashlib.sha256(source.read(text_end)).hexdigest()
        data_hash = hashlib.file_digest(source, 'sha256').hexdigest()
    layout = {'firmware': CORPUS['firmware'], 'base': CORPUS['base'], 'segments': {
        'text': {'vaddr': hex(base), 'size': text_end, 'sha256': text_hash},
        'data': {'vaddr': hex(base + data_offset), 'size': size - text_end, 'sha256': data_hash}}}
    return layout


class ImportDiagnostics(unittest.TestCase):
    def setUp(self):
        self.temp = tempfile.TemporaryDirectory(prefix='fw-import-')
        self.addCleanup(self.temp.cleanup)
        self.work = Path(self.temp.name)

    def archive(self, image, *, gap=False, error=False, text_only=False):
        elf = self.work / 'kernel.elf'
        base = int(CORPUS['base'], 16)
        text = int(CORPUS['text_end'], 16) if not (gap or text_only) else PAGE
        layout = make_elf(image, elf, base, text, gaps=gap)
        if text_only:
            with elf.open('r+b') as stream:
                stream.seek(56)
                stream.write(struct.pack('<H', 1))
                stream.truncate(PAGE + text)
            del layout['segments']['data']
        cache = {'identity': {'firmware': CORPUS['firmware'], 'soc_id': CORPUS['soc_id']},
                 'resolution': {'ids': {
                     'kimports.copyin': {'status': 'unresolved', 'value': None, 'reason': 'nomatch', 'lists': []}}}}
        build = json.loads((ROOT / 'ps5/fw/reference/10.60.json').read_text())['identity']['build']
        discovery_layout = {'schema': 1, 'firmware': CORPUS['firmware'], 'soc_id': CORPUS['soc_id'],
                            'build': build, 'text_base': CORPUS['base'], 'text_end': hex(text),
                            'image_end': hex(image.stat().st_size), 'image_end_reason': None,
                            'mapped_end': hex(image.stat().st_size), 'masked_text_sha256': 'a' * 64,
                            'recipes_sha256': 'b' * 64, 'id_set_sha256': 'c' * 64,
                            'snapshot': 'last-snapshot.json', 'pid': 123, 'written_unix': 123}
        cache['identity']['build'] = build
        name = self.work / 'diagnostics.tar.gz'
        with tarfile.open(name, 'w:gz') as archive:
            elf_info = tarfile.TarInfo('kernel/kernel.elf')
            elf_info.size = elf.stat().st_size
            with elf.open('rb') as stream:
                archive.addfile(elf_info, stream)
            add_bytes(archive, 'kernel/layout.json', json.dumps(layout).encode())
            add_bytes(archive, 'core/fw/last-layout.json', json.dumps(discovery_layout).encode())
            add_bytes(archive, 'core/fw/last-snapshot.json', b'{"schema":1,"runs":[]}')
            add_bytes(archive, 'core/fw/snapshot-progress', b'pid 123 reading raw 0x0 of 0x0\n')
            add_bytes(archive, 'core/fw/' + 'a' * 64 + '.json', json.dumps(cache).encode())
            if error or text_only:
                reason = 'Data segment skipped; run discover first' if text_only else 'incomplete'
                add_bytes(archive, 'kernel/error.json', json.dumps({'error': reason}).encode())
        return name

    def raw_archive(self, image, *, firmware=None, base=None, size=None, complete=True, error=False,
                    build=None, discovery_build=None):
        firmware = firmware or CORPUS['firmware']
        base = base or CORPUS['base']
        size = image.stat().st_size if size is None else size
        layout = {'schema': 1, 'firmware': firmware, 'soc_id': CORPUS['soc_id'],
                  'text_base': base, 'data_base': hex(int(base, 16) + 0x1000000),
                  'allproc': hex(int(base, 16) + 0x2000000),
                  'ksize': size, 'module_info': hex(int(base, 16) + size - PAGE),
                  'bytes_written': image.stat().st_size, 'complete': complete,
                  'method': 'preload-modinfo'}
        if build:
            layout['build'] = build
        discovery = {'schema': 1, 'firmware': firmware, 'soc_id': CORPUS['soc_id'],
                     'text_base': base, 'text_end': hex(min(2 * PAGE, int(CORPUS['text_end'], 16)))
                     if image.stat().st_size < int(CORPUS['text_end'], 16) else CORPUS['text_end'],
                     'build': discovery_build or build}
        archive_path = self.work / 'diagnostics-raw.tar.gz'
        with tarfile.open(archive_path, 'w:gz') as archive:
            info = tarfile.TarInfo('kernel/kernel.bin')
            info.size = image.stat().st_size
            with image.open('rb') as stream:
                archive.addfile(info, stream)
            add_bytes(archive, 'kernel/layout.json', json.dumps(layout).encode())
            add_bytes(archive, 'kernel/README.txt', b'Import with tools/ps5-fw-import-diag.py\n')
            add_bytes(archive, 'core/fw/last-layout.json', json.dumps(discovery).encode())
            add_bytes(archive, 'core/fw/snapshot-progress', b'pid 123 reading raw 0x0 of 0x0\n')
            if error:
                add_bytes(archive, 'kernel/error.json', b'{"error":"kernel read failed"}')
        return archive_path

    def small_raw_image(self):
        """Small valid image; hammer_time stores a pointer to its end in data."""
        base = int(CORPUS['base'], 16)
        image = bytearray(3 * PAGE)
        pattern = bytes.fromhex('48 c1 e0 1e 48 01 c7 48 89 3d')
        image[0x100:0x10a] = pattern
        struct.pack_into('<i', image, 0x10a, 2 * PAGE - 0x10e)
        struct.pack_into('<Q', image, 2 * PAGE, base + len(image))
        path = self.work / 'small-raw.bin'
        path.write_bytes(image)
        return path

    def test_raw_golden_archive(self):
        archive = self.raw_archive(require_image('10.60')[1])
        result = self.run_import(archive, name='raw-golden')
        self.assertEqual(result.returncode, 0, result.stderr)
        image = self.work / 'import/raw-golden.bin'
        with image.open('rb') as stream:
            self.assertEqual(hashlib.file_digest(stream, 'sha256').hexdigest(), CORPUS['sha256'])
        self.assertFalse(image.with_suffix('.bin.pages').exists())
        self.assertTrue((self.work / 'import/raw-golden.fw/snapshot-progress').exists())
        self.assertTrue(json.loads((self.work / 'import/raw-golden-resolved.json').read_text())['go'])

    def test_raw_incomplete_and_invalid_size_are_rejected(self):
        image = self.small_raw_image()
        for name, options in [('read-failed', {'error': True, 'complete': False}),
                              ('size-mismatch', {'size': image.stat().st_size + PAGE}),
                              ('no-completion', {'complete': False})]:
            with self.subTest(name=name):
                result = self.run_import(self.raw_archive(image, **options), name=name,
                                         extra=['--text-end', hex(2 * PAGE)])
                self.assertEqual(result.returncode, 1, result.stderr)
                self.assertFalse((self.work / f'import/{name}.bin').exists())

    def test_raw_preload_base_mismatch_is_rejected(self):
        image = self.small_raw_image()
        # Both layout records agree, but the image's own pointer reveals the real base.
        archive = self.raw_archive(image, base=hex(int(CORPUS['base'], 16) + PAGE))
        result = self.run_import(archive, name='wrong-base', extra=['--text-end', hex(2 * PAGE)])
        self.assertEqual(result.returncode, 1)
        self.assertIn('preload_metadata-derived text_base differs', result.stderr)
        self.assertFalse((self.work / 'import/wrong-base.bin').exists())

    def test_raw_unknown_firmware_needs_text_end(self):
        image = self.small_raw_image()
        archive = self.raw_archive(image, firmware='0x99990000')
        result = self.run_import(archive, name='no-envelope')
        self.assertEqual(result.returncode, 1)
        self.assertIn('supply --text-end', result.stderr)
        accepted = self.run_import(archive, name='explicit-envelope', extra=['--text-end', hex(2 * PAGE)])
        self.assertEqual(accepted.returncode, 0, accepted.stderr)

    def test_raw_build_mismatch_needs_text_end(self):
        image = self.small_raw_image()
        archive = self.raw_archive(image, firmware='0x99990000', build='build-A',
                                   discovery_build='build-B')
        result = self.run_import(archive, name='wrong-build')
        self.assertEqual(result.returncode, 1)
        self.assertIn('identity differs', result.stderr)

    def test_raw_build_matched_layout_provides_text_end(self):
        image = self.small_raw_image()
        archive = self.raw_archive(image, firmware='0x99990000', build='build-A')
        result = self.run_import(archive, name='matching-build')
        self.assertEqual(result.returncode, 0, result.stderr)

    def run_import(self, archive, name='test-golden', extra=()):
        return subprocess.run(['python3', str(TOOL), str(archive), '--name', name,
                               '--output-dir', str(self.work / 'import'), *extra],
                              cwd=ROOT, capture_output=True, text=True, timeout=300)

    def test_golden_archive_and_corpus_entry(self):
        archive = self.archive(require_image('10.60')[1])
        corpus = self.work / 'corpus.json'
        corpus.write_text('{"schema":1,"images":[]}\n')
        result = self.run_import(archive, extra=['--write-corpus', '--corpus', str(corpus)])
        self.assertEqual(result.returncode, 0, result.stderr)
        image = self.work / 'import/test-golden.bin'
        with image.open('rb') as stream:
            self.assertEqual(hashlib.file_digest(stream, 'sha256').hexdigest(), CORPUS['sha256'])
        self.assertFalse(image.with_suffix('.bin.pages').exists())
        entry = json.loads(corpus.read_text())['images'][0]
        self.assertEqual((entry['firmware'], entry['base'], entry['text_end'], entry['size'], entry['sha256']),
                         (CORPUS['firmware'], CORPUS['base'], CORPUS['text_end'], CORPUS['size'], CORPUS['sha256']))
        self.assertEqual(entry['soc_id'], CORPUS['soc_id'])
        self.assertTrue(json.loads((self.work / 'import/test-golden-resolved.json').read_text())['go'])
        self.assertIn('Console/offline diff:', result.stdout)
        self.assertIn('kimports.copyin', result.stdout)
        self.assertTrue((self.work / 'import/test-golden.fw/snapshot-progress').exists())
        self.assertTrue((self.work / 'import/test-golden-worksheet.md').exists())

    def test_missing_pages_create_sidecar_and_worksheet(self):
        small = self.work / 'small.bin'
        small.write_bytes(bytes(2 * PAGE))
        result = self.run_import(self.archive(small, gap=True), name='sparse')
        self.assertEqual(result.returncode, 0, result.stderr)
        sidecar = self.work / 'import/sparse.bin.pages'
        self.assertEqual(sidecar.read_bytes(), b'\x01\x00\x01')
        self.assertEqual((self.work / 'import/sparse.bin').stat().st_size, 3 * PAGE)
        self.assertIn('Golden 10.60:', (self.work / 'import/sparse-worksheet.md').read_text())

    def test_text_only_fallback_is_importable(self):
        small = self.work / 'small.bin'
        small.write_bytes(bytes(2 * PAGE))
        result = self.run_import(self.archive(small, text_only=True), name='text-only')
        self.assertEqual(result.returncode, 0, result.stderr)
        self.assertEqual((self.work / 'import/text-only.bin').stat().st_size, PAGE)
        self.assertIn('unresolved', result.stdout)


    def test_incomplete_elf_is_rejected(self):
        small = self.work / 'small.bin'
        small.write_bytes(bytes(2 * PAGE))
        result = self.run_import(self.archive(small, gap=True, error=True), name='incomplete')
        self.assertEqual(result.returncode, 1)
        self.assertIn('kernel/error.json', result.stderr)
        self.assertFalse((self.work / 'import/incomplete.bin').exists())


if __name__ == '__main__':
    unittest.main()

#!/usr/bin/env python3
"""Ownership and image-backed golden gate for PS5 firmware discovery."""
import hashlib
import io
import json
import importlib.util
from pathlib import Path
import subprocess
import tempfile
import unittest
from unittest import mock
from ps5_fw_corpus import IMAGES, require_image

ROOT = Path(__file__).resolve().parents[1]
SPEC = importlib.util.spec_from_file_location('ps5_fw_gate', ROOT / 'tools/ps5-fw-gate.py')
gate = importlib.util.module_from_spec(SPEC)
SPEC.loader.exec_module(gate)


class GoldenGate(unittest.TestCase):
    def test_structure(self):
        _, errors = gate.structure()
        self.assertEqual(errors, [], '\n'.join(errors))

    def test_structure_rejects_bad_ownership_and_duplicates(self):
        with tempfile.TemporaryDirectory() as directory:
            root = Path(directory)
            fw = root / 'ps5/fw'
            recipes = fw / 'recipes'
            recipes.mkdir(parents=True)
            (fw / 'registry.json').write_text(json.dumps({'schema': 1, 'records': [
                {'id': 'a', 'kind': 'func'}, {'id': 'b', 'kind': 'data'},
                {'id': 'b', 'kind': 'data'}, {'id': 'unassigned', 'kind': 'off'}]}))
            (fw / 'assignment.json').write_text(json.dumps({'rules': [
                {'family': 'first', 'kinds': ['func']},
                {'family': 'second', 'kinds': ['data']}]}))
            (recipes / 'first.json').write_text(json.dumps({
                'schema': 1, 'family': 'first', 'helpers': [],
                'recipes': [{'id': 'a'}, {'id': 'b'}, {'id': 'not_registered'}]}))
            (recipes / 'second.json').write_text(json.dumps({
                'schema': 1, 'family': 'second', 'helpers': [{'id': 'h.first.foo'}],
                'recipes': [{'id': 'a'}]}))
            _, errors = gate.structure(root)
            self.assertTrue(any('registry ID b occurs 2 times' in e for e in errors), errors)
            self.assertTrue(any('unassigned has no family' in e for e in errors), errors)
            self.assertTrue(any('b belongs to second' in e for e in errors), errors)
            self.assertTrue(any('unknown registry ID not_registered' in e for e in errors), errors)
            self.assertTrue(any('recipe ID a occurs 2 times' in e for e in errors), errors)
            self.assertTrue(any('helper h.first.foo belongs to another family' in e for e in errors), errors)

    def test_missing_and_corrupt_image_are_failures(self):
        with tempfile.TemporaryDirectory() as directory:
            path = Path(directory) / 'kernel.bin'
            image = {'name': 'fixture', 'path': str(path), 'size': 3,
                     'sha256': '0' * 64}
            report, error = gate.scan_image(image)
            self.assertIsNone(report)
            self.assertIn('missing image', error)
            path.write_bytes(b'abc')
            report, error = gate.scan_image(image)
            self.assertIsNone(report)
            self.assertIn('sha256 mismatch', error)
            image['size'] = 4
            report, error = gate.scan_image(image)
            self.assertIsNone(report)
            self.assertIn('size mismatch', error)

    def test_image_identity_environment(self):
        with tempfile.TemporaryDirectory() as directory:
            path = Path(directory) / 'kernel.bin'
            path.write_bytes(b'abc')
            digest = hashlib.sha256(b'abc').hexdigest()
            image = {'name': 'fixture', 'path': str(path), 'size': 3,
                     'sha256': digest, 'base': '0x1000',
                     'text_end': '0x2', 'data_start': '0x2',
                     'firmware': '0x10600006', 'soc_id': '0x00840f80'}
            commands = []

            def fake_engine(command, **_):
                commands.append(command)
                Path(command[command.index('--out') + 1]).write_text(
                    json.dumps({'image': {'sha256': digest}, 'ids': {}}))
                return subprocess.CompletedProcess(command, 0)

            with mock.patch.object(gate.subprocess, 'run', side_effect=fake_engine):
                report, error = gate.scan_image(image)
                self.assertIsNone(error)
                self.assertIsNotNone(report)
                self.assertEqual([commands[-1][i + 1] for i, arg in enumerate(commands[-1])
                                  if arg == '--env'],
                                 ['firmware=0x10600006', 'soc_id=0x00840f80'])
                image['soc_id'] = None
                report, error = gate.scan_image(image)
                self.assertIsNone(error)
                self.assertIsNotNone(report)
                self.assertEqual([commands[-1][i + 1] for i, arg in enumerate(commands[-1])
                                  if arg == '--env'], ['firmware=0x10600006'])

    def test_norecipe_table_limits_ids_per_family(self):
        ids = [f'example.{n:02}' for n in range(12)]
        summary = {'structure_errors': [], 'images': {'fixture': {
            'golden': True, 'error': None,
            'families': {'example': {column: 0 for column in gate.COLUMNS}},
            'norecipe_by_family': {'example': ids}, 'boot_variant': {}}}}
        output = io.StringIO()
        gate.print_table(summary, stream=output)
        self.assertIn('example.09 (+2 more)', output.getvalue())
        self.assertNotIn('example.10', output.getvalue())

    def test_corpus_image_availability_and_integrity(self):
        with tempfile.TemporaryDirectory() as directory:
            path = Path(directory) / 'kernel.bin'
            image = {'name': 'fixture', 'path': str(path), 'size': 3,
                     'sha256': hashlib.sha256(b'abc').hexdigest()}
            with mock.patch.dict(IMAGES, {'fixture': image}):
                with self.assertRaisesRegex(unittest.SkipTest, 'image unavailable'):
                    require_image('fixture')
                path.write_bytes(b'abd')
                with self.assertRaisesRegex(AssertionError, 'sha256 mismatch'):
                    require_image('fixture')
                path.write_bytes(b'abc')
                self.assertEqual(require_image('fixture'), (image, path))

    def test_missing_image_exit_is_distinct(self):
        summary = {'ok': False, 'structure_errors': [], 'missing_images': ['10.60'],
                   'images': {'10.60': {'golden': True, 'error': '10.60: missing image /missing',
                                        'families': {}, 'boot_variant': {}, 'norecipe_by_family': {}}}}
        with mock.patch.object(gate, 'run', return_value=summary):
            self.assertEqual(gate.main([]), 2)
            summary['structure_errors'] = ['bad ownership']
            self.assertEqual(gate.main([]), 1)

    def test_1060_one_to_one(self):
        require_image('10.60')
        summary = gate.run(names={'10.60'})
        self.assertFalse(summary['structure_errors'], '\n'.join(summary['structure_errors']))
        image = summary['images']['10.60']
        self.assertIsNone(image['error'], image['error'])
        failures = image['details']
        pending = {key: value for key, value in failures.items() if value}
        if pending:
            self.fail('; '.join(
                f'{key}: {len(value)} (first IDs: ' + ', '.join(list(value)[:10]) + ')'
                for key, value in pending.items()))
        for family, counts in image['families'].items():
            with self.subTest(family=family):
                self.assertEqual(counts['resolved'], counts['owned'])
                self.assertEqual(counts['==golden'], counts['owned'])

    def test_1360_report(self):
        require_image('13.60')
        summary = gate.run(names={'13.60'})
        image = summary['images']['13.60']
        gate.print_table(summary)
        self.assertFalse(summary['structure_errors'], '\n'.join(summary['structure_errors']))
        self.assertIsNone(image['error'], image['error'])
        self.assertEqual(image['details']['conflict'], {}, str(image['details']['conflict']))


if __name__ == '__main__':
    unittest.main()

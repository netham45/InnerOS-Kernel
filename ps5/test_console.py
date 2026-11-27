#!/usr/bin/env python3
"""Exact management checks must not depend on the capped payload inventory."""
import contextlib
import hashlib
import io
import json
import socket
from pathlib import Path
import tempfile
import unittest
from unittest import mock

import console
from console import Client, ConsoleError, UploadConnection


class ManagementClient(Client):
    def __init__(self, checks):
        self.checks = iter(checks)
        self.owned = {}
        self.requests = []
        self.saved = False

    def request(self, path, **kwargs):
        if path == '/processes_list':
            return 'PID NAME\n1 init\n'
        self.requests.append(path)
        if path.startswith('/manage:check?'):
            return json.dumps(next(self.checks))
        if path.startswith('/manage:upload?'):
            return 'OK'
        if path.startswith('/manage:delete?'):
            return 'OK'
        raise AssertionError('Unexpected endpoint: ' + path)

    def save(self):
        self.saved = True


def check(folder='lklfb-new', exists=False):
    return {'status': 'ok', 'folder_name': folder,
            'folder_exists': exists, 'file_exists': exists}


SHA = hashlib.sha256(b'unit-test-payload').hexdigest()


class ConsoleManagementTest(unittest.TestCase):
    def setUp(self):
        self.bad_dir = tempfile.TemporaryDirectory()
        self.addCleanup(self.bad_dir.cleanup)
        last = mock.patch.object(console, 'LAST_LAUNCH', Path(self.bad_dir.name) / 'last-launch.json')
        last.start()
        self.addCleanup(last.stop)

    def test_upload_socket_caps_mss_before_connect(self):
        with socket.socket(socket.AF_INET, socket.SOCK_STREAM) as server:
            server.bind(('127.0.0.1', 0))
            server.listen(1)
            connection = UploadConnection('127.0.0.1',
                                          server.getsockname()[1], timeout=2)
            try:
                connection.connect()
                accepted, _ = server.accept()
                with accepted:
                    self.assertLessEqual(connection.sock.getsockopt(
                        socket.IPPROTO_TCP, socket.TCP_MAXSEG), 536)
            finally:
                connection.close()

    def test_fresh_upload_and_resolve_without_listing(self):
        client = ManagementClient([check(), check(exists=True), check(exists=True)])
        with tempfile.TemporaryDirectory() as directory:
            source = Path(directory) / 'lklfb-new.elf'
            source.write_bytes(b'unit-test-payload')
            with contextlib.redirect_stdout(io.StringIO()):
                path = client.upload(source)
        self.assertEqual(path, '/data/pldmgr/payloads/lklfb-new/lklfb-new.elf')
        self.assertTrue(client.saved)
        self.assertEqual(client.resolve('lklfb-new.elf'), path)
        self.assertFalse(any('/list_payloads' in p for p in client.requests))

    def test_existing_unowned_folder_is_never_overwritten(self):
        client = ManagementClient([check(exists=True)])
        with tempfile.TemporaryDirectory() as directory:
            source = Path(directory) / 'lklfb-new.elf'
            source.write_bytes(b'unit-test-payload')
            with self.assertRaises(ConsoleError):
                client.upload(source)
        self.assertFalse(any('/manage:upload?' in p for p in client.requests))

    def test_receipt_cannot_authorize_different_folder(self):
        client = ManagementClient([check('lklfb-other', True)])
        client.owned['lklfb-new.elf'] = {
            'path': '/data/pldmgr/payloads/lklfb-new/lklfb-new.elf'}
        with self.assertRaises(ConsoleError):
            client.resolve('lklfb-new.elf')

    def test_unsafe_management_folder_fails_closed(self):
        client = ManagementClient([check('lklfb-../../outside', True)])
        with self.assertRaises(ConsoleError):
            client.resolve('lklfb-new.elf')

    def test_missing_post_upload_file_has_no_receipt(self):
        client = ManagementClient([check(), check()])
        with tempfile.TemporaryDirectory() as directory:
            source = Path(directory) / 'lklfb-new.elf'
            source.write_bytes(b'unit-test-payload')
            with self.assertRaises(ConsoleError):
                client.upload(source)
        self.assertFalse(client.saved)
        self.assertEqual(client.owned, {})

    def test_delete_requires_receipt_and_confirms_absence(self):
        client = ManagementClient([check(exists=True), check(exists=False)])
        name = 'lklfb-owned.elf'
        path = '/data/pldmgr/payloads/lklfb-new/' + name
        client.owned[name] = {'path': path, 'sha256': 'known'}
        with contextlib.redirect_stdout(io.StringIO()):
            client.delete(name)
        self.assertNotIn(name, client.owned)
        self.assertTrue(client.saved)
        self.assertEqual(len([p for p in client.requests
                              if p.startswith('/manage:delete?')]), 1)

    def test_delete_keeps_receipt_if_file_remains(self):
        client = ManagementClient([check(exists=True), check(exists=True)])
        name = 'lklfb-owned.elf'
        client.owned[name] = {
            'path': '/data/pldmgr/payloads/lklfb-new/' + name,
        }
        with self.assertRaises(ConsoleError):
            client.delete(name)
        self.assertIn(name, client.owned)

    def test_delete_refuses_unowned_file(self):
        client = ManagementClient([check(exists=True)])
        with self.assertRaises(ConsoleError):
            client.delete('lklfb-unowned.elf')
        self.assertFalse(any(p.startswith('/manage:delete?') for p in client.requests))


if __name__ == '__main__':
    unittest.main()

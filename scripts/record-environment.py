#!/usr/bin/env python3
"""Record host/guest facts and exit statuses, not inferred capabilities."""
import json
from pathlib import Path
import platform
import subprocess
from importlib.util import spec_from_file_location, module_from_spec

ROOT = Path(__file__).resolve().parents[1]
spec = spec_from_file_location('vm_test', ROOT / 'scripts/test-in-vm.py')
vm_test = module_from_spec(spec)
spec.loader.exec_module(vm_test)

def run(command):
    result = subprocess.run(command, stdout=subprocess.PIPE, stderr=subprocess.STDOUT, timeout=60)
    return {'command': command, 'exit_status': result.returncode, 'output': result.stdout.decode(errors='replace')}

report = {'host': {'system': platform.platform(), 'machine': platform.machine()},
          'qemu': run(['qemu-system-x86_64', '--version']),
          'qemu_img': run(['qemu-img', '--version']),
          'vm_command': json.loads((ROOT / 'artifacts/vm-command.json').read_text()),
          'vm_provenance': json.loads(
              (ROOT / 'artifacts/vm-provenance.json').read_text()
          ),
          'image': json.loads((ROOT / 'artifacts/image.json').read_text()),
          'sources': json.loads((ROOT / 'sources.lock.json').read_text()),
          'guest': {}}
for name, command in {
    'version': 'freebsd-version -kru', 'uname': 'uname -a', 'page_size': 'getconf PAGESIZE',
    'filesystem': 'df -h /', 'modules': 'kldstat', 'linux_service': 'sysrc linux_enable',
    'kernel_identity': 'sysctl kern.ident kern.bootfile kern.version',
    'kernel_hash': 'sha256 /boot/kernel/kernel',
    'loader_configuration': 'cat /boot/loader.conf', 'ttys': 'cat /etc/ttys',
    'compiler': 'cc --version', 'gcc': 'gcc --version', 'make': 'gmake --version',
    'packages': 'pkg info'}.items():
    report['guest'][name] = run(vm_test.ssh_args() + [command])
(ROOT / 'artifacts/environment.json').write_text(json.dumps(report, indent=2) + '\n')
print(json.dumps(report, indent=2))

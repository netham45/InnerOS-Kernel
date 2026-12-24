#!/usr/bin/env python3
"""FreeBSD slot VM: sample the test-bed pool (the layer's stat file), gpud's resident size and FreeBSD's free memory
every 0.5 s as JSON lines.   sampler.py POOL_STAT GPUD_PIDFILE OUTPUT"""
import json
import subprocess
import sys
import time

stat_path, pidfile, output = sys.argv[1:4]
page = int(subprocess.check_output(['sysctl', '-n', 'hw.pagesize'], text=True))
FIELDS = ('used', 'cap', 'peak', 'failed', 'live', 'host_pointer_imports', 'host_pointer_import_bytes')
with open(output, 'a', buffering=1) as out:
    while True:
        row = {'t': round(time.time(), 3)}
        try:
            values = open(stat_path).read().split()
            row.update({name: int(value) for name, value in zip(FIELDS, values)})
        except (OSError, ValueError):
            pass
        free = subprocess.run(['sysctl', '-n', 'vm.stats.vm.v_free_count'], capture_output=True, text=True).stdout.strip()
        if free.isdigit():
            row['freebsd_free'] = int(free) * page
        try:
            pid = open(pidfile).read().strip()
            rss = subprocess.run(['ps', '-o', 'rss=', '-p', pid], capture_output=True, text=True).stdout.strip()
            if rss.isdigit():
                row['gpud_rss'] = int(rss) * 1024
        except OSError:
            pass
        out.write(json.dumps(row) + '\n')
        time.sleep(0.5)

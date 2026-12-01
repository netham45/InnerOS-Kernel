#!/usr/bin/env python3
"""Exercise io_uring allocation and asynchronous last-reference teardown in a guest.

No liburing or compiler is needed; io_uring_params is the zero-initialized
120-byte x86-64 UAPI structure and the setup syscall number is 425.
"""
import ctypes
import os
import time

libc = ctypes.CDLL(None, use_errno=True)
libc.syscall.argtypes = [ctypes.c_long, ctypes.c_uint, ctypes.c_void_p]
libc.syscall.restype = ctypes.c_long

for i in range(24):
    entries = (8, 32, 128)[i % 3]
    params = ctypes.create_string_buffer(120)
    fd = libc.syscall(425, entries, params)
    if fd < 0:
        error = ctypes.get_errno()
        raise OSError(error, os.strerror(error), f'io_uring_setup({entries})')
    os.close(fd)

# Ring finalizers run asynchronously; give their workqueue a bounded chance
# to drain before reporting success to the VM gate.
time.sleep(0.2)
print('IO_URING_RING_LIFECYCLE_PASS')

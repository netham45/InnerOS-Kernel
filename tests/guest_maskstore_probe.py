"""Guest-side probe (run inside the LKL guest under the translator): AVX2 VMASKMOVPS store at the end of a mapped page whose next page is PROT_NONE.
mode "tail": only the 4 in-page lanes active -> must succeed (hardware masked-lane semantics; the translator copies the instruction verbatim and never
pre-qualifies its footprint). mode "full": all 8 lanes active -> must SIGSEGV (negative control). Native evidence 2026-11-05: tail stored_ok, full rc=139.
Run: python3 maskstore.py tail; python3 maskstore.py full"""
import ctypes, mmap, sys, struct
code = bytes.fromhex("c5fd76c0" "c5fe6f0e" "c4e2752e07" "c5f877" "c3")
buf = mmap.mmap(-1, 4096, prot=mmap.PROT_READ|mmap.PROT_WRITE|mmap.PROT_EXEC)
buf.write(code)
addr = ctypes.addressof(ctypes.c_char.from_buffer(buf))
fn = ctypes.CFUNCTYPE(None, ctypes.c_void_p, ctypes.c_void_p)(addr)
libc = ctypes.CDLL(None, use_errno=True)
libc.mmap.restype = ctypes.c_void_p
libc.mmap.argtypes = [ctypes.c_void_p, ctypes.c_size_t, ctypes.c_int, ctypes.c_int, ctypes.c_int, ctypes.c_long]
base = libc.mmap(None, 8192, 3, 0x22, -1, 0)
assert libc.mprotect(ctypes.c_void_p(base + 4096), 4096, 0) == 0
mode = sys.argv[1]
mask = (ctypes.c_uint32 * 8)(*([0xffffffff] * (4 if mode == "tail" else 8) + [0] * (0 if mode != "tail" else 4)))
dst = base + 4096 - 16
fn(dst, ctypes.addressof(mask))
ok = bytes((ctypes.c_char * 16).from_address(dst).raw) == b"\xff" * 16
print("maskstore", mode, "stored_ok" if ok else "BAD")

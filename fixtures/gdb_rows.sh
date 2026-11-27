#!/bin/sh
# gdb_rows.sh: gdb (stock distribution gdb) debugging a dynamically linked x86-64 and i386 program in the guest, batch mode, one PASS/FAIL line per row; exit 0 = all rows pass.
# Needs gdb, gcc, gcc-multilib (libc6-i386) in the guest (Debian: apt-get install gdb gcc gcc-multilib).  Companion of fixtures/ptrace_regs_abi.c (the same facts at the ptrace level).
# Rows per ABI: gdb picks the right architecture (no "not compatible with reported target architecture" warning), break main / run / bt / next / step / finish / info registers / x/i $pc / info
# sharedlibrary / software watchpoint / continue to exit, and the registers show cs 0x33 (x86-64) or 0x23 (i386).  Hardware watchpoints are not covered: debug registers are not implemented
# (POKEUSER of them is accepted and ignored), gdb's `watch` is run with `set can-use-hw-watchpoints 0`.
set -u
W=${GDB_ROWS_DIR:-/tmp/gdb-rows}; mkdir -p "$W"; cd "$W"
cat > t.c <<'EOC'
#include <stdio.h>
volatile int g;
int add(int a, int b)
{
	return a + b;
}
int main(void)
{
	int s = 0;
	for (int i = 0; i < 3; i++) {
		s = add(s, i);
		g = s;
	}
	printf("s=%d\n", s);
	return s == 3 ? 0 : 1;
}
EOC
fail=0; total=0
row() { total=$((total+1)); if [ "$2" = ok ]; then echo "PASS $1"; else echo "FAIL $1 :: $3"; fail=$((fail+1)); fi; }
have() { grep -q -E -- "$2" "$1"; }
for abi in 64 32; do
  if [ $abi = 32 ]; then F=-m32; want_cs=0x23; name=i386; else F=; want_cs=0x33; name=x86-64; fi
  gcc $F -g -O0 -o t$abi t.c 2> build$abi.err || { row "$name: build" fail "$(head -2 build$abi.err)"; continue; }
  G="timeout 300 gdb -nx -batch"
  $G -ex "break main" -ex run -ex bt -ex "info registers pc cs ss" -ex "x/i \$pc" -ex next -ex next -ex step -ex bt -ex finish -ex "info sharedlibrary" t$abi > out$abi.txt 2>&1
  have out$abi.txt "not compatible|Couldn't get|Cannot access|SIGTRAP|SIGSEGV" && row "$name: no architecture / stray signal errors" fail "$(grep -E 'not compatible|Couldn.t get|SIGTRAP|SIGSEGV' out$abi.txt | head -2)" || row "$name: no architecture / stray signal errors" ok
  have out$abi.txt "Breakpoint 1, main" && row "$name: breakpoint at main hit" ok || row "$name: breakpoint at main hit" fail "$(head -5 out$abi.txt | tr '\n' '|')"
  have out$abi.txt "^#0 +main \(\) at t.c:9" && row "$name: bt shows main" ok || row "$name: bt shows main" fail "bt"
  have out$abi.txt "^cs +$want_cs" && row "$name: cs = $want_cs" ok || row "$name: cs = $want_cs" fail "$(grep '^cs' out$abi.txt)"
  have out$abi.txt "^ss +0x2b" && row "$name: ss = 0x2b" ok || row "$name: ss = 0x2b" fail "$(grep '^ss' out$abi.txt)"
  have out$abi.txt "add \(a=0, b=0\)" && row "$name: step into add" ok || row "$name: step into add" fail "step"
  have out$abi.txt "Value returned is" && row "$name: finish returns a value" ok || row "$name: finish returns a value" fail "finish"
  have out$abi.txt "libc\.so" && row "$name: info sharedlibrary lists libc" ok || row "$name: info sharedlibrary lists libc" fail "sharedlibrary"
  $G -ex "set can-use-hw-watchpoints 0" -ex "break main" -ex run -ex "watch g" -ex continue -ex continue -ex "info registers xmm0" -ex "delete" -ex continue t$abi > wout$abi.txt 2>&1
  have wout$abi.txt "Old value = 0" && have wout$abi.txt "New value = 0|New value = 1" && row "$name: software watchpoint triggers" ok || row "$name: software watchpoint triggers" fail "$(grep -E 'atchpoint|Old|New' wout$abi.txt | head -3 | tr '\n' '|')"
  have wout$abi.txt "exited (normally|with code)" && row "$name: runs to exit" ok || row "$name: runs to exit" fail "$(tail -3 wout$abi.txt | tr '\n' '|')"
  have wout$abi.txt "^xmm0 +\{" && row "$name: xmm0 readable (XSTATE layout)" ok || row "$name: xmm0 readable (XSTATE layout)" fail "$(grep xmm0 wout$abi.txt | head -1)"
done
echo "gdb_rows: $((total-fail))/$total rows pass"
[ $fail = 0 ]

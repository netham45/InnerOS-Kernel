/* SPDX-License-Identifier: GPL-2.0 */
/* Stock Wine's PE32 loader and Windows CRT, without any Wine modifications. */
#include <windows.h>
#include <stdio.h>

_Static_assert(sizeof(void *) == 4, "build this fixture with the i686 MinGW compiler");

int main(void)
{
	DWORD pid = GetCurrentProcessId(), tid = GetCurrentThreadId();

	if (!pid || !tid)
		return 1;
	printf("ia32 Windows hello pointer_bits=32 pid=%lu tid=%lu\n",
		(unsigned long)pid, (unsigned long)tid);
	return 0;
}

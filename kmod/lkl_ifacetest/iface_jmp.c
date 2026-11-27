/* Same-thread tests of the original core/host/host_jmp.S implementation. */
#include <sys/param.h>
#include <sys/errno.h>
#include <sys/systm.h>
#include <sys/pcpu.h>

#include "iface_internal.h"
#include "../../core/host/host_jmp_internal.h"

/*
 * The shared jump header supplies the production returns_twice/noreturn
 * declarations and lkl_host.h's actual struct lkl_host_jb without libc headers.
 * The assembly witness returns normally once, with the native ABI restored;
 * only its calls to host_setjmp/host_longjmp perform the nonlocal transfer.
 * Keep this result-word order in sync with iface_jmp_witness.S.
 */
enum iface_jmp_result_word {
	IFACE_JMP_INITIAL,
	IFACE_JMP_RESUMED,
	IFACE_JMP_VISITS,
	IFACE_JMP_BAD_REGS,
	IFACE_JMP_EXPECTED_RSP,
	IFACE_JMP_OBSERVED_RSP,
	IFACE_JMP_EXPECTED_RIP,
	IFACE_JMP_RETURNED,
	IFACE_JMP_WORDS
};

void iface_jmp_witness(struct lkl_host_jb *jb,
    const unsigned long *registers, unsigned long *result, int value);

static const unsigned long iface_jmp_registers[] = {
	0x1122334455667788UL,
	0x2233445566778899UL,
	0x33445566778899aaUL,
	0x445566778899aabbUL,
	0x5566778899aabbccUL,
	0x66778899aabbccddUL
};

static void
iface_jmp_roundtrip(struct iface_context *ctx, int value)
{
	static const char * const saved_messages[] = {
		"host_setjmp did not save rbx",
		"host_setjmp did not save rbp",
		"host_setjmp did not save r12",
		"host_setjmp did not save r13",
		"host_setjmp did not save r14",
		"host_setjmp did not save r15"
	};
	static const char * const restored_messages[] = {
		"host_longjmp did not restore rbx",
		"host_longjmp did not restore rbp",
		"host_longjmp did not restore r12",
		"host_longjmp did not restore r13",
		"host_longjmp did not restore r14",
		"host_longjmp did not restore r15"
	};
	struct lkl_host_jb jb = { { 0 } };
	unsigned long result[IFACE_JMP_WORDS] = { 0 };
	long expected;
	size_t i;

	expected = value == 0 ? 1 : value;
	iface_jmp_witness(&jb, iface_jmp_registers, result, value);
	iface_check(ctx, result[IFACE_JMP_INITIAL] == 0,
	    "host_setjmp initial return was not zero");
	iface_check(ctx, result[IFACE_JMP_VISITS] == 2,
	    "host_longjmp did not revisit the saved return address exactly once");
	iface_check(ctx, result[IFACE_JMP_RETURNED] == 0,
	    "host_longjmp returned to its caller");
	iface_check(ctx, (long)result[IFACE_JMP_RESUMED] == expected,
	    "host_longjmp did not preserve its value or map zero to one");
	for (i = 0; i < nitems(iface_jmp_registers); i++) {
		iface_check(ctx, jb.r[i] == iface_jmp_registers[i],
		    saved_messages[i]);
		iface_check(ctx, (result[IFACE_JMP_BAD_REGS] & (1UL << i)) == 0,
		    restored_messages[i]);
	}
	iface_check(ctx, jb.r[6] == result[IFACE_JMP_EXPECTED_RSP],
	    "host_setjmp did not save the post-return stack pointer");
	iface_check(ctx, jb.r[7] == result[IFACE_JMP_EXPECTED_RIP],
	    "host_setjmp did not save its actual return address");
	iface_check(ctx,
	    result[IFACE_JMP_OBSERVED_RSP] == result[IFACE_JMP_EXPECTED_RSP],
	    "host_longjmp did not restore rsp from its displaced call frame");
}

int
iface_run_jmp(const char *id, struct iface_context *ctx)
{
	if (strcmp(id, "inline.core.host.host_jmp.S") != 0)
		return (ENOENT);

	ctx->result->observed_errno = 0;
	iface_check(ctx, curthread == ctx->td,
	    "jump test did not start on the invoking thread");
	iface_jmp_roundtrip(ctx, 0);
	iface_jmp_roundtrip(ctx, 0x13579bdf);
	iface_jmp_roundtrip(ctx, -37);
	iface_check(ctx, curthread == ctx->td,
	    "jump test did not finish on the invoking thread");
	return (0);
}

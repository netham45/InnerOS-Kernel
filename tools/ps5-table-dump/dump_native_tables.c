/*
 * lkl_table_dump: JSON of the tables the NATIVE loader builds on this kernel (sysctl debug.lkl_table_dump).  Output format =
 * tools/ps5-table-check.py input (docs/PS5_TABLE_CHECK.md).  The PS5 values come from the user's kernel dump instead.
 */
#include <sys/param.h>
#include <sys/systm.h>
#include <sys/kernel.h>
#include <sys/module.h>
#include <sys/malloc.h>
#include <sys/sbuf.h>
#include <sys/sysctl.h>
#include "lkl_loader.h"

MALLOC_DEFINE(M_LKL, "lkl", "LKL core table dump");

static struct lkl_kimports tab_i;
static struct lkl_kabi tab_k;

static int
dump_sysctl(SYSCTL_HANDLER_ARGS)
{
	struct sbuf sb;
	const char *c;
	int error;

	sbuf_new_for_sysctl(&sb, NULL, 16384, req);
	sbuf_printf(&sb, "{\n  \"target\": \"native\",\n  \"kimports_version\": %u,\n  \"kabi_version\": %u,\n",
	    tab_i.version, tab_k.version);
	sbuf_printf(&sb, "  \"note\": \"native FreeBSD %d table: format example, NOT PS5 values\",\n", tab_k.target_major);
	sbuf_printf(&sb, "  \"kimports\": {\n");
	c = "";
#define X(f) do { sbuf_printf(&sb, "%s    \"%s\": \"0x%lx\"", c, #f, (unsigned long)(uintptr_t)tab_i.f); c = ",\n"; } while (0);
	LKL_KIMPORTS_REQUIRED(X)
	LKL_KIMPORTS_OPTIONAL(X)
#undef X
	sbuf_printf(&sb, "\n  },\n  \"kabi\": {\n    \"capabilities\": %u,\n    \"offsets\": {\n", tab_k.capabilities);
	c = "";
#define X(s, f) do { sbuf_printf(&sb, "%s      \"%s.%s\": %u", c, #s, #f, tab_k.s##_##f); c = ",\n"; } while (0);
	LKL_KABI_OFFSETS(X)
	LKL_KABI_OPTIONAL_OFFSETS(X)
#undef X
	sbuf_printf(&sb, "\n    },\n    \"sizes\": {\n");
	c = "";
#define X(s) do { sbuf_printf(&sb, "%s      \"%s\": %u", c, #s, tab_k.sizeof_##s); c = ",\n"; } while (0);
	LKL_KABI_SIZES(X)
#undef X
	sbuf_printf(&sb, "\n    },\n    \"consts\": {\n");
	c = "";
#define X(n) do { sbuf_printf(&sb, "%s      \"%s\": %u", c, #n, tab_k.k_##n); c = ",\n"; } while (0);
	LKL_KABI_CONSTS(X)
#undef X
	sbuf_printf(&sb, "\n    }\n  }\n}\n");
	error = sbuf_finish(&sb);
	sbuf_delete(&sb);
	return (error);
}

SYSCTL_PROC(_debug, OID_AUTO, lkl_table_dump, CTLTYPE_STRING | CTLFLAG_RD | CTLFLAG_MPSAFE, NULL, 0, dump_sysctl, "A",
    "native lkl_kimports/lkl_kabi tables as JSON");

static int
event(module_t mod, int what, void *arg)
{
	(void)mod; (void)arg;
	if (what == MOD_LOAD)
		lkl_native_tables(&tab_i, &tab_k);
	return (0);
}

static moduledata_t mod_data = { "lkl_table_dump", event, NULL };
DECLARE_MODULE(lkl_table_dump, mod_data, SI_SUB_KLD, SI_ORDER_ANY);

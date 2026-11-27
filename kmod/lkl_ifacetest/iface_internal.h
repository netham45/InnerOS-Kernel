#ifndef LKL_IFACETEST_INTERNAL_H
#define LKL_IFACETEST_INTERNAL_H

#include <sys/param.h>
#include <sys/proc.h>
#include <sys/systm.h>
#include "iface_protocol.h"
#include "../../core/include/lkl_kimports.h"
#include "../../core/include/lkl_kabi.h"

struct iface_context {
    const struct lkl_kimports *imports;
    const struct lkl_kabi *kabi;
    struct thread *td;
    struct iface_result *result;
    uint64_t deadline_ns;
    void *control;
};

static inline bool
iface_check(struct iface_context *ctx, bool ok, const char *message)
{
    ctx->result->checks++;
    if (!ok) {
        ctx->result->failed_checks++;
        if (ctx->result->detail[0] == '\0')
            strlcpy(ctx->result->detail, message, sizeof(ctx->result->detail));
    }
    return ok;
}

int iface_run_import_a(const char *id, struct iface_context *ctx);
int iface_run_import_b(const char *id, struct iface_context *ctx);
int iface_run_import(const char *id, struct iface_context *ctx);
int iface_run_layout(const char *id, struct iface_context *ctx);
int iface_run_inline(const char *id, struct iface_context *ctx);
int iface_run_hook(const char *id, struct iface_context *ctx);
int iface_run_symbol(const char *id, struct iface_context *ctx);
int iface_run_vmstat(const char *id, struct iface_context *ctx);
int iface_run_loader(const char *id, struct iface_context *ctx);
int iface_run_entry_layouts(const char *id, struct iface_context *ctx);
int iface_run_hostvec_layouts(const char *id, struct iface_context *ctx);
int iface_run_jmp(const char *id, struct iface_context *ctx);
int iface_run_declaration(const char *id, struct iface_context *ctx);
void iface_declarations_note_module(void *module, int event);

#endif

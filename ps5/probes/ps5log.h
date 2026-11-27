#ifndef LKLFB_PS5LOG_H
#define LKLFB_PS5LOG_H

#include <stddef.h>
#include <stdint.h>

int ps5log_init(const char *name, uint16_t port);
/* Bind before zygote preinit without starting a thread; ps5log_init adopts it. */
int ps5log_early_listen(uint16_t port);
void ps5log_early_note(const char *message, size_t length);
void ps5log_early_flush(int timeout_ms);
int ps5log_early_active(void);
/* Wait until the collector has been accepted before a probe alters VM state. */
int ps5log_wait_client(int timeout_ms);
/* Once enabled, producers retain records and sleep when the bounded ring is
 * full until every connected collector advances. Emergency writes bypass it. */
void ps5log_enable_backpressure(void);
/* Returns nanoseconds spent waiting for reliable-ring space. */
uint64_t ps5log(const char *fmt, ...)
    __attribute__((format(printf, 1, 2)));
void ps5log_flush_wait(int ms);
/* Send one complete census JSON line, waiting at most timeout_ms for socket
 * backpressure. Unlike ps5log(), it neither splits records nor blocks forever.
 * Failed sends are detectable when subsequent census records arrive. */
int ps5log_census_write(const char *record, size_t length, int timeout_ms);
void ps5log_emergency_write(const char *message, size_t length);
/* Send a terminal record directly, with a bounded wait for socket space;
 * bypass the serve thread and flush the pre-init listener before dying. */
void ps5log_terminal_write(const char *message, size_t length);

#endif

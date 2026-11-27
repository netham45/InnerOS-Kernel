/* FreeBSD stand-in build of ps5wl (the outer compositor of the VM gates): ps5wl's embedded PulseAudio is console audio and not part of what the outer is used for here. */
#include <stdatomic.h>
int ps5wl_pulse_run(const atomic_bool *stop)
{
    (void)stop;
    return 0;
}

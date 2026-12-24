/* Device-interrupt spans. Timestamps are monotonic ns. */
PF_KIND(IRQ_DEFER, 0x708, "a=CPU; b=pending age ns; c=owner kind low32 | IRQ source high32")
PF_KIND(IRQ_PUMP, 0x709, "a=source; b=raise-to-dispatch ns; c=pump index")

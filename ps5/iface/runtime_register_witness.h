#ifndef PS5_IFACE_RUNTIME_REGISTER_WITNESS_H
#define PS5_IFACE_RUNTIME_REGISTER_WITNESS_H

/* User runtime seeds these preserved registers immediately before syscall 504.
 * The independent R9 catalog token is uap[5] in the kernel case. */
#define IFACE_WITNESS_RBX_XOR 0x11111
#define IFACE_WITNESS_RBP_XOR 0x22222
#define IFACE_WITNESS_R12_XOR 0x33333
#define IFACE_WITNESS_R13_XOR 0x44444
#define IFACE_WITNESS_R14_XOR 0x55555
#define IFACE_WITNESS_R15_XOR 0x66666
#define IFACE_WITNESS_STRINGIFY2(value) #value
#define IFACE_WITNESS_STRINGIFY(value) IFACE_WITNESS_STRINGIFY2(value)

#endif

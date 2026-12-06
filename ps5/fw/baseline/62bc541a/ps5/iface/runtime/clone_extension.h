/* Interface-test loader mode only: an owned extension after the native
 * 0x200-byte sysentvec, within the private writable clone vector page.
 * No stock sysentvec field is reused and the user's default loader is unchanged.
 */
#ifndef LKL_PS5_IFACE_CLONE_EXTENSION_H
#define LKL_PS5_IFACE_CLONE_EXTENSION_H
#include <stdint.h>
#define IFACE_CLONE_NATIVE_VECTOR_BYTES 0x200u
#define IFACE_CLONE_EXTENSION_OFFSET 0x200u
#define IFACE_CLONE_EXTENSION_MAGIC UINT64_C(0x3145584543494649)
#define IFACE_CLONE_OWNER_OFFSET 0x208u
#define IFACE_CLONE_ACTIVE_OFFSET 0x210u
#define IFACE_CLONE_SENDSIG_ORIGINAL_OFFSET 0x218u
#define IFACE_CLONE_NATIVE_SENDSIG_FIELD_OFFSET 0x30u
#define IFACE_CLONE_SYSCALL_ORIGINAL_OFFSET 0x220u
#define IFACE_CLONE_FETCH_ORIGINAL_OFFSET 0x228u
#define IFACE_CLONE_SET_ORIGINAL_OFFSET 0x230u
#define IFACE_CLONE_TRAP_ORIGINAL_OFFSET 0x238u
struct iface_clone_extension_v1 {
  uint64_t magic;
  uint64_t owner;
  uint32_t active;
  uint32_t reserved;
  uint64_t sendsig_original;
  uint64_t syscall_original;
  uint64_t fetch_original;
  uint64_t set_original;
  uint64_t trap_original;
};
_Static_assert(sizeof(struct iface_clone_extension_v1) == 64,
               "private vector extension must remain 64 bytes");
_Static_assert(IFACE_CLONE_OWNER_OFFSET ==
                   IFACE_CLONE_EXTENSION_OFFSET +
                       __builtin_offsetof(struct iface_clone_extension_v1, owner),
               "callback owner offset drift");
_Static_assert(IFACE_CLONE_ACTIVE_OFFSET ==
                   IFACE_CLONE_EXTENSION_OFFSET +
                       __builtin_offsetof(struct iface_clone_extension_v1, active),
               "callback active counter offset drift");
_Static_assert(IFACE_CLONE_SENDSIG_ORIGINAL_OFFSET ==
                   IFACE_CLONE_EXTENSION_OFFSET +
                       __builtin_offsetof(struct iface_clone_extension_v1,
                                          sendsig_original),
               "original stock sendsig pointer offset drift");
_Static_assert(IFACE_CLONE_SYSCALL_ORIGINAL_OFFSET ==
                   IFACE_CLONE_EXTENSION_OFFSET +
                       __builtin_offsetof(struct iface_clone_extension_v1,
                                          syscall_original),
               "native syscall callback offset drift");
_Static_assert(IFACE_CLONE_FETCH_ORIGINAL_OFFSET ==
                   IFACE_CLONE_EXTENSION_OFFSET +
                       __builtin_offsetof(struct iface_clone_extension_v1,
                                          fetch_original),
               "native fetch callback offset drift");
_Static_assert(IFACE_CLONE_SET_ORIGINAL_OFFSET ==
                   IFACE_CLONE_EXTENSION_OFFSET +
                       __builtin_offsetof(struct iface_clone_extension_v1,
                                          set_original),
               "native retval setter offset drift");
_Static_assert(IFACE_CLONE_TRAP_ORIGINAL_OFFSET ==
                   IFACE_CLONE_EXTENSION_OFFSET +
                       __builtin_offsetof(struct iface_clone_extension_v1,
                                          trap_original),
               "native trap callback offset drift");
#endif

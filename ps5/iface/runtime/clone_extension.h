/* Interface-test loader mode only: an owned extension after the native
 * sysentvec, within the private writable clone vector page. Its starting
 * offset comes from the loader's validated firmware table; no stock sysentvec
 * field is reused and the user's default loader is unchanged.
 */
#ifndef LKL_PS5_IFACE_CLONE_EXTENSION_H
#define LKL_PS5_IFACE_CLONE_EXTENSION_H
#include <stdint.h>
#include "../../../core/target/ps5/ps5_fw_ids.h"
#define IFACE_CLONE_NATIVE_VECTOR_BYTES \
  PS5_IFACE_CLONE_FW_VALUE(PS5_FW_LOADER_PROFILE_SYSENTVEC_SIZE)
#define IFACE_CLONE_EXTENSION_OFFSET IFACE_CLONE_NATIVE_VECTOR_BYTES
#define IFACE_CLONE_EXTENSION_MAGIC UINT64_C(0x3145584543494649)
#define IFACE_CLONE_OWNER_OFFSET (IFACE_CLONE_EXTENSION_OFFSET + \
  __builtin_offsetof(struct iface_clone_extension_v1, owner))
#define IFACE_CLONE_ACTIVE_OFFSET (IFACE_CLONE_EXTENSION_OFFSET + \
  __builtin_offsetof(struct iface_clone_extension_v1, active))
#define IFACE_CLONE_SENDSIG_ORIGINAL_OFFSET (IFACE_CLONE_EXTENSION_OFFSET + \
  __builtin_offsetof(struct iface_clone_extension_v1, sendsig_original))
#define IFACE_CLONE_NATIVE_SENDSIG_FIELD_OFFSET \
  PS5_IFACE_CLONE_FW_VALUE(PS5_FW_KABI_OFFSET_SYSENTVEC_SV_SENDSIG)
#define IFACE_CLONE_SYSCALL_ORIGINAL_OFFSET (IFACE_CLONE_EXTENSION_OFFSET + \
  __builtin_offsetof(struct iface_clone_extension_v1, syscall_original))
#define IFACE_CLONE_FETCH_ORIGINAL_OFFSET (IFACE_CLONE_EXTENSION_OFFSET + \
  __builtin_offsetof(struct iface_clone_extension_v1, fetch_original))
#define IFACE_CLONE_SET_ORIGINAL_OFFSET (IFACE_CLONE_EXTENSION_OFFSET + \
  __builtin_offsetof(struct iface_clone_extension_v1, set_original))
#define IFACE_CLONE_TRAP_ORIGINAL_OFFSET (IFACE_CLONE_EXTENSION_OFFSET + \
  __builtin_offsetof(struct iface_clone_extension_v1, trap_original))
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
_Static_assert(__builtin_offsetof(struct iface_clone_extension_v1, owner) == 8,
               "callback owner offset drift");
_Static_assert(__builtin_offsetof(struct iface_clone_extension_v1, active) == 16,
               "callback active counter offset drift");
_Static_assert(__builtin_offsetof(struct iface_clone_extension_v1, sendsig_original) == 24,
               "original stock sendsig pointer offset drift");
_Static_assert(__builtin_offsetof(struct iface_clone_extension_v1, syscall_original) == 32,
               "native syscall callback offset drift");
_Static_assert(__builtin_offsetof(struct iface_clone_extension_v1, fetch_original) == 40,
               "native fetch callback offset drift");
_Static_assert(__builtin_offsetof(struct iface_clone_extension_v1, set_original) == 48,
               "native retval setter offset drift");
_Static_assert(__builtin_offsetof(struct iface_clone_extension_v1, trap_original) == 56,
               "native trap callback offset drift");
#endif

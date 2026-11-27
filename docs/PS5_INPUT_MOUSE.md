# Relative mouse device (LKL_INPUT_MOUSE, hwgl14u)

`LKL_INPUT_MOUSE = 4u` (append-only after GAMEPAD = 3, `core/include/lkl_bridge_abi.h`): a fifth virtio-input device, "LKL virtio mouse" (vendor 0x1af4, product 6 = kind + 2, BUS_VIRTUAL), created with the touchpad and the gamepad under `LKL_BOOT_F_PAD_INPUT` (boot.c) and fed through the same `LKL_BRIDGE_A_INPUT` / `lkl_dev_input_post` path (1..8 events per batch, one SYN_REPORT appended).  Capabilities: EV_KEY BTN_LEFT/RIGHT/MIDDLE/SIDE/EXTRA (0x110..0x114), EV_REL REL_X, REL_Y, REL_HWHEEL, REL_WHEEL, REL_WHEEL_HI_RES, REL_HWHEEL_HI_RES; no EV_ABS, no INPUT_PROP.  The core passes the deltas unmodified: the guest's libinput applies the pointer acceleration, as on real hardware.  The tablet stays for absolute pointing (warps, nested compositors).

Why: with the native mouse on the tablet path every motion went wl_pointer -> absolute position -> guest, with cursor feedback between them (docs on the cursor round trip); a relative device is what real mice are and what games/pointer-lock expect.

Header: a new `lkl_bridge_abi.h` seal (the compositor restages against it).  Test: `core_gpu_host.py --only input_configs` (name, ids, event bits, key bits, rel bits, no abs/props).

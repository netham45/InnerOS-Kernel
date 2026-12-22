# Relative mouse device (LKL_INPUT_MOUSE, hwgl14u)

`LKL_INPUT_MOUSE = 4u` (`core/include/lkl_bridge_abi.h`): the "InnerOS Mouse" virtio-input device (vendor 0x1af4, product 6, BUS_VIRTUAL), created alongside the touchpad and four gamepad transports under `LKL_BOOT_F_PAD_INPUT` and fed through `LKL_BRIDGE_A_INPUT` (1–8 events per batch, one SYN_REPORT appended). Capabilities: EV_KEY BTN_LEFT/RIGHT/MIDDLE/SIDE/EXTRA (0x110–0x114), EV_REL REL_X, REL_Y, REL_HWHEEL, REL_WHEEL, REL_HWHEEL_HI_RES, REL_WHEEL_HI_RES; no EV_ABS, no INPUT_PROP. The core passes the deltas unmodified: the guest's libinput applies pointer acceleration, as on real hardware. The tablet stays for absolute pointing (warps, nested compositors).

Why: with the native mouse on the tablet path every motion went wl_pointer -> absolute position -> guest, with cursor feedback between them (docs on the cursor round trip); a relative device is what real mice are and what games/pointer-lock expect.

Header: a new `lkl_bridge_abi.h` seal (the compositor restages against it).  Test: `core_gpu_host.py --only input_configs` (name, ids, event bits, key bits, rel bits, no abs/props).

## Controller slots

The frontend and core must be built against the same `lkl_bridge_abi.h`. `LKL_BRIDGE_A_PAD_PRESENT` attaches or detaches a gamepad input device in Linux, named after the controller the frontend reports (`pad_name`, for example `DualSense Wireless Controller`) or `InnerOS Controller` when it cannot tell; the underlying virtio-MMIO slots stay in place. Each connected slot has its own evdev and joydev node. Neither the device names nor the `/dev/input/event*` or `js*` suffixes carry the player number. An unplug ends that device's lifetime even if another controller immediately takes its slot.

Gamepad reports share the usual input posting action. Linux `FF_RUMBLE` effects go back through each slot's status queue, and `LKL_BRIDGE_A_PAD_RUMBLE` reads the latest strong/weak levels for all four slots. Disconnect invalidates effects from the old device. Neither the touchpad nor the mouse is a gamepad.

A DualShock 4 on Bluetooth does not rumble through the pad library: Sony's pad driver writes zero motors into every output report it builds for a DualShock 4 while a PS5 app has the focus (the light bar is sent). The frontend therefore passes that controller's levels and its Bluetooth address (from the pad library's device record) with `LKL_BRIDGE_A_PAD_DS4_RUMBLE`, and the core writes them through the Bluetooth stack's own DualShock 4 output with only the motor flag valid (`core/target/ps5/ps5_bthid.c`). The core rewrites running motors every 50 ms, because Sony's own reports overwrite them, and stops them when the frontend asks, when it hears nothing from the frontend for 2 s, and at the halt. `ENODEV` (the core does not list that controller yet) is asked again at the frontend's next 500 ms renewal; any other refusal (an older core, no Bluetooth facts) makes the frontend use `scePadSetVibration` as before. Test: `tests/ps5_bthid_host.py`.

Transport regression: `tests/core_snd_host.py --only input_gamepads`.

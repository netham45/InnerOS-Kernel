# VIRTIO_GPU_F_EDID: the scanout's EDID

Status: implemented (`core/dev/dev_gpu.c` do_edid, `core/dev/dev_gpu_edid.inc`), host-tested (`tests/gpu_edid_host.c`, `test_edid` in `tests/core_gpu_host_scanout.inc`); console-tested (every console session from hwgl13q on: `+edid` and KDE at 1920x1080 without a manual mode set, g26/g27). PS5 default ON (`LKL_TARGET_GPU_EDID 1` in `core/include/lkl_target.h`; the FreeBSD tier keeps 0 = the legacy device). `gpu_edid_enable` is a variable so the host tests run both.

## Why

P-run evidence (`g26-hwgl13n-r4s4p-gravitymark-governor-9530.log`, `...-glmark2-twice-guest-kscreen.log`): the guest's greeter ran 1920x1080 (the presenter was connected from the guest's BOOT), then KDE switched the output to 1024x768 at the start of the user session (`kscreen.xrandr: Requested screen size is QSize(1024, 768)`) although the DRM mode list was fine (1920x1080 first, `+preferred`). Cause (read-only, in the guest): a SAVED kscreen config `~/.local/share/kscreen/{outputs/,}cca5b2c6a5fbfdc9ff2f84ca107a2982` that names `Virtual-1` 1024x768@60: without an EDID the output has no identity but its connector name, so any old 1024x768 choice is re-applied for ever. The device offered `-edid` (no feature) and answered GET_EDID with ERR_UNSPEC.

## What the device does

- Feature bit 1 (`VIRTIO_GPU_F_EDID`) is offered when a scanout is configured (`lkl_gpu_cfg.scanout_w != 0`) and `gpu_edid_enable` is set.
- `GET_EDID` (0x010a, `{hdr, scanout, padding}`) -> `OK_EDID` (0x1104, `{hdr, size = 128 or 256, padding, edid[1024]}`): scanout 0 only (any other: ERR_INVALID_PARAMETER; a short request too); with no scanout or the feature off: ERR_UNSPEC as before.
- The EDID (`gpu_edid_build(out, w, h, identity)`, a pure function of the scanout's CURRENT mode `cfg_w x cfg_h` and the display's identity):
  - EDID 1.4, digital 8 bpc; manufacturer ID and monitor name are the connected TV's or monitor's when the compositor reports them (its wl_output description `monitor:PPP:XXXX:name`), otherwise `NOS` and `InnerOS` (the EDID name field holds 13 characters); product and serial are always 1. `NOS` is in nobody's PNP list and descriptor 2 is then a blank `0xfe` text, so KWin labels the display `InnerOS` with no maker in front; detailed timing 2 moves unchanged into a CTA-861 extension. `edid-decode --check` reports that one blank string. sRGB, physical size 600 mm wide (aspect from the mode: the guest's DPI stays about 90-120 at 1080p..4K);
  - detailed timing 1 = the preferred mode at 60 Hz with CVT reduced-blanking timings (1920x1080: 138.5 MHz, 2080x1111; 3840x2160: 533 MHz, the 16-bit 10 kHz pixel-clock field allows up to 655 MHz);
  - detailed timing 2 = the next standard mode strictly below it (1920x1080, 1280x720, 1024x768, 800x600) or a dummy descriptor (in the extension for our own identity);
  - range limits 24-75 Hz, 20-160 kHz, max clock 660 MHz, default GTF, EDID byte 24 bit 0 (continuous frequency) set: Linux's `drm_add_edid_modes` then adds every DMT / GTF mode inside the range, so the guest lists all the standard modes up to the native one (4K, 1440p, 1080p, 1600x900, 1280x720 ...), the native one `+preferred`;
  - standard timings: 1920x1080, 1280x720, 1600x900, 1680x1050, 1280x800, 1440x900, 1024x768, 800x600 at 60 Hz; established 640x480, 800x600, 1024x768.
- A mode change (the Wayland presenter's configure / wl_output mode -> `gpu_sc_connection`, or `lkl_dev_gpu_display` for the headless presenter) already updates `cfg_w/cfg_h` and raises the DISPLAY config event; the Linux driver then fetches `GET_DISPLAY_INFO` AND (with the feature) the EDID again, so the EDID follows the mode with no extra path. `GET_DISPLAY_INFO` is unchanged (scanout 0 = the current mode, `enabled` = presenter connected: a real compositor disconnect stays a hot-unplug).
- An EDID gives KDE an output identity that is not just `Virtual-1`: the stale saved 1024x768 no longer matches and KDE starts from the preferred (native) mode.

## Bounds (ABI for the compositor)

`w, h >= 32`, `w * h <= 3840 * 2160` (GPU_SC_MAX_PIXELS), 60 Hz in the EDID (`scanout_hz` only paces the headless presenter; the Wayland presenter follows its frame callbacks). `boot_args.gpu_scanout_w/h` is the INITIAL mode only; later changes arrive through the presenter's configure.

## Tests

`python3 tests/gpu_edid_host.c` (compile + run; an independent decoder checks every standard mode up to 4K: checksum, version, preferred timing = the mode at 59-60 Hz, reduced blanking, the second timing smaller, range limits cover the line rate and the pixel clock, name, standard timings, the exact known 1080p CVT-RB bytes `1a 36 80 a0 70 38 1f 40`), and `python3 tests/core_gpu_host.py --only edid` (feature absent without a scanout, offered with one, GET_EDID round trip, scanout 1 and a short request refused, a mode change raises the DISPLAY event and the next EDID has the new preferred mode, 1280x720 and 3840x2160, the legacy device with `gpu_edid_enable = 0`). The default `core_gpu_host.py` build is the PS5 value (EDID on); `--no-edid` / `--freebsd` build the FreeBSD value.

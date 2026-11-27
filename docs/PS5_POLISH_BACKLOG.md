# PS5 final-polish backlog

Status: tracked only (user, 2026-11-21). Not scheduled: these come after the
PS5 desktop is functional end to end. Nothing here is authorized work yet.

## Items

1. **First-run "how to exit / sleep properly" prompt.** A one-time prompt that
   shows the user how to quit or suspend cleanly instead of hard-exiting.

2. **Installed-distro manager (launcher).** For users without per-distro icons
   on the PS5 home menu: a launcher where they add and remove entries. Probably
   a PS5-side Wayland client. It would also create and remove virtual disk
   images on internal storage, M.2 and USB. Network storage: look into after
   polish.

3. **Multiple dashboard icons.** Several icons on the PS5 dashboard, each
   launching a different distro.

4. **Custom Linux apps on the dashboard.** Icons for individual Linux apps, not
   just whole distros. Open question: hard to do in a distro-neutral way.

5. **No ISO or disk given.** What the kernel does when started with neither.
   Idea: a built-in squashfs setup environment that lets the user create a
   disk on the PS5 and run buildroot for various distros. Alternative: build
   the images with GitHub Actions and download them from there. Open: which.

6. **Microphone input.** No capture device in the guest today. Expose a
   virtio-snd input stream backed by the PS5's mic (controller/headset) so
   stock PipeWire sees a source. After everything else works (user,
   2026-11-21).

7. **Look into: per-controller audio in/out.** Exploratory, not committed
   (user, 2026-11-21): find out how the PS5 exposes each DualSense's speaker,
   headset jack and mic (separate sceAudioOut/sceAudioIn ports per user/pad?),
   and whether they could appear in Linux as separate PipeWire sinks/sources.

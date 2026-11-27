# libps5compat

This directory is the repository-owned PS5 libc compatibility layer. The
compiler proxy in `../cross/` injects these overlay headers and links the
archive with the matching `--wrap` options.

The implementation originated from the PS5 shim imported during P1 and is now
maintained here. Build and run its native regression suite with:

```sh
make ps5-compat
```

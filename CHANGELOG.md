# Changelog

## 1.1.0 — 2026-12-06

### Changed
- State is kept per instance and per device, keyed by the dispatch pointer and protected by a mutex, instead of in global variables. Destroying the newest of two instances and then using the oldest used to crash the process; it now works. Entries are removed in `vkDestroyInstance` and `vkDestroyDevice`.
- `vkGetInstanceProcAddr` only returns a hook when the next layer or the driver provides the function.
- One status line per process, `reims-pascal-fix 1.1.0: hide=... single-queue=on|off fifo=on|off`, replaces the three per-fix lines. `reims-pascal-fix: hiding <extension>` is still printed when the driver actually offers the extension. The layer stays silent outside QEMU unless one of its variables is set.
- Manifest `implementation_version` is now `2`.

### Added
- MAILBOX is also removed from `vkGetPhysicalDeviceSurfacePresentModes2EXT` and from the compatible-modes list of `vkGetPhysicalDeviceSurfaceCapabilities2KHR` (`VK_KHR/EXT_surface_maintenance1`).
- `vkCreateDevice` drops a hidden extension that a caller enables anyway, working on a copy of the create info. The Khronos loader already rejects it with `VK_ERROR_EXTENSION_NOT_PRESENT`, so this only matters for callers that reach the layer some other way.
- `./install.sh --on-demand` installs a manifest with `enable_environment`, so the layer is only loaded when `REIMS_PASCAL_FIX_ENABLE=1` is set.
- `make test`: `tests/multi-instance.c` (several instances and devices, destruction order, two threads) and `tests/check.sh` (with and without the fixes, and `vulkaninfo` renamed to `qemu-system-test`). Built with `-Wall -Wextra -Werror`.
- README sections on testing (including a QMP-based smoke test) and on the measured performance cost.

### Documentation
- The queue race is now described as the likely cause of the flicker, not a proven one: Khronos synchronization validation found no hazard on images or across queues while the flicker was reproduced.
- Guest stalls (`waiter N waited 2s for stamp ...`) seen with several queues are documented; the single queue removes them too.
- MotionMark 1.3.2: the single queue's cost is within the noise. Without FIFO the guest's frame cadence halves (45 fps instead of 90 fps).

## 1.0.0 — 2026-12-06 (commit `31532b3`, untagged)

- First release: hides `VK_NV_linear_color_attachment`, with an optional single queue per family and optional FIFO, only inside `qemu-system*` processes.

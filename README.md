# fix-macos-reims-vgpu

**English** | [Português](README.pt-BR.md)

A small Vulkan layer that lets macOS guests run on **NVIDIA Pascal GPUs** (tested on a GTX 1050 Ti) through [reims-vgpu](https://github.com/steelbrain/reims-vgpu). Without it, macOS installs fine but the screen stays black at Setup Assistant. With only the first fix, the desktop shows up but flickers.

The layer is called `VK_LAYER_reims_pascal_fix`, and its files, settings and log lines use the `reims-pascal-fix` prefix.

Full write-up, with the whole investigation: https://genersonsilva.com.br/artigos/macos-vm-gtx-1050-ti/

## Background

reims-vgpu adds an `apple-gfx-pci` device to QEMU. macOS uses it through its own paravirtual GPU driver (AppleParavirtGPU), and the Metal commands sent by the guest are translated to Vulkan on the host by the [metal2vulkan](https://github.com/steelbrain/metal2vulkan) runtime. On AMD (RADV) and on lavapipe this works out of the box. On a GTX 1050 Ti with driver 580, two problems showed up.

### 1. Black screen at Setup Assistant

The guest is alive (VoiceOver talks, the cursor moves), but nothing else is drawn.

metal2vulkan has two ways to deal with textures that live in guest memory, imported on the host with `VK_EXT_external_memory_host`:

- **linear path:** when the driver exposes `VK_NV_linear_color_attachment`, it renders in place into linear images over the imported memory;
- **shadowed path:** otherwise it renders into a regular "shadow" image, copying texels in before each use and back after each write.

The NVIDIA driver exposes the extension on Pascal, so the linear path is chosen, and on this hardware it produces no visible output. RADV and lavapipe don't have the extension, use the shadowed path and render correctly. That difference is what pointed to the cause.

**Fix 1:** hide `VK_NV_linear_color_attachment` from `vkEnumerateDeviceExtensionProperties`. metal2vulkan falls back to the shadowed path and Setup Assistant appears.

### 2. Flicker

With the screen working, some regions blink for a frame, showing old or empty content. It is easy to reproduce by clicking the desktop after playing a video, and it also shows up during boot. It happens at 60 Hz and gets worse at 120 Hz.

NVIDIA exposes 16 graphics queues in a single family; RADV and lavapipe expose one, and never showed the flicker. With more than one queue, the guest also stalls at times: reims-vgpu logs `waiter N waited 2s for stamp ...` with commands pending, and the guest can freeze. Neither problem has shown up with a single queue.

The likely cause is a race between queues. In the shadowed path, the texture the guest renders to and the texture the host presents are different runtime objects backed by the same memory, and work spread across parallel queues may not be ordered against that shared memory, so the host can read it before the shadow copy back is done. **This is not proven:** the Khronos synchronization validation (1.4.341), run with and without the single queue while reproducing the flicker, reported no hazard on images or across queues. It does not see accesses made outside Vulkan, such as the guest CPU writing the same pages, so the race may be there.

**Fix 2:** report `queueCount = 1` in `vkGetPhysicalDeviceQueueFamilyProperties` (and the `2`/`2KHR` variants). Everything runs on one queue, and both the flicker and the stalls are gone.

### 3. FIFO present mode (optional)

The layer can also remove `VK_PRESENT_MODE_MAILBOX_KHR` from the present modes, so the QEMU window uses FIFO. It was tested as a flicker fix first and did **not** solve it alone, but it stayed in the final setup that has been in daily use. On KDE Plasma with driver 580 MAILBOX is not offered anyway. On GNOME it is, and there FIFO turned out to matter: with MAILBOX, MotionMark measured the guest's frame rate at half (45 fps instead of 90 fps; see [Known limits](#known-limits)).

Things that were tried and made no difference to the flicker: forcing FIFO, turning `DontCare` loads into `Load` in metal2vulkan, and always copying the whole shadow texture back.

## Tested setup

| | |
|---|---|
| CPU | Intel Xeon E5-2680 v4 (Broadwell-EP) |
| GPU | NVIDIA GeForce GTX 1050 Ti (Pascal), driver 580 |
| Hosts | Ubuntu 26.04 (GNOME, Wayland) and Manjaro-based distro (KDE Plasma, Wayland) |
| Guest | macOS 15.7 (24H241) |
| reims-vgpu | `c099dd5a`, metal2vulkan `720ef1ce` |
| How the VM was run | [OSX-REIMS](https://www.osx-reims.com) 0.6.0 on Ubuntu; a plain QEMU command line on the Manjaro-based host |
| Layer version | 1.1.0 tested on the real VM through OSX-REIMS (fullscreen, Wayland, stock QEMU binary) and on a test VM over throwaway overlays (smoke test, synchronization validation, MotionMark) |

Other Pascal cards should behave the same, since the extension and the queue layout come from the driver, but this was not tested. Turing and newer cards were not tested either.

The macOS VM itself was installed and run with [OSX-REIMS](https://www.osx-reims.com), a project by Universo Hackintosh that brings reims-vgpu and an already configured macOS VM together on Ubuntu. The layer does not depend on it: it works with any QEMU started with reims-vgpu's `apple-gfx-pci` device, and it was also tested that way.

## Install

Requirements: `gcc`, `make` and the Vulkan loader. No Vulkan headers are needed.

```bash
git clone https://github.com/generson-a-silva/fix-macos-reims-vgpu.git
cd fix-macos-reims-vgpu
./install.sh
```

This installs the layer for the current user, in `~/.local/share/vulkan/implicit_layer.d`, with all three fixes enabled. Other options:

```bash
./install.sh --extension-only   # only fix 1
./install.sh --on-demand        # load the layer only when REIMS_PASCAL_FIX_ENABLE=1 is set
sudo ./install.sh --system      # for every user, in /etc/vulkan/implicit_layer.d
./uninstall.sh                  # remove (use sudo to remove the system install too)
```

Start the VM as usual. The QEMU output should contain:

```
reims-pascal-fix 1.1.0: hide=VK_NV_linear_color_attachment single-queue=on fifo=on
reims-pascal-fix: hiding VK_NV_linear_color_attachment
```

The first line shows the active fixes; the second confirms the driver offered the extension and the layer removed it. Outside QEMU the layer prints nothing.

`--on-demand` installs a manifest with `enable_environment`, so the Vulkan loader only loads the layer in processes started with `REIMS_PASCAL_FIX_ENABLE=1`. Every other program runs without it. Use it with your own launch script; OSX-REIMS needs the default mode, since its environment can't be changed.

## Configuration

By default the layer only acts on processes named `qemu-system*`. Games and other Vulkan apps are not touched.

| Fix | File (read only by QEMU) | Environment variable (any process) |
|---|---|---|
| hide extensions | always on in QEMU | `REIMS_PASCAL_FIX_HIDE_EXTENSIONS=VK_ext_a,VK_ext_b` |
| single queue | `~/.config/reims-pascal-fix/single-queue` (empty file) | `REIMS_PASCAL_FIX_SINGLE_QUEUE=1` (or `0` to turn off) |
| FIFO | `~/.config/reims-pascal-fix/present-mode` containing `fifo` | `REIMS_PASCAL_FIX_PRESENT_MODE=fifo` |
| whole layer off | | `REIMS_PASCAL_FIX_DISABLE=1` |

Files under `/etc/reims-pascal-fix/` are used when the user files don't exist.

## How it works

`src/reims_pascal_fix.c` is a single C file, about 500 lines, with no Vulkan headers. Only the few types the dispatch chain needs are declared by hand. State is kept per instance and per device, keyed by the handle's dispatch pointer and protected by a mutex, so several instances and devices can live side by side.

It hooks into the loader through `VK_STRUCTURE_TYPE_LOADER_INSTANCE_CREATE_INFO` / `LOADER_DEVICE_CREATE_INFO` and intercepts only:

- `vkEnumerateDeviceExtensionProperties` (fix 1);
- `vkGetPhysicalDeviceQueueFamilyProperties`, `...2` and `...2KHR` (fix 2);
- `vkGetPhysicalDeviceSurfacePresentModesKHR`, `...PresentModes2EXT` and the compatible-modes list of `vkGetPhysicalDeviceSurfaceCapabilities2KHR` (fix 3);
- `vkCreateDevice` (drops a hidden extension if a caller enables it anyway), `vkDestroyInstance` and `vkDestroyDevice` (bookkeeping).

Everything else goes straight to the next layer or the driver.

## Testing

### Quick check without a VM

Rename a copy of `vulkaninfo` so the layer treats it as QEMU:

```sh
cp "$(command -v vulkaninfo)" /tmp/qemu-system-test
/tmp/qemu-system-test --summary 2>&1 | grep reims-pascal-fix   # the three fixes
vulkaninfo --summary 2>&1 | grep -c reims-pascal-fix           # 0: silent outside QEMU
```

### Unit tests

```sh
make test
```

Builds the layer with `-Wall -Wextra -Werror` and runs `tests/check.sh`, using a temporary `HOME` so an installed copy is not involved:

- `tests/multi-instance.c` keeps two instances and two devices alive, destroys the newest first and keeps using the oldest, then creates and destroys instances from two threads. It runs with the fixes forced on through variables, with no variables (nothing may change) and with `REIMS_PASCAL_FIX_DISABLE=1`.
- `vulkaninfo`, normally and renamed to `qemu-system-test`: the fixes and the status line inside, nothing outside.

### Smoke test with the real guest

After any update (driver, reims-vgpu, the layer), the question is simple: does the guest still reach the login screen? It can be automated with QEMU's QMP socket, without a window:

1. Boot the VM on throwaway qcow2 overlays (`qemu-img create -f qcow2 -b <disk> -F qcow2 overlay.qcow2`), with `-display none`, `REIMS_VGPU_WINDOW=0` and `-qmp unix:qmp.sock,server=on,wait=off`.
2. Every 15 s, take a `screendump` over QMP.
3. **Pass** when two captures in a row look like the login screen; **fail** if that doesn't happen within 6 minutes. Quit with the QMP `quit` command.

Counting non-black pixels is not enough: the EFI boot screen (grey, with the Apple logo) is 100% non-black. Comparing each capture with a reference screenshot of the login screen works well. Measured RMSE (ImageMagick `compare -metric RMSE`, normalized, at 480×270) against the reference:

| Screen | Non-black samples | RMSE |
|---|---|---|
| login | 99% | 0.03 |
| black screen (bug 1) | 0% | 0.23 |
| EFI boot screen | 100% | 0.59 |

A threshold of 0.12 separates them. The test must also **fail** with `REIMS_PASCAL_FIX_DISABLE=1`, otherwise it proves nothing.

## Known limits

- **Not an upstream fix.** These are workarounds. The proper fix belongs in metal2vulkan: either the linear path on Pascal or the cross-queue synchronization for aliased memory.
- **Performance cost.** Measured with MotionMark 1.3.2 in Safari, 3 runs per setup, on the test VM (GNOME Wayland, 120 Hz monitor, 1920×1080 guest):

  | Setup | Scores | Mean ± SD | Target frame rate |
  |---|---|---|---|
  | all fixes | 196.48 · 220.13 · 216.85 | 211.15 ± 12.81 | 90 fps |
  | without single queue | 221.06 · 212.67 · 217.14 | 216.96 ± 4.20 | 90 fps |
  | without FIFO | 496.33 · 525.38 · 537.42 | 519.71 ± 21.12 | 45 fps |

  The single queue's cost is within the noise: not measurable. The scores without FIFO are **not comparable**: MotionMark picks its target frame rate from the browser's frame cadence and scores the complexity sustained at it. Without FIFO the cadence it measured was half (45 fps), so the lower target gives higher numbers. FIFO costs nothing and keeps the frame rate up.
- **Boot tearing remains.** Before the paravirtual driver loads, the EFI framebuffer is shown with a diagonal tear. This is unrelated to the layer and only cosmetic.
- **`VK_EXT_external_memory_host` is required.** Hiding it makes the runtime abort; there is no dma-buf-only path.

## How this was made

The investigation and the fixes were done with the help of Claude, through the Claude Desktop app, over several hours of debugging and many test runs: comparing NVIDIA against lavapipe, reading the metal2vulkan source, frame-by-frame analysis of screen recordings, and trying hypotheses that were later ruled out (FIFO, `DontCare` loads, full shadow copy-back) before reaching the single-queue fix. Every fix was tested on the real VM before being kept.

## Credits

- [reims-vgpu](https://github.com/steelbrain/reims-vgpu) and [metal2vulkan](https://github.com/steelbrain/metal2vulkan) by steelbrain, which do all the heavy lifting.
- [OSX-REIMS](https://www.osx-reims.com) by Universo Hackintosh, used to install and run the configured macOS VM in these tests.
- This repository only contains the layer and the notes on how the problems were found. It is not affiliated with reims-vgpu, OSX-REIMS or Universo Hackintosh.

## License

MIT. See [LICENSE](LICENSE).

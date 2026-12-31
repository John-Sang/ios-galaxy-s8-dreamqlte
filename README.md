# iOS on Samsung Galaxy S8 Snapdragon (SM-G9500 / `dreamqlte`)

Experimental XNU 8796 (iOS 16 / Darwin 22.6.0) port to the **Qualcomm Snapdragon 835 (msm8998) Galaxy S8 SM-G9500** (`dreamqlte`). Archived source snapshot, December 2026.

> This is an unfinished bring-up, archived for reference. It boots to SpringBoard but is extremely slow (no GPU acceleration). Do not put anything personal on the device.

## Status

| Area | State |
| --- | --- |
| Bootloader | HackiOS UEFI 0.8.0 (XNULOADER / OpenDuet), started from `adb shell start` in UEFI |
| Kernel | XNU 8796.141.3, `DEVELOPMENT_ARM64_DREAMQLTE`, Darwin 22.6.0 |
| CPU | 8 cores: 4× Cortex-A53 (MPIDR 0x0–0x3) + 4× Cortex-A73 (0x100–0x103), PSCI |
| Interrupts / time | GICv3, 19.2 MHz timebase |
| Storage / root | SweetUFS + HFS+ root filesystem on UFS; AKS/activation stubs; Setup skipped |
| Input | `dreamqlte_touch.c` (S6SY761 / s6sy761 touch) + HID |
| USB | SweetUSB (adb unavailable while XNU runs; UEFI `UEFI000001` uses adb) |
| Display | `SweetFramebuffer.cpp` (AppleCLCD / IOMobileFramebuffer) + `SweetSurface.cpp`; software composition, 1440×2960 panel, 1125×2436 logical size, 3-slot fixed physical framebuffer pool, zero-copy present (cp84) |
| GUI | SpringBoard main screen / App Library, clock, touch and swipe work |
| GPU | **Not working.** Adreno 540 probe stops at GPU_GX GDSC power-on timeout (see `docs/PROGRESS.md`) |
| Missing | Wi-Fi, Bluetooth, cellular, audio, camera, sensors, GPS, battery/charging, GPU acceleration |

Known visual artifacts not fixed: white bar at the top on swipe, occasional black frame/edges in app transitions; rainbow test background bits in older builds. The project was paused at checkpoint **cp91**.

Unlock note: the Galaxy S8 bootloader was unlocked and a custom XNU kernel was booted, so the Knox warranty bit (`Warranty Bit: Kernel`) is permanently fused to 1. This cannot be undone by flashing stock firmware.

## Repository layout

```
README.md
docs/PROGRESS.md                 checkpoint history, GPU register findings, dead ends
xnu/patches/0001-xnu-8796-sweet-dreamqlte.patch   tracked-file changes vs upstream xnu-8796.141.3
xnu/files/                       new files added to the XNU tree (Sweet* drivers, configs, stubs, ...)
xnu/apply.sh                     apply patch + overlay onto a clean xnu-8796.141.3 tree
scripts/                         build, rootfs staging/patching and HFS helper scripts
reference/                       msm8998 device tree / clock / pinctrl / touch reference sources
```

The upstream XNU tarball (`xnu-8796.141.3.tar.gz`, Apple open source) is not bundled; fetch it and apply the archive on top:

```sh
tar xzf xnu-8796.141.3.tar.gz
./xnu/apply.sh xnu-8796.141.3
```

`scripts/kbuild.sh` contains absolute paths from the build VM (`/home/user/work/ios-s8`, SDK, LLVM 19.1.7 toolchain). Adjust `env.sh`/`kbuild.sh` paths before building. Output kernel is `mach.development.dreamqlte`, packed into a `XNUP` payload by replacing the `kernel` entry of the UEFI payload.

## Bootloader / flashing notes

- UEFI: HackiOS UEFI 0.8.0 (upstream `oosexgang/xnu-uefi`).
- Flash sequence used on the test device:
  - `adb -s UEFI000001 push xnu8796-dreamqlte-*.payload /ram/payload`
  - `adb -s UEFI000001 shell start bootcpu=0 cpus=8`
  - XNU disconnects adb while running; after it returns to UEFI, persistent log is read with
    `adb exec-out read userdata da13d3000 401000 > sweetlog.bin` (ring log at the end of userdata).
- The `sweetlog` ring is written by a background thread every ~10 s after UFS mount, so a kernel that hangs early leaves the previous log in place.

## Hardware / memory constants

- Panel physical 1440×2960, stride 5760; logical 1125×2436.
- Framebuffer physical base `0x9d400000`, three slots at +0x1100000 each (`0x9d400000`, `0x9e500000`, `0x9f600000`), reused UEFI framebuffer region as a fixed zero-copy pool.
- GPU register bases: KGSL `0x5000000`, SMMU `0x5040000`, GPUCC `0x5065000`, GCC `0x100000` (GPU GPLL0 branch at `0x15200c`).

# Bring-up progress notes (archived snapshot, cp91)

## Display path (working)

- `SweetFramebuffer.cpp`: built-in `AppleCLCD` (`IOMobileFramebuffer`) for `DREAMQLTE`. Exposes the panel memory as an iOSurface, implements the CoreAnimation user-client selectors (`SwapBegin`/`SwapEnd`/`SwapWait`, layer rects, vsync notification via 60 Hz timer).
- Rendering is entirely CPU CoreAnimation; the MDP/QSEED hardware compositor paths were explored and abandoned:
  - MDP `VSYNC` / `PROG_LINE` interrupts never asserted in this setup; vsync is a software timer.
  - `ml_io_map` of a 17 MB window crashes; QSEED2 gave nothing usable; AP SPMI access hard-hangs.
  - `kmem_alloc_contig` for an 11 MB contiguous buffer fails (`vm_page_find_contiguous`); early 24 MB contig pool caused reboots.
- cp84 (stable display baseline): fixed 3-slot physical framebuffer pool reused from the UEFI framebuffer (`0x9d400000`, slot delta `0x1100000`), zero-copy present through `IOSurface`; present time dropped from ~8 ms to ~1.3 ms, black edges gone.
- cp84 notable constants: source stride 4608, background offset `0xc00000`, background stride 5760, 740 rows, top crop 32, 4 layers.
- Known remaining cosmetic issues at pause: white bar at the top edge when swiping (from the status-bar/search area), occasional black frame during app transitions. Not fixed before archiving.

## Kernel milestones (cp1 → cp84)

- 8-core SMP bring-up, GICv3, 19.2 MHz timer fixes, IOKit, USB, SweetUFS, HFS+ rootfs, AKS/activation stubs, Setup skip, touch/HID, SpringBoard reached.
- Rootfs tools: `stage-iosroot.sh`, `apply-rootfs-tweaks.py`, `finish-rootfs.sh`, `hfsget.py`, `hfsinspect.py`.
- Display iterations cp38–cp83: single buffer → double/triple buffering, software scaling, MDP layers, QSEED3 attempt, contig pool attempts, top-crop 32, three-slot pool. cp84 is the good display state.

## GPU bring-up (Adreno 540 / msm8998 — paused at GX GDSC)

Goal: kernel-side Adreno 540 power/register/firmware bring-up. Note: iOS Metal/AGX has no Adreno userland backend, so a kernel GPU driver would not by itself make SpringBoard GPU-accelerated; this was explained and the bring-up was kept as low-level work.

Key facts confirmed on hardware:

- `adreno_gpu: gpu@5000000` (`qcom,adreno-540.1`, no GMU node on msm8998); SMMU `0x5040000`; GPUCC `0x5065000`; GCC base `0x100000`.
- Initial state (cp89/cp90 logs):
  - GCC GPU gates: `0x171004=0x20008001`, `0x17100c=0x80004221`, `0x171010=1`, `0x171000=0`; GCC GPU GPLL0 CBCR at `0x15200c` initially `0x2`.
  - GPUCC: CX GDSCR `0x1004=0x00222001`, CX hw_ctrl `0x1008=0x5ff4`, GX GDSCR `0x1094=0x00222001`, gfx3d clk `0x1098=0x80000620`, clamp `0x130=1`, cxo `0x1020=1`.
  - KGSL registers at 0x5000000 read all-zero while powered off; SMMU reads 0x48016403 / 0x20008003 / 0x7511 / 0.
  - GPUCC PLL dump offset 0x00..0x1c: `0, 0x1a, 0x1a, 0x107, 0x4805, 0x20485699, 0x2067, 0x40000000`.

- cp90 (boots, logs flushed):
  1. GCC `0x15200c |= 0x18` → reads back `0x1a` (GPLL0 branch enabled).
  2. GPUCC cxo `0x1020` already bit0 set.
  3. CX GDSC: clear bit0 of `0x1004`, poll `0x1008` bit31 → **CX ON**, `gdscr=0xa0222000`, `hw=0x80001fe0`.
  4. GX reset `0x1090` 1→0; clamp pulse; clear `0x1094` bit0 and poll bit31 (500 tries) → **TIMEOUT**, `gdscr=0x08222000` (bit31=0, bit27=1), `clk=0x80000620`, `clamp=0`.

- cp91 (compiled, flashed, **hangs in XNU**; device does not return to UEFI and no new log is written):
  - Added GDSCR wait-field writes `((reg & ~0x00fff007) | 0x00282000)`, 200 ms IODelay after CX on, GX AON reset bit4 pulse, `0x1098 |= 0x6000` (RETAIN_MEM/RETAIN_PERIPH), 5000-poll wait.
  - It never came back; likely one of the extra GX writes (AON reset / retention / clamp order) hangs the bus. Device needs manual reboot to UEFI.

Open items for whoever resumes:

1. Revert `sweet_gpu_probe()` to cp90 sequence and bisect the cp91 additions one at a time (start with `0x1098 |= 0x6000` alone, then clamp/AON reset).
2. Check whether GX needs parent CX/GFX3D clock branch + RCG configured, or an RPM/VDDMX power vote (msm8998 uses RPM/SMD; `sweet_rpmh.c` is for SWEET/PM6150L and not applicable).
3. After GX on: read KGSL identification registers, SMMU, then look at Adreno 540 firmware (`a540_*` zap/sqe/pfp/pm4) availability in the device vendor/firmware partition.
4. GX firmware/TrustZone zap is not started.

## Source / artifact checkpoints

- Stable display baseline kernel: ckpt84 (14,806,864 bytes, sha256 `58ad3601434b8fe125095e289df56d53ddba55855f35c7cf80f70a6cfc1d23d7`).
- GPU probes: cp85/cp89 (read-only dumps), cp90 (CX on / GX timeout), cp91 (hang). Kernels and logs are not included in this repo (binary artifacts); only source is archived here.

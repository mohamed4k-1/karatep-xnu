# iOS 13 (`arm64`) Userspace Prep on `karatep` (MSM8937)

> No Apple binaries, IPSWs, dyld shared caches, or firmware files are committed to this repository.
> All extraction must be performed locally from an official IPSW.

## Why iOS 13.7 Is the Sweet Spot for `karatep`

- **Plain `arm64` (no PAC / `arm64e`)**: `iPhone 7` (`iPhone9,1`/`9,3`), `iPhone 8` (`iPhone10,1`/`10,4`), and `iPhone X` (`iPhone10,3`/`10,6`) run plain `arm64` on iOS 13 — Cortex-A53 (`ARMv8.0-A`) executes every instruction natively without `pacstrip`.
- **3 GiB RAM match**: `karatep` matches `iPhone X` / `iPhone 8 Plus` (3 GiB RAM).
- **Lighter UI stack**: far lower memory/GPU pressure than iOS 26/27.

## Practical Bring-Up Order

1. **Extract locally** (on a Linux/macOS host with ~15 GB free):
   - Target IPSW: `iPhone10,6` or `iPhone9,1` **iOS 13.7** (`17H35`).
   - Extract the root DMG (`.dmg` → raw/HFS+ or APFS tree), focusing first on:
     - `/usr/lib/dyld`
     - `/System/Library/Caches/com.apple.dyld/dyld_shared_cache_arm64`
     - `/bin/sh`, `/bin/ls`, `/sbin/launchd` (optional — start with `hakios` `/sbin/launchd` executing `/bin/sh`!)
2. **Stage 1 — `dyld` + `/bin/sh` CLI over APFS/ramdisk**
   - Test dynamic Mach-O execution on `xnu-12377.121.6` first using a minimal rootfs containing `dyld`, `libSystem` (via shared cache), and `/bin/sh`.
   - Note: `xnu-12377.121.6` is **Darwin 26** while iOS 13 expects **Darwin 19 (`xnu-6153`)** — track any syscall/MIG/shared-region ABI mismatches using `exc_trace=1` boot-arg.
3. **Stage 2 — Persistent storage (`sdhci-msm` / microSD)**
   - The full `dyld_shared_cache_arm64` (~1.2–1.5 GB) does not fit inside a `fastboot boot` RAM image on `lk2nd`; it needs either `sdhci-msm` (eMMC/SD) or streaming over USB/fastboot resident RAM window.
4. **Stage 3 — UI (`backboardd` / `SpringBoard`)**
   - `MiniIOMobileFramebuffer` now supports `r8g8b8` (`1080×1920×3`) blit for software presentation.
   - Touch controller `edt,edt-ft5306` (`blsp1_i2c3`, `0x38`, `INT=gpio65`, `RST=gpio64`) is mapped for wiring into `drivers/board/ft5x06.c`.
   - **Honest GPU caveat**: MSM8937 has **Adreno 505** (no Metal/Mesa driver in `hakios`, which targets Adreno 6xx). Software rendering is required unless an Adreno 505 driver is written.

## Alternative Kernel Option (`xnu-6153`)

If Darwin 26 (`xnu-12377.121.6`) ABI gaps block iOS 13 `SpringBoard`, the exact same **`arch/arm64/boot/lk2nd_shim/`**, **GICv2 MMIO logic**, and **`fb24` RGB24 console** can be reused on **`xnu-6153.141.x` (Darwin 19 / iOS 13)**.

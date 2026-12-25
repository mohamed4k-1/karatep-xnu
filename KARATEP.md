# Apple XNU (`hakios`) on Lenovo K6 Note (`karatep` / MSM8937)

Apple's open-source **`xnu-12377.121.6` (Darwin 26)** booting **natively on real 2016 Qualcomm MSM8937 hardware** (`8× Cortex-A53 ARMv8.0-A`, `GICv2`, `4K pages`, no hardware PAC, no PAN, no LSE, `lk2nd-msm8952`) — built entirely on free `ubuntu-24.04` GitHub Actions!

## Live Hardware Status (Verified on `K53a48` / `karatep`, 2026-12-24)

| Milestone | Status | Verified Output |
| --- | --- | --- |
| **M1 — Kernel Boot** | ✅ Working | XNU `12377.121.6` boots via `lk2nd-msm8952` `fastboot boot` (RAM-only, zero flash writes), `GICv2`, `GenericARMPE`, `MiniFairPlay` |
| **M2 — APFS + PID 1** | ✅ Working | Real APFS root (`/dev/md0`), `devfs`, `/sbin/launchd` (PID 1), `ls /`, `cat /etc/motd`, `df`, `ps`, `id`, `memory 16` (`114–131 ms`) |
| **M3 — 8× A53 SMP** | ✅ Working | `PSCI=0x10000`, all 8 Cortex-A53 cores **`RUNNING (RRRRRRRR)`** (`0x100..0x103`, `0x000..0x003`), `mach 5000` (`14,408 ns/msg`, ~69.4k msgs/s) |
| **M4 — Clean Console + 8-Core Benchmarks** | ✅ Working | Zero demand-paging spam, **`threads 8`: `1342 ms → 336 ms` (4.0× speedup!)**, **`locks 4`: `800,000/800,000` (15,431 kernel waits, `108 ms`)**, **`mach 5000`: `14,480 ns/msg`**, **`memory 16`: `101 ms`** |
| **M5 — Virtual Timer Fix (`PPI 4 = INTID 20`)** | ✅ Working | **`sleep 1` → `uptime: up 0 min 1 s`**, stock `threads 8` (`1353 ms → 338 ms`, **4.0×!**), stock `locks 4` (`800,000/800,000`, `100 ms`), **full preemptive 8× A53 scheduling!** |
| **M6b — GCC-Guarded Storage/Touch Probes** | ✅ Working | `sdcc1_ahb=0x2000cff1`, `apps=0x00004ff1`, `sdcc2_ahb=0x8000cff0` (`CLK_OFF=1` safely skipped), `sdhc2 cd_gpio67=1 (empty)`, `sdhc1 ver=0x4d02 state=0x01f80000`, `ft5x06` `SDA=1 SCL=1 RST(g64)=0` |
| **M7 — Touch Alive** | ✅ Working | Releasing `RST(gpio64)` brought **`edt,edt-ft5306` (`0x38`)** online (**`mode=0x00 chip=0x54 fw=0x16 vid=0x01`**) with zero PMIC driver! |
| **M10 — 29.8 GB eMMC + GPT + `/dev/emmc0`** | ✅ Working | Clean `SW_RESET_ALL` + 390 kHz 1-bit RO init (`C0 75µs`, `C1 150µs`, `C16 cs=4 READY!`), bumped to ~25 MHz: **`EFI PART` + all 56 GPT entries** (`userdata` `25,083 MB` @ `9699328..61071326`, `system` `3,584 MB`), **`/dev/emmc0` + `/dev/remmc0` ready (READ-ONLY)**! |
| **iOS 13.7 Stage A (local IPSW)** | ✅ Working | Real Apple `iOS 13.7 (17H35)` `/usr/lib/dyld` + `/bin/ps` + `/bin/df` execute natively via `execve` (plain `arm64`, zero PAC) and cleanly report `dyld cache load error: shared cache file open() failed` — only `dyld_shared_cache_arm64` (`1.64 GiB`) missing! |
| **M11–M12 — iOS 13.7 APFS Mounted** | ✅ Working | Read-only `/dev/userdata` + `/dev/ruserdata` (`LBA 9699328..61071326`, `25,083 MB`) with `DKIOCSETBLOCKSIZE(512)`/`DKIOCISWRITABLE(0)`/`DKIOCGETMAXBLOCKCOUNTREAD(256)` mounts **real 6.92 GB Apple iOS 13.7 APFS** at `/private/preboot/Cryptexes/OS` (`6,761,120 KB`), exposing `1.64 GiB` `dyld_shared_cache_arm64` |
| **M13–M19 — Legacy iOS 13.7 Syscall & IPC Compat** | ✅ Working | Restored syscall `438` (`shared_region_map_and_slide_np`), enabled `IPC_HAS_LEGACY_MACH_MSG_TRAP=1` + `allow_legacy_mach_msg=true` before `MACH64_POLICY_ENHANCED`, returned mutable `IPC_SEC_POLICY_MODE_DISABLED` from `ipc_sec_policy_config_get()` (zero `__DATA_CONST` writes), skipped `ipc_validate_local_port()` for legacy `mach_msg` (`policy 1`), and wired console `fd 0/1/2` + `LIBDISPATCH_NO_FAULTS=1` in local `stageB5` |
| **M19 + `stageB5` — Real Apple iOS 13.7 Userspace Live!** | ✅ Working | Unmodified plain-`arm64` Apple iOS 13.7 **`/bin/df`**, **`/bin/df -h`**, **`/bin/ps`**, and **`/bin/ps -ef`** run natively through real `dyld` + `dyld_shared_cache_arm64` + `libSystem.B` + `libsystem_pthread` + `libdispatch`, **print formatted output (`/sbin/launchd`, `/bin/ps -ef`) live on screen, and exit `0`!** *(Known: first-mapper `sr438` caller hits `SIGBUS`, subsequent processes reuse the region cleanly.)* |

## Key Hardware Map (`msm8937-lenovo-karatep.dts`)

| Block | Value |
| --- | --- |
| SoC / CPUs | Qualcomm MSM8937, 8× Cortex-A53 (`ARMv8.0-A`, `4K` pages, no `FEAT_PAN`, no `LSE`, no `PAC`) |
| Cluster MPIDRs | Boot core `0x100`; cluster 1 (`1.4 GHz`): `0x100..0x103`; cluster 0 (`1.1 GHz`): `0x000..0x003` |
| Interrupt controller | `GICv2` (`qcom,msm-qgic2`): `GICD=0x0b000000` (`0x1000`), `GICC=0x0b002000` (`0x1000`) |
| Timer | ARM Generic Timer `19.2 MHz`, virtual timer `GIC_PPI 4` (`INTID 20`) |
| Framebuffer | `simplefb` `0x90001000`, `1080×1920`, `r8g8b8` (24-bit), `stride=3240` |
| Touchscreen | `edt,edt-ft5306` on `blsp1_i2c3` (`0x38`), `INT=gpio65` (falling), `RST=gpio64` (active-low), `vcc=pm8937_l10`, `iovcc=pm8937_l5`, `1080×1920`, capacitive keys `APPSELECT=200`, `HOME=500`, `BACK=800` at `y=2040` |
| XNU DRAM Window | `physBase=0xA0000000` (`1 GiB` default, safely clear of TZ/modem/ADSP/FB below `0x90600000`) |
| Bootloader | `lk2nd-msm8952` (`hdr_ver=2` Android boot image with `msm8937-lenovo-karatep.dtb`) |

## Build & Boot (RAM-only — zero flash writes)

1. Trigger or download artifact from `.github/workflows/build-karatep-xnu.yml` (runs on free `ubuntu-24.04` with `clang-20` + `lld-20` + sparse `iPhoneOS16.5.sdk`).
2. Boot into `lk2nd-msm8952` (`adb reboot bootloader`, or hold Volume Down right after the Lenovo logo).
3. Run:
   ```sh
   fastboot boot boot-xnu-v2.img
   ```
   Nothing is written to eMMC; holding Power ~10 s returns straight to Android 17.

## Next: Real `arm64` iOS 13 Userspace

See [Documentation/karatep-ios13.md](Documentation/karatep-ios13.md) for the plain-`arm64` iOS 13.7 bring-up guide (no Apple binaries are stored in this repository).

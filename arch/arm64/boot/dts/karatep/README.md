# Lenovo K6 Note (`karatep`)

| | |
| --- | --- |
| Device | Lenovo K6 Note (`K53a48` / `karatep`) |
| SoC | Qualcomm MSM8937 (`soc.dtsi`) — 8× Cortex-A53 ARMv8.0-A |
| State | **Verified on hardware (2026-12-24)**: XNU `12377.121.6` (Darwin 26) boots on **all 8× Cortex-A53 cores (`RRRRRRRR`)** via `lk2nd-msm8952` `fastboot boot`, mounts APFS root (`/dev/md0`), runs PID 1 `/sbin/launchd`, `mach 5000` (`14.4 µs/msg`), `memory 16` (`131 ms`). |

## Verified Peripheral Map (`msm8937-lenovo-karatep.dts`)

- **GICv2 (`qcom,msm-qgic2`)**: `GICD=0x0b000000`, `GICC=0x0b002000`
- **Timer**: `19.2 MHz` generic timer, virtual timer PPI `27`
- **Framebuffer**: `0x90001000`, `1080×1920`, `r8g8b8` (24-bit), `stride=3240`
- **Touchscreen**: `edt,edt-ft5306` on `blsp1_i2c3` (`0x38`), `INT=gpio65` (edge-falling), `RST=gpio64` (active-low), `vcc=pm8937_l10`, `iovcc=pm8937_l5`, `1080×1920`
  - Capacitive keys: `APPSELECT=200`, `HOME=500`, `BACK=800` at `y=2040`
- **GPIO keys**: `gpio91` (Volume Up, active-low), `pm8937_resin` (Volume Down)

See [KARATEP.md](../../../../KARATEP.md) and [Documentation/karatep-ios13.md](../../../../Documentation/karatep-ios13.md).

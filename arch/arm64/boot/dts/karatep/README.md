# Lenovo K6 Note (`karatep`)

| | |
| --- | --- |
| Device | Lenovo K6 Note (`K53a48` / `karatep`) |
| SoC | Qualcomm MSM8937 (`soc.dtsi`) — 8× Cortex-A53 ARMv8.0-A |
| State | Milestone 1 bring-up: 4K-page plain `arm64` XNU (`XNU_CPU_FLAGS=`, no PAN, no LSE), GICv2 (`qcom,msm-qgic2`), RGB24 console (`0x90001000`), bare-metal `lk2nd → XNU` trampoline for RAM-only `fastboot boot`. |

Nothing in the Milestone 1 flow writes to flash storage. Boot `boot-xnu.img` from `lk2nd` with
`fastboot boot boot-xnu.img`; rebooting returns directly to Android 17.

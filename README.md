# linux-chromaos

[![CI](https://github.com/Project-ChromaOS/linux-chromaos/actions/workflows/ci.yml/badge.svg)](https://github.com/Project-ChromaOS/linux-chromaos/actions/workflows/ci.yml)
![Linux: v7.4-rc6](https://img.shields.io/badge/Linux-v7.4--rc6-blue)
![Arch: ARM64](https://img.shields.io/badge/Arch-ARM64-green)
![SoC: SM8750](https://img.shields.io/badge/SoC-Snapdragon%208%20Elite%20(sm8750)-orange)

Near-mainline **Linux `v7.4-rc6`** kernel tree, board Devicetrees, ARC++ compatibility modules, and layered Kconfig fragments for [**Project ChromaOS**](https://github.com/Project-ChromaOS).

## Highlights over Mainline `v7.4-rc6`

- **Qualcomm SM8750 / Xiaomi Pad 8 Pro (`piano`)**: Complete board DTS (`sm8750-xiaomi-piano.dts`, `sm8750-xiaomi-piano-desktop.dts` with desktop thermal targets and GICv3 MBI / non-ESI UFS routing), Novatek `NT36532` panel + `NT36532E` THP touch, Nanosic `WN8030` keyboard/pen dock, Xiaomi MCA power supply, Iris VPU35, `ath12k` fixes, and Foursemi `FS19xx` speaker DSP.
- **ChromeOS / FydeOS & ARC++ Readiness**:
  - Built-in `/dev/ashmem` shmem compatibility driver ([`drivers/misc/ashmem_compat.c`](drivers/misc/ashmem_compat.c), `CONFIG_ASHMEM_COMPAT=y`).
  - Android `netd` `xt_quota2` match module ([`net/netfilter/xt_quota2.c`](net/netfilter/xt_quota2.c), `CONFIG_NETFILTER_XT_MATCH_QUOTA2=m`).
  - Rust Binder IPC support (`CONFIG_ANDROID_BINDER_IPC_RUST=y`) and unified fragment [`arch/arm64/configs/chromaos-fydeos.config`](arch/arm64/configs/chromaos-fydeos.config).
- **One-Command Device Packaging**: [`scripts/package-chroma.sh`](scripts/package-chroma.sh) merges fragments, compiles `Image`, `modules`, and `dtbs`, runs `depmod`, strips dangling symlinks, and exports directly into any `device-*` repository.

## Quick Build & Package

Toolchain prerequisites: `aarch64-linux-gnu-gcc` (cross-compiling), `rustc >= 1.85`, and `bindgen` (for `CONFIG_ANDROID_BINDER_IPC_RUST`).

```bash
bash scripts/package-chroma.sh \
  --device-dir ../device-xiaomi-piano \
  --dtb qcom/sm8750-xiaomi-piano-desktop.dtb \
  --configs "sm8750-desktop.config sm8750-netfilter.config sm8750-peripherals.config sm8750-waydroid.config piano-desktop-diag.config piano-persistent.config piano-release.config chromaos-fydeos.config"
```

Pass `--cross ""` on native ARM64 hosts. See [`README.ChromaOS.md`](README.ChromaOS.md) and upstream Linux [`README`](README) / `Documentation/` for details.

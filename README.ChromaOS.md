# linux-chromaos

Near-mainline Linux kernel trees, board DTS files, and layered Kconfig fragments for [**Project ChromaOS**](https://github.com/Project-ChromaOS/ChromaOS).

## Building & Packaging for a `device-*` Repo

Use [`scripts/package-chroma.sh`](scripts/package-chroma.sh) to merge `defconfig` plus any SoC/board config fragments, compile `Image`, `dtbs`, and modules, and write `kernel/Image`, `kernel/<board>.dtb`, and `kernel/modules.tar.zst` directly into your device repo:

```bash
# Example: Xiaomi Pad 8 Pro (piano / SM8750)
bash scripts/package-chroma.sh \
  --device-dir ../Project-ChromaOS/device-xiaomi-piano \
  --dtb qcom/sm8750-xiaomi-piano-desktop.dtb \
  --configs "sm8750-desktop.config sm8750-peripherals.config sm8750-waydroid.config piano-desktop-diag.config piano-persistent.config piano-release.config"
```

Pass `--cross ""` if compiling natively on ARM64, or override `--jobs` / `--out-dir` (`KBUILD_OUTPUT`, default `.out-chroma`).

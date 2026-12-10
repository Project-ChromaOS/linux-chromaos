# linux-chromaos

Near-mainline Linux (`v7.4-rc6`) kernel tree, board DTS files, ARC++ compatibility modules (`ashmem_compat`, `xt_quota2`), and layered Kconfig fragments for [**Project ChromaOS**](https://github.com/Project-ChromaOS/ChromaOS).

## Building & Packaging for a `device-*` Repo

Make sure your toolchain includes `aarch64-linux-gnu-gcc` (when cross-compiling), `rustc` (>= 1.85), and `bindgen` (required for `CONFIG_ANDROID_BINDER_IPC_RUST`).

Use [`scripts/package-chroma.sh`](scripts/package-chroma.sh) to merge `defconfig` plus SoC/board/FydeOS config fragments, compile `Image`, `dtbs`, and modules, run `depmod`, and write `kernel/Image`, `kernel/<board>.dtb`, and `kernel/modules.tar.zst` directly into your device repo:

```bash
# Example: Xiaomi Pad 8 Pro (piano / SM8750, 7.4.0-rc6-piano-fydeos)
bash scripts/package-chroma.sh \
  --device-dir ../device-xiaomi-piano \
  --dtb qcom/sm8750-xiaomi-piano-desktop.dtb \
  --configs "sm8750-desktop.config sm8750-netfilter.config sm8750-peripherals.config sm8750-waydroid.config piano-desktop-diag.config piano-persistent.config piano-release.config chromaos-fydeos.config"
```

Pass `--cross ""` if compiling natively on ARM64, or override `--jobs` / `--out-dir` (`KBUILD_OUTPUT`, default `.out-chroma`).

#!/usr/bin/env bash
set -euo pipefail

# Build and package ARM64 Image, DTB, and modules.tar.zst into a Project ChromaOS device repo.

usage() {
  cat <<'USAGE'
Usage: scripts/package-chroma.sh --device-dir DIR --dtb SUBPATH [options]

Required:
  --device-dir DIR   Target device-<vendor>-<codename> directory
  --dtb SUBPATH      Relative DTB path under arch/arm64/boot/dts/
                     (e.g. qcom/sm8750-xiaomi-piano-desktop.dtb)

Options:
  --defconfig NAME   Base defconfig target (default: defconfig)
  --configs "LIST"   Space-separated Kconfig fragments in arch/arm64/configs/
  --out-dir DIR      Out-of-tree Kbuild output dir (default: .out-chroma)
  --cross PREFIX     CROSS_COMPILE prefix (default: auto if not on aarch64)
  --jobs N           Parallel make jobs (default: nproc)
  --skip-config      Reuse existing .config in --out-dir
  -h, --help         Show this help
USAGE
}

DEVICE_DIR=""
DTB_REL=""
BASE_DEFCONFIG="defconfig"
CONFIG_FRAGMENTS=""
KBUILD_OUT=".out-chroma"
CROSS_PREFIX="auto"
JOBS="$(nproc 2>/dev/null || echo 4)"
SKIP_CONFIG=0

while [[ $# -gt 0 ]]; do
  case "$1" in
    --device-dir) DEVICE_DIR="${2:?missing --device-dir}"; shift 2 ;;
    --dtb) DTB_REL="${2:?missing --dtb}"; shift 2 ;;
    --defconfig) BASE_DEFCONFIG="${2:?missing --defconfig}"; shift 2 ;;
    --configs) CONFIG_FRAGMENTS="${2:-}"; shift 2 ;;
    --out-dir) KBUILD_OUT="${2:?missing --out-dir}"; shift 2 ;;
    --cross) CROSS_PREFIX="${2-}"; shift 2 ;;
    --jobs|-j) JOBS="${2:?missing --jobs}"; shift 2 ;;
    --skip-config) SKIP_CONFIG=1; shift ;;
    -h|--help) usage; exit 0 ;;
    *) echo "Unknown option: $1" >&2; usage >&2; exit 2 ;;
  esac
done

if [[ -z "$DEVICE_DIR" || -z "$DTB_REL" ]]; then
  usage >&2
  exit 2
fi

if [[ "$CROSS_PREFIX" == "auto" ]]; then
  if [[ "$(uname -m)" != "aarch64" ]]; then
    CROSS_PREFIX="aarch64-linux-gnu-"
  else
    CROSS_PREFIX=""
  fi
fi

MAKE_ARGS=(ARCH=arm64 "O=$KBUILD_OUT" "-j$JOBS" "LOCALVERSION=${LOCALVERSION-}")
if [[ -n "$CROSS_PREFIX" ]]; then
  MAKE_ARGS+=("CROSS_COMPILE=$CROSS_PREFIX")
fi

mkdir -p "$KBUILD_OUT" "$DEVICE_DIR/kernel"

if [[ "$SKIP_CONFIG" -eq 0 || ! -f "$KBUILD_OUT/.config" ]]; then
  make "${MAKE_ARGS[@]}" "$BASE_DEFCONFIG"
  if [[ -n "$CONFIG_FRAGMENTS" ]]; then
    FRAG_PATHS=()
    for frag in $CONFIG_FRAGMENTS; do
      FRAG_PATHS+=("arch/arm64/configs/$frag")
    done
    ARCH=arm64 KCONFIG_CONFIG="$KBUILD_OUT/.config" \
      ./scripts/kconfig/merge_config.sh -m -O "$KBUILD_OUT" "$KBUILD_OUT/.config" "${FRAG_PATHS[@]}"
    make "${MAKE_ARGS[@]}" olddefconfig
  fi
fi

make "${MAKE_ARGS[@]}" Image modules "$DTB_REL"
KVER="$(make -s "${MAKE_ARGS[@]}" kernelrelease)"

DTB_SRC="$KBUILD_OUT/arch/arm64/boot/dts/$DTB_REL"
if [[ ! -f "$DTB_SRC" ]]; then
  echo "Expected DTB not found: $DTB_SRC" >&2
  exit 1
fi

MOD_STAGE="$(mktemp -d)"
trap 'rm -rf "$MOD_STAGE"' EXIT
make "${MAKE_ARGS[@]}" INSTALL_MOD_PATH="$MOD_STAGE" INSTALL_MOD_STRIP=1 modules_install
rm -f "$MOD_STAGE/lib/modules/$KVER/build" "$MOD_STAGE/lib/modules/$KVER/source"
if command -v depmod >/dev/null 2>&1; then
  depmod -a -b "$MOD_STAGE" "$KVER"
fi

cp -a "$KBUILD_OUT/arch/arm64/boot/Image" "$DEVICE_DIR/kernel/Image"
cp -a "$DTB_SRC" "$DEVICE_DIR/kernel/$(basename "$DTB_REL")"
tar --zstd -cf "$DEVICE_DIR/kernel/modules.tar.zst" -C "$MOD_STAGE/lib/modules" .

echo "Packaged kernel $KVER -> $DEVICE_DIR/kernel/"
echo "Set kernel.version: $KVER in $DEVICE_DIR/device.yaml"

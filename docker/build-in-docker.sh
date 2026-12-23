#!/usr/bin/env bash
set -euo pipefail

PROJECT_DIR="/Volumes/Flexar1TB/projects/campi2"
source "$PROJECT_DIR/colima-env.sh"

BOARDNAME="${1:-raspberrypi4}"
MODE="${2:-all}" # "configure" to test config only, "all" to build full sdcard.img

mkdir -p "$PROJECT_DIR/images"

docker volume create showmewebcam-output >/dev/null
docker volume create showmewebcam-dl >/dev/null

# Ensure volume directories are writable by builder (1000:1000, matching virtiofs)
docker run --rm --user root \
  -v showmewebcam-output:/build/output \
  -v showmewebcam-dl:/build/dl \
  showmewebcam-builder:ubuntu20.04 \
  chown -R 1000:1000 /build/output /build/dl

docker run --rm \
  -e BOARDNAME="$BOARDNAME" \
  -e MODE="$MODE" \
  -e BR2_DL_DIR=/build/dl \
  -v "$PROJECT_DIR/showmewebcam:/src/showmewebcam" \
  -v "$PROJECT_DIR/uvc-gadget:/src/uvc-gadget" \
  -v showmewebcam-output:/build/output \
  -v showmewebcam-dl:/build/dl \
  -v "$PROJECT_DIR/images:/out" \
  showmewebcam-builder:ubuntu20.04 \
  bash -euo pipefail -c '
    cd /src/showmewebcam
    BUILDROOT_DIR=/src/showmewebcam/buildroot

    prepend_header() {
      local f="$1"
      { printf "### DO NOT EDIT, this file was automatically generated\n\n"; cat "$f"; } > "${f}.tmp"
      mv "${f}.tmp" "$f"
    }

    # Point piwebcam package at local uvc-gadget checkout
    mkdir -p "/build/output/$BOARDNAME"
    echo "PIWEBCAM_OVERRIDE_SRCDIR = /src/uvc-gadget" > "/build/output/$BOARDNAME/local.mk"

    if [ "$MODE" = "rebuild" ] && [ -f "/build/output/$BOARDNAME/.config" ]; then
      cd "/build/output/$BOARDNAME"
      make piwebcam-dirclean piwebcam all
      cp "/build/output/$BOARDNAME/images/sdcard.img" "/out/sdcard-${BOARDNAME}.img"
      echo "Built /out/sdcard-${BOARDNAME}.img"
      exit 0
    fi

    # Merge custom buildroot configurations
    CONFIG_="BR2" KCONFIG_CONFIG="configs/${BOARDNAME}_defconfig" \
      "$BUILDROOT_DIR/support/kconfig/merge_config.sh" -m -r configs/config "configs/$BOARDNAME"
    prepend_header "configs/${BOARDNAME}_defconfig"

    # Merge kernel configurations
    if [ -f "board/linux-${BOARDNAME}.config" ]; then
      KCONFIG_CONFIG="board/linux.config" \
        "$BUILDROOT_DIR/support/kconfig/merge_config.sh" -m -r board/linux-base.config "board/linux-${BOARDNAME}.config"
    else
      cp board/linux-base.config board/linux.config
    fi
    prepend_header board/linux.config

    # Configure Buildroot on case-sensitive ext4 volume
    BR2_EXTERNAL="/src/showmewebcam" make O="/build/output/$BOARDNAME" -C "$BUILDROOT_DIR" "${BOARDNAME}_defconfig"

    if [ "$MODE" = "configure" ]; then
      echo "Configure succeeded for $BOARDNAME!"
      exit 0
    fi

    # Build full image
    make -C "/build/output/$BOARDNAME" piwebcam-dirclean all
    cp "/build/output/$BOARDNAME/images/sdcard.img" "/out/sdcard-${BOARDNAME}.img"
    echo "Built /out/sdcard-${BOARDNAME}.img"
  '

#!/usr/bin/env bash
set -euo pipefail

PROJECT_DIR="/Volumes/Flexar1TB/projects/campi2"
OUT="${1:-$PROJECT_DIR/captures/latest.jpg}"
RES="${2:-1280x720}"
FPS="${3:-15}"
DEVICE_NAME="${4:-UVC Camera}"

mkdir -p "$(dirname "$OUT")"

echo "Capturing from '$DEVICE_NAME' @ ${RES} ${FPS}fps -> $OUT"
ffmpeg -hide_banner -loglevel error -y \
  -f avfoundation -pixel_format uyvy422 -framerate "$FPS" -video_size "$RES" -i "${DEVICE_NAME}:none" \
  -vf "select=gte(n\,6)" -frames:v 1 -update 1 -q:v 2 "$OUT"

ls -lh "$OUT"
if [ -x "$PROJECT_DIR/piwebcam-bg" ]; then
  echo "--- Pi 4 status ---"
  "$PROJECT_DIR/piwebcam-bg" -cmd "status" || true
fi

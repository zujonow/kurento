#!/bin/sh
# Rebuild Ubuntu's GStreamer "matroska" plugin with keyframe-marks.patch.
# Runs as root in a throwaway Ubuntu container/stage. Usage: build.sh <out-dir>
# Fails if the patch no longer applies. Once Ubuntu's gst-plugins-good has both
# fixes named in the patch, delete this directory and its Dockerfile stage.
set -eu

HERE=$(cd "$(dirname "$0")" && pwd)
OUT=$1
export DEBIAN_FRONTEND=noninteractive

sed -i 's/^Types: deb$/Types: deb deb-src/' /etc/apt/sources.list.d/ubuntu.sources
apt-get update
apt-get install --no-install-recommends --yes \
    dpkg-dev gcc g++ meson ninja-build patch pkg-config \
    libgstreamer1.0-dev libgstreamer-plugins-base1.0-dev zlib1g-dev libbz2-dev

WORK=$(mktemp -d)
chmod 755 "$WORK"
cd "$WORK"
apt-get source gst-plugins-good1.0
cd gst-plugins-good1.0-*/
patch -p1 --fuzz=0 < "$HERE/keyframe-marks.patch"

meson setup build --buildtype=release -Dauto_features=disabled -Dmatroska=enabled
ninja -C build gst/matroska/libgstmatroska.so

mkdir -p "$OUT"
install -m 644 build/gst/matroska/libgstmatroska.so "$OUT/"

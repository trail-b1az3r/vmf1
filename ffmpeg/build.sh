#!/usr/bin/env bash
# Builds an FFmpeg fork with VMF1, ANCLE and ANLE support in one folder, without installing
# anything system-wide.
#
#   ./ffmpeg/build.sh ~/ffmpeg-vmf1          # FFmpeg 9.1 by default
#   FFMPEG_TAG=n9.1 JOBS=4 ./ffmpeg/build.sh DIR
#
# DIR gets the FFmpeg source (cloned if missing), deps/ (libancle and libanle from this
# repository) and install/ (ffmpeg, ffprobe and ffplay in install/bin). Needs git, a C/C++
# compiler, cmake, ninja, make, nasm and pkg-config. External libraries (dav1d, SVT-AV1, aom,
# x264, x265, opus, ...) are used when pkg-config finds them; set EXTRA_CONFIGURE to add flags.
# Vulkan is off: FFmpeg 9.1 does not build against some vulkan-headers releases.
set -euo pipefail
here=$(cd "$(dirname "$0")/.." && pwd)
dir=${1:?usage: build.sh DIR}
tag=${FFMPEG_TAG:-n9.1}
jobs=${JOBS:-$(nproc)}
nice=${NICE:-nice -n 19}

mkdir -p "$dir"
dir=$(cd "$dir" && pwd)
if [ ! -f "$dir/configure" ]; then
  git clone --depth 1 --branch "$tag" https://git.ffmpeg.org/ffmpeg.git "$dir.tmp"
  mv "$dir.tmp"/* "$dir.tmp"/.git* "$dir"/ && rmdir "$dir.tmp"
fi

deps=$dir/deps
for lib in ancle anle; do
  $nice cmake -S "$here/$lib" -B "$dir/build-$lib" -G Ninja -DCMAKE_BUILD_TYPE=Release -DCMAKE_INSTALL_PREFIX="$deps"
  $nice ninja -j"$jobs" -C "$dir/build-$lib" install
done

python3 "$here/ffmpeg/apply.py" "$dir"

want=()
for pair in dav1d:libdav1d SvtAv1Enc:libsvtav1 aom:libaom x264:libx264 x265:libx265 opus:libopus vpx:libvpx \
            libwebp:libwebp vorbis:libvorbis libass:libass freetype2:libfreetype libpulse:libpulse zimg:libzimg \
            libdrm:libdrm gnutls:gnutls; do
  pkg-config --exists "${pair%%:*}" && want+=("--enable-${pair#*:}")
done
[ -e /usr/lib/libmp3lame.so ] || [ -e /usr/lib/x86_64-linux-gnu/libmp3lame.so ] && want+=(--enable-libmp3lame)

cd "$dir"
$nice ./configure --prefix="$dir/install" --enable-gpl --enable-version3 --disable-doc \
  --disable-vulkan --extra-cflags="-I$deps/include" --extra-ldflags="-L$deps/lib -Wl,-rpath,$deps/lib" \
  --enable-libancle --enable-libanle "${want[@]}" ${EXTRA_CONFIGURE:-}
$nice make -j"$jobs"
make install
echo "built: $dir/install/bin/ffmpeg"

#!/usr/bin/env bash
set -euo pipefail

# Ensure MSYS2 core/mingw64 tools precede Windows System32 when bash is invoked without -l.
if [ -n "${MSYSTEM:-}" ] && [ -d /usr/bin ]; then
  export PATH="/mingw64/bin:/usr/bin:${PATH}"
fi

# Cross-compile static ARM64 (aarch64-linux-android) libx264, libvpx 1.16.0,
# and FFmpeg 8.1.2 into a target prefix. Works on Linux CI and Windows MSYS2.

SCRIPT_VERSION="2"

X264_COMMIT="0480cb05fa188d37ae87e8f4fd8f1aea3711f7ee"
X264_SHA256="f05c59f2e83d494c36307025dca2d3afc6b4d185f3a3453d06cc4fecd7094057"
X264_URL="https://code.videolan.org/videolan/x264/-/archive/${X264_COMMIT}/x264-${X264_COMMIT}.tar.bz2"
X264_FALLBACK_URL="https://code.videolan.org/videolan/x264/-/archive/master/x264-master.tar.bz2"

LIBVPX_VERSION="1.16.0"
LIBVPX_SHA256="7a479a3c66b9f5d5542a4c6a1b7d3768a983b1e5c14c60a9396edc9b649e015c"
LIBVPX_URL="https://github.com/webmproject/libvpx/archive/refs/tags/v${LIBVPX_VERSION}.tar.gz"

FFMPEG_VERSION="8.1.2"
FFMPEG_SHA256="b4925bd4411e654ad3884bc8da1860b0d860bd64a95a17220de48cfcd5f0a859"
FFMPEG_URL="https://ffmpeg.org/releases/ffmpeg-${FFMPEG_VERSION}.tar.bz2"
FFMPEG_FALLBACK_URL="https://github.com/FFmpeg/FFmpeg/archive/refs/tags/n${FFMPEG_VERSION}.tar.gz"

NDK="${NDK:-${ANDROID_NDK_HOME:-${ANDROID_NDK_ROOT:-}}}"
PREFIX="${PREFIX:-}"
WORK_DIR="${WORK_DIR:-${WORK:-}}"
CACHE_DIR="${CACHE_DIR:-${CACHE:-}}"
API="${API:-${ANDROID_API:-26}}"
JOBS="${JOBS:-}"
FORCE=0

usage() {
  cat <<EOF
Usage: $0 [options]
  --ndk <path>      Android NDK root (or ANDROID_NDK_HOME / ANDROID_NDK_ROOT)
  --prefix <dir>    Install prefix for headers and static .a libraries
  --work <dir>      Temporary build working directory (default: <prefix>-work)
  --cache <dir>     Tarball download cache directory (default: <work>/cache)
  --api <level>     Android API level (default: 26)
  --jobs <N>        Parallel make jobs (default: nproc)
  --force           Force rebuild even if .stamp matches
  -h, --help        Show this help
EOF
}

while [ $# -gt 0 ]; do
  case "$1" in
    --ndk)
      NDK="$2"; shift 2 ;;
    --prefix)
      PREFIX="$2"; shift 2 ;;
    --work)
      WORK_DIR="$2"; shift 2 ;;
    --cache)
      CACHE_DIR="$2"; shift 2 ;;
    --api)
      API="$2"; shift 2 ;;
    --jobs)
      JOBS="$2"; shift 2 ;;
    --force)
      FORCE=1; shift ;;
    -h|--help)
      usage; exit 0 ;;
    *)
      echo "Unknown option: $1" >&2
      usage >&2
      exit 1 ;;
  esac
done

if [ -z "$NDK" ] || [ -z "$PREFIX" ]; then
  echo "Error: --ndk and --prefix are required." >&2
  usage >&2
  exit 1
fi

UNAME_S="$(uname -s)"
IS_WINDOWS=0
case "$UNAME_S" in
  Linux*)
    HOST_TAG="linux-x86_64"
    EXE_EXT=""
    ;;
  MINGW*|MSYS*|CYGWIN*)
    HOST_TAG="windows-x86_64"
    EXE_EXT=".exe"
    IS_WINDOWS=1
    ;;
  *)
    echo "Unsupported host OS: $UNAME_S" >&2
    exit 1 ;;
esac

to_posix_path() {
  local p="$1"
  if [ "$IS_WINDOWS" -eq 1 ] && command -v cygpath >/dev/null 2>&1; then
    cygpath -u "$p"
  else
    printf '%s\n' "$p"
  fi
}

NDK="$(to_posix_path "$NDK")"
PREFIX="$(to_posix_path "$PREFIX")"
if [ -z "$WORK_DIR" ]; then
  WORK_DIR="${PREFIX}-work"
else
  WORK_DIR="$(to_posix_path "$WORK_DIR")"
fi
if [ -z "$CACHE_DIR" ]; then
  CACHE_DIR="${WORK_DIR}/cache"
else
  CACHE_DIR="$(to_posix_path "$CACHE_DIR")"
fi

if [ -z "$JOBS" ]; then
  if command -v nproc >/dev/null 2>&1; then
    JOBS="$(nproc)"
  else
    JOBS=4
  fi
fi

TOOLCHAIN_BIN="${NDK}/toolchains/llvm/prebuilt/${HOST_TAG}/bin"
if [ ! -d "$TOOLCHAIN_BIN" ]; then
  echo "Error: NDK toolchain bin directory not found: $TOOLCHAIN_BIN" >&2
  exit 1
fi

export PATH="/mingw64/bin:/usr/bin:${PATH}:${TOOLCHAIN_BIN}"

export CC="${TOOLCHAIN_BIN}/aarch64-linux-android${API}-clang"
export CXX="${TOOLCHAIN_BIN}/aarch64-linux-android${API}-clang++"
export AR="${TOOLCHAIN_BIN}/llvm-ar${EXE_EXT}"
export RANLIB="${TOOLCHAIN_BIN}/llvm-ranlib${EXE_EXT}"
export STRIP="${TOOLCHAIN_BIN}/llvm-strip${EXE_EXT}"
export NM="${TOOLCHAIN_BIN}/llvm-nm${EXE_EXT}"
export STRINGS="${TOOLCHAIN_BIN}/llvm-strings${EXE_EXT}"
export AS="${CC}"
export LD="${CC}"

for tool in "$CC" "$CXX" "$AR" "$RANLIB" "$STRIP" "$NM"; do
  if [ ! -e "$tool" ]; then
    echo "Error: Required NDK tool missing: $tool" >&2
    exit 1
  fi
done

STAMP_FILE="${PREFIX}/.stamp"
STAMP_VALUE="v=${SCRIPT_VERSION};arch=arm64;api=${API};x264=${X264_COMMIT};libvpx=${LIBVPX_VERSION};ffmpeg=${FFMPEG_VERSION}"

check_outputs() {
  local lib
  for lib in libx264.a libvpx.a libavutil.a libswresample.a libswscale.a libavcodec.a libavformat.a; do
    if [ ! -s "${PREFIX}/lib/${lib}" ]; then
      return 1
    fi
  done
  if [ ! -s "${PREFIX}/include/libavcodec/jni.h" ]; then
    return 1
  fi
  return 0
}

if [ "$FORCE" -eq 0 ] && [ -f "$STAMP_FILE" ]; then
  if [ "$(cat "$STAMP_FILE")" = "$STAMP_VALUE" ] && check_outputs; then
    echo "Up-to-date build found in ${PREFIX} (stamp matches). Skipping."
    exit 0
  fi
fi

sha256_file() {
  local file="$1"
  if command -v sha256sum >/dev/null 2>&1; then
    sha256sum "$file" | awk '{print $1}'
  elif command -v shasum >/dev/null 2>&1; then
    shasum -a 256 "$file" | awk '{print $1}'
  else
    echo "Error: sha256sum or shasum is required" >&2
    exit 1
  fi
}

download_file() {
  local url="$1"
  local dest="$2"
  local tmp="${dest}.tmp.$$"
  echo "Downloading ${url} -> ${dest}" >&2
  rm -f "$tmp"
  if command -v curl >/dev/null 2>&1; then
    curl -fSL --retry 3 --retry-delay 2 -o "$tmp" "$url"
  elif command -v wget >/dev/null 2>&1; then
    wget -O "$tmp" "$url"
  else
    echo "Error: curl or wget is required" >&2
    exit 1
  fi
  mv -f "$tmp" "$dest"
}

fetch_cached() {
  local url="$1"
  local dest="$2"
  local expected_sha="$3"
  local fallback_url="${4:-}"
  local fallback_dest="${5:-}"

  mkdir -p "$(dirname "$dest")"
  if [ -s "$dest" ]; then
    if [ -n "$expected_sha" ]; then
      local got
      got="$(sha256_file "$dest")"
      if [ "$got" = "$expected_sha" ]; then
        echo "Using cached $(basename "$dest") (sha256 verified)" >&2
        printf '%s\n' "$dest"
        return 0
      fi
      echo "Cached $(basename "$dest") sha256 mismatch ($got != $expected_sha); re-downloading." >&2
      rm -f "$dest"
    else
      echo "Using cached $(basename "$dest")" >&2
      printf '%s\n' "$dest"
      return 0
    fi
  fi

  if download_file "$url" "$dest"; then
    if [ -n "$expected_sha" ]; then
      local got
      got="$(sha256_file "$dest")"
      if [ "$got" != "$expected_sha" ]; then
        echo "Error: sha256 mismatch for ${url}: got ${got}, expected ${expected_sha}" >&2
        rm -f "$dest"
        return 1
      fi
    fi
    printf '%s\n' "$dest"
    return 0
  fi

  if [ -n "$fallback_url" ] && [ -n "$fallback_dest" ]; then
    echo "Primary URL failed, trying fallback: ${fallback_url}" >&2
    download_file "$fallback_url" "$fallback_dest"
    printf '%s\n' "$fallback_dest"
    return 0
  fi

  return 1
}

extract_single_root() {
  local archive="$1"
  local dest_dir="$2"
  rm -rf "$dest_dir"
  mkdir -p "$dest_dir"
  case "$archive" in
    *.tar.bz2|*.tbz2)
      tar -xjf "$archive" -C "$dest_dir" --strip-components=1 ;;
    *.tar.gz|*.tgz)
      tar -xzf "$archive" -C "$dest_dir" --strip-components=1 ;;
    *.tar.xz|*.txz)
      tar -xJf "$archive" -C "$dest_dir" --strip-components=1 ;;
    *)
      echo "Error: Unsupported archive format: $archive" >&2
      exit 1 ;;
  esac
}

mkdir -p "$PREFIX" "$WORK_DIR" "$CACHE_DIR"

echo "=== Toolchain ==="
echo "HOST_TAG: $HOST_TAG"
echo "NDK:      $NDK"
echo "PREFIX:   $PREFIX"
echo "WORK_DIR: $WORK_DIR"
echo "CACHE:    $CACHE_DIR"
echo "API:      $API"
echo "JOBS:     $JOBS"
echo "CC:       $CC"

# Download sources into cache
X264_ARCHIVE="$(fetch_cached \
  "$X264_URL" \
  "${CACHE_DIR}/x264-${X264_COMMIT}.tar.bz2" \
  "$X264_SHA256" \
  "$X264_FALLBACK_URL" \
  "${CACHE_DIR}/x264-master.tar.bz2")"

LIBVPX_ARCHIVE="$(fetch_cached \
  "$LIBVPX_URL" \
  "${CACHE_DIR}/libvpx-v${LIBVPX_VERSION}.tar.gz" \
  "$LIBVPX_SHA256")"

FFMPEG_ARCHIVE="$(fetch_cached \
  "$FFMPEG_URL" \
  "${CACHE_DIR}/ffmpeg-${FFMPEG_VERSION}.tar.bz2" \
  "$FFMPEG_SHA256" \
  "$FFMPEG_FALLBACK_URL" \
  "${CACHE_DIR}/ffmpeg-n${FFMPEG_VERSION}.tar.gz")"

COMMON_CFLAGS="-fPIC -O2 -fvisibility=hidden"

# 1. Build libx264
echo "=== [1/3] Building libx264 ==="
X264_SRC="${WORK_DIR}/x264-src"
extract_single_root "$X264_ARCHIVE" "$X264_SRC"

build_x264() {
  local extra_cfg=("$@")
  (
    cd "$X264_SRC" &&
    ./configure \
      --prefix="$PREFIX" \
      --host=aarch64-linux-android \
      --cross-prefix="${TOOLCHAIN_BIN}/llvm-" \
      --enable-static \
      --enable-pic \
      --disable-cli \
      --disable-opencl \
      --extra-cflags="$COMMON_CFLAGS" \
      "${extra_cfg[@]}" &&
    make -j"$JOBS" &&
    make install
  )
}

if ! build_x264; then
  echo "Warning: libx264 build with ARM64 asm failed; retrying with --disable-asm" >&2
  extract_single_root "$X264_ARCHIVE" "$X264_SRC"
  build_x264 --disable-asm
fi

# 2. Build libvpx
echo "=== [2/3] Building libvpx ${LIBVPX_VERSION} ==="
LIBVPX_SRC="${WORK_DIR}/libvpx-src"
LIBVPX_BUILD="${WORK_DIR}/libvpx-build"
extract_single_root "$LIBVPX_ARCHIVE" "$LIBVPX_SRC"
rm -rf "$LIBVPX_BUILD"
mkdir -p "$LIBVPX_BUILD"
(
  cd "$LIBVPX_BUILD"
  CFLAGS="$COMMON_CFLAGS" \
  CXXFLAGS="$COMMON_CFLAGS" \
  "${LIBVPX_SRC}/configure" \
    --prefix="$PREFIX" \
    --target=arm64-android-gcc \
    --enable-static \
    --disable-shared \
    --disable-examples \
    --disable-tools \
    --disable-docs \
    --disable-unit-tests \
    --enable-vp9-encoder \
    --enable-vp9-decoder \
    --disable-vp8 \
    --enable-pic \
    --as=auto
  make -j"$JOBS"
  make install
)

# 3. Build FFmpeg
echo "=== [3/3] Building FFmpeg ${FFMPEG_VERSION} ==="
FFMPEG_SRC="${WORK_DIR}/ffmpeg-src"
FFMPEG_BUILD="${WORK_DIR}/ffmpeg-build"
extract_single_root "$FFMPEG_ARCHIVE" "$FFMPEG_SRC"
rm -rf "$FFMPEG_BUILD"
mkdir -p "$FFMPEG_BUILD"

export PKG_CONFIG_PATH="${PREFIX}/lib/pkgconfig"
export PKG_CONFIG_LIBDIR="${PREFIX}/lib/pkgconfig"

PKG_CONFIG_ARGS=()
if command -v pkg-config >/dev/null 2>&1; then
  PKG_CONFIG_ARGS=(--pkg-config=pkg-config --pkg-config-flags=--static)
fi

(
  cd "$FFMPEG_BUILD"
  "${FFMPEG_SRC}/configure" \
    --prefix="$PREFIX" \
    --target-os=android \
    --arch=aarch64 \
    --enable-cross-compile \
    --cc="$CC" \
    --cxx="$CXX" \
    --ar="$AR" \
    --ranlib="$RANLIB" \
    --strip="$STRIP" \
    --nm="$NM" \
    --as="$AS" \
    --enable-static \
    --disable-shared \
    --enable-pic \
    --disable-programs \
    --disable-doc \
    --disable-debug \
    --disable-avdevice \
    --disable-avfilter \
    --disable-autodetect \
    --disable-network \
    --disable-everything \
    --enable-gpl \
    --enable-version3 \
    --enable-pthreads \
    --enable-zlib \
    --enable-jni \
    --enable-mediacodec \
    --enable-libx264 \
    --enable-libvpx \
    --enable-protocol=file \
    --enable-encoder=libx264,libvpx_vp9,prores_ks,gif,png,h264_mediacodec,hevc_mediacodec,vp9_mediacodec,av1_mediacodec,aac,opus,flac,pcm_s16le,pcm_f32le \
    --enable-muxer=mp4,mov,matroska,webm,gif,wav \
    --enable-demuxer=wav,mov,matroska,mp3,ogg,flac,aac,gif \
    --enable-decoder=h264,hevc,vp9,prores,gif,png,aac,mp3,mp3float,vorbis,opus,flac,alac,adpcm_ms,adpcm_ima_wav,pcm_alaw,pcm_mulaw,pcm_u8,pcm_s16le,pcm_s24le,pcm_s32le,pcm_f32le,pcm_f64le \
    --enable-parser=h264,hevc,av1,vp9,png,gif,aac,mpegaudio,flac,opus,vorbis \
    --enable-bsf=h264_mp4toannexb,hevc_mp4toannexb,h264_metadata,hevc_metadata,vp9_superframe,av1_frame_split,extract_extradata \
    --extra-cflags="-I${PREFIX}/include ${COMMON_CFLAGS}" \
    --extra-ldflags="-L${PREFIX}/lib" \
    "${PKG_CONFIG_ARGS[@]}"
  make -j"$JOBS"
  make install
)

if ! check_outputs; then
  echo "Error: Build finished but expected outputs are missing in ${PREFIX}" >&2
  exit 1
fi

printf '%s\n' "$STAMP_VALUE" > "$STAMP_FILE"
echo "=== Build complete: ${PREFIX} ==="

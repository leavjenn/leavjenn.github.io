#!/usr/bin/env bash
# build_android.sh — Minimal LGPL FFmpeg build for Android + ljffmpeg wrapper compile
#
# Outputs (per ABI):
#   downloads/src/main/jniLibs/<abi>/libavutil.so
#   downloads/src/main/jniLibs/<abi>/libavcodec.so
#   downloads/src/main/jniLibs/<abi>/libavformat.so
#   downloads/src/main/jniLibs/<abi>/libljffmpeg.so（wrapper/ljffmpeg.c）
# FFmpeg form: minimal stream-copy set — demuxers (mpegts/hls/mov/aac/mp3/ac3),
# muxer (mp4), parsers, bitstream filters (aac_adtstoasc, etc.), protocols (file/cache/pipe);
# no encoders/filters, no network stack, no GPL components (--disable-gpl).
# Audio decoders (aac/mp3/ac3/eac3/opus/flac/alac) and video decoders (h264/hevc/mpeg4)
# are used only to backfill sample_rate/channels/width/height after opening (TS audio
# tracks and HLS video tracks are incomplete after find_stream_info; movenc would EINVAL), not for transcoding.
# Default version 9.1 (latest stable); fall back to 8.1.1 if P0/build fails.
#
# Usage:
#   tools/ffmpeg/build_android.sh [--abis "arm64-v8a armeabi-v7a x86_64"]
#                                 [--api 26] [--jobs N] [--ndk DIR]
#                                 [--skip-copy] [--wrapper-only]
# Environment variables: FFMPEG_VERSION(9.1) FFMPEG_URL FFMPEG_SHA256
#           ANDROID_API(26) ABIS("arm64-v8a armeabi-v7a x86_64") JOBS
#           ANDROID_NDK_HOME / ANDROID_NDK_ROOT / ANDROID_SDK_ROOT / ANDROID_HOME
# Dependencies: curl, make, tar (xz support required: macOS bsdtar / brew install xz);
#       patchelf optional (only when SONAME normalization triggers: brew install patchelf).
set -euo pipefail

# ---------------------------------------------------------------- Defaults
FFMPEG_VERSION="${FFMPEG_VERSION:-9.1}"
FFMPEG_URL="${FFMPEG_URL:-https://ffmpeg.org/releases/ffmpeg-${FFMPEG_VERSION}.tar.xz}"
FFMPEG_SHA256="${FFMPEG_SHA256:-}"
# SHA-256 of the official 9.1 tarball (default version only; custom versions stay empty for the caller to supply)
if [ -z "$FFMPEG_SHA256" ] && [ "$FFMPEG_VERSION" = "9.1" ]; then
    FFMPEG_SHA256="1a4d394ae63d190a526cd052eb4415c156b5c5e2df37efab41a7de0b8fde2433"
fi
ANDROID_API="${ANDROID_API:-26}"
ABIS="${ABIS:-arm64-v8a armeabi-v7a x86_64}"
SKIP_COPY="${SKIP_COPY:-0}"
WRAPPER_ONLY="${WRAPPER_ONLY:-0}"
USER_NDK_DIR="${USER_NDK_DIR:-}"
if command -v sysctl >/dev/null 2>&1 && sysctl -n hw.logicalcpu >/dev/null 2>&1; then
    JOBS="${JOBS:-$(sysctl -n hw.logicalcpu)}"
else
    JOBS="${JOBS:-$(getconf _NPROCESSORS_ONLN 2>/dev/null || echo 4)}"
fi

# Host isolation: cross-compile uses only the NDK clang and --extra-*, avoiding host CFLAGS/toolchain leakage
unset CFLAGS CPPFLAGS CXXFLAGS LDFLAGS CC CXX AS LD AR NM RANLIB STRIP \
      OBJCOPY OBJDUMP PKG_CONFIG PKG_CONFIG_PATH || true

die() { echo "ERROR: $*" >&2; exit 1; }

usage() {
    cat <<'EOF'
Usage: build_android.sh [options]
  --abis "a b"   ABI list (space or comma separated), default "arm64-v8a armeabi-v7a x86_64"
  --api N        Android API level (minSdk), default 26
  --jobs N       Parallel build jobs, default host core count
  --ndk DIR      NDK root (default: auto-detect newest under SDK/ndk)
  --skip-copy    Skip copying to dist/ and jniLibs (build verification only)
  --wrapper-only Skip the FFmpeg build; compile the ljffmpeg wrapper from existing dist/ artifacts
  -h, --help     Show this help
EOF
}

# ---------------------------------------------------------------- Argument parsing
while [ $# -gt 0 ]; do
    case "$1" in
        --abis)        [ $# -ge 2 ] || die "--abis requires an argument"; ABIS="$2"; shift 2 ;;
        --abis=*)      ABIS="${1#--abis=}"; shift ;;
        --api)         [ $# -ge 2 ] || die "--api requires an argument"; ANDROID_API="$2"; shift 2 ;;
        --api=*)       ANDROID_API="${1#--api=}"; shift ;;
        --jobs|-j)     [ $# -ge 2 ] || die "--jobs requires an argument"; JOBS="$2"; shift 2 ;;
        --jobs=*)      JOBS="${1#--jobs=}"; shift ;;
        --ndk)         [ $# -ge 2 ] || die "--ndk requires an argument"; USER_NDK_DIR="$2"; shift 2 ;;
        --ndk=*)       USER_NDK_DIR="${1#--ndk=}"; shift ;;
        --skip-copy)   SKIP_COPY=1; shift ;;
        --wrapper-only) WRAPPER_ONLY=1; shift ;;
        -h|--help)     usage; exit 0 ;;
        *)             die "Unknown option: $1 (see --help)" ;;
    esac
done
ABIS=$(printf '%s' "$ABIS" | tr ',' ' ')
case "$ANDROID_API" in
    ''|*[!0-9]*) die "ANDROID_API must be an integer, got: $ANDROID_API" ;;
esac
case "$JOBS" in
    ''|*[!0-9]*) die "JOBS must be an integer, got: $JOBS" ;;
esac

# ---------------------------------------------------------------- Paths
SCRIPT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
PROJECT_ROOT="$(cd "$SCRIPT_DIR/../.." && pwd)"
WORK_DIR="$SCRIPT_DIR/build"
SRC_DIR="$SCRIPT_DIR/src"
DIST_DIR="$SCRIPT_DIR/dist"
WRAPPER_SRC="$SCRIPT_DIR/wrapper/ljffmpeg.c"
JNILIBS_DIR="$PROJECT_ROOT/downloads/src/main/jniLibs"
TARBALL="$SRC_DIR/ffmpeg-${FFMPEG_VERSION}.tar.xz"
SRC_TREE="$SRC_DIR/ffmpeg-${FFMPEG_VERSION}"
mkdir -p "$WORK_DIR" "$SRC_DIR" "$DIST_DIR"

# ---------------------------------------------------------------- NDK detection
detect_host_tag() {
    case "$(uname -s)" in
        Darwin) printf '%s' "darwin-x86_64" ;;
        Linux)  printf '%s' "linux-x86_64" ;;
        *) return 1 ;;
    esac
}

detect_ndk() {
    if [ -n "$USER_NDK_DIR" ]; then printf '%s' "$USER_NDK_DIR"; return 0; fi
    if [ -n "${ANDROID_NDK_HOME:-}" ]; then printf '%s' "$ANDROID_NDK_HOME"; return 0; fi
    if [ -n "${ANDROID_NDK_ROOT:-}" ]; then printf '%s' "$ANDROID_NDK_ROOT"; return 0; fi
    roots=""
    if [ -n "${ANDROID_SDK_ROOT:-}" ]; then roots="$ANDROID_SDK_ROOT"; fi
    if [ -n "${ANDROID_HOME:-}" ]; then roots="$roots $ANDROID_HOME"; fi
    roots="$roots $HOME/Library/Android/sdk $HOME/Android/Sdk"
    for root in $roots; do
        if [ -d "$root/ndk" ]; then
            found=""
            for d in "$root"/ndk/*/; do
                if [ -d "$d" ]; then found="$d"; fi
            done
            if [ -n "$found" ]; then printf '%s' "${found%/}"; return 0; fi
        fi
    done
    return 1
}

HOST_TAG="$(detect_host_tag)" || die "Unsupported host OS: $(uname -s)"
NDK_DIR="$(detect_ndk)" || die "Android NDK not found (set --ndk or ANDROID_NDK_HOME)"
TOOLCHAIN="$NDK_DIR/toolchains/llvm/prebuilt/$HOST_TAG"
SYSROOT="$TOOLCHAIN/sysroot"
READELF="$TOOLCHAIN/bin/llvm-readelf"
STRIP_BIN="$TOOLCHAIN/bin/llvm-strip"
[ -d "$SYSROOT" ] || die "NDK sysroot missing: $SYSROOT"
[ -x "$READELF" ] || die "llvm-readelf not found: $READELF"

# ABI -> clang triple (API-level dependent, e.g. aarch64-linux-android26)
abi_triple() {
    case "$1" in
        arm64-v8a)   printf '%s' "aarch64-linux-android${ANDROID_API}" ;;
        armeabi-v7a) printf '%s' "armv7a-linux-androideabi${ANDROID_API}" ;;
        x86_64)      printf '%s' "x86_64-linux-android${ANDROID_API}" ;;
        x86)         printf '%s' "i686-linux-android${ANDROID_API}" ;;
        *) return 1 ;;
    esac
}

page_size_ldflag() { # 16KB page alignment only needed for 64-bit ABIs
    case "$1" in
        arm64-v8a|x86_64) printf '%s' " -Wl,-z,max-page-size=16384" ;;
        *) printf '%s' "" ;;
    esac
}

# ---------------------------------------------------------------- Download & extract (skipped for --wrapper-only)
if [ "$WRAPPER_ONLY" -eq 0 ]; then
    mkdir -p "$SRC_DIR"
    if [ ! -f "$TARBALL" ]; then
        tmp_tarball="${TARBALL}.download"
        rm -f "$tmp_tarball"
        echo "Downloading $FFMPEG_URL"
        curl -fsSL --retry 3 -o "$tmp_tarball" "$FFMPEG_URL" || die "Download failed: $FFMPEG_URL"
        mv "$tmp_tarball" "$TARBALL"
    fi
    if [ -n "$FFMPEG_SHA256" ]; then
        if command -v sha256sum >/dev/null 2>&1; then
            actual_sha="$(sha256sum "$TARBALL" | awk '{print $1}')"
        elif command -v shasum >/dev/null 2>&1; then
            actual_sha="$(shasum -a 256 "$TARBALL" | awk '{print $1}')"
        else
            die "FFMPEG_SHA256 is set but neither sha256sum nor shasum is available"
        fi
        [ "$actual_sha" = "$FFMPEG_SHA256" ] || die "FFmpeg tarball checksum mismatch: $actual_sha != $FFMPEG_SHA256"
    fi
    if [ ! -f "$SRC_TREE/configure" ]; then
        echo "Extracting $TARBALL"
        rm -rf "$SRC_TREE"
        tar -xf "$TARBALL" -C "$SRC_DIR" || die "Extraction failed (tar needs xz support: brew install xz)"
    fi
fi

# ---------------------------------------------------------------- ELF helpers
find_lib() { # $1=prefix $2=shortname(avutil/avcodec/avformat)
    for cand in "$1/lib/lib$2.so" "$1/lib/lib$2.so."*; do
        if [ -f "$cand" ]; then printf '%s' "$cand"; return 0; fi
    done
    return 1
}

# The FFmpeg libraries embed the exact configure command (including absolute
# host paths under $HOME) as the avutil "configuration" string. Scrub $HOME
# with a same-length placeholder so ELF offsets stay intact and no local
# username leaks into the shipped binaries. No-op without python3.
scrub_home_paths() { # $1=file
    command -v python3 >/dev/null 2>&1 || return 0
    python3 - "$1" "$HOME" <<'PYEOF'
import sys
path, home = sys.argv[1], sys.argv[2]
old = home.encode()
if len(old) < 6:
    sys.exit(0)
new = b'/home/' + b'x' * (len(old) - 6)
data = open(path, 'rb').read()
if old in data:
    open(path, 'wb').write(data.replace(old, new))
PYEOF
}

soname_of() { # $1=file
    "$READELF" -d "$1" 2>/dev/null | awk '/\(SONAME\)/{gsub(/\[|\]/, "", $NF); print $NF; exit}'
}

lib_needed() { # $1=file $2=needed-soname
    "$READELF" -d "$1" 2>/dev/null | grep -Fq "Shared library: [$2]"
}

verify_android_elf() { # $1=file $2=abi
    file="$1"; abi="$2"
    case "$abi" in
        arm64-v8a|x86_64)
            max_align=0
            while read -r align; do
                # readelf alignment column is hexadecimal (0x10000 = 65536); plain decimals used as-is
                case "$align" in
                    0x*) dec=$((16#${align#0x})) ;;
                    ''|*[!0-9]*) continue ;;
                    *) dec="$align" ;;
                esac
                if [ "$dec" -gt "$max_align" ]; then max_align="$dec"; fi
            done < <("$READELF" -lW "$file" | awk '$1 == "LOAD" {print $NF}')
            if [ "$max_align" -lt 16384 ]; then
                die "$file max LOAD alignment $max_align < 16384: 16KB page-size requirement not met (check -Wl,-z,max-page-size=16384)"
            fi
            ;;
    esac
    echo "  $(basename "$file") SONAME=$(soname_of "$file")"
}

copy_and_normalize_libs() { # $1=abi $2=prefix
    abi="$1"; prefix="$2"
    dest="$JNILIBS_DIR/$abi"
    mkdir -p "$dest"
    for lib in avutil avcodec avformat; do
        rm -f "$dest/lib${lib}.so"
        src="$(find_lib "$prefix" "$lib")" || die "lib${lib} build output not found (prefix=$prefix/lib/lib${lib}.so*)"
        cp -L "$src" "$dest/lib${lib}.so"
    done
    # SONAME normalization (safety net): the Android target already emits unversioned sonames
    # (libav*.so); patchelf fixes DT_SONAME/DT_NEEDED only on version drift.
    for lib in avutil avcodec avformat; do
        f="$dest/lib${lib}.so"
        cur="$(soname_of "$f")"
        want="lib${lib}.so"
        if [ -n "$cur" ] && [ "$cur" != "$want" ]; then
            if ! command -v patchelf >/dev/null 2>&1; then
                die "$f SONAME is $cur, expected $want; install patchelf and re-run (brew install patchelf)"
            fi
            echo "  patchelf: $cur -> $want"
            patchelf --set-soname "$want" "$f"
            for other in "$dest"/*.so; do
                if lib_needed "$other" "$cur"; then
                    patchelf --replace-needed "$cur" "$want" "$other"
                fi
            done
        fi
    done
    for lib in avutil avcodec avformat; do
        "$STRIP_BIN" --strip-unneeded "$dest/lib${lib}.so"
        scrub_home_paths "$dest/lib${lib}.so"
        verify_android_elf "$dest/lib${lib}.so" "$abi"
    done
}

# ---------------------------------------------------------------- Wrapper compile
compile_wrapper() { # $1=abi $2=prefix
    abi="$1"; prefix="$2"
    [ -f "$WRAPPER_SRC" ] || die "Wrapper source not found: $WRAPPER_SRC"
    find_lib "$prefix" avformat >/dev/null \
        || die "[$abi] FFmpeg libraries not found in dist (build FFmpeg first)"
    triple="$(abi_triple "$abi")" || die "Unknown ABI: $abi"
    cc="$TOOLCHAIN/bin/${triple}-clang"
    [ -x "$cc" ] || die "NDK clang not found: $cc"
    out="$JNILIBS_DIR/$abi/libljffmpeg.so"
    mkdir -p "$JNILIBS_DIR/$abi"
    pageflag="$(page_size_ldflag "$abi")"
    echo "[$abi] Compiling libljffmpeg.so (triple=${triple})"
    # shellcheck disable=SC2086 # $pageflag must word-split
    if ! "$cc" -shared -fPIC -O2 -Wall \
            -I"$prefix/include" \
            -o "$out" "$WRAPPER_SRC" \
            -L"$prefix/lib" -lavformat -lavcodec -lavutil \
            -Wl,--no-undefined -Wl,--gc-sections$pageflag \
            -lm >"$WORK_DIR/wrapper-${abi}.log" 2>&1; then
        echo "ERROR: [$abi] wrapper compilation failed, log:" >&2
        cat "$WORK_DIR/wrapper-${abi}.log" >&2
        exit 1
    fi
    "$STRIP_BIN" --strip-unneeded "$out"
    verify_android_elf "$out" "$abi"
    echo "  $(basename "$out") NEEDED: $("$READELF" -d "$out" | awk '/\(NEEDED\)/{gsub(/\[|\]/, "", $NF); printf "%s ", $NF}')"
}

# ---------------------------------------------------------------- FFmpeg build for one ABI
build_one_abi() {
    abi="$1"
    arch=""; cpu=""; abi_flags=""
    extra_cflags="-Os -ffunction-sections -fdata-sections -DANDROID"
    extra_ldflags="-Wl,--gc-sections"
    case "$abi" in
        arm64-v8a)
            arch="aarch64"; cpu="armv8-a"
            abi_flags="--enable-neon"
            ;;
        armeabi-v7a)
            arch="arm"; cpu="armv7-a"
            abi_flags="--enable-neon"
            extra_cflags="$extra_cflags -mfpu=neon -mfloat-abi=softfp"
            ;;
        x86_64)
            arch="x86_64"; cpu="x86-64"
            abi_flags="--disable-x86asm"
            ;;
        x86)
            arch="i686"; cpu="i686"
            abi_flags="--disable-x86asm"
            ;;
        *) die "Unknown ABI: $abi (supported: arm64-v8a / armeabi-v7a / x86_64 / x86)" ;;
    esac
    triple="$(abi_triple "$abi")"
    extra_ldflags="$extra_ldflags$(page_size_ldflag "$abi")"

    cc="$TOOLCHAIN/bin/${triple}-clang"
    [ -x "$cc" ] || die "NDK clang not found: $cc (check NDK and API=$ANDROID_API)"
    prefix="$DIST_DIR/$abi"
    rm -rf "$prefix"
    mkdir -p "$prefix"
    configure_log="$WORK_DIR/configure-${abi}.log"

    echo "[$abi] triple=$triple arch=$arch cpu=$cpu"
    make -C "$SRC_TREE" distclean >/dev/null 2>&1 || true
    cd "$SRC_TREE"
    # shellcheck disable=SC2086 # $abi_flags must word-split
    if ! ./configure \
        --prefix="$prefix" \
        --enable-cross-compile \
        --target-os=android \
        --arch="$arch" \
        --cpu="$cpu" \
        --sysroot="$SYSROOT" \
        --cc="$cc" --as="$cc" --ld="$cc" \
        --ar="$TOOLCHAIN/bin/llvm-ar" --nm="$TOOLCHAIN/bin/llvm-nm" \
        --ranlib="$TOOLCHAIN/bin/llvm-ranlib" --strip="$STRIP_BIN" \
        --pkg-config=false \
        --extra-cflags="$extra_cflags" \
        --extra-ldflags="$extra_ldflags" \
        --enable-pic \
        --enable-shared --disable-static \
        --disable-gpl --disable-version3 --disable-nonfree \
        --disable-debug --disable-doc --disable-programs \
        --disable-avdevice --disable-avfilter \
        --disable-swscale --disable-swresample \
        --disable-network \
        --disable-everything \
        --enable-protocol=file,cache,pipe \
        --enable-demuxer=mpegts,hls,mov,aac,mp3,ac3 \
        --enable-muxer=mp4 \
        --enable-parser=h264,hevc,mpeg4video,mpegvideo,vc1,vp8,vp9,av1,aac,aac_latm,ac3,mpegaudio,opus,flac,dca \
        --enable-bsf=aac_adtstoasc,h264_mp4toannexb,hevc_mp4toannexb,extract_extradata \
        --disable-decoders --disable-encoders --disable-filters \
        --enable-decoder=aac,mp3,ac3,eac3,opus,flac,alac,h264,hevc,mpeg4 \
        --disable-hwaccels --disable-indevs --disable-outdevs \
        $abi_flags \
        >"$configure_log" 2>&1; then
        echo "ERROR: [$abi] configure failed, log tail:" >&2
        tail -n 120 "$configure_log" >&2
        exit 1
    fi
    if ! make -j"$JOBS" >"$WORK_DIR/make-${abi}.log" 2>&1; then
        echo "ERROR: [$abi] make failed, log tail:" >&2
        tail -n 120 "$WORK_DIR/make-${abi}.log" >&2
        exit 1
    fi
    make install >"$WORK_DIR/install-${abi}.log" 2>&1 \
        || die "[$abi] make install failed, see $WORK_DIR/install-${abi}.log"
    cp "$configure_log" "$prefix/ffmpeg-configure.log"
    echo "[$abi] Installed: $prefix"
}

# ---------------------------------------------------------------- Main flow
echo "FFmpeg $FFMPEG_VERSION | API $ANDROID_API | ABIS: $ABIS | JOBS: $JOBS"
echo "NDK: $NDK_DIR"
for ABI in $ABIS; do
    echo "=== ABI: $ABI ==="
    if [ "$WRAPPER_ONLY" -eq 0 ]; then
        build_one_abi "$ABI"
    else
        [ -d "$DIST_DIR/$ABI/lib" ] || die "[$ABI] --wrapper-only but dist is missing: $DIST_DIR/$ABI (run a full build first)"
    fi
    if [ "$SKIP_COPY" -eq 0 ]; then
        echo "[$ABI] Copying libraries to $JNILIBS_DIR/$ABI"
        copy_and_normalize_libs "$ABI" "$DIST_DIR/$ABI"
        compile_wrapper "$ABI" "$DIST_DIR/$ABI"
    else
        echo "[$ABI] --skip-copy: kept only in $DIST_DIR/$ABI"
    fi
done
echo "Done. dist: $DIST_DIR"
if [ "$SKIP_COPY" -eq 0 ]; then
    echo "jniLibs: $JNILIBS_DIR"
    ls -lh "$JNILIBS_DIR"/*/*.so 2>/dev/null || true
fi

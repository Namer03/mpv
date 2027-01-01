#!/bin/bash
set -eu

sdk=${TIZEN_CROSS_SDK:-$HOME/.cache/webos-toolchain/sdk/arm-webos-linux-gnueabi_sdk-buildroot}
cross=${TIZEN_CROSS_PREFIX:-$sdk/bin/arm-linux-}
jobs=${JOBS:-$(nproc)}

src=$(cd "$(dirname "$0")/../.." && pwd)
work=${WORK:-$src/tizen-build}
prefix=$work/prefix
mkdir -p "$work" "$prefix"

arch_flags="-march=armv7-a -mfpu=neon -mfloat-abi=softfp -fPIC"

cat > "$work/cross.ini" <<CROSS
[binaries]
c = '${cross}gcc'
cpp = '${cross}g++'
ar = '${cross}ar'
strip = '${cross}strip'
pkg-config = 'pkg-config'

[built-in options]
c_args = ['-march=armv7-a', '-mfpu=neon', '-mfloat-abi=softfp', '-fPIC', '-D__NO_STRING_INLINES']
cpp_args = ['-march=armv7-a', '-mfpu=neon', '-mfloat-abi=softfp', '-fPIC']

[host_machine]
system = 'linux'
cpu_family = 'arm'
cpu = 'armv7'
endian = 'little'
CROSS

cat > "$work/toolchain.cmake" <<CMAKE
set(CMAKE_SYSTEM_NAME Linux)
set(CMAKE_SYSTEM_PROCESSOR arm)
set(CMAKE_C_COMPILER ${cross}gcc)
set(CMAKE_CXX_COMPILER ${cross}g++)
set(CMAKE_C_FLAGS_INIT "$arch_flags")
set(CMAKE_CXX_FLAGS_INIT "$arch_flags")
set(CMAKE_FIND_ROOT_PATH $prefix)
set(CMAKE_FIND_ROOT_PATH_MODE_PROGRAM NEVER)
set(CMAKE_FIND_ROOT_PATH_MODE_LIBRARY BOTH)
set(CMAKE_FIND_ROOT_PATH_MODE_INCLUDE BOTH)
CMAKE

export PKG_CONFIG_LIBDIR="$prefix/lib/pkgconfig"
export PKG_CONFIG_PATH=

fetch() {
    [ -d "$work/$1" ] && return
    git init -q "$work/$1"
    git -C "$work/$1" fetch -q --depth 1 "$2" "$3"
    git -C "$work/$1" checkout -q FETCH_HEAD
    git -C "$work/$1" submodule -q update --init --depth 1
    for patch in ${4:-}; do
        git -C "$work/$1" apply "$src/third_party/$patch"
    done
}

meson_dep() {
    name=$1; shift
    [ -f "$work/$name/.done" ] && return
    meson setup "$work/$name/build" "$work/$name" --cross-file "$work/cross.ini" \
        --prefix "$prefix" --libdir lib --buildtype release --default-library static \
        -Db_staticpic=true "$@"
    meson install -C "$work/$name/build"
    touch "$work/$name/.done"
}

cmake_dep() {
    name=$1; shift
    [ -f "$work/$name/.done" ] && return
    cmake -S "$work/$name" -B "$work/$name/build" \
        -DCMAKE_TOOLCHAIN_FILE="$work/toolchain.cmake" -DCMAKE_INSTALL_PREFIX="$prefix" \
        -DCMAKE_BUILD_TYPE=Release -DCMAKE_POSITION_INDEPENDENT_CODE=ON \
        -DBUILD_SHARED_LIBS=OFF "$@"
    cmake --build "$work/$name/build" -j"$jobs"
    cmake --install "$work/$name/build"
    touch "$work/$name/.done"
}

fetch mbedtls https://github.com/Mbed-TLS/mbedtls.git v3.6.4
# gcc 14 raises a false -Warray-bounds in ctr_drbg.c and mbedTLS makes
# warnings fatal by default. AT_HWCAP2: the SDK glibc headers are older than it.
cmake_dep mbedtls -DENABLE_TESTING=OFF -DENABLE_PROGRAMS=OFF \
    -DMBEDTLS_FATAL_WARNINGS=OFF \
    -DCMAKE_C_FLAGS="-march=armv8-a+crypto -mfpu=crypto-neon-fp-armv8 -mfloat-abi=softfp -fPIC -DAT_HWCAP2=26"

# For Matroska tracks compressed with zlib, as mkvmerge writes PGS and VobSub
# subtitles. Its own configure, because its CMake file always adds a shared library.
fetch zlib https://github.com/madler/zlib.git v1.3.1
if [ ! -f "$work/zlib/.done" ]; then
    (cd "$work/zlib" &&
        CC="${cross}gcc" AR="${cross}ar" RANLIB="${cross}ranlib" CFLAGS="-O3 $arch_flags" \
            ./configure --static --prefix="$prefix" &&
        make -j"$jobs" libz.a && make install)
    touch "$work/zlib/.done"
fi

fetch libxml2 https://gitlab.gnome.org/GNOME/libxml2.git v2.14.5
cmake_dep libxml2 -DLIBXML2_WITH_PYTHON=OFF -DLIBXML2_WITH_ICONV=OFF \
    -DLIBXML2_WITH_LZMA=OFF -DLIBXML2_WITH_ZLIB=OFF -DLIBXML2_WITH_TESTS=OFF \
    -DLIBXML2_WITH_PROGRAMS=OFF -DLIBXML2_WITH_ICU=OFF

# 32-bit Arm NEON for 10-bit H.264 (Hi10P, decoded on the CPU: the TV's decoder
# refuses it). FFmpeg has it only for AArch64 and x86. FFmpeg master, pinned to
# the commit the patch was written for.
fetch ffmpeg https://github.com/FFmpeg/FFmpeg.git 2fd6d21f76b4419e4c2ae16d9f5b8a6e7d36f036 \
    "ffmpeg-arm-h264-10bit.patch ffmpeg-arm-h264-10bit-qpel2d.patch ffmpeg-arm-h264-strength.patch ffmpeg-cabac-residual-inline.patch ffmpeg-arm-cabac.patch ffmpeg-arm-h264-early-fetch.patch ffmpeg-h264-keep-memory.patch ffmpeg-http-keep-redirect.patch ffmpeg-tls-hardware-aes.patch ffmpeg-http-close-first.patch ffmpeg-tls-reuse.patch"
if [ ! -f "$work/ffmpeg/.done" ]; then
    mkdir -p "$work/ffmpeg/build"
    # Keep libdl for the toolchain's getauxval polyfill used by Mbed TLS.
    (cd "$work/ffmpeg/build" &&
        ../configure --prefix="$prefix" --target-os=linux --arch=arm --cpu=armv7-a \
            --enable-cross-compile --cross-prefix="$cross" \
            --pkg-config=pkg-config --pkg-config-flags=--static \
            --extra-cflags="-I$prefix/include $arch_flags" --extra-ldflags="-L$prefix/lib" \
            --extra-libs="-Wl,--push-state,--no-as-needed -ldl -Wl,--pop-state" \
            --enable-static --disable-shared --enable-pic --enable-neon \
            --disable-programs --disable-doc --disable-autodetect --disable-devices \
            --enable-version3 --enable-network --enable-mbedtls --enable-libxml2 \
            --disable-encoders --enable-encoder=mjpeg,png,ac3,eac3 \
            --disable-muxers --enable-muxer=image2,mjpeg,spdif \
            --enable-swresample --enable-swscale --enable-avfilter &&
        make -j"$jobs" install)
    touch "$work/ffmpeg/.done"
fi

fetch freetype https://github.com/freetype/freetype.git 5c79d6cd1ac73d70a55f3d963fb568aa32f6d794
# No SLP vectorizing: gcc 14 vectorizes FT_Matrix_Multiply(_Scaled) with NEON
# wrongly, and CFF/CID fonts then lose their 1/1000 font matrix (Hiragino
# Kaku Gothic ProN loads 1000 times too big, so libass draws none of it).
meson_dep freetype -Dtests=disabled -Dharfbuzz=disabled -Dbrotli=disabled \
    -Dbzip2=disabled -Dpng=disabled -Dzlib=disabled -Derror_strings=false \
    "-Dc_args=-march=armv7-a -mfpu=neon -mfloat-abi=softfp -fPIC -D__NO_STRING_INLINES -fno-tree-slp-vectorize"

fetch fribidi https://github.com/fribidi/fribidi.git c928e4c77549de59e057f72bbbec1e38ce8b43bd
meson_dep fribidi -Ddocs=false -Dbin=false -Dtests=false

fetch harfbuzz https://github.com/harfbuzz/harfbuzz.git 64e2b53235aa33b5bad5442449a092b5729be66a
meson_dep harfbuzz -Dglib=disabled -Dgobject=disabled -Dcairo=disabled \
    -Dchafa=disabled -Dpng=disabled -Dzlib=disabled -Dicu=disabled \
    -Dfreetype=disabled -Dtests=disabled -Dintrospection=disabled -Ddocs=disabled \
    -Dutilities=disabled -Dbenchmark=disabled -Dgraphite2=disabled \
    -Dsubset=disabled -Draster=disabled -Dvector=disabled -Dgpu=disabled

fetch libplacebo https://github.com/haasn/libplacebo.git master libplacebo-gles-compute.patch
meson_dep libplacebo -Dtests=false -Ddemos=false -Dbench=false -Dfuzz=false \
    -Dvulkan=disabled -Dopengl=enabled -Dd3d11=disabled -Dshaderc=disabled \
    -Dglslang=disabled -Dlcms=disabled -Dlibdovi=disabled -Dxxhash=disabled \
    -Dunwind=disabled

static="libz.a:libxml2.a:libmbedtls.a:libmbedx509.a:libmbedcrypto.a:libstdc++.a"
[ -f "$work/mpv/build.ninja" ] || meson setup "$work/mpv" "$src" \
    --cross-file "$work/cross.ini" --prefix "$prefix" --libdir lib \
    --buildtype release --default-library shared \
    -Dbetterass:gpu=disabled -Dlibmpv=true -Dcplayer=false -Dgpl=true -Dbuild-date=false -Dtests=false \
    -Dlua=disabled -Djavascript=disabled -Dcplugins=disabled -Diconv=disabled \
    -Dlcms2=disabled -Dlibarchive=disabled -Dlibavdevice=disabled \
    -Dlibbluray=disabled -Ddvdnav=disabled -Ddvda=disabled -Dcdda=disabled -Dlibcurl=disabled \
    -Dlibdovi=disabled -Drubberband=disabled -Duchardet=disabled -Dvapoursynth=disabled \
    -Dzimg=disabled -Dzlib=enabled -Djpeg=disabled -Dsdl2-gamepad=disabled \
    -Dsdl2-audio=disabled -Dsdl2-video=disabled -Dalsa=disabled -Djack=disabled \
    -Dopenal=disabled -Dpipewire=disabled -Dpulse=disabled -Dsndio=disabled \
    -Doss-audio=disabled -Daaudio=disabled -Dopensles=disabled -Daudiotrack=disabled \
    -Dcaca=disabled -Ddrm=disabled -Degl=disabled -Degl-android=disabled -Dgl=enabled \
    -Dplain-gl=enabled -Dgl-x11=disabled -Dshaderc=disabled -Dsixel=disabled \
    -Dspirv-cross=disabled -Dvdpau=disabled -Dvaapi=disabled -Dvulkan=disabled \
    -Dwayland=disabled -Dx11=disabled -Dx11-clipboard=disabled \
    -Dandroid-media-ndk=disabled -Dtizen-esplus=enabled -Dcuda-hwaccel=disabled -Dcuda-interop=disabled \
    -Dmanpage-build=disabled -Dhtml-build=disabled -Dpdf-build=disabled \
    "-Dc_link_args=-L$prefix/lib -Wl,--exclude-libs,$static -lxml2 -lmbedtls -lmbedx509 -lmbedcrypto -l:libstdc++.a -lm"
meson compile -C "$work/mpv"

out=$work/out
mkdir -p "$out/include/mpv"
cp "$work/mpv/libmpv.so" "$out/"
${cross}strip "$out/libmpv.so"
cp "$src"/include/mpv/*.h "$out/include/mpv/"
echo "built $out/libmpv.so"

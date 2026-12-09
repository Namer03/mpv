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
    if [ -n "${4:-}" ]; then
        git -C "$work/$1" apply "$src/third_party/$4"
    fi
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

# mbedTLS with its Armv8 AES path (AES + PMULL for AES-GCM). FFmpeg reads https
# on mpv's demux thread, and in plain C that thread capped a 100 Mbit/s remux
# at the file's own bitrate: no read-ahead, buffering (S95C, 2026-12-08).
# Only aesce.c is built for Armv8 + crypto; aes.c and gcm.c stay Armv7 and call
# it only when the kernel reports AES (getauxval), so Armv7 CPUs keep plain C.
# MBEDTLS_ARCH_IS_ARMV8_A makes aes.c/gcm.c compile those calls; the sysroot's
# headers lack AT_HWCAP2. The directory name keeps an older build from being
# reused (its .done would skip this one).
fetch mbedtls-ce https://github.com/Mbed-TLS/mbedtls.git v3.6.4
grep -q "nuvio-aesce" "$work/mbedtls-ce/library/CMakeLists.txt" || cat >> "$work/mbedtls-ce/library/CMakeLists.txt" <<'AESCE'
# nuvio-aesce: Armv8 crypto only for the AES/PMULL code (see ci/tizen/build.sh).
set_source_files_properties(aesce.c PROPERTIES COMPILE_OPTIONS
    "-march=armv8-a+crypto;-mfpu=crypto-neon-fp-armv8;-DAT_HWCAP2=26")
AESCE
# gcc 14 (webOS buildroot) raises a false -Warray-bounds in ctr_drbg.c, and
# mbedTLS makes warnings fatal by default.
cmake_dep mbedtls-ce -DENABLE_TESTING=OFF -DENABLE_PROGRAMS=OFF -DMBEDTLS_FATAL_WARNINGS=OFF \
    "-DCMAKE_C_FLAGS=$arch_flags -DMBEDTLS_ARCH_IS_ARMV8_A"
if ! ${cross}objdump -d "$work/mbedtls-ce/build/library/libmbedcrypto.a" 2>/dev/null | grep -q "aese"; then
    echo "mbedTLS built without its Armv8 AES code (aesce.c)" >&2
    exit 1
fi

fetch libxml2 https://gitlab.gnome.org/GNOME/libxml2.git v2.14.5
cmake_dep libxml2 -DLIBXML2_WITH_PYTHON=OFF -DLIBXML2_WITH_ICONV=OFF \
    -DLIBXML2_WITH_LZMA=OFF -DLIBXML2_WITH_ZLIB=OFF -DLIBXML2_WITH_TESTS=OFF \
    -DLIBXML2_WITH_PROGRAMS=OFF -DLIBXML2_WITH_ICU=OFF

# FFmpeg master, pinned (the same commit as the Android build), plus Nuvio's
# 32-bit Arm NEON for 10-bit H.264 (Hi10P, decoded on the CPU on Tizen TVs;
# FFmpeg has it only for AArch64 and x86; checkasm passes on this commit).
# The build is keyed to the commit and the patch: a change fetches and builds
# FFmpeg again.
ffref=2fd6d21f76b4419e4c2ae16d9f5b8a6e7d36f036
ffpatch=ffmpeg-arm-h264-10bit.patch
ffkey=$( (echo "$ffref"; cat "$src/third_party/$ffpatch") | sha256sum | cut -c1-16)
if [ "$(cat "$work/ffmpeg/.key" 2>/dev/null)" != "$ffkey" ]; then
    rm -rf "$work/ffmpeg"
fi
fetch ffmpeg https://github.com/FFmpeg/FFmpeg.git "$ffref" "$ffpatch"
echo "$ffkey" > "$work/ffmpeg/.key"
if [ ! -f "$work/ffmpeg/.done" ]; then
    # mbedTLS checks the CPU with getauxval, which the sysroot provides through
    # libglibc_polyfills.a, which the toolchain adds after every other library and
    # which calls dlsym: libdl has to stay linked though nothing before it uses it.
    mkdir -p "$work/ffmpeg/build"
    (cd "$work/ffmpeg/build" &&
        ../configure --prefix="$prefix" --target-os=linux --arch=arm --cpu=armv7-a \
            --enable-cross-compile --cross-prefix="$cross" \
            --pkg-config=pkg-config --pkg-config-flags=--static \
            --extra-cflags="-I$prefix/include $arch_flags" --extra-ldflags="-L$prefix/lib" \
            --extra-libs="-Wl,--no-as-needed -ldl -Wl,--as-needed" \
            --enable-static --disable-shared --enable-pic --enable-neon \
            --disable-programs --disable-doc --disable-autodetect --disable-devices \
            --enable-version3 --enable-network --enable-mbedtls --enable-libxml2 \
            --disable-encoders --enable-encoder=mjpeg,png \
            --disable-muxers --enable-muxer=image2,mjpeg \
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

# libunibreak 8.0.1: mpvNova builds libass with it (line breaking).
if [ ! -f "$work/unibreak/.done" ]; then
    mkdir -p "$work/unibreak"
    curl -fsSL https://github.com/adah1972/libunibreak/releases/download/libunibreak_8_0_1/libunibreak-8.0.1.tar.gz |
        tar -xz -C "$work/unibreak" --strip-components=1
    (cd "$work/unibreak" &&
        CC="${cross}gcc" AR="${cross}ar" RANLIB="${cross}ranlib" CFLAGS="$arch_flags -O2" \
        ./configure --host=arm-linux-gnueabi --prefix="$prefix" --libdir="$prefix/lib" \
            --with-pic --enable-static --disable-shared &&
        make -j"$jobs" install)
    touch "$work/unibreak/.done"
fi

# mpvNova-libass (Laskco) 6dc26f5d55, plus third_party/libass-nv-6dc26f5d55.patch:
# Nuvio's libass-nv API and 32-bit Arm NEON engine, and from KhooLy/libass the
# stateless renderer + history check (mpv's render-ahead), the parser fast
# path, the Android font provider, parser-state and fonts-dir fixes. Nothing
# Nuvio changes output unless the app calls ass_nv_*: mpv calls only
# ass_nv_set_split, and only with MPV_NV_ASS_SPLIT=1. Defines as mpvNova
# (ASS_EVENT_THREADS) and the hybrid (mpvNova's armv7 NEON engine). Keyed to
# the patch like FFmpeg.
lapatch=libass-nv-6dc26f5d55.patch
lakey=$(sha256sum "$src/third_party/$lapatch" | cut -c1-16)
if [ "$(cat "$work/libass/.key" 2>/dev/null)" != "$lakey" ]; then
    rm -rf "$work/libass"
fi
fetch libass https://github.com/Laskco/mpvNova-libass.git 6dc26f5d55be50c23ad2fac714b3cff865a1e922 "$lapatch"
echo "$lakey" > "$work/libass/.key"
meson_dep libass -Dfontconfig=disabled -Ddirectwrite=disabled -Dcoretext=disabled \
    -Dlibunibreak=enabled -Dasm=disabled -Dtest=disabled -Dcompare=disabled -Dprofile=disabled \
    -Dcheckasm=disabled -Dfuzz=disabled -Drequire-system-font-provider=false \
    "-Dc_args=-march=armv7-a -mfpu=neon -mfloat-abi=softfp -fPIC -D__NO_STRING_INLINES -DASS_EVENT_THREADS -DASS_NV_ARMV7_NOVA=1"

# libplacebo master, pinned (this mpv needs >= 7.387; KhooLy built master here).
fetch libplacebo https://github.com/haasn/libplacebo.git 15641865ddb3efa284edc3e323d46e6e91ac0c94
meson_dep libplacebo -Dtests=false -Ddemos=false -Dbench=false -Dfuzz=false \
    -Dvulkan=disabled -Dopengl=enabled -Dd3d11=disabled -Dshaderc=disabled \
    -Dglslang=disabled -Dlcms=disabled -Dlibdovi=disabled -Dxxhash=disabled \
    -Dunwind=disabled

static="libxml2.a:libmbedtls.a:libmbedx509.a:libmbedcrypto.a:libstdc++.a"
[ -f "$work/mpv/build.ninja" ] || meson setup "$work/mpv" "$src" \
    --cross-file "$work/cross.ini" --prefix "$prefix" --libdir lib \
    --buildtype release --default-library shared \
    -Dlibmpv=true -Dcplayer=false -Dgpl=true -Dbuild-date=false -Dtests=false \
    -Dlua=disabled -Djavascript=disabled -Dcplugins=disabled -Diconv=disabled \
    -Dlcms2=disabled -Dlibarchive=disabled -Dlibavdevice=disabled \
    -Dlibbluray=disabled -Ddvdnav=disabled -Dcdda=disabled -Dlibcurl=disabled \
    -Dlibdovi=disabled -Drubberband=disabled -Duchardet=disabled -Dvapoursynth=disabled \
    -Dzimg=disabled -Dzlib=disabled -Djpeg=disabled -Dsdl2-gamepad=disabled \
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
# The static libraries above come in through link args, which ninja does not
# track: drop the old libmpv so a rebuilt dependency is always linked in.
find "$work/mpv" -maxdepth 1 -name "libmpv.so*" ! -type d -delete
meson compile -C "$work/mpv"

out=$work/out
mkdir -p "$out/include/mpv"
cp "$work/mpv/libmpv.so" "$out/"
${cross}strip "$out/libmpv.so"
cp "$src"/include/mpv/*.h "$out/include/mpv/"
echo "built $out/libmpv.so"

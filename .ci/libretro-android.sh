#!/bin/bash
# The libretro core for Android, as the buildbot's jobs build it
# (.gitlab-ci.yml) in its Android image; the GitLab preflight workflow runs
# the same script with the NDK of a GitHub runner.
#
# QEMU's libraries (GLib, pixman, libepoxy, libsamplerate) are not in the NDK,
# so they are built here from their sources with the NDK's clang, static and
# position independent, and linked into the core, which is one file as the
# buildbot ships it. The GitHub workflow takes the same libraries from vcpkg.
# Nothing is installed: the image's Python, meson, ninja, cmake, pkg-config,
# git and curl are what QEMU's configure and these builds use.
#
# In:  NDK_ROOT (the template's NDK), ANDROID_ABI (arm64-v8a or x86_64),
#      API_LEVEL (29 by default), NUMPROC
# Out: xemu_libretro_android.so in the working directory
set -euxo pipefail

NUMPROC=${NUMPROC:-$(nproc)}
[ "$NUMPROC" -ge 1 ] || NUMPROC=1
API_LEVEL=${API_LEVEL:-29}
NDK_ROOT=${NDK_ROOT:-${ANDROID_NDK_HOME:-}}
[ -d "$NDK_ROOT" ]
# CMake, which builds glslang for QEMU's meson, finds the NDK only through
# these: the buildbot's image does not set them, GitHub's runners do
export ANDROID_NDK_ROOT=$NDK_ROOT ANDROID_NDK=$NDK_ROOT
git config --global --add safe.directory '*' || true

case "$ANDROID_ABI" in
  arm64-v8a) cpu=aarch64; triple=aarch64-linux-android ;;
  x86_64)    cpu=x86_64;  triple=x86_64-linux-android ;;
  *) echo "unsupported ABI $ANDROID_ABI"; exit 1 ;;
esac

T=$NDK_ROOT/toolchains/llvm/prebuilt/linux-x86_64/bin
CC=$T/$triple$API_LEVEL-clang
CXX=$T/$triple$API_LEVEL-clang++
PREFIX=$PWD/android-deps-$ANDROID_ABI
SRC=$PWD/android-src-$ANDROID_ABI
mkdir -p "$PREFIX" "$SRC"

# Every dependency is looked up in PREFIX only, never on the build machine
export PKG_CONFIG_LIBDIR=$PREFIX/lib/pkgconfig
export PKG_CONFIG_PATH=$PREFIX/lib/pkgconfig

cat > "$SRC/cross.ini" <<EOF
[binaries]
c = '$CC'
cpp = '$CXX'
ar = '$T/llvm-ar'
ranlib = '$T/llvm-ranlib'
strip = '$T/llvm-strip'
nm = '$T/llvm-nm'
pkg-config = 'pkg-config'

[host_machine]
system = 'android'
cpu_family = '$cpu'
cpu = '$cpu'
endian = 'little'

[built-in options]
c_args = ['-fPIC']
cpp_args = ['-fPIC']
EOF

meson_dep() { # name url tag [meson options...]
  local name=$1 url=$2 tag=$3; shift 3
  git clone --quiet --depth 1 -b "$tag" "$url" "$SRC/$name"
  meson setup "$SRC/$name/build" "$SRC/$name" --cross-file "$SRC/cross.ini" \
    --buildtype=release --prefix="$PREFIX" --libdir=lib \
    -Ddefault_library=static -Db_staticpic=true "$@"
  ninja -C "$SRC/$name/build" -j "$NUMPROC" install
}

# GLib 2.80.0 as in the Linux job, PCRE2 and libffi from its subprojects;
# bionic has iconv from API 28
meson_dep glib https://gitlab.gnome.org/GNOME/glib.git 2.80.0 \
  --force-fallback-for=libpcre2-8,libffi \
  -Dtests=false -Dintrospection=disabled -Dnls=disabled -Dlibmount=disabled \
  -Dselinux=disabled -Dxattr=false -Dlibelf=disabled -Dsysprof=disabled \
  -Dman-pages=disabled -Ddocumentation=false -Ddtrace=false -Dsystemtap=false \
  -Dglib_debug=disabled

meson_dep pixman https://gitlab.freedesktop.org/pixman/pixman.git pixman-0.43.4 \
  -Dtests=disabled -Ddemos=disabled -Dgtk=disabled -Dlibpng=disabled -Dopenmp=disabled

# EGL only: Android has neither GLX nor X11
meson_dep libepoxy https://github.com/anholt/libepoxy.git 1.5.10 \
  -Dtests=false -Ddocs=false -Degl=yes -Dglx=no -Dx11=false

git clone --quiet --depth 1 -b 0.2.2 https://github.com/libsndfile/libsamplerate.git "$SRC/libsamplerate"
cmake -S "$SRC/libsamplerate" -B "$SRC/libsamplerate/build" -G Ninja \
  -DCMAKE_TOOLCHAIN_FILE="$NDK_ROOT/build/cmake/android.toolchain.cmake" \
  -DANDROID_ABI="$ANDROID_ABI" -DANDROID_PLATFORM="android-$API_LEVEL" \
  -DCMAKE_BUILD_TYPE=Release -DCMAKE_INSTALL_PREFIX="$PREFIX" -DCMAKE_INSTALL_LIBDIR=lib \
  -DBUILD_SHARED_LIBS=OFF -DCMAKE_POSITION_INDEPENDENT_CODE=ON \
  -DBUILD_TESTING=OFF -DLIBSAMPLERATE_EXAMPLES=OFF -DLIBSAMPLERATE_INSTALL=ON
cmake --build "$SRC/libsamplerate/build" -j "$NUMPROC" --target install

# pkg-config hands out a static library's own dependencies only with
# --static, which QEMU's meson does not ask for: make them public ones
for pc in "$PREFIX"/lib/pkgconfig/*.pc; do
  python3 - "$pc" <<'PCEOF'
import re, sys
p = sys.argv[1]; s = open(p).read()
for k in ('Libs', 'Requires'):
    m = re.search(r'^%s\.private:(.*)$' % k, s, re.M)
    if not m:
        continue
    s = re.sub(r'^%s\.private:.*\n' % k, '', s, flags=re.M)
    if re.search(r'^%s:' % k, s, re.M):
        s = re.sub(r'^(%s:.*)$' % k, lambda x: x.group(1) + ' ' + m.group(1).strip(), s, count=1, flags=re.M)
    else:
        s += '%s: %s\n' % (k, m.group(1).strip())
open(p, 'w').write(s)
PCEOF
done
pkg-config --libs glib-2.0 gio-2.0 gmodule-2.0 gobject-2.0 pixman-1 epoxy samplerate

# As the GitHub workflow's Android job configures it
export AR=$T/llvm-ar RANLIB=$T/llvm-ranlib NM=$T/llvm-nm STRIP=$T/llvm-strip
./configure \
  --cross-prefix= \
  --cc="$CC" --cxx="$CXX" \
  --host-cc=cc --cpu="$cpu" \
  --target-list=i386-softmmu \
  --disable-werror --disable-rust --disable-docs --disable-tools --disable-guest-agent \
  --disable-gtk --disable-sdl --disable-sdl-image --disable-vnc --disable-spice --disable-curses \
  --disable-virglrenderer --disable-libusb --disable-usb-redir --disable-curl \
  --disable-gnutls --disable-nettle --disable-gcrypt --disable-bzip2 --disable-zstd --disable-lzo \
  --disable-libnfs --disable-libiscsi --disable-linux-aio --disable-linux-io-uring \
  --disable-slirp --disable-pa --disable-pipewire --disable-alsa --disable-jack --disable-oss \
  --disable-sndio --audio-drv-list= \
  --extra-cflags="-DXBOX=1 -Wno-error" \
  --extra-ldflags="-L$PREFIX/lib -static-libstdc++" \
  -Dlibretro=true -Db_staticpic=true

ninja -C build -j "$NUMPROC" xemu_libretro.so
mv build/xemu_libretro.so xemu_libretro_android.so
"$T/llvm-strip" --strip-unneeded xemu_libretro_android.so
ls -la xemu_libretro_android.so
# GLib and the other libraries are inside: only the system's are needed
"$T/llvm-readelf" -d xemu_libretro_android.so | grep NEEDED
if "$T/llvm-readelf" -d xemu_libretro_android.so | grep -E 'NEEDED.*lib(glib|gio|gobject|gmodule|pixman|epoxy|samplerate)'; then exit 1; fi
# and so is the C++ runtime: RetroArch for Android has no libc++_shared.so for
# a core to load (the NDK's clang++ links it by default)
if "$T/llvm-readelf" -d xemu_libretro_android.so | grep 'NEEDED.*libc++_shared'; then exit 1; fi

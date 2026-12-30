#!/bin/sh
# builds Mesa's drivers for HarmonyOS: Turnip (Vulkan for Adreno on /dev/kgsl-3d0), output build/vulkan.tu.so, and EGL with OpenGL ES on top of whatever Vulkan
# the system has (zink), output build/gles/*.so: HarmonyOS' web engine draws with nothing else, and Huawei's own driver only knows its own chip
#   MESA=GIT_CHECKOUT sh drivers/mesa/mesa.sh       (Mesa 27.0.0-devel, commit 3942883ac0861246d0e275082177530b51612afc)
#   MESA=GIT_CHECKOUT sh drivers/mesa/mesa.sh venus  builds the optional Venus ICD, build/vulkan.venus.so
# Needed: bison, flex, Python packages (requirements.txt), Rust's rust-lld, and the headers (tools/sysroot.sh)
set -e; cd "$(dirname "$0")"; H=$PWD; R=$(cd "$H/../.." && pwd); cd "$R"; . tools/env.sh; cd "$H"; S=$(cd "$SYSROOT" && pwd); W=${MESA_BUILD:-$(cd "$R" && mkdir -p build/mesa && cd build/mesa && pwd)}; COMMIT=3942883ac0861246d0e275082177530b51612afc
MODE=${1:-all}; case "$MODE" in all|vulkan|gles|venus) ;; *) echo "usage: $0 [all|vulkan|gles|venus]" >&2; exit 2;; esac
OC=$(dirname "$LLD")/rust-objcopy; mkdir -p "$W/bin" "$W/lib"; ln -sf "$LLD" "$W/bin/ld.lld"; cp "$H/gnuar" "$W/bin/"; chmod 755 "$W/bin/gnuar"
if [ ! -d "$W/mesa" ]; then [ -n "$MESA" ] || { echo "MESA= names a git checkout of Mesa"; exit 1; }; mkdir "$W/mesa.new"; git -C "$MESA" archive $COMMIT | tar -xf - -C "$W/mesa.new"; patch -s -p1 -d "$W/mesa.new" < "$H/mesa.patch"; mv "$W/mesa.new" "$W/mesa"; fi
if [ "$MODE" = venus ]; then PKG=pkg-config; PKGDIR=$W/drm-venus/lib/pkgconfig; fi
. "$H/cross.sh"
if [ "$MODE" = venus ]; then
  clang -target aarch64-linux-musl -O2 -fPIC -ffreestanding -c "$H/compat.c" -o "$W/lib/libc_compat.o"
  "$W/bin/gnuar" csr "$W/lib/libcxxshim.a" "$W/lib/cxx.o" "$W/lib/libc_compat.o"
  # Kernarium's renderer backs Venus allocations with HOST3D shared memory,
  # not a native dma-buf. Keep this bridge in the Venus build only: Turnip and
  # zink must retain their ordinary Mesa capabilities.
  if [ ! -e "$W/mesa/.msh-venus-host-memory" ]; then
    patch -s -p1 -d "$W/mesa" < "$H/venus-host-memory.patch"
    : > "$W/mesa/.msh-venus-host-memory"
  fi
  if [ ! -e "$W/mesa/.msh-venus-sync-export" ]; then
    patch -s -p1 -d "$W/mesa" < "$H/venus-sync-export.patch"
    : > "$W/mesa/.msh-venus-sync-export"
  fi
fi
setup() { d=$1; vk=$2; shift 2; [ -f "$W/$d/build.ninja" ] || meson setup "$W/$d" "$W/mesa" --cross-file "$W/cross.ini" --wrap-mode=nodownload -Dbuildtype=release -Db_ndebug=true -Dplatforms= -Dvulkan-drivers=$vk -Dfreedreno-kmds=kgsl -Dopengl=false -Dglx=disabled -Dgbm=disabled -Dglvnd=disabled -Dllvm=disabled -Dshader-cache=enabled -Dshader-cache-max-size=256M -Dzstd=disabled -Dzlib=disabled -Dexpat=disabled -Dxmlconfig=disabled -Dlibunwind=disabled -Dvalgrind=disabled -Dbuild-tests=false -Dvideo-codecs= -Dtools= -Dvulkan-icd-dir=x "$@" > "$W/$d-setup.log" 2>&1 || { tail -8 "$W/$d-setup.log"; exit 1; }; }
make() { d=$1; shift; ninja -C "$W/$d" "$@" > "$W/link.log" 2>&1 || { grep -E 'error|FAILED' "$W/link.log" | head; exit 1; }; }
O=$R/build; mkdir -p "$O/gles"
if [ "$MODE" = venus ]; then
  protocol=$W/mesa/subprojects/venus-protocol-1.1.3
  if [ ! -d "$protocol" ]; then git clone -q --depth 1 --branch v1.1.3 https://gitlab.freedesktop.org/virgl/venus-protocol.git "$protocol"; fi
  [ "$(git -C "$protocol" rev-parse HEAD)" = ca19b6358d7cc491bc3e4de76f04c6700876a8fa ] || { echo "unexpected Venus protocol revision in $protocol" >&2; exit 1; }
  drm=$W/libdrm-venus
  if [ ! -d "$drm" ]; then git clone -q --depth 1 --branch libdrm-2.4.125 https://gitlab.freedesktop.org/mesa/libdrm.git "$drm"; fi
  [ "$(git -C "$drm" rev-parse HEAD)" = 76a1e97a9a7c29fa3035bb370d654791bdc23d90 ] || { echo "unexpected libdrm revision in $drm" >&2; exit 1; }
  if [ ! -f "$PKGDIR/libdrm.pc" ]; then
    meson setup "$W/drmout-venus" "$drm" --cross-file "$W/cross.ini" --prefix="$W/drm-venus" --libdir=lib -Dbuildtype=release -Ddefault_library=static -Dintel=disabled -Dradeon=disabled -Damdgpu=disabled -Dnouveau=disabled -Dvmwgfx=disabled -Domap=disabled -Dexynos=disabled -Dfreedreno=disabled -Dtegra=disabled -Dvc4=disabled -Detnaviv=disabled -Dcairo-tests=disabled -Dman-pages=disabled -Dvalgrind=disabled -Dtests=false -Dudev=false > "$W/drm-venus-setup.log" 2>&1 || { tail -20 "$W/drm-venus-setup.log"; exit 1; }
    ninja -C "$W/drmout-venus" install > "$W/drm-venus-link.log" 2>&1 || { grep -E 'error|FAILED' "$W/drm-venus-link.log" | head; tail -20 "$W/drm-venus-link.log"; exit 1; }
  fi
  v=$(PKG_CONFIG_LIBDIR="$PKGDIR" pkg-config --modversion libdrm) || { echo "libdrm pkg-config file not found in $PKGDIR" >&2; exit 1; }
  [ "$v" = 2.4.125 ] || { echo "expected libdrm 2.4.125, found $v" >&2; exit 1; }
  setup venus virtio -Dgallium-drivers= -Dgles1=disabled -Dgles2=disabled -Degl=disabled
  rm -f "$W/venus/src/virtio/vulkan/libvulkan_virtio.so"
  make venus src/virtio/vulkan/libvulkan_virtio.so
  venus_tmp=$(mktemp "$O/.vulkan.venus.so.XXXXXX"); trap 'rm -f "$venus_tmp"' EXIT
  DYLD_LIBRARY_PATH=${OC%/lib/rustlib*}/lib LD_LIBRARY_PATH=${OC%/lib/rustlib*}/lib "$OC" --strip-unneeded "$W/venus/src/virtio/vulkan/libvulkan_virtio.so" "$venus_tmp"
  (cd "$R" && VENUS_HARMONY_LIBC=${VENUS_HARMONY_LIBC:-} python3 "$H/check-venus.py" "$venus_tmp" --sysroot-libc "$S/lib/libc.so")
  mv -f "$venus_tmp" "$O/vulkan.venus.so"
  ls -la "$O/vulkan.venus.so"
  exit 0
fi
if [ "$MODE" != gles ]; then setup out freedreno -Dgallium-drivers= -Dgles1=disabled -Dgles2=disabled -Degl=disabled; make out src/freedreno/vulkan/libvulkan_freedreno.so; cp "$W/out/src/freedreno/vulkan/libvulkan_freedreno.so" "$O/vulkan.tu.so"; fi
if [ "$MODE" != vulkan ]; then setup outgl freedreno -Dgallium-drivers=zink -Dgles1=enabled -Dgles2=enabled -Degl=enabled; G=src/gallium/targets/dri/libgallium-27.0.0-devel.so; A=src/mesa/glapi; make outgl src/egl/libEGL.so.1.0.0 $G $A/es1api/libGLESv1_CM.so.1.1.0 $A/es2api/libGLESv2.so.2.0.0
  # the names that HarmonyOS' own libEGL.so loads its driver by; ES 3 is the same library as ES 2
  for x in src/egl/libEGL.so.1.0.0:libEGL_impl $A/es1api/libGLESv1_CM.so.1.1.0:libGLESv1_impl $A/es2api/libGLESv2.so.2.0.0:libGLESv2_impl $A/es2api/libGLESv2.so.2.0.0:libGLESv3_impl $G:libgallium-27.0.0-devel; do DYLD_LIBRARY_PATH=${OC%/lib/rustlib*}/lib LD_LIBRARY_PATH=${OC%/lib/rustlib*}/lib "$OC" --strip-unneeded "$W/outgl/${x%:*}" "$O/gles/${x#*:}.so"; done; fi
ls -la "$O/vulkan.tu.so" "$O"/gles/lib*impl.so "$O"/gles/libgallium*

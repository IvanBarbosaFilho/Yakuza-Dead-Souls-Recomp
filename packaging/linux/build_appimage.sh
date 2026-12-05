#!/usr/bin/env bash
# Builds DeadSouls-x86_64.AppImage: the launcher, the engine, the 60 FPS game module, the patched EBOOT,
# the settings run.sh gives the game (defaults.env) and the verified job shapes, 7-Zip, and every library they load -- glibc included, started through the
# bundle's own ld-linux so the host's glibc version does not matter. The GPU stack (libGL/libEGL/
# libvulkan and the drivers) is the host's.
#   nix-shell packaging/linux/shell.nix --run 'bash packaging/linux/build_appimage.sh'
set -euo pipefail
D=$(cd "$(dirname "$0")/../.." && pwd)
W=$D/work
OUT=$W/appimage
APP=$OUT/AppDir
rm -rf "$APP"; mkdir -p "$APP/usr/bin" "$APP/usr/lib" "$APP/usr/libexec" "$APP/usr/share/kenzan" "$APP/usr/share/licenses"

echo "== launcher"
( cd "$D/launcher" && RUSTFLAGS="--remap-path-prefix=$HOME=~" cargo build --release 2>&1 | tail -1 )   # no home path in the binary
cp "$D/launcher/target/release/deadsouls-launcher" "$APP/usr/bin/"

echo "== engine, modules, executables"
cp "$W/build/KenzanRecomp" "$APP/usr/bin/"
cp "$W/build/libInfamous2Game_60.so" "$APP/usr/share/kenzan/"
cp "$W/EBOOT_60.elf" "$APP/usr/share/kenzan/"
# 30 FPS: the game as shipped (lift/recompiled30 = recompiled60 with the 60 FPS patch's functions as the
# original has them, tools/ds_lift_mode.py), built from work/port30 into work/build/m30
cp "$W/build/m30/libInfamous2Game.so" "$APP/usr/share/kenzan/libInfamous2Game.so"
cp "$W/EBOOT.elf" "$APP/usr/share/kenzan/"
# run.sh's settings for the game (paths left out: the launcher sets those), and the verified job shapes
T=$(mktemp -d)
env -i HOME="$T" PATH="$PATH" KZ_PRINT_ENV=1 bash "$D/run.sh" 2>/dev/null \
  | grep -E '^(PS3|DS_|KZ_|GCM_|RSX_|PXN_|SPU_|ENG_)' | grep -v '=/' | grep -vE '^(KZ_PRINT_ENV|PS3_FTRACE|PS3_JOBREC)' | sort > "$APP/usr/share/kenzan/defaults.env"
rm -rf "$T"
echo "   defaults.env: $(wc -l < "$APP/usr/share/kenzan/defaults.env") settings"
[ -f "$W/nchain_shapes.txt" ] && cp "$W/nchain_shapes.txt" "$APP/usr/share/kenzan/"
# shaders translated before release (tools/make_shader_seed.py; engine PS3RECOMP_VK_SHADER_SEED)
[ -f "$W/shader_seed/seed.lst" ] && cp -r "$W/shader_seed" "$APP/usr/share/kenzan/shader_seed"
SEVEN=$(command -v 7zz); cp "$SEVEN" "$APP/usr/libexec/7zz"

echo "== libraries"
# the libraries the programs link, plus the ones SDL (and sdl2-compat -> SDL3) and the launcher's
# window code dlopen at run time
DLOPEN="libSDL3.so.0 libX11.so.6 libX11-xcb.so.1 libxcb.so.1 libXext.so.6 libXcursor.so.1 libXi.so.6 libXrandr.so.2
        libXfixes.so.3 libXrender.so.1 libXss.so.1 libXinerama.so.1 libxkbcommon.so.0 libxkbcommon-x11.so.0 libwayland-client.so.0
        libwayland-cursor.so.0 libwayland-egl.so.1 libdecor-0.so.0 libpulse.so.0 libasound.so.2 libdbus-1.so.3"
# the host's own: graphics drivers and their loaders
SKIP='^(libGL\.|libEGL\.|libGLX|libGLdispatch|libGLES|libvulkan\.|libdrm|libgbm|libnvidia|linux-vdso|ld-linux)'
find_lib() {   # a library by soname, from the nix-shell's LD_LIBRARY_PATH
  local IFS=:; for d in $LD_LIBRARY_PATH; do [ -e "$d/$1" ] && { readlink -f "$d/$1"; return; }; done
}
declare -A seen
add_with_deps() {   # $1 = a file; copies every library it needs (ldd resolves through the nix paths)
  ldd "$1" 2>/dev/null | awk '/=> \// {print $1, $3}' | while read -r name path; do
    name=${name##*/}
    [[ $name =~ $SKIP ]] && continue
    [ -e "$APP/usr/lib/$name" ] && continue
    cp -L "$path" "$APP/usr/lib/$name"
  done
}
for f in "$APP/usr/bin/KenzanRecomp" "$APP/usr/bin/deadsouls-launcher" "$APP/usr/libexec/7zz"; do add_with_deps "$f"; done
for so in $DLOPEN; do
  p=$(find_lib "$so") || true
  if [ -z "${p:-}" ]; then echo "   (not found, skipped: $so)"; continue; fi
  [ -e "$APP/usr/lib/$so" ] || cp -L "$p" "$APP/usr/lib/$so"
  add_with_deps "$p"
done
# a second pass: dependencies of the dlopen'd libraries' own dependencies
for f in "$APP"/usr/lib/*.so*; do add_with_deps "$f"; done
# the dynamic loader that goes with this glibc
LDSO=$(ldd "$APP/usr/bin/KenzanRecomp" | awk '/ld-linux-x86-64/ {print $1}')
cp -L "$LDSO" "$APP/usr/lib/ld-linux-x86-64.so.2"
chmod +x "$APP/usr/lib/ld-linux-x86-64.so.2"
# GL/EGL and Vulkan loaders for systems that keep none in the usual folders (NixOS: libglvnd and
# vulkan-loader live in the nix store). Vendor-neutral dispatchers only -- the drivers stay the host's.
# AppRun puts them on the path only when the host has no libEGL.so.1 / libvulkan.so.1 of its own.
FB="$APP/usr/lib/fallback"; mkdir -p "$FB"
GLVND=$(nix-build '<nixpkgs>' -A libglvnd --no-out-link)
VKL=$(nix-build '<nixpkgs>' -A vulkan-loader --no-out-link)
for l in libEGL.so.1 libGL.so.1 libGLX.so.0 libGLdispatch.so.0 libOpenGL.so.0 libGLESv2.so.2; do cp -L "$GLVND/lib/$l" "$FB/$l"; done
cp -L "$VKL/lib/libvulkan.so.1" "$FB/libvulkan.so.1"
for f in "$FB"/*.so*; do add_with_deps "$f"; done
# Host libraries asked for by their unversioned (-dev) names: nixpkgs' ffmpeg links "libvulkan.so", which
# Ubuntu/Debian/Fedora only ship in their -dev packages (the game would not start there). Ask for the
# runtime names instead.
for f in "$APP"/usr/bin/KenzanRecomp "$APP"/usr/bin/deadsouls-launcher "$APP"/usr/lib/*.so* "$FB"/*.so*; do
  for n in $(patchelf --print-needed "$f" 2>/dev/null); do
    case $n in
      libvulkan.so) chmod u+w "$f"; patchelf --replace-needed "$n" libvulkan.so.1 "$f" ;;
      libGL.so)     chmod u+w "$f"; patchelf --replace-needed "$n" libGL.so.1 "$f" ;;
      libEGL.so)    chmod u+w "$f"; patchelf --replace-needed "$n" libEGL.so.1 "$f" ;;
      libdrm.so)    chmod u+w "$f"; patchelf --replace-needed "$n" libdrm.so.2 "$f" ;;
      libgbm.so)    chmod u+w "$f"; patchelf --replace-needed "$n" libgbm.so.1 "$f" ;;
    esac
  done
done
# every library a bundled file needs must be in the bundle, or be a host library (SKIP) by its runtime name
bad=0
for f in "$APP"/usr/bin/KenzanRecomp "$APP"/usr/bin/deadsouls-launcher "$APP"/usr/libexec/7zz "$APP"/usr/lib/*.so* "$FB"/*.so*; do
  for n in $(patchelf --print-needed "$f" 2>/dev/null); do
    [ -e "$APP/usr/lib/$n" ] || [ -e "$FB/$n" ] && continue
    case $n in libc.so.6|libm.so.6|libdl.so.2|librt.so.1|libpthread.so.0|ld-linux-x86-64.so.2) continue ;; esac
    if [[ $n =~ $SKIP ]] && [[ $n =~ \.so\.[0-9] ]]; then continue; fi
    echo "   MISSING: $(basename "$f") needs $n"; bad=1
  done
done
[ $bad = 0 ] || { echo "a bundled file needs a library that is neither bundled nor a host runtime library"; exit 1; }
echo "   $(ls "$APP/usr/lib" | wc -l) libraries"

echo "== launchers"
cat > "$APP/AppRun" <<'EOF'
#!/bin/bash
# Everything runs through the bundle's ld-linux with the bundle's libraries first and the host's
# library folders after them (for the GPU drivers and their GL/Vulkan loaders).
HERE=$(dirname "$(readlink -f "$0")")
export KZ_APPDIR="$HERE"
export KZ_LDSO="$HERE/usr/lib/ld-linux-x86-64.so.2"
HOST=/usr/lib/x86_64-linux-gnu:/lib/x86_64-linux-gnu:/usr/lib64:/lib64:/usr/lib:/lib:/run/opengl-driver/lib
# the bundle's ld-linux does not read the host's ld.so.cache: add the folders the host lists (drivers that
# live elsewhere, e.g. /usr/lib64/nvidia), after the usual ones
for c in /etc/ld.so.conf /etc/ld.so.conf.d/*.conf; do
  [ -f "$c" ] || continue
  while read -r d _; do
    case $d in /*) [ -d "$d" ] && case ":$HOST:" in *":$d:"*) ;; *) HOST="$HOST:$d" ;; esac ;; esac
  done < "$c"
done
export KZ_LIBPATH="$HERE/usr/lib:$HOST"
# no GL/EGL or Vulkan loader of the host's (NixOS): the bundle's (usr/lib/fallback), after the host's
has() { local IFS=:; for d in $HOST; do [ -e "$d/$1" ] && return 0; done; return 1; }
if ! has libEGL.so.1 || ! has libvulkan.so.1; then export KZ_LIBPATH="$KZ_LIBPATH:$HERE/usr/lib/fallback"; fi
# the bundle's libX11/libxkbcommon look for their data under /nix/store: the host's
[ -z "${XLOCALEDIR:-}" ] && [ -d /usr/share/X11/locale ] && export XLOCALEDIR=/usr/share/X11/locale
[ -z "${XKB_CONFIG_ROOT:-}" ] && [ -d /usr/share/X11/xkb ] && export XKB_CONFIG_ROOT=/usr/share/X11/xkb
# libXcursor/libwayland-cursor: the cursor themes (the bundle's look under /nix/store)
[ -z "${XCURSOR_PATH:-}" ] && export XCURSOR_PATH="$HOME/.local/share/icons:$HOME/.icons:/usr/share/icons:/usr/share/pixmaps"
# the bundle's SDL3 dlopens the Vulkan loader and libX11-xcb by their /nix/store paths: without these the
# game window fails off NixOS ("SDL_CreateWindow failed: Failed loading /nix/store/.../libvulkan.so.1")
[ -z "${SDL_VULKAN_LIBRARY:-}" ] && export SDL_VULKAN_LIBRARY=libvulkan.so.1
[ -z "${SDL_X11_XCB_LIBRARY:-}" ] && export SDL_X11_XCB_LIBRARY=libX11-xcb.so.1
export PATH="$HERE/usr/bin:$PATH"
exec "$KZ_LDSO" --library-path "$KZ_LIBPATH" "$HERE/usr/bin/deadsouls-launcher" "$@"
EOF
cat > "$APP/usr/bin/7zz" <<'EOF'
#!/bin/bash
exec "$KZ_LDSO" --library-path "$KZ_LIBPATH" "$KZ_APPDIR/usr/libexec/7zz" "$@"
EOF
chmod +x "$APP/AppRun" "$APP/usr/bin/7zz"

echo "== desktop entry, icon, licenses"
cat > "$APP/deadsouls.desktop" <<'EOF'
[Desktop Entry]
Type=Application
Name=Yakuza: Dead Souls (PC port, beta)
Comment=Launcher and settings for the Yakuza: Dead Souls PC port
Exec=deadsouls-launcher
Icon=kenzan
Categories=Game;
Terminal=false
EOF
cp "$D/packaging/linux/deadsouls.png" "$APP/kenzan.png"
ln -sf kenzan.png "$APP/.DirIcon"
cp "$D/launcher/assets/OFL-ShipporiMincho.txt" "$APP/usr/share/licenses/"
cp "$D"/packaging/licenses/* "$APP/usr/share/licenses/"   # engine, glslang, SPIRV-Tools, ImGui, SMAA...

echo "== AppImage"
RUNTIME=$OUT/runtime-x86_64
[ -s "$RUNTIME" ] || curl -sSL -o "$RUNTIME" https://github.com/AppImage/type2-runtime/releases/download/continuous/runtime-x86_64
rm -f "$OUT/kenzan.squashfs" "$OUT/DeadSouls-x86_64.AppImage"
mksquashfs "$APP" "$OUT/kenzan.squashfs" -root-owned -noappend -comp zstd -Xcompression-level 15 -quiet
cat "$RUNTIME" "$OUT/kenzan.squashfs" > "$OUT/DeadSouls-x86_64.AppImage"
chmod +x "$OUT/DeadSouls-x86_64.AppImage"
rm -f "$OUT/kenzan.squashfs"
ls -la "$OUT/DeadSouls-x86_64.AppImage"

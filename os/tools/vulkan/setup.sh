#!/bin/bash
# tools/vulkan/setup.sh [DEST] -- Vulkan with NVIDIA's own driver on this DeviOS (docs/vulkan.md), from files already on this computer:
# nothing is downloaded.  DEST (/opt/dv-vulkan) gets
#   lib/    NVIDIA's Vulkan driver, exactly the version of nvidia.ko (NVIDIA_LIBS: a folder with its libraries; by default the flatpak
#           runtime org.freedesktop.Platform.GL.nvidia-VERSION in a home folder), Khronos's Vulkan loader (VULKAN_LOADER: a
#           libvulkan.so.1 file; by default a Steam runtime's), and the present layer libdvwsi.so (ours, user/vulkan)
#   bin/    dv-vulkan (run, env, check, info), vkcheck, vkwindow
#   share/vulkan/icd.d/nvidia_icd.json, share/vulkan/implicit_layer.d/dvwsi_layer.json, SOURCES (where each file came from)
# Then it runs dv-vulkan check.  Needs lib-debian (Debian's glibc, libwayland-client), clang and ld.lld, glslc for vkcheck.
# NVIDIA's libraries are not open: they stay on this computer, never in git or a package of the public feed (as nvidia-files).
set -e -o pipefail
cd "$(dirname "$0")/../.."
DEST=${1:-/opt/dv-vulkan}; DEB=/usr/lib/x86_64-linux-gnu
VER=$(grep -oE '[0-9]+\.[0-9]+\.[0-9]+' /proc/driver/nvidia/version 2>/dev/null | head -1) || true
[ -n "$VER" ] || { echo "setup: no NVIDIA driver running (/proc/driver/nvidia/version)" >&2; exit 1; }
[ -c /dev/nvidiactl ] || { echo "setup: no /dev/nvidiactl" >&2; exit 1; }
[ -f "$DEB/libc.so.6" ] && [ -f "$DEB/libwayland-client.so.0" ] || { echo "setup: Debian's libraries are missing: pkg install lib-debian" >&2; exit 1; }

NV="libEGL_nvidia libnvidia-eglcore libnvidia-glsi libnvidia-glvkspirv libnvidia-gpucomp libnvidia-allocator libnvidia-rtcore"
if [ -z "$NVIDIA_LIBS" ]; then
    for d in /home/*/.local/share/flatpak/runtime/org.freedesktop.Platform.GL.nvidia-"${VER//./-}"/x86_64/*/active/files/lib \
             /var/lib/flatpak/runtime/org.freedesktop.Platform.GL.nvidia-"${VER//./-}"/x86_64/*/active/files/lib; do
        [ -f "$d/libEGL_nvidia.so.$VER" ] && { NVIDIA_LIBS=$d; break; }
    done
fi
[ -n "$NVIDIA_LIBS" ] || { echo "setup: no copy of NVIDIA's $VER libraries found; NVIDIA_LIBS=a folder with libEGL_nvidia.so.$VER and the rest" >&2; exit 1; }
for n in $NV; do [ -f "$NVIDIA_LIBS/$n.so.$VER" ] || { echo "setup: $NVIDIA_LIBS has no $n.so.$VER (the driver is $VER)" >&2; exit 1; }; done
if [ -z "$VULKAN_LOADER" ]; then
    for f in /home/*/.local/share/*/umu/steamrt3/*/files/lib/x86_64-linux-gnu/libvulkan.so.1.* \
             /home/*/.local/share/Steam/steamrt64/*/files/lib/x86_64-linux-gnu/libvulkan.so.1.* \
             /home/*/.steam/steam/ubuntu12_64/steam-runtime-sniper/*/files/lib/x86_64-linux-gnu/libvulkan.so.1.*; do
        [ -f "$f" ] && { VULKAN_LOADER=$f; break; }
    done
fi
[ -f "$VULKAN_LOADER" ] || { echo "setup: no Vulkan loader found; VULKAN_LOADER=a libvulkan.so.1 (Khronos's loader for glibc, 1.3.234 or newer)" >&2; exit 1; }
API=$(grep -oE '"api_version" *: *"[0-9.]+"' "$NVIDIA_LIBS/../vulkan/icd.d/nvidia_icd.json" 2>/dev/null | grep -oE '[0-9]+\.[0-9]+\.[0-9]+') || API=1.3.0

T=$DEST.new; rm -rf "$T"; mkdir -p "$T/bin" "$T/lib" "$T/share/vulkan/icd.d" "$T/share/vulkan/implicit_layer.d"
for n in $NV; do cp "$NVIDIA_LIBS/$n.so.$VER" "$T/lib/"; done
ln -s "libEGL_nvidia.so.$VER" "$T/lib/libEGL_nvidia.so.0"; ln -s "libnvidia-allocator.so.$VER" "$T/lib/libnvidia-allocator.so.1"
cp "$VULKAN_LOADER" "$T/lib/libvulkan.so.1"
OUT=$T bash user/vulkan/build.sh
install -m 755 tools/vulkan/dv-vulkan "$T/bin/dv-vulkan"
# The driver through libEGL_nvidia.so.0 itself: NVIDIA's own manifest names libGLX_nvidia.so.0, which finds its driver through
# glvnd's libEGL and a vendor file; this way needs neither.
printf '{\n    "file_format_version": "1.0.1",\n    "ICD": { "library_path": "%s/lib/libEGL_nvidia.so.0", "api_version": "%s" }\n}\n' "$DEST" "$API" \
    > "$T/share/vulkan/icd.d/nvidia_icd.json"
cat > "$T/share/vulkan/implicit_layer.d/dvwsi_layer.json" <<EOF
{
    "file_format_version": "1.2.0",
    "layer": {
        "name": "VK_LAYER_DEVIOS_present",
        "type": "GLOBAL",
        "library_path": "$DEST/lib/libdvwsi.so",
        "api_version": "1.3.0",
        "implementation_version": "1",
        "description": "DeviOS: Vulkan windows on the desktop through wl_shm (docs/vulkan.md)",
        "functions": { "vkNegotiateLoaderLayerInterfaceVersion": "vkNegotiateLoaderLayerInterfaceVersion" },
        "disable_environment": { "DVWSI_OFF": "1" }
    }
}
EOF
{ echo "driver $VER, made $(date '+%Y-%m-%d %H:%M') by tools/vulkan/setup.sh"; echo "NVIDIA's libraries from $NVIDIA_LIBS"; echo "Vulkan loader from $VULKAN_LOADER"; } > "$T/SOURCES"
rm -rf "$DEST.old"; [ -d "$DEST" ] && mv "$DEST" "$DEST.old"; mv "$T" "$DEST"; rm -rf "$DEST.old"
echo "setup: Vulkan in $DEST ($(du -sh "$DEST" | cut -f1)); now $DEST/bin/dv-vulkan check"
"$DEST/bin/dv-vulkan" check

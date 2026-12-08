#!/bin/bash
# Build framelock and install its Vulkan implicit layer manifest.
# The layer stays completely dormant unless a game is launched with FRAMELOCK=1.
#
# Usage:
#   ./install.sh            # install for native Linux (Steam/Lutris/etc.), or Heroic Flatpak if present
#   ./install.sh --native   # install to ~/.local/share (Steam, Lutris, native Vulkan)
#   ./install.sh --heroic   # install into the Heroic Games Launcher Flatpak sandbox
set -euo pipefail
cd "$(dirname "$0")"

TARGET="auto"
if [[ "${1:-}" == "--native" ]]; then
    TARGET="native"
elif [[ "${1:-}" == "--heroic" ]]; then
    TARGET="heroic"
elif [[ -n "${1:-}" ]]; then
    echo "Usage: $0 [--native | --heroic]" >&2
    exit 1
fi

if [[ "$TARGET" == "auto" ]]; then
    if [[ -d "$HOME/.var/app/com.heroicgameslauncher.hgl/data" ]]; then
        TARGET="heroic"
    else
        TARGET="native"
    fi
fi

VULKAN_INC=()
if [[ -f /usr/include/vulkan/vk_layer.h ]]; then
    :
elif [[ -f third_party/Vulkan-Headers/include/vulkan/vk_layer.h ]]; then
    VULKAN_INC=(-Ithird_party/Vulkan-Headers/include)
else
    echo "Error: Vulkan headers not found." >&2
    echo "Install vulkan-headers (Fedora/Arch) or libvulkan-dev (Debian/Ubuntu)," >&2
    echo "or clone KhronosGroup/Vulkan-Headers into third_party/Vulkan-Headers." >&2
    exit 1
fi

gcc -O2 -Wall -Wextra -Werror -fPIC -shared -fvisibility=hidden \
    "${VULKAN_INC[@]}" \
    -o libframelock.so framelock.c -lm -lpthread

if [[ "$TARGET" == "heroic" ]]; then
    APPDATA="$HOME/.var/app/com.heroicgameslauncher.hgl/data"
else
    APPDATA="${XDG_DATA_HOME:-$HOME/.local/share}"
fi

LIBDIR="$APPDATA/framelock"
LAYERDIR="$APPDATA/vulkan/implicit_layer.d"

mkdir -p "$LIBDIR" "$LAYERDIR"
# Atomic swap: a running game keeps its mapped inode and never crashes
install -m 755 libframelock.so "$LIBDIR/.libframelock.so.new"
mv -f "$LIBDIR/.libframelock.so.new" "$LIBDIR/libframelock.so"

cat > "$LAYERDIR/framelock.json" <<EOF
{
  "file_format_version": "1.1.2",
  "layer": {
    "name": "VK_LAYER_framelock",
    "type": "GLOBAL",
    "library_path": "$LIBDIR/libframelock.so",
    "api_version": "1.4.0",
    "implementation_version": "1",
    "description": "framelock: precise frame-time lock",
    "functions": {
      "vkNegotiateLoaderLayerInterfaceVersion": "framelock_NegotiateLoaderLayerInterfaceVersion",
      "vkGetInstanceProcAddr": "framelock_GetInstanceProcAddr",
      "vkGetDeviceProcAddr": "framelock_GetDeviceProcAddr"
    },
    "enable_environment": { "FRAMELOCK": "1" },
    "disable_environment": { "DISABLE_FRAMELOCK": "1" }
  }
}
EOF

echo "target:    $TARGET"
echo "installed: $LIBDIR/libframelock.so"
echo "manifest:  $LAYERDIR/framelock.json"

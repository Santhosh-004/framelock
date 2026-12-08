#!/bin/bash
# Remove framelock (keeps the source directory intact).
# Usage: ./uninstall.sh [--native | --heroic | --all]
set -eu

remove_from() {
    local base="$1"
    rm -fv "$base/vulkan/implicit_layer.d/framelock.json" "$base/framelock/libframelock.so"
}

case "${1:---all}" in
    --native) remove_from "${XDG_DATA_HOME:-$HOME/.local/share}" ;;
    --heroic) remove_from "$HOME/.var/app/com.heroicgameslauncher.hgl/data" ;;
    --all)
        remove_from "${XDG_DATA_HOME:-$HOME/.local/share}"
        remove_from "$HOME/.var/app/com.heroicgameslauncher.hgl/data"
        ;;
    *)
        echo "Usage: $0 [--native | --heroic | --all]" >&2
        exit 1
        ;;
esac

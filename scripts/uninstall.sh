#!/usr/bin/env bash
set -euo pipefail

usage() {
    cat <<'USAGE'
Usage: ./scripts/uninstall.sh [--prefix DIR]

Cleanly stop and remove LaneOne binaries, Vulkan layer manifests, and user service.
USAGE
}

prefix="/usr/local"
while (( $# )); do
    case "$1" in
        --prefix)
            [[ $# -ge 2 ]] || { usage >&2; exit 2; }
            prefix="$2"; shift ;;
        -h|--help) usage; exit 0 ;;
        *) printf 'Unknown option: %s\n' "$1" >&2; usage >&2; exit 2 ;;
    esac
    shift
done

if [[ $EUID -eq 0 ]]; then
    printf 'Run uninstall.sh as your normal user (it will invoke sudo only for system paths).\n' >&2
    exit 1
fi

run_priv() {
    if [[ -w "${1:-/etc}" ]]; then
        shift
        "$@"
    else
        shift
        sudo "$@"
    fi
}

unit_file="${XDG_CONFIG_HOME:-$HOME/.config}/systemd/user/laneone-presenter.service"
if command -v systemctl >/dev/null 2>&1; then
    printf '==> [1/3] Stopping and disabling laneone-presenter.service...\n'
    systemctl --user disable --now laneone-presenter.service 2>/dev/null || true
    rm -f "$unit_file"
    systemctl --user daemon-reload 2>/dev/null || true
else
    rm -f "$unit_file"
fi

printf '==> [2/3] Removing Vulkan layer manifests...\n'
run_priv "/etc" rm -f \
    /etc/vulkan/implicit_layer.d/VK_LAYER_LANEONE.x86_64.json \
    /etc/vulkan/implicit_layer.d/VK_LAYER_LANEONE.i686.json \
    /etc/vulkan/explicit_layer.d/VK_LAYER_LANEONE.x86_64.json \
    /etc/vulkan/explicit_layer.d/VK_LAYER_LANEONE.i686.json

printf '==> [3/3] Removing installed binaries and libraries from %s...\n' "$prefix"
run_priv "$prefix" rm -rf "$prefix/lib/laneone"
run_priv "$prefix" rm -f \
    "$prefix/bin/laneone-presenter" \
    "$prefix/bin/laneone-run"

rm -f "/tmp/laneone-$(id -u).sock"
printf '\nLaneOne uninstalled cleanly.\n'

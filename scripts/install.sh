#!/usr/bin/env bash
set -euo pipefail

usage() {
    cat <<'USAGE'
Usage: ./scripts/install.sh [options]

Build and install LaneOne (host presenter + Vulkan display bridge layer).

Options:
  --with-32             Also build and install the 32-bit (i686) Vulkan layer
  --prefix DIR          Install prefix (default: /usr/local)
  --mode implicit|explicit
                        Register as Vulkan implicit layer (default, zero-config
                        for all Vulkan apps; bypass with DISABLE_LANEONE=1) or
                        explicit layer (requires VK_INSTANCE_LAYERS / laneone-run)
  --display DISP        X11 DISPLAY for laneone-presenter.service (default: :0)
  --no-service          Skip installing/enabling user systemd service
  --no-test             Skip running ctest after build
  -h, --help            Show this help message
USAGE
}

root=$(cd -- "$(dirname -- "$(readlink -f -- "$0")")/.." && pwd -P)
prefix="/usr/local"
mode="implicit"
with32=0
enable_service=1
run_tests=1
display_val="${DISPLAY:-:0}"

while (( $# )); do
    case "$1" in
        --with-32) with32=1 ;;
        --prefix)
            [[ $# -ge 2 ]] || { usage >&2; exit 2; }
            prefix="$2"; shift ;;
        --mode)
            [[ $# -ge 2 && ( $2 == implicit || $2 == explicit ) ]] || { usage >&2; exit 2; }
            mode="$2"; shift ;;
        --display)
            [[ $# -ge 2 ]] || { usage >&2; exit 2; }
            display_val="$2"; shift ;;
        --no-service) enable_service=0 ;;
        --no-test) run_tests=0 ;;
        -h|--help) usage; exit 0 ;;
        *) printf 'Unknown option: %s\n' "$1" >&2; usage >&2; exit 2 ;;
    esac
    shift
done

if [[ $EUID -eq 0 ]]; then
    printf 'Run install.sh as your normal user (it will invoke sudo only for system paths).\n' >&2
    exit 1
fi

require_cmd() {
    command -v "$1" >/dev/null 2>&1 || {
        printf 'Missing required tool: %s\n' "$1" >&2
        exit 1
    }
}

require_cmd cmake
require_cmd c++
if ! command -v glslangValidator >/dev/null 2>&1 && ! command -v glslc >/dev/null 2>&1; then
    printf 'Missing shader compiler: install glslangValidator (glslang-tools) or glslc\n' >&2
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

cd "$root"

printf '==> [1/5] Building LaneOne (x86_64)...\n'
cmake -S . -B build-64 \
    -DCMAKE_BUILD_TYPE=Release \
    -DCMAKE_INSTALL_PREFIX="$prefix" \
    -DCMAKE_INSTALL_LIBDIR=lib
cmake --build build-64 --parallel
if (( run_tests )); then
    ctest --test-dir build-64 --output-on-failure
fi

if (( with32 )); then
    printf '==> [2/5] Building LaneOne Vulkan layer (i686)...\n'
    cmake -S . -B build-32 \
        --toolchain cmake/i686-linux.cmake \
        -DCMAKE_BUILD_TYPE=Release \
        -DCMAKE_INSTALL_PREFIX="$prefix" \
        -DCMAKE_INSTALL_LIBDIR=lib
    cmake --build build-32 --parallel
    if (( run_tests )); then
        ctest --test-dir build-32 --output-on-failure
        ./build-64/ipc_socket_test --peer ./build-32/ipc_socket_test
    fi
else
    printf '==> [2/5] Skipping 32-bit layer (pass --with-32 for 32-bit Wine/Steam games)\n'
fi

printf '==> [3/5] Installing binaries and Vulkan layer libraries to %s...\n' "$prefix"
run_priv "$prefix" cmake --install build-64
if (( with32 )); then
    run_priv "$prefix" cmake --install build-32
fi

if [[ $mode == implicit ]]; then
    target_layer_dir="/etc/vulkan/implicit_layer.d"
    stale_layer_dir="/etc/vulkan/explicit_layer.d"
else
    target_layer_dir="/etc/vulkan/explicit_layer.d"
    stale_layer_dir="/etc/vulkan/implicit_layer.d"
fi

printf '==> [4/5] Registering Vulkan %s layer in %s...\n' "$mode" "$target_layer_dir"
run_priv "/etc" mkdir -p "$target_layer_dir"
run_priv "/etc" install -m 0644 \
    "$prefix/lib/laneone/x86_64/VK_LAYER_LANEONE.x86_64.json" \
    "$target_layer_dir/VK_LAYER_LANEONE.x86_64.json"
if (( with32 )); then
    run_priv "/etc" install -m 0644 \
        "$prefix/lib/laneone/i686/VK_LAYER_LANEONE.i686.json" \
        "$target_layer_dir/VK_LAYER_LANEONE.i686.json"
else
    run_priv "/etc" rm -f "$target_layer_dir/VK_LAYER_LANEONE.i686.json"
fi
# Remove stale manifests from the opposite directory to avoid duplicate loading.
run_priv "/etc" rm -f \
    "$stale_layer_dir/VK_LAYER_LANEONE.x86_64.json" \
    "$stale_layer_dir/VK_LAYER_LANEONE.i686.json"

if (( enable_service )); then
    printf '==> [5/5] Installing and starting user service laneone-presenter.service...\n'
    unit_dir="${XDG_CONFIG_HOME:-$HOME/.config}/systemd/user"
    unit_file="$unit_dir/laneone-presenter.service"
    mkdir -p "$unit_dir"
    sed \
        -e "s|@LANEONE_DISPLAY@|$display_val|g" \
        -e "s|@LANEONE_PRESENTER_BIN@|$prefix/bin/laneone-presenter|g" \
        "$root/systemd/laneone-presenter.service.in" > "$unit_file"
    systemctl --user daemon-reload
    systemctl --user enable laneone-presenter.service
    systemctl --user restart laneone-presenter.service
    sleep 0.5
else
    printf '==> [5/5] Skipping systemd user service (--no-service)\n'
fi

sock="/tmp/laneone-$(id -u).sock"
printf '\nLaneOne installation complete.\n'
printf '  Prefix:        %s\n' "$prefix"
printf '  Layer mode:    %s (%s)\n' "$mode" "$target_layer_dir"
if [[ $mode == implicit ]]; then
    printf '  Bypass switch: DISABLE_LANEONE=1 <command>\n'
fi
printf '  Socket path:   %s\n' "$sock"
if (( enable_service )); then
    if [[ -S "$sock" ]]; then
        printf '  Presenter:     active and listening at %s\n' "$sock"
    else
        printf '  Presenter:     service enabled (check: systemctl --user status laneone-presenter.service)\n'
    fi
fi

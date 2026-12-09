#!/usr/bin/env bash
# Build the Reviung41 firmware locally.
#
# Zephyr can't build from a path with spaces ("ai playground"), so this copies
# the config into the space-free workspace at ~/zmk-workspace and builds there.
#
#   ./build.sh                # reviung41 firmware
#   ./build.sh settings_reset # the settings-reset firmware
#
# Output: firmware/<shield>.uf2 next to this script.
set -euo pipefail

SHIELD="${1:-reviung41}"
BOARD="nice_nano//zmk"
HERE="$(cd "$(dirname "$0")" && pwd)"
WS="${ZMK_WORKSPACE:-$HOME/zmk-workspace}"
CFG="$WS/revuing41-config"

export ZEPHYR_TOOLCHAIN_VARIANT=zephyr
export ZEPHYR_SDK_INSTALL_DIR="${ZEPHYR_SDK_INSTALL_DIR:-$HOME/zephyr-sdk-0.17.0}"

# Copy the config (not the git history) into the workspace.
[ -L "$CFG" ] && rm "$CFG"
mkdir -p "$CFG"
rsync -a --delete --exclude .git --exclude firmware --exclude .DS_Store "$HERE/" "$CFG/"

cd "$WS"
# shellcheck disable=SC1091
source .venv/bin/activate

west build -p -s zmk/app -d "build/$SHIELD" -b "$BOARD" -- \
    -DSHIELD="$SHIELD" \
    -DZMK_CONFIG="$CFG/config" \
    -DZMK_EXTRA_MODULES="$CFG"

mkdir -p "$HERE/firmware"
cp "build/$SHIELD/zephyr/zmk.uf2" "$HERE/firmware/$SHIELD.uf2"
echo "Firmware: $HERE/firmware/$SHIELD.uf2"

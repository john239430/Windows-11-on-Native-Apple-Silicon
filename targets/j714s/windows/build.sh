#!/usr/bin/env bash
# SPDX-License-Identifier: MIT
# Cross-build the canonical J714s / T6050 Windows baseline drivers via tools/driver.
set -euo pipefail

profile=$(CDPATH= cd -- "$(dirname -- "$0")" && pwd)
repo=$(CDPATH= cd -- "$profile/../../.." && pwd)
kind=${1:-all}
output=${OUT_DIR:-$repo/build/j714s-windows}
mkdir -p "$output"
output=$(CDPATH= cd -- "$output" && pwd)

baseline=(
    aic-hal
    nvme
    serial
    smc-gpio
    smc-battery
    smc-buttons
    kbd-backlight
    mtp-hid
    cpufreq-pep
    centauri-wireless
    centauri-platform
)

build_one() {
    local name=$1
    case "$name" in
        aic-hal|nvme|serial|smc-gpio|smc-battery|smc-buttons|kbd-backlight|mtp-hid|cpufreq-pep)
            OUT_DIR="$output/$name" python3 "$repo/tools/driver" build "$name"
            ;;
        centauri-wireless|centauri-platform)
            rm -rf "$output/$name"
            python3 "$repo/tools/driver" build "$name" --out "$output/$name"
            ;;
        *)
            echo "Unknown J714s driver target: $name" >&2
            echo "Supported targets: all ${baseline[*]}" >&2
            exit 2
            ;;
    esac
}

if [[ $kind == all ]]; then
    for name in "${baseline[@]}"; do
        build_one "$name"
    done
else
    build_one "$kind"
fi

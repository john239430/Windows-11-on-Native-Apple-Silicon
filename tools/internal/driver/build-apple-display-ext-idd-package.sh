#!/usr/bin/env bash
# SPDX-License-Identifier: MIT
# Build and stage the AppleDisplayExtIdd IddCx UMDF driver package.
set -euo pipefail
script_dir="$(cd "$(dirname "$0")" && pwd)"
project_dir="${AURORA_REPO_ROOT:-$(cd "$script_dir/../../.." && pwd)}"
driver_dir="$project_dir/drivers/AppleDisplayExtIdd"
out_dir="${OUT_DIR:-$project_dir/build/apple-display-ext-idd}"
stage="${STAGE_DIR:-$project_dir/build/apple-display-ext-idd-stage}"
OUT_DIR="$out_dir" "$driver_dir/build-macos.sh"
mkdir -p "$stage"
cp -f "$out_dir/AppleDisplayExtIdd.dll" "$stage/AppleDisplayExtIdd.dll"
cp -f "$out_dir/AppleDisplayExtIdd.inf" "$stage/AppleDisplayExtIdd.inf"
echo "Staged AppleDisplayExtIdd package in $stage"

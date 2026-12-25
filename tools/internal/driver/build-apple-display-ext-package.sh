#!/usr/bin/env bash
# SPDX-License-Identifier: MIT
# Build and stage the AppleDisplayExt kernel driver package.
set -euo pipefail
script_dir="$(cd "$(dirname "$0")" && pwd)"
project_dir="${AURORA_REPO_ROOT:-$(cd "$script_dir/../../.." && pwd)}"
driver_dir="$project_dir/drivers/AppleDisplayExt"
out_dir="${OUT_DIR:-$project_dir/build/apple-display-ext}"
stage="${STAGE_DIR:-$project_dir/build/apple-display-ext-stage}"
OUT_DIR="$out_dir" "$driver_dir/build-macos.sh"
mkdir -p "$stage"
cp -f "$out_dir/AppleDisplayExt.sys" "$stage/AppleDisplayExt.sys"
cp -f "$out_dir/AppleDisplayExt.inf" "$stage/AppleDisplayExt.inf"
echo "Staged AppleDisplayExt package in $stage"

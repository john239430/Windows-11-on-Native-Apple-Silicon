#!/bin/zsh
# SPDX-License-Identifier: MIT
set -euo pipefail
exec "${0:A:h}/build-macos.sh" "$@"

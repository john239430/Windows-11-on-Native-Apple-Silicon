#!/bin/zsh
# SPDX-License-Identifier: MIT
set -euo pipefail

script_dir=${0:A:h}
project_dir=${AURORA_REPO_ROOT:-${script_dir:h:h:h}}

exec sh "$project_dir/drivers/AppleDcp/tests/run-host-tests.sh" "$@"

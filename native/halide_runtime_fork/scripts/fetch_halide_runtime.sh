#!/bin/bash
# Re-fetches the pristine Halide runtime sources in native/halide_runtime_fork/upstream/
# (the include closure of vulkan.cpp) at the given Halide tag, default the
# vendored version. Run on a Halide upgrade, then re-apply the [CEYX-FORK]
# hunks (README "Re-applying on a Halide upgrade").
set -eu
TAG="${1:-v22.1.0}"
SCRIPT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
DEST="$SCRIPT_DIR/../upstream"
BASE="https://raw.githubusercontent.com/halide/Halide/$TAG/src/runtime"
cd "$DEST"
for f in $(find . -type f | sort); do
    curl -sfL -o "$f" "$BASE/${f#./}"
    echo "OK $f"
done

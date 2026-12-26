#!/usr/bin/env bash
# stage_crns.sh — stage the local crns checkout into ./crns for image builds
# and firmware vendoring (the copy install_retcon_locally.sh prefers and
# microretcon/firmware/t3s3/vendor.sh reads).
#
# Usage: ./stage_crns.sh [crns-checkout]   (default: ~/crns)
#
# The staged copy is a plain tree (no .git) so a git -C inside it walks up to
# THIS repo — so provenance is recorded explicitly in crns/CRNS_STAGED_FROM
# (repo url, branch, commit, ABI), which vendor.sh prefers over guessing.
set -euo pipefail

here="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
src="${1:-$(cd ~ && pwd)/crns}"

if [ ! -f "$src/core/api/c_abi.h" ]; then
    echo "no crns checkout at $src (expected core/api/c_abi.h)" >&2
    exit 1
fi

abi="$(grep -E '^#define CRNS_ABI_VERSION_(MAJOR|MINOR|PATCH) ' "$src/core/api/c_abi.h" \
    | awk '{print $3}' | paste -sd. -)"
branch="$(git -C "$src" branch --show-current 2>/dev/null || echo detached)"
commit="$(git -C "$src" rev-parse HEAD 2>/dev/null || echo unknown)"
remote="$(git -C "$src" remote get-url origin 2>/dev/null || echo unknown)"

echo "staging crns from $src ($branch @ $commit, ABI $abi)"
mkdir -p "$here/crns"
rsync -a --delete \
    --exclude='.git' --exclude='build' --exclude='build-*' \
    --exclude='__pycache__' --exclude='.venv' \
    "$src/" "$here/crns/"

cat > "$here/crns/CRNS_STAGED_FROM" <<EOF
repo:    $remote
branch:  $branch
commit:  $commit
abi:     $abi
staged:  $(date -u +%Y-%m-%dT%H:%M:%SZ)
EOF

echo "staged to $here/crns (provenance in crns/CRNS_STAGED_FROM)"

#!/usr/bin/env bash
# Vendor crns into this firmware project, from the crns checkout this repo
# stages (default: the root ../.../crns checkout — override with $CRNS_DIR,
# e.g. an independent clone).
#
#   - crns-core/ (committed): the pure-logic headers the RNode image needs.
#     Re-synced here so a crns bump also updates this vendored copy —
#     keep in sync by running this script after any crns update.
#   - lib/ (gitignored, build-time only): the full crns core (headers +
#     the two compiled units) and the bearssl pal, for the t3s3_dev image.
#
# Usage: ./vendor.sh [repo-root]
set -euo pipefail

here="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
retcon_root="${1:-$(cd "$here/../../.." && pwd)}"
crns="${CRNS_DIR:-$retcon_root/crns}"

if [ ! -f "$crns/core/node/node.hpp" ]; then
    echo "crns checkout not found at $crns (set CRNS_DIR)" >&2
    exit 1
fi
CRNS_COMMIT="$(git -C "$crns" rev-parse HEAD 2>/dev/null || echo unknown)"
echo "vendoring from $crns @ $CRNS_COMMIT"

# --- committed pure-logic headers (rnode posture) ---
for f in core/assert.hpp core/byte_view.hpp core/result.hpp core/be.hpp \
         core/pal/irng.hpp core/pal/ibyte_stream.hpp \
         core/kiss/kiss_framer.hpp \
         core/lora/rnode_air_framer.hpp core/lora/rnode_kiss_host.hpp; do
    dest="$here/crns-core/$f"
    mkdir -p "$(dirname "$dest")"
    cp "$crns/$f" "$dest"
done

# --- build-time libs (dev posture) ---
rm -rf "$here/lib" && mkdir -p "$here/lib"
# core: headers + the two compiled units; the _compile_check.cpp canary is
# host-only and excluded (it is not target code)
mkdir -p "$here/lib/crnscore"
cp -r "$crns/core" "$here/lib/crnscore/core"
cp -r "$crns/third_party" "$here/lib/crnscore/third_party"
cat > "$here/lib/crnscore/library.json" <<'EOF'
{
    "name": "crnscore",
    "version": "2.3.0",
    "description": "crns core: headers + cmp (msgpack codec) + bz2 decode; _compile_check.cpp excluded (host no-heap canary)",
    "build": {
        "flags": ["-I third_party/cmp"],
        "srcFilter": ["+<third_party/cmp/cmp.c>", "+<core/compress/bz2_decode.cpp>"]
    }
}
EOF
# pal: bearssl + ed25519 + adapters (posix/wasm are host-only and skipped)
mkdir -p "$here/lib/crnspal/pal"
cp -r "$crns/pal/bearssl" "$crns/pal/kiss" "$crns/pal/espnow" \
      "$crns/pal/wrappers" "$crns/pal/crypto_must.hpp" \
      "$here/lib/crnspal/pal/"
cat > "$here/lib/crnspal/library.json" <<'EOF'
{
    "name": "crnspal",
    "version": "0.1.0",
    "description": "crns pal: vendored BearSSL + ed25519-orlp + the crypto adapter layer",
    "build": {
        "flags": [
            "-I pal/bearssl/third_party/bearssl/inc",
            "-I pal/bearssl/third_party/bearssl/src",
            "-I pal/bearssl/third_party/ed25519-orlp"
        ],
        "srcFilter": [
            "+<pal/bearssl/crypto.cpp>",
            "+<pal/bearssl/third_party/bearssl/src/*.c>",
            "+<pal/bearssl/third_party/bearssl/src/*/*.c>",
            "+<pal/bearssl/third_party/ed25519-orlp/*.c>"
        ]
    }
}
EOF
echo "record commit $CRNS_COMMIT" > "$here/lib/CRNS_VENDORED_FROM"
echo "done"
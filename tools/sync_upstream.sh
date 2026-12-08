#!/bin/sh
# Vendor the ESPHome-independent protocol core of OneESP32ToRuleThemAll at a
# pinned commit and regenerate the model tables.
#   tools/sync_upstream.sh            -> uses UPSTREAM_REF below
#   tools/sync_upstream.sh <ref>      -> other commit/branch
set -eu
UPSTREAM_REF="${1:-ea6a772}"
ROOT="$(cd "$(dirname "$0")/.." && pwd)"
UP="$ROOT/upstream/OneESP32ToRuleThemAll"
DST="$ROOT/firmware/RemoteTHZ/src/wp_core"

if [ ! -d "$UP/.git" ]; then
  git clone https://github.com/kr0ner/OneESP32ToRuleThemAll.git "$UP"
fi
git -C "$UP" fetch --quiet --depth 1 origin "$UPSTREAM_REF" 2>/dev/null || git -C "$UP" fetch --quiet origin
git -C "$UP" checkout --quiet "$UPSTREAM_REF"

mkdir -p "$DST"
for f in property.h property.cpp type.h type.cpp mapper.h mapper.cpp simple_variant.h; do
  cp "$UP/components/wp_core/$f" "$DST/$f"
done
cp "$UP/LICENSE" "$DST/LICENSE"
cp "$UP/COPYRIGHT" "$DST/COPYRIGHT"
git -C "$UP" rev-parse --short HEAD > "$DST/UPSTREAM_REV"

[ -x "$ROOT/tools/.venv/bin/python" ] || { python3 -m venv "$ROOT/tools/.venv" && "$ROOT/tools/.venv/bin/pip" -q install pyyaml; }
"$ROOT/tools/.venv/bin/python" "$ROOT/tools/gen_entities.py" "$UP" "$ROOT/firmware/RemoteTHZ/src/thz/models_gen.h"
echo "upstream @ $(cat "$DST/UPSTREAM_REV") vendored into $DST"

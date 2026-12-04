#!/bin/sh
# Builds and runs the aura_live host test. Needs g++ and a cJSON checkout:
#   CJSON=/path/to/cJSON tools/anim_test/run.sh tools/anim_test/sample-bundle.json
set -e
HERE=$(cd "$(dirname "$0")" && pwd); ROOT=$HERE/../..
CJSON=${CJSON:-$ROOT/components/cjson/cJSON}
OUT=${TMPDIR:-/tmp}/frost_anim_test
mkdir -p "$OUT"
python3 - "$ROOT/main/aura_face.cpp" "$OUT/builtin_tables.inc" <<'PY'
import sys
s = open(sys.argv[1]).read()
a = s.index('enum Param : uint8_t'); b = s.index('/* ------------------------------------------------------------------ poses */')
open(sys.argv[2], 'w').write(s[a:b])
PY
g++ -std=c++17 -Wall -Wextra -O1 -I"$ROOT/main" -I"$CJSON" -I"$OUT" \
    "$HERE/test_aura_live.cpp" "$ROOT/main/aura_live.cpp" "$CJSON/cJSON.c" -o "$OUT/test_aura_live"
"$OUT/test_aura_live" "${1:-$HERE/sample-bundle.json}"

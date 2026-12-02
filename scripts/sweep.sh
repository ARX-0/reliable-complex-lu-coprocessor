#!/bin/bash
# runs pipeline.sh for the given Ws sequentially; waits for pipeline_W16 first
S="$(cd "$(dirname "$0")" && pwd)"
while ! grep -qE "^(done|failed)" "$S/../runs/pipeline_W16.status" 2>/dev/null; do sleep 30; done
for W in "$@"; do "$S/pipeline.sh" "$W" || echo "[sweep] W=$W failed, continuing"; done

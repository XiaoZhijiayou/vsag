#!/usr/bin/env bash
set -euo pipefail

if [[ $# -lt 6 ]]; then
    echo "Usage: $0 YAML CASE HDF5 BINARY OUT_DIR cpu|conse|compare [prepare options]" >&2
    exit 2
fi

tool="$(cd "$(dirname "$0")" && pwd)"
yaml="$(realpath "$1")"
case_id="$2"
dataset="$(realpath "$3")"
binary="$(realpath "$4")"
out="$(realpath -m "$5")"
backend="$6"
shift 6
python="${CONSE_PYTHON:-python3}"

"$python" "$tool/prepare_vecbase.py" "$yaml" "$case_id" "$dataset" "$out" \
    --score-backend "$backend" "$@"
"$tool/run_docker.sh" "$binary" "$out/data" "$out" "$out/scores.csv" 2>&1 | tee "$out/run.log"
"$python" "$tool/summarize.py" "$out/scores.csv" "$out/summary.csv"
cat "$out/summary.csv"

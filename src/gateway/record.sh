#!/usr/bin/env bash
# Record one labelled training session from the gateway's CSV serial log.
#
#   ./record.sh <label>        e.g. ./record.sh airflow_blocked
#   PORT=/dev/ttyACM1 ./record.sh normal
#
# One session = one class; the label is the filename prefix.
# Output: <repo>/data/raw/<label>_<YYYYmmdd-HHMMSS>.csv   (Ctrl+C to stop)
#
# Loading in Python (status lines start with '#', the header repeats every 60 rows):
#   df = pd.read_csv(path, comment="#")
#   df = df[df.uptime_ms != "uptime_ms"]
#   num = df.columns.drop("utc")
#   df[num] = df[num].apply(pd.to_numeric)
set -euo pipefail

CLASSES="normal fan_stall airflow_blocked imbalance overload"
LABEL="${1:-}"
if [[ -z "$LABEL" ]]; then
  echo "usage: $0 <label>   (classes: $CLASSES)" >&2
  exit 1
fi
if [[ " $CLASSES " != *" $LABEL "* ]]; then
  echo "warning: '$LABEL' is not one of: $CLASSES" >&2
fi

SKETCH_DIR="$(cd -- "$(dirname -- "${BASH_SOURCE[0]}")" && pwd)"
OUT_DIR="$SKETCH_DIR/../../data/raw"
PORT="${PORT:-/dev/ttyACM0}"
mkdir -p "$OUT_DIR"
OUT="$(cd -- "$OUT_DIR" && pwd)/${LABEL}_$(date +%Y%m%d-%H%M%S).csv"

echo "Recording '$LABEL' from $PORT to $OUT (Ctrl+C to stop)" >&2
arduino-cli monitor -p "$PORT" --config baudrate=115200 --quiet | tee "$OUT"

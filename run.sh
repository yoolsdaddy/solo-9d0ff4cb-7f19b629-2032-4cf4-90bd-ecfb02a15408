#!/usr/bin/env bash
#
# run.sh - start the diagnostic API natively (no Docker required).
# Builds the delivered ELF sample on first use, then serves the HTTP API.
#
#   ./run.sh                 # listens on 0.0.0.0:8080
#   PORT=9090 ./run.sh       # custom port
#   LISTEN_PORTS=8080,8000 ./run.sh
set -euo pipefail

ROOT="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"

if [ ! -x "${ROOT}/native/dist/bin/cal_sample" ] || \
   [ ! -x "${ROOT}/native/dist/bin/cal_trial" ] || \
   [ ! -f "${ROOT}/native/dist/libs/old/libcal.so" ] || \
   [ ! -f "${ROOT}/native/dist/libs/new/libcal.so" ]; then
    bash "${ROOT}/native/build.sh"
fi

export CAL_SAMPLE_ROOT="${CAL_SAMPLE_ROOT:-${ROOT}/native/dist}"
export HOST="${HOST:-0.0.0.0}"
export LISTEN_PORTS="${LISTEN_PORTS:-${PORT:-8080}}"

echo "[run.sh] starting cal-diagnostic-api on ${HOST}:${LISTEN_PORTS}"
exec python3 "${ROOT}/service/app.py"

#!/usr/bin/env bash
#
# build.sh - build the self-delivered ELF sample and the two same-named
# algorithm library versions into native/dist:
#
#   native/dist/bin/cal_sample            the diagnostic ELF driver
#   native/dist/bin/cal_trial             the callback-rounding trial ELF
#   native/dist/libs/old/libcal.so        old algorithm (calibration 101, Build ID A)
#   native/dist/libs/new/libcal.so        new algorithm (calibration 102, Build ID B)
#
# Both shared objects keep the identical file name and SONAME "libcal.so".
set -euo pipefail

SCRIPT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
ROOT="$(cd "${SCRIPT_DIR}/.." && pwd)"
OUT="${ROOT}/native/dist"

CC_BIN="${CC:-gcc}"
BUILD_ID_FLAGS="-Wl,--build-id=sha1"

echo "[build] compiler: $(${CC_BIN} --version | head -1)"

rm -rf "${OUT}"
mkdir -p "${OUT}/bin" "${OUT}/libs/old" "${OUT}/libs/new"

# --- two versions of the SAME-named library -----------------------------
# Old version: calibration result 101.  No -g: Build ID then reflects the
# code/contents of the version rather than the build directory.
${CC_BIN} -O2 -fPIC -shared -Wall -Wextra \
    -DCAL_VARIANT=1 -DCAL_VALUE=101 \
    ${BUILD_ID_FLAGS} -Wl,-soname,libcal.so \
    "${ROOT}/native/cal.c" -o "${OUT}/libs/old/libcal.so" -lm

# New version: calibration result 102 (different contents -> different
# NT_GNU_BUILD_ID, same file name and SONAME).
${CC_BIN} -O2 -fPIC -shared -Wall -Wextra \
    -DCAL_VARIANT=2 -DCAL_VALUE=102 \
    ${BUILD_ID_FLAGS} -Wl,-soname,libcal.so \
    "${ROOT}/native/cal.c" -o "${OUT}/libs/new/libcal.so" -lm

# --- the diagnostic sample executable ------------------------------------
${CC_BIN} -O2 -Wall -Wextra \
    ${BUILD_ID_FLAGS} \
    "${ROOT}/native/sample.c" -o "${OUT}/bin/cal_sample" -ldl

# --- the callback-rounding trial executable ------------------------------
${CC_BIN} -O2 -Wall -Wextra -pthread \
    ${BUILD_ID_FLAGS} \
    "${ROOT}/native/trial.c" -o "${OUT}/bin/cal_trial" -ldl -lm

echo "[build] artifact layout:"
find "${OUT}" -type f -printf '  %P  (%s bytes)\n' | sort

echo "[build] Build IDs:"
for v in old new; do
    bid="$(readelf -n "${OUT}/libs/${v}/libcal.so" | awk '/Build ID:/ {print $3; exit}')"
    soname="$(readelf -d "${OUT}/libs/${v}/libcal.so" | awk -F'[][]' '/SONAME/ {print $2; exit}')"
    echo "  ${v}: libcal.so  SONAME=${soname}  BuildID=${bid}"
done
sample_bid="$(readelf -n "${OUT}/bin/cal_sample" | awk '/Build ID:/ {print $3; exit}')"
echo "  sample: cal_sample BuildID=${sample_bid}"
trial_bid="$(readelf -n "${OUT}/bin/cal_trial" | awk '/Build ID:/ {print $3; exit}')"
echo "  trial:  cal_trial BuildID=${trial_bid}"

echo "[build] OK -> ${OUT}"

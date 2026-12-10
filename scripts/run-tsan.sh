#!/usr/bin/env bash
# Run the suites that exercise threads (the background writer and the
# engine-state saver built on it) under ThreadSanitizer. TSan cannot share a process with the ASan libfprint of
# run-tests.sh, so this builds the libfprint-free driver modules alone.
#
#   scripts/run-tsan.sh [RUNS]     # default: 20 runs
set -euo pipefail

ROOT=$(cd "$(dirname "$0")/.." && pwd)
LF=${LIBFPRINT_DIR:-$ROOT/.build/libfprint}
LF_BUILD=$LF/builddir-asan
OUT=$ROOT/.build/tsan
DRV=$ROOT/driver/goodix55b4
RUNS=${1:-20}

if [[ ! -d $LF_BUILD/libfprint ]]; then
    SANITIZE=1 "$ROOT/scripts/build-local.sh"
fi
mkdir -p "$OUT"
# TSan aborts ("unexpected memory mapping") on kernels with high mmap
# randomisation, e.g. the GitHub runners; run without ASLR where possible.
NO_ASLR=()
if command -v setarch > /dev/null && setarch "$(uname -m)" -R true 2> /dev/null; then
    NO_ASLR=(setarch "$(uname -m)" -R)
fi
# Everything but the device layer and the modules using libfprint symbols
# (goodix55b4-outcome: FP_DEVICE_RETRY).
mapfile -t SRCS < <(cd "$DRV" && ls ./*.c milan/*.c milan/*/*.c |
    grep -vE '^\./(goodix|goodix_cmd|goodix55b4|goodix55b4-outcome|goodixtls)\.c$' | sed "s|^|$DRV/|")
read -ra CFLAGS <<< "$(pkg-config --cflags glib-2.0 gio-2.0 gusb)"
read -ra LIBS <<< "$(pkg-config --libs glib-2.0 gio-2.0 libdeflate)"
# One compiler call per suite: several sources share a basename (mask.c,
# study.c), so separate objects would overwrite each other.
for suite in goodix55b4-writer goodix55b4-state goodix55b4-baseline; do
    nice cc -std=gnu11 -O1 -g -fsanitize=thread -w -I"$DRV" -I"$LF/libfprint" \
        -I"$LF_BUILD/libfprint" "${CFLAGS[@]}" "$ROOT/tests/test-$suite.c" \
        "${SRCS[@]}" -o "$OUT/test-$suite" -lpthread "${LIBS[@]}"
    for ((i = 1; i <= RUNS; i++)); do
        TSAN_OPTIONS=halt_on_error=1 "${NO_ASLR[@]}" "$OUT/test-$suite" > "$OUT/run.log" 2>&1 || {
            cat "$OUT/run.log"
            echo "$suite: TSan run $i failed" >&2
            exit 1
        }
    done
    echo "ThreadSanitizer: $suite, $RUNS runs clean"
done

#!/bin/bash
# SPDX-License-Identifier: MIT
set -eu
cd "$(dirname "$0")/../.."
emu=${PMB_EMU:-/workspace/pmb887x-emu-master}
export NODE_SIE_FFS=${NODE_SIE_FFS:-/workspace/node-sie-ffs}
case ${1:-el71} in el71|s75) ;; *) echo "Usage: $0 [el71|s75] [basic|small|boundary]" >&2; exit 2 ;; esac
export SIEFFS_PROFILE=${2:-basic}
make img
work=$(mktemp -d)
echo "Benchmark files in $work"
export SIEFFS_STOCK_WORK=$work
mkdir -p "$work/qemu/bin"
cp "$emu/build/pmb887x-emu" "$work/"
ln -s "$emu/bsp/lib/data/board" "$work/boards"
cc -shared -fPIC -O2 $(pkg-config --cflags glib-2.0) -I"$emu/qemu/include/plugins" tests/stock/loads.c -o "$work/loads.so"
cat > "$work/qemu/bin/qemu-system-arm" <<'WRAPPER'
#!/bin/bash
export PMB887X_TRACE_ALL='FLASH'
# Keep guest timers independent of host scheduling during long trace runs.
if [[ ${SIEFFS_FIXED_CLOCK:-0} == 1 ]]; then
    set -- "${@/precise-clocks=on/shift=3,sleep=off}"
fi
exec stdbuf -oL "$BENCH_QEMU" "$@" -plugin "$BENCH_PLUGIN" > "$BENCH_TRACE" 2>&1
WRAPPER
chmod +x "$work/qemu/bin/qemu-system-arm"
if [[ -x build/bench-qemu/qemu-system-arm ]]; then
    BENCH_QEMU=${BENCH_QEMU:-$PWD/build/bench-qemu/qemu-system-arm}
fi
export BENCH_QEMU="${BENCH_QEMU:-$emu/build/qemu-install/bin/qemu-system-arm}"
if "$BENCH_QEMU" -plugin "$work/loads.so" 2>&1 | grep -q "interface not enabled"; then
    echo "Set BENCH_QEMU to a pmb887x QEMU built with --enable-plugins (tests/stock/README.md)" >&2
    exit 1
fi
export SIE_FFS_E2E_EMU="$work/pmb887x-emu"
"$NODE_SIE_FFS/node_modules/.bin/tsx" tests/stock/stock.mts perf "${1:-el71}"

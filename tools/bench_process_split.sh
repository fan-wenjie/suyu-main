#!/usr/bin/env bash
# SPDX-FileCopyrightText: Copyright 2026 suyu Emulator Project
# SPDX-License-Identifier: GPL-3.0-or-later
#
# P6 acceptance: split-process frame-time comparison.
#
# Runs the same game twice for BENCH_SECONDS each:
#
#   single  the ordinary in-process GPU (SUYU_GFX_PROCESS unset)
#   dual    SUYU_GFX_PROCESS=1 (renderer/window/GPU thread in suyu_gfx.exe)
#
# and compares the per-presented-frame intervals. Both modes use the same hook and the same code
# point: EmuWindow::OnFrameDisplayed(), which the renderer calls after it presents a frame. The
# backend's GRenderWindow appends to frames_qt.txt in single mode, suyu_gfx's GfxWindow appends to
# frames_gfx.txt in dual mode. Both files are one row per presented frame, flushed per row.
#
# The hook is deliberately not a LOG_* line: Common::Log throttles a call site to 32 messages per
# 5 s and the default *:Info filter would drop a debug-level variant, while the ordinary log has to
# stay byte-for-byte unchanged. The files are written only when SUYU_BENCH_FRAME_LOG names the
# output directory, which only this script sets.
#
# Dual mode needs the Vulkan renderer (or Null for a smoke run): the Win32 window is created by
# suyu_gfx, and OpenGL is deliberately not given a driver context there.
#
# The hook is gated on SUYU_BENCH_FRAME_LOG naming a directory, so normal runs write no frame file
# and the baseline log line count is untouched.
#
# Usage (Windows, Git Bash, from the repository root):
#   bash tools/bench_process_split.sh "D:/games/game.nsp"
#   bash tools/bench_process_split.sh "D:/games/game.nsp" 60
#   BUILD_DIR=E:/suyu-build bash tools/bench_process_split.sh "D:/games/game.nsp"
#
# Environment:
#   BUILD_DIR          build tree                          (default: E:/suyu-build)
#   BIN_DIR            directory containing suyu.exe       (default: probed under BUILD_DIR)
#   BENCH_SECONDS      measured window per mode            (default: 45)
#   WARMUP_SAMPLES     per-mode samples dropped from the front (default: 120, ~2 s at 60 fps)
#   MIN_SAMPLES        minimum accepted samples per mode   (default: 120)
#   MAX_DEGRADATION    percent allowed for median *and* p95 (default: 5)
#   OUTPUT_DIR         where the run logs are written      (default: <build>/bench_process_split_<pid>)
#
# Exit status: 0 pass, 1 a criterion failed, 2 missing build/game/tooling.
#
# Manual criterion the script cannot check: watch the dual-mode window during the run and confirm
# there is no tearing. The script prints a reminder with the result.

set -u
set -o pipefail

BUILD_DIR=${BUILD_DIR:-E:/suyu-build}
BENCH_SECONDS=${BENCH_SECONDS:-45}
WARMUP_SAMPLES=${WARMUP_SAMPLES:-120}
MIN_SAMPLES=${MIN_SAMPLES:-120}
MAX_DEGRADATION=${MAX_DEGRADATION:-5}
OUTPUT_DIR=${OUTPUT_DIR:-}

GAME=${1:-${SUYU_BENCH_GAME:-}}
if [ -z "$GAME" ]; then
    printf 'usage: bash tools/bench_process_split.sh <game.nsp|game.xci> [seconds]\n' >&2
    exit 2
fi
if [ $# -ge 2 ]; then
    BENCH_SECONDS=$2
fi

fail() {
    printf 'FAIL: %s\n' "$*" >&2
    exit 1
}

note() {
    printf '%s\n' "$*"
}

case "$BENCH_SECONDS" in
    '' | *[!0-9]*)
        fail "the measurement window must be a positive integer number of seconds (got '$BENCH_SECONDS')"
        ;;
esac

case "$(uname -s)" in
    MINGW* | MSYS* | CYGWIN*) ;;
    *)
        fail "this benchmark drives suyu.exe/suyu_gfx.exe and uses tasklist/taskkill; run it from Git Bash on Windows"
        ;;
esac

[ -d "$BUILD_DIR" ] || fail "build directory '$BUILD_DIR' does not exist (configure/build, or set BUILD_DIR=...)"
[ -f "$GAME" ] || fail "game file not found: '$GAME'"
GAME=$(cd "$(dirname "$GAME")" && pwd)/$(basename "$GAME")
if command -v cygpath >/dev/null 2>&1; then
    # The emulator is a native Windows executable: it does not understand MSYS paths. Command-line
    # arguments are usually converted by the MSYS runtime, but environment variable values are not.
    GAME_ARG=$(cygpath -w "$GAME")
else
    GAME_ARG=$GAME
fi

if [ -z "${BIN_DIR:-}" ]; then
    BIN_DIR="$BUILD_DIR/bin"
    [ -d "$BIN_DIR" ] || BIN_DIR="$BUILD_DIR"
fi
BIN_DIR=$(cd "$BIN_DIR" && pwd) || fail "cannot enter binary directory '$BIN_DIR'"
BUILD_DIR=$(cd "$BUILD_DIR" && pwd) || fail "cannot enter build directory '$BUILD_DIR'"

find_binary() {
    local name=$1
    local directory
    local candidate
    for directory in "$BIN_DIR" "$BIN_DIR/Debug" "$BIN_DIR/Release" "$BIN_DIR/RelWithDebInfo" "$BIN_DIR/MinSizeRel"; do
        for candidate in "$directory/$name.exe" "$directory/$name"; do
            if [ -x "$candidate" ]; then
                printf '%s\n' "$candidate"
                return 0
            fi
        done
    done
    return 1
}

SUYU_BIN=$(find_binary suyu) || fail "suyu not found under '$BIN_DIR'"
GFX_BIN=$(find_binary suyu_gfx) || fail "suyu_gfx not found under '$BIN_DIR' (build the suyu_gfx target)"
command -v tasklist >/dev/null 2>&1 || fail "tasklist not found; this script must run on Windows"

if [ -z "$OUTPUT_DIR" ]; then
    OUTPUT_DIR="$BUILD_DIR/bench_process_split_$$"
fi
mkdir -p "$OUTPUT_DIR" || fail "cannot create output directory '$OUTPUT_DIR'"
OUTPUT_DIR=$(cd "$OUTPUT_DIR" && pwd) || fail "cannot enter output directory '$OUTPUT_DIR'"
if command -v cygpath >/dev/null 2>&1; then
    BENCH_LOG_DIR_WIN=$(cygpath -w "$OUTPUT_DIR")
else
    BENCH_LOG_DIR_WIN=$OUTPUT_DIR
fi

# Log directories the emulator may use: a portable "user" directory next to the executable wins,
# otherwise %APPDATA%/suyu. Both processes append to the same file name; the second process rotates
# it to suyu_log.txt.old.txt, which is why both names are parsed.
LOG_DIRS=()
if [ -d "$BIN_DIR/user" ]; then
    LOG_DIRS+=("$BIN_DIR/user/log")
fi
if [ -n "${APPDATA:-}" ]; then
    if command -v cygpath >/dev/null 2>&1; then
        APP_DATA_UNIX=$(cygpath -u "$APPDATA")
    else
        APP_DATA_UNIX=$APPDATA
    fi
    LOG_DIRS+=("$APP_DATA_UNIX/suyu/log")
fi
[ ${#LOG_DIRS[@]} -gt 0 ] || fail "cannot determine the emulator log directory (APPDATA is empty)"
# The portable path and %APPDATA% can resolve to the same directory; parsing it twice would
# double-count every sample.
if [ ${#LOG_DIRS[@]} -gt 1 ]; then
    mapfile -t LOG_DIRS < <(printf '%s\n' "${LOG_DIRS[@]}" | awk '!seen[$0]++')
fi
mkdir -p "$OUTPUT_DIR/pre_single" "$OUTPUT_DIR/pre_dual"

# Moves the previous run's logs aside and clears the frame CSVs so every count belongs to exactly
# one mode.
prepare_run() {
    local mode=$1
    local directory
    local file
    rm -f "$OUTPUT_DIR/frames_qt.txt" "$OUTPUT_DIR/frames_gfx.txt"
    for directory in "${LOG_DIRS[@]}"; do
        [ -d "$directory" ] || continue
        for file in suyu_log.txt suyu_log.txt.old.txt; do
            if [ -f "$directory/$file" ]; then
                mv "$directory/$file" "$OUTPUT_DIR/pre_$mode/${file}" 2>/dev/null || rm -f "$directory/$file"
            fi
        done
    done
}

count_gfx_processes() {
    tasklist //FI "IMAGENAME eq suyu_gfx.exe" //FO CSV //NH 2>/dev/null |
        grep -ci '"suyu_gfx.exe"' || true
}

count_critical_lines() {
    local total=0
    local directory
    local file
    local count
    for directory in "${LOG_DIRS[@]}"; do
        for file in suyu_log.txt suyu_log.txt.old.txt; do
            if [ -f "$directory/$file" ]; then
                count=$(grep -c '<Critical>' "$directory/$file" 2>/dev/null || true)
                total=$((total + count))
            fi
        done
    done
    printf '%s\n' "$total"
}

run_mode() {
    local mode=$1
    local run_log="$OUTPUT_DIR/${mode}_stdout.log"
    local budget=$((BENCH_SECONDS + 60))
    local waited=0
    local pid

    prepare_run "$mode"
    note "running $mode mode for ${BENCH_SECONDS}s ..."

    (
        cd "$BIN_DIR" || exit 1
        # Directory for frames_qt.txt / frames_gfx.txt. One row per presented frame; the hook is
        # inert when the variable is unset, so ordinary runs write no file and no log line.
        export SUYU_BENCH_FRAME_LOG="$BENCH_LOG_DIR_WIN"
        export SUYU_TEST_EXIT_AFTER_MS=$((BENCH_SECONDS * 1000))
        if [ "$mode" = "dual" ]; then
            export SUYU_GFX_PROCESS=1
            # Temporary bridge: the CreateProcess command line in src/core does not pass --window
            # yet, so the child enables its window from this environment variable.
            export SUYU_GFX_WINDOW=1
        else
            unset SUYU_GFX_PROCESS
            unset SUYU_GFX_WINDOW
        fi
        exec "$SUYU_BIN" "$GAME_ARG"
    ) >"$run_log" 2>&1 &
    pid=$!

    while kill -0 "$pid" 2>/dev/null; do
        if [ "$waited" -ge "$budget" ]; then
            printf 'WARN: %s mode did not exit within %ss; terminating it\n' "$mode" "$budget" >&2
            # `pid` is an MSYS pid; taskkill expects a Windows pid, so signal through the MSYS
            # runtime. Leftover children are still caught by the suyu_gfx.exe count below.
            kill -9 "$pid" 2>/dev/null || true
            break
        fi
        sleep 1
        waited=$((waited + 1))
    done

    wait "$pid" 2>/dev/null
    RUN_STATUS=$?
    RUN_WAITED=$waited
}

# Extracts one role's per-frame CSV. The backend writes frames_qt.txt in single mode, suyu_gfx
# writes frames_gfx.txt in dual mode; the pre-run clear above guarantees that only this mode's rows
# are present.
extract_samples() {
    local tag=$1
    local destination=$2
    local source="$OUTPUT_DIR/frames_${tag}.txt"
    : >"$destination"
    if [ -f "$source" ]; then
        # The file contains one milliseconds value per line; strip CR from a Windows text stream and
        # discard anything non-numeric defensively.
        LC_ALL=C tr -d '\r' <"$source" |
            grep -E '^[0-9]+(\.[0-9]+)?$' >>"$destination" || true
    fi

    local total
    total=$(wc -l <"$destination" | tr -d '[:space:]')
    if [ "${total:-0}" -gt "$WARMUP_SAMPLES" ]; then
        tail -n +$((WARMUP_SAMPLES + 1)) "$destination" >"$destination.tmp"
        mv "$destination.tmp" "$destination"
    fi
}

# Prints "median p95 samples" for a numeric file.
compute_stats() {
    local file=$1
    local count
    count=$(wc -l <"$file" | tr -d '[:space:]')
    if [ "${count:-0}" -lt 1 ]; then
        printf '0 0 0\n'
        return
    fi
    LC_ALL=C sort -n "$file" -o "$file.sorted"
    awk '
        { value[NR] = $1 }
        END {
            n = NR
            if (n % 2 == 1) {
                median = value[(n + 1) / 2]
            } else {
                median = (value[n / 2] + value[n / 2 + 1]) / 2.0
            }
            p95_index = int(n * 0.95 + 0.999999)
            if (p95_index < 1) p95_index = 1
            if (p95_index > n) p95_index = n
            printf "%.6f %.6f %d\n", median, value[p95_index], n
        }' "$file.sorted"
}

degradation_percent() {
    awk -v single="$1" -v dual="$2" 'BEGIN {
        if (single <= 0) { print "nan"; exit }
        printf "%.3f", (dual - single) / single * 100.0
    }'
}

BASELINE_GFX=$(count_gfx_processes | tr -d '[:space:]')
BASELINE_GFX=${BASELINE_GFX:-0}

note "=== P6 process-split benchmark ==="
note "build:      $BUILD_DIR"
note "binary:     $SUYU_BIN"
note "gfx binary: $GFX_BIN"
note "game:       $GAME"
note "window:     ${BENCH_SECONDS}s per mode, warm-up ${WARMUP_SAMPLES} samples"
note "output:     $OUTPUT_DIR"
note

run_mode single
SINGLE_STATUS=$RUN_STATUS
SINGLE_WAITED=$RUN_WAITED
extract_samples qt "$OUTPUT_DIR/single_samples.txt"
read -r SINGLE_MEDIAN SINGLE_P95 SINGLE_N <<<"$(compute_stats "$OUTPUT_DIR/single_samples.txt")"
SINGLE_CRITICAL=$(count_critical_lines | tr -d '[:space:]')
SINGLE_CRITICAL=${SINGLE_CRITICAL:-0}

run_mode dual
DUAL_STATUS=$RUN_STATUS
DUAL_WAITED=$RUN_WAITED
extract_samples gfx "$OUTPUT_DIR/dual_samples.txt"
read -r DUAL_MEDIAN DUAL_P95 DUAL_N <<<"$(compute_stats "$OUTPUT_DIR/dual_samples.txt")"
DUAL_CRITICAL=$(count_critical_lines | tr -d '[:space:]')
DUAL_CRITICAL=${DUAL_CRITICAL:-0}

AFTER_GFX=$(count_gfx_processes | tr -d '[:space:]')
AFTER_GFX=${AFTER_GFX:-0}
CRITICAL_COUNT=$((SINGLE_CRITICAL + DUAL_CRITICAL))

MEDIAN_DEG=$(degradation_percent "$SINGLE_MEDIAN" "$DUAL_MEDIAN")
P95_DEG=$(degradation_percent "$SINGLE_P95" "$DUAL_P95")

note
note "mode     samples  median_ms  p95_ms   wall_s"
printf '%-8s %-8s %-10s %-8s %s\n' "single" "$SINGLE_N" "$SINGLE_MEDIAN" "$SINGLE_P95" "$SINGLE_WAITED"
printf '%-8s %-8s %-10s %-8s %s\n' "dual" "$DUAL_N" "$DUAL_MEDIAN" "$DUAL_P95" "$DUAL_WAITED"
note "degradation (dual vs single): median ${MEDIAN_DEG}%  p95 ${P95_DEG}%"
note

FAILED=0
if [ "$SINGLE_STATUS" -ne 0 ]; then
    note "[FAIL] single-mode emulator exit status $SINGLE_STATUS (see $OUTPUT_DIR/single_stdout.log)"
    FAILED=1
else
    note "[PASS] single-mode emulator exited cleanly"
fi
if [ "$DUAL_STATUS" -ne 0 ]; then
    note "[FAIL] dual-mode emulator exit status $DUAL_STATUS (see $OUTPUT_DIR/dual_stdout.log)"
    FAILED=1
else
    note "[PASS] dual-mode emulator exited cleanly"
fi

if [ "$SINGLE_N" -lt "$MIN_SAMPLES" ]; then
    note "[FAIL] single mode produced $SINGLE_N frame samples (need $MIN_SAMPLES)"
    FAILED=1
else
    note "[PASS] single mode produced $SINGLE_N frame samples"
fi
if [ "$DUAL_N" -lt "$MIN_SAMPLES" ]; then
    note "[FAIL] dual mode produced $DUAL_N frame samples (need $MIN_SAMPLES)"
    FAILED=1
else
    note "[PASS] dual mode produced $DUAL_N frame samples"
fi

if awk -v deg="$MEDIAN_DEG" -v limit="$MAX_DEGRADATION" 'BEGIN { exit !(deg == deg && deg < limit) }'; then
    note "[PASS] median degradation ${MEDIAN_DEG}% < ${MAX_DEGRADATION}%"
else
    note "[FAIL] median degradation ${MEDIAN_DEG}% >= ${MAX_DEGRADATION}%"
    FAILED=1
fi
if awk -v deg="$P95_DEG" -v limit="$MAX_DEGRADATION" 'BEGIN { exit !(deg == deg && deg < limit) }'; then
    note "[PASS] p95 degradation ${P95_DEG}% < ${MAX_DEGRADATION}%"
else
    note "[FAIL] p95 degradation ${P95_DEG}% >= ${MAX_DEGRADATION}%"
    FAILED=1
fi

if [ "$AFTER_GFX" -gt "$BASELINE_GFX" ]; then
    note "[FAIL] $((AFTER_GFX - BASELINE_GFX)) suyu_gfx.exe process(es) left behind ($BASELINE_GFX -> $AFTER_GFX)"
    FAILED=1
else
    note "[PASS] no suyu_gfx.exe left behind ($BASELINE_GFX -> $AFTER_GFX)"
fi

if [ "$CRITICAL_COUNT" -ne 0 ]; then
    note "[FAIL] the run logs contain $CRITICAL_COUNT <Critical> line(s)"
    FAILED=1
else
    note "[PASS] no <Critical> lines in the run logs"
fi

note "[MANUAL] tearing: watch the dual-mode window; the script cannot check it"

note
if [ "$FAILED" -ne 0 ]; then
    note "RESULT: FAIL"
    exit 1
fi
note "RESULT: PASS"
exit 0

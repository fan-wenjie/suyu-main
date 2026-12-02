#!/usr/bin/env bash
# SPDX-FileCopyrightText: Copyright 2026 suyu Emulator Project
# SPDX-License-Identifier: GPL-3.0-or-later
#
# PC acceptance run for the GPU process split (D1 log layout).
#
# Runs the emulator once for DURATION seconds and reports what both processes logged. The mode is
# taken from the environment, exactly like the application does:
#
#   SUYU_GFX_PROCESS unset   single process: the GPU lives in suyu.exe
#   SUYU_GFX_PROCESS=1       split process: suyu.exe spawns suyu_gfx.exe
#
# Files read after a split run (all in the emulator's log directory):
#
#   suyu_log.txt             backend log      (always)
#   suyu_gfx_log.txt         frontend log     (split only, added by D1)
#   suyu_gfx_stdout.log      frontend stdout  (split only, added by D1)
#
# In single-process mode the two frontend files do not exist, so the frontend section is skipped
# silently instead of being reported as an error. In split mode the frontend log's Critical/Error
# counts and its last lines are printed, and a missing/empty frontend log fails the run: that is
# exactly the D1 regression (the frontend used to write into the backend's suyu_log.txt, or not at
# all).
#
# Usage (Windows, Git Bash, from the repository root):
#   bash tools/verify_pc.sh 运行
#   SUYU_GFX_PROCESS=1 bash tools/verify_pc.sh 运行
#   DURATION=30 bash tools/verify_pc.sh 运行
#
# Environment:
#   BUILD      build tree                                   (default: E:/suyu-build)
#   BIN_DIR    directory containing suyu.exe                 (default: probed under BUILD)
#   GAME       game file                                     (default: the RichMan11 nsp under E:/suyu-data)
#   DURATION   seconds to run                                (default: 45)
#   OUT_DIR    where the captured logs are copied            (default: /tmp/verify-pc)
#   SUYU_LOG_DIR  emulator log directory (overrides the default probe list)
#
# Exit status: 0 every check passed, 1 a check failed, 2 missing build/binary/game/tooling.

set -u
set -o pipefail

BUILD=${BUILD:-E:/suyu-build}
GAME=${GAME:-"E:/suyu-data/0100ACB0187C0000 RichMan11 (US) 1.0.0(v0) (1).nsp"}
DURATION=${DURATION:-45}
OUT_DIR=${OUT_DIR:-/tmp/verify-pc}

note() {
    printf '%s\n' "$*"
}

fail() {
    printf 'FAIL: %s\n' "$*" >&2
    exit 2
}

# --- preflight ---------------------------------------------------------------------------------

case "${DURATION}" in
    '' | *[!0-9]*) fail "DURATION must be a positive integer number of seconds (got '$DURATION')" ;;
esac
[ "${DURATION}" -gt 0 ] || fail "DURATION must be greater than zero (got '$DURATION')"

case "$(uname -s)" in
    MINGW* | MSYS* | CYGWIN*) ;;
    *) fail "this script drives suyu.exe/suyu_gfx.exe and taskkill; run it from Git Bash on Windows" ;;
esac

[ -d "$BUILD" ] || fail "build directory '$BUILD' does not exist (configure/build, or set BUILD=...)"
[ -f "$GAME" ] || fail "game file not found: '$GAME' (set GAME=...)"

if [ -z "${BIN_DIR:-}" ]; then
    BIN_DIR="$BUILD/bin"
    [ -d "$BIN_DIR" ] || BIN_DIR="$BUILD"
fi
# The emulator is started after cd'ing into BIN_DIR, so make the paths independent of the caller's
# working directory before that.
BUILD=$(cd "$BUILD" && pwd) || fail "cannot enter build directory '$BUILD'"
BIN_DIR=$(cd "$BIN_DIR" && pwd) || fail "cannot enter binary directory '$BIN_DIR'"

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
# The emulator's portable data directory is <executable dir>/user, which can be a configuration
# subdirectory (bin/Debug) even when the binary was found under bin/.
EXE_DIR=$(cd "$(dirname "$SUYU_BIN")" && pwd) || fail "cannot enter the suyu.exe directory"
command -v taskkill >/dev/null 2>&1 || fail "taskkill not found; this script must run on Windows"
command -v timeout >/dev/null 2>&1 || fail "timeout not found; install GNU coreutils or run from Git Bash"

mkdir -p "$OUT_DIR" || fail "cannot create output directory '$OUT_DIR'"

# Log directories the emulator may use: the portable "user" directory next to the executable, the
# custom data directory this project uses on the build machine, and finally SUYU_LOG_DIR.
LOG_DIRS=()
if [ -n "${SUYU_LOG_DIR:-}" ]; then
    LOG_DIRS+=("$SUYU_LOG_DIR")
fi
LOG_DIRS+=("$EXE_DIR/user/log" "E:/suyu-data/user/log")

# Prints the first existing candidate file, or an empty line.
find_log() {
    local basename=$1
    local directory
    for directory in "${LOG_DIRS[@]}"; do
        if [ -f "$directory/$basename" ]; then
            printf '%s\n' "$directory/$basename"
            return 0
        fi
    done
    printf '\n'
}

count_matches() {
    # $1 = fixed string, $2 = file. grep -c prints 0 and exits 1 when there is no match.
    grep -acF -- "$1" "$2" 2>/dev/null || true
}

tail_of() {
    # $1 = file, $2 = number of lines.
    sed -e 's/\r$//' "$1" 2>/dev/null | tail -n "$2" | sed -e 's/^/    /'
}

# --- run / report ------------------------------------------------------------------------------

RUN_STATUS=
RUN_MODE=

run() {
    local directory
    local file

    if [ -n "${SUYU_GFX_PROCESS:-}" ]; then
        RUN_MODE=split
    else
        RUN_MODE=single
    fi

    note "=== verify_pc: mode=$RUN_MODE duration=${DURATION}s ==="
    note "build:  $BUILD"
    note "binary: $SUYU_BIN"
    note "game:   $GAME"
    note "output: $OUT_DIR"
    note

    # Nothing from a previous run may leak into this one.
    taskkill //F //IM suyu.exe >/dev/null 2>&1 || true
    taskkill //F //IM suyu_gfx.exe >/dev/null 2>&1 || true
    sleep 1
    for directory in "${LOG_DIRS[@]}"; do
        [ -d "$directory" ] || continue
        for file in suyu_log.txt suyu_log.txt.old.txt suyu_gfx_log.txt \
            suyu_gfx_log.txt.old.txt suyu_gfx_stdout.log; do
            rm -f "$directory/$file" 2>/dev/null || true
        done
    done

    # Native Windows executables do not understand MSYS paths in environment values; the game path
    # is a command-line argument and is converted by the MSYS runtime, so keep it as given.
    ( cd "$BIN_DIR" && timeout "$DURATION" "$SUYU_BIN" "$GAME" ) \
        >"$OUT_DIR/emulator-stdout.log" 2>&1
    RUN_STATUS=$?

    # In split mode `timeout` kills the backend; the frontend notices the closed pipe and exits on
    # its own, which is what flushes its last log lines. Give it a moment, then make sure a stuck
    # child cannot hold the log file open for the next run.
    sleep 2
    taskkill //F //IM suyu_gfx.exe >/dev/null 2>&1 || true
}

exitrun() {
    local blog flog fout
    local backend_lines backend_critical backend_error
    local frontend_lines frontend_critical frontend_error frontend_nvdrv
    local checkpoints=0
    local failed=0

    blog=$(find_log suyu_log.txt)
    flog=$(find_log suyu_gfx_log.txt)
    fout=$(find_log suyu_gfx_stdout.log)

    note "--- process exit ---"
    # 124 is `timeout` ending the run on purpose; 0 is a clean shutdown before the deadline.
    case "$RUN_STATUS" in
        0 | 124 | 143)
            note "  exit=$RUN_STATUS (expected)"
            checkpoints=$((checkpoints + 1))
            ;;
        *)
            note "  exit=$RUN_STATUS (unexpected; see $OUT_DIR/emulator-stdout.log)"
            failed=1
            ;;
    esac
    note

    note "--- backend log (suyu_log.txt) ---"
    if [ -n "$blog" ] && [ -s "$blog" ]; then
        [ -n "$blog" ] && cp -f "$blog" "$OUT_DIR/backend.log" 2>/dev/null || true
        backend_lines=$(wc -l <"$blog" | tr -d '[:space:]')
        backend_critical=$(count_matches '<Critical>' "$blog")
        backend_error=$(count_matches '<Error>' "$blog")
        note "  file:   $blog"
        note "  lines:  $backend_lines  Critical=$backend_critical  Error=$backend_error"
        if [ "${backend_critical:-0}" -eq 0 ]; then
            checkpoints=$((checkpoints + 1))
        else
            note "  [FAIL] backend log contains <Critical> lines"
            failed=1
        fi
    else
        note "  [FAIL] missing or empty backend log (looked in: ${LOG_DIRS[*]})"
        failed=1
    fi
    note

    if [ "$RUN_MODE" = "split" ]; then
        note "--- frontend log (suyu_gfx_log.txt) ---"
        if [ -n "$flog" ] && [ -s "$flog" ]; then
            [ -n "$flog" ] && cp -f "$flog" "$OUT_DIR/frontend.log" 2>/dev/null || true
            frontend_lines=$(wc -l <"$flog" | tr -d '[:space:]')
            frontend_critical=$(count_matches '<Critical>' "$flog")
            frontend_error=$(count_matches '<Error>' "$flog")
            frontend_nvdrv=$(count_matches 'nvdrv_server.cpp' "$flog")
            note "  file:   $flog"
            note "  lines:  $frontend_lines  Critical=$frontend_critical  Error=$frontend_error"
            note "  nvdrv_server.cpp lines: $frontend_nvdrv"
            if [ "${frontend_critical:-0}" -eq 0 ]; then
                checkpoints=$((checkpoints + 1))
            else
                note "  [FAIL] frontend log contains <Critical> lines"
                failed=1
            fi
            if [ "${frontend_nvdrv:-0}" -gt 0 ]; then
                checkpoints=$((checkpoints + 1))
            else
                note "  [FAIL] frontend log has no nvdrv_server.cpp line (did the ioctl bridge run?)"
                failed=1
            fi
            note "  last 25 lines:"
            tail_of "$flog" 25
        else
            note "  [FAIL] missing or empty frontend log (looked in: ${LOG_DIRS[*]})"
            note "         D1 regressed: suyu_gfx.exe logged nowhere, or into the backend's file."
            failed=1
        fi
        note

        note "--- frontend stdout archive (suyu_gfx_stdout.log) ---"
        if [ -n "$fout" ] && [ -s "$fout" ]; then
            [ -n "$fout" ] && cp -f "$fout" "$OUT_DIR/frontend-stdout.log" 2>/dev/null || true
            note "  file: $fout"
            note "  last 10 lines:"
            tail_of "$fout" 10
        else
            note "  (missing; the frontend may have exited before its first printf)"
        fi
        note
    else
        # Single process: suyu_gfx.exe never runs and the frontend files do not exist. Skip them
        # silently so the single-process baseline keeps its existing output.
        :
    fi

    note "--- checkpoints ---"
    note "  passed: $checkpoints"
    if [ "$failed" -ne 0 ]; then
        note "  RESULT: FAIL"
        return 1
    fi
    note "  RESULT: PASS"
    return 0
}

run
exitrun
exit $?

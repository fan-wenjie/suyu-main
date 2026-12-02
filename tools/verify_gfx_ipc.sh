#!/usr/bin/env bash
# SPDX-FileCopyrightText: Copyright 2026 suyu Emulator Project
# SPDX-License-Identifier: GPL-3.0-or-later
#
# P3-C acceptance: run gfx_ipc_echo_server and gfx_ipc_echo_client as two real processes over
# GfxIpc::Channel, then assert that
#
#   1. the client received a byte-identical echo for every frame   -> "ECHO OK"
#   2. both processes mapped the same HostMemory backing           -> "SHM FORWARD OK"
#      and the server's write is visible in the client              -> "SHM REVERSE OK"
#   3. both sides reached their final marker                       -> "GFX_IPC ... PASS"
#
# Usage (Windows, Git Bash, from the repository root):
#   bash tools/verify_gfx_ipc.sh
#   FRAMES=200 bash tools/verify_gfx_ipc.sh            # quick smoke run
#   BUILD_DIR=E:/suyu-build bash tools/verify_gfx_ipc.sh
#
# Path convention on Windows:
#   * The build tree is E:/suyu-build by default (override with BUILD_DIR). Native "E:/..."
#     paths work unchanged in Git Bash, no /e/... translation is needed.
#   * CMake sets CMAKE_RUNTIME_OUTPUT_DIRECTORY to <build>/bin, so the executables are expected in
#     E:/suyu-build/bin. A multi-config generator (Visual Studio) appends the configuration name,
#     so bin/Debug, bin/Release, bin/RelWithDebInfo and bin/MinSizeRel are probed as well. Ninja
#     and make put both binaries directly into <build>/bin.
#   * Override BIN_DIR if the binaries live somewhere else entirely.
#
# Environment:
#   BUILD_DIR        build tree                                  (default: E:/suyu-build)
#   BIN_DIR          directory containing both executables        (default: probed under BUILD_DIR)
#   FRAMES           echo frames                                 (default: 10000)
#   SHARED_SIZE      shared backing size in bytes                (default: 2097152)
#   SERVER_TIMEOUT   seconds before a stuck server is killed     (default: 300)
#   CLIENT_TIMEOUT   seconds before a stuck client is killed     (default: 300)
#   USE_TIMEOUT      set to 0 to launch the two processes without timeout(1), for example when
#                    the local timeout implementation cannot launch native Windows binaries
#   LOG_DIR          where server.log and client.log are written (default: <tmp>/gfx_ipc_verify_$$)
#
# Exit status: 0 when every assertion passed, 1 on a failed assertion, 2 on a missing
# build directory or binary.

set -u
set -o pipefail

BUILD_DIR=${BUILD_DIR:-E:/suyu-build}
FRAMES=${FRAMES:-10000}
SHARED_SIZE=${SHARED_SIZE:-2097152}
SERVER_TIMEOUT=${SERVER_TIMEOUT:-300}
CLIENT_TIMEOUT=${CLIENT_TIMEOUT:-300}

# Unique channel name so parallel runs (or a stale server) cannot collide. The name charset is
# limited to [A-Za-z0-9_.-] by CreateChannel, and "$$" is numeric.
CHANNEL_NAME="gfx_echo_$$"

LOG_DIR=${LOG_DIR:-"${TMPDIR:-/tmp}/gfx_ipc_verify_$$"}
SERVER_LOG="$LOG_DIR/server.log"
CLIENT_LOG="$LOG_DIR/client.log"

SERVER_PID=

fail() {
    printf 'FAIL: %s\n' "$*" >&2
    exit 1
}

note() {
    printf '%s\n' "$*"
}

cleanup() {
    if [ -n "$SERVER_PID" ]; then
        kill "$SERVER_PID" 2>/dev/null || true
        wait "$SERVER_PID" 2>/dev/null || true
    fi
}
trap cleanup EXIT

print_logs() {
    note "--- server log ($SERVER_LOG) ---"
    sed -e 's/\r$//' "$SERVER_LOG" 2>/dev/null || true
    note "--- client log ($CLIENT_LOG) ---"
    sed -e 's/\r$//' "$CLIENT_LOG" 2>/dev/null || true
    note "--- end of logs (full files: $LOG_DIR) ---"
}

# --- preflight ------------------------------------------------------------------------------

if [ ! -d "$BUILD_DIR" ]; then
    fail "build directory '$BUILD_DIR' does not exist (configure/build the project, or set BUILD_DIR=...)"
fi

if [ -z "${BIN_DIR:-}" ]; then
    BIN_DIR="$BUILD_DIR/bin"
    [ -d "$BIN_DIR" ] || BIN_DIR="$BUILD_DIR"
fi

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

SERVER_BIN=$(find_binary gfx_ipc_echo_server) ||
    fail "gfx_ipc_echo_server not found under '$BIN_DIR' (build the gfx_ipc_echo_server target)"
CLIENT_BIN=$(find_binary gfx_ipc_echo_client) ||
    fail "gfx_ipc_echo_client not found under '$BIN_DIR' (build the gfx_ipc_echo_client target)"

mkdir -p "$LOG_DIR" || fail "cannot create log directory '$LOG_DIR'"

HAVE_TIMEOUT=0
if [ "${USE_TIMEOUT:-1}" -eq 1 ] && command -v timeout >/dev/null 2>&1; then
    HAVE_TIMEOUT=1
fi

note "build:   $BUILD_DIR"
note "server:  $SERVER_BIN"
note "client:  $CLIENT_BIN"
note "channel: $CHANNEL_NAME  frames: $FRAMES  shared: $SHARED_SIZE bytes"
note "logs:    $LOG_DIR"
note

# --- run both processes ---------------------------------------------------------------------

# The server is started first and blocks in CreateChannel() until the client connects. The client
# retries the connection for ~10 s internally, so no sleep is needed between the two launches.
if [ "$HAVE_TIMEOUT" -eq 1 ]; then
    timeout "$SERVER_TIMEOUT" "$SERVER_BIN" \
        --name "$CHANNEL_NAME" --frames "$FRAMES" --shared "$SHARED_SIZE" \
        >"$SERVER_LOG" 2>&1 &
else
    "$SERVER_BIN" \
        --name "$CHANNEL_NAME" --frames "$FRAMES" --shared "$SHARED_SIZE" \
        >"$SERVER_LOG" 2>&1 &
fi
SERVER_PID=$!

if [ "$HAVE_TIMEOUT" -eq 1 ]; then
    timeout "$CLIENT_TIMEOUT" "$CLIENT_BIN" \
        --name "$CHANNEL_NAME" --frames "$FRAMES" --shared "$SHARED_SIZE" \
        >"$CLIENT_LOG" 2>&1
    CLIENT_STATUS=$?
else
    "$CLIENT_BIN" \
        --name "$CHANNEL_NAME" --frames "$FRAMES" --shared "$SHARED_SIZE" \
        >"$CLIENT_LOG" 2>&1
    CLIENT_STATUS=$?
fi

# If the client failed before it ever connected, the server can still be parked in
# CreateChannel()/accept(). Stop it instead of waiting for the timeout.
if [ "$CLIENT_STATUS" -ne 0 ]; then
    kill "$SERVER_PID" 2>/dev/null || true
fi

wait "$SERVER_PID"
SERVER_STATUS=$?
SERVER_PID=

# --- assertions -----------------------------------------------------------------------------

if [ "$CLIENT_STATUS" -eq 124 ]; then
    print_logs
    fail "client timed out after ${CLIENT_TIMEOUT}s"
fi
if [ "$SERVER_STATUS" -eq 124 ]; then
    print_logs
    fail "server timed out after ${SERVER_TIMEOUT}s (client status $CLIENT_STATUS)"
fi
if [ "$CLIENT_STATUS" -ne 0 ]; then
    print_logs
    fail "client exited with status $CLIENT_STATUS"
fi
if [ "$SERVER_STATUS" -ne 0 ]; then
    print_logs
    fail "server exited with status $SERVER_STATUS"
fi

grep -q "ECHO OK frames=$FRAMES bytes=" "$CLIENT_LOG" ||
    { print_logs; fail "client log has no 'ECHO OK frames=$FRAMES bytes=' line"; }

grep -q "ECHO SERVER OK frames=$FRAMES bytes=" "$SERVER_LOG" ||
    { print_logs; fail "server log has no 'ECHO SERVER OK frames=$FRAMES bytes=' line"; }

# Shared-memory markers are checked on both sides: the client line proves the server reported the
# right value, the server line proves the import itself saw it.
grep -q "SHM FORWARD OK" "$SERVER_LOG" ||
    { print_logs; fail "server log has no 'SHM FORWARD OK' marker"; }
grep -q "SHM FORWARD OK" "$CLIENT_LOG" ||
    { print_logs; fail "client log has no 'SHM FORWARD OK' marker"; }
grep -q "SHM REVERSE OK" "$SERVER_LOG" ||
    { print_logs; fail "server log has no 'SHM REVERSE OK' marker"; }
grep -q "SHM REVERSE OK" "$CLIENT_LOG" ||
    { print_logs; fail "client log has no 'SHM REVERSE OK' marker"; }

grep -q "GFX_IPC SERVER PASS" "$SERVER_LOG" ||
    { print_logs; fail "server log has no 'GFX_IPC SERVER PASS' marker"; }
grep -q "GFX_IPC CLIENT PASS" "$CLIENT_LOG" ||
    { print_logs; fail "client log has no 'GFX_IPC CLIENT PASS' marker"; }

# --- summary --------------------------------------------------------------------------------

note "PASS: gfx_ipc loopback verified (frames=$FRAMES, shared=$SHARED_SIZE bytes)"
note
note "server:"
grep -E "ECHO SERVER OK|SHM (FORWARD|REVERSE) OK|GFX_IPC SERVER PASS" "$SERVER_LOG" | sed -e 's/^/  /' || true
note "client:"
grep -E "ECHO OK|SHM (FORWARD|REVERSE) OK|GFX_IPC CLIENT PASS" "$CLIENT_LOG" | sed -e 's/^/  /' || true
note
note "logs: $LOG_DIR"
exit 0

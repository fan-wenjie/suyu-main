#!/usr/bin/env bash
# SPDX-FileCopyrightText: Copyright 2026 suyu Emulator Project
# SPDX-License-Identifier: GPL-3.0-or-later
#
# P4-A acceptance for the standalone headless gfx process.
#
# This script checks the process skeleton, not the full emulator split:
#
#   1. suyu_gfx.exe starts with exactly the P4 command-line contract
#        --gfx-channel <name> --gfx-backing <decimal> --gfx-backing-size <bytes>
#        --gfx-virtual-size <bytes>
#   2. it publishes the channel (the backend proxy currently in the tree is the client half),
#      prints its startup markers, creates the headless GPU stack, receives a Shutdown frame
#      (method 0) and exits with status 0
#   3. the log contains no <Critical> line
#
# To keep the smoke test independent of a GPU driver, the process is started with
# SUYU_GFX_RENDERER=null (RendererNull) and SUYU_GFX_CHANNEL_ROLE=auto. It also uses
# --gfx-backing 0, which selects the private bring-up arena: the real backend passes an inherited
# host-memory HANDLE here. The SharedMemory import path itself is covered by
# tools/verify_gfx_ipc.sh.
#
# Usage (Windows, Git Bash, from the repository root):
#   bash tools/verify_gfx_process.sh
#   BUILD_DIR=E:/suyu-build bash tools/verify_gfx_process.sh
#   CONNECT_TIMEOUT_MS=30000 bash tools/verify_gfx_process.sh
#
# Path convention (same as tools/verify_gfx_ipc.sh):
#   * The build tree defaults to E:/suyu-build (override BUILD_DIR). Native "E:/..." paths work
#     unchanged in Git Bash.
#   * CMake puts runtimes in <build>/bin. Visual Studio appends the configuration name, so
#     bin/Debug, bin/Release, bin/RelWithDebInfo and bin/MinSizeRel are probed as well.
#   * Override BIN_DIR if suyu_gfx.exe lives somewhere else.
#
# Environment:
#   BUILD_DIR          build tree                                   (default: E:/suyu-build)
#   BIN_DIR            directory containing suyu_gfx.exe             (default: probed under BUILD_DIR)
#   POWERSHELL         PowerShell executable                         (default: powershell.exe)
#   CONNECT_TIMEOUT_MS timeout for the test client to reach the pipe (default: 15000)
#   LOG_DIR            where the process and client logs are written  (default: <build>/gfx_process_verify_$$)
#
# Exit status: 0 when every assertion passed, 1 on a failed assertion, 2 on a missing build
# directory/binary or PowerShell.

set -u
set -o pipefail

BUILD_DIR=${BUILD_DIR:-E:/suyu-build}
POWERSHELL=${POWERSHELL:-powershell.exe}
CONNECT_TIMEOUT_MS=${CONNECT_TIMEOUT_MS:-15000}

# Unique channel name so parallel runs cannot collide. CreateChannel prefixes "suyu_gfx_" and
# limits the name to [A-Za-z0-9_.-]{1,64}; "$$" is numeric.
CHANNEL_NAME="gfx_process_$$"

LOG_DIR=${LOG_DIR:-"$BUILD_DIR/gfx_process_verify_$$"}
GFX_LOG="$LOG_DIR/suyu_gfx.log"
CLIENT_LOG="$LOG_DIR/client.log"
PS1="$LOG_DIR/connect_shutdown.ps1"

GFX_PID=
GFX_STATUS=

fail() {
    printf 'FAIL: %s\n' "$*" >&2
    exit 1
}

note() {
    printf '%s\n' "$*"
}

cleanup() {
    if [ -n "${GFX_PID:-}" ]; then
        kill "$GFX_PID" 2>/dev/null || true
        wait "$GFX_PID" 2>/dev/null || true
        GFX_PID=
    fi
}
trap cleanup EXIT

print_logs() {
    note "--- suyu_gfx log ($GFX_LOG) ---"
    sed -e 's/\r$//' "$GFX_LOG" 2>/dev/null || true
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

GFX_BIN=$(find_binary suyu_gfx) ||
    fail "suyu_gfx not found under '$BIN_DIR' (build the suyu_gfx target)"

command -v "$POWERSHELL" >/dev/null 2>&1 ||
    fail "'$POWERSHELL' not found; this acceptance script needs PowerShell for the pipe peer"

mkdir -p "$LOG_DIR" || fail "cannot create log directory '$LOG_DIR'"

# PowerShell does not understand MSYS paths such as /tmp/...; convert when cygpath is available.
if command -v cygpath >/dev/null 2>&1; then
    PS1_WIN=$(cygpath -w "$PS1")
else
    PS1_WIN=$PS1
fi

cat > "$PS1" <<'PSEOF'
param(
    [Parameter(Mandatory = $true)][string]$ChannelName,
    [int]$TimeoutMs = 15000
)

$ErrorActionPreference = 'Stop'

# GfxIpc creates "\\.\pipe\suyu_gfx_<name>". NamedPipeClientStream takes the name without the
# "\\.\pipe\" prefix and the local server name ".".
$pipeName = 'suyu_gfx_' + $ChannelName
$pipe = [System.IO.Pipes.NamedPipeClientStream]::new(
    '.',
    $pipeName,
    [System.IO.Pipes.PipeDirection]::InOut)

try {
    $pipe.Connect($TimeoutMs)
    # FrameHeader { s32 method; u32 size; } = { 0, 0 }, little-endian on Windows x64/arm64.
    $shutdown = [byte[]](0, 0, 0, 0, 0, 0, 0, 0)
    $pipe.Write($shutdown, 0, $shutdown.Length)
    $pipe.Flush()
    # Give the peer time to read the frame before the handle closes.
    Start-Sleep -Milliseconds 250
    Write-Output 'CLIENT OK shutdown sent'
}
catch {
    [Console]::Error.WriteLine('client: ' + $_.Exception.Message)
    exit 1
}
finally {
    $pipe.Dispose()
}

exit 0
PSEOF

note "build:    $BUILD_DIR"
note "binary:   $GFX_BIN"
note "channel:  $CHANNEL_NAME"
note "logs:     $LOG_DIR"
note

# --- run ------------------------------------------------------------------------------------

# The gfx process publishes the server end (the backend proxy in the tree connects as a client).
# It binds the bring-up arena for --gfx-backing 0 and starts RendererNull, so no Vulkan driver is
# required for this smoke test.
SUYU_GFX_RENDERER=null SUYU_GFX_CHANNEL_ROLE=auto \
    "$GFX_BIN" \
    --gfx-channel "$CHANNEL_NAME" \
    --gfx-backing 0 \
    --gfx-backing-size 16777216 \
    --gfx-virtual-size 1073741824 \
    >"$GFX_LOG" 2>&1 &
GFX_PID=$!

# The test client retries until the process has created the pipe, then sends Shutdown.
"$POWERSHELL" -NoLogo -NoProfile -NonInteractive -ExecutionPolicy Bypass \
    -File "$PS1_WIN" -ChannelName "$CHANNEL_NAME" -TimeoutMs "$CONNECT_TIMEOUT_MS" \
    >"$CLIENT_LOG" 2>&1
CLIENT_STATUS=$?

if [ "$CLIENT_STATUS" -ne 0 ]; then
    kill "$GFX_PID" 2>/dev/null || true
fi

# Wait for the process to leave on its own; do not let a stuck process hang the suite.
GFX_TIMED_OUT=0
for _ in $(seq 1 100); do
    if ! kill -0 "$GFX_PID" 2>/dev/null; then
        break
    fi
    sleep 0.1
done
if kill -0 "$GFX_PID" 2>/dev/null; then
    GFX_TIMED_OUT=1
    kill "$GFX_PID" 2>/dev/null || true
fi

wait "$GFX_PID" 2>/dev/null
GFX_STATUS=$?
GFX_PID=

# --- assertions -----------------------------------------------------------------------------

if [ "$CLIENT_STATUS" -ne 0 ]; then
    print_logs
    fail "the test client could not connect to or write to the channel (status $CLIENT_STATUS)"
fi
if [ "$GFX_TIMED_OUT" -ne 0 ]; then
    print_logs
    fail "suyu_gfx did not exit within 10 s of the Shutdown frame"
fi
if [ "$GFX_STATUS" -ne 0 ]; then
    print_logs
    fail "suyu_gfx exited with status $GFX_STATUS (expected 0)"
fi

grep -q "SUYU_GFX STARTUP" "$GFX_LOG" ||
    { print_logs; fail "startup marker 'SUYU_GFX STARTUP' is missing"; }
grep -q "SUYU_GFX BACKING mode=local" "$GFX_LOG" ||
    { print_logs; fail "bring-up backing marker 'SUYU_GFX BACKING mode=local' is missing"; }

# The task contract says this process is the client, while the backend proxy currently in the
# tree is also a client; auto detection is expected to pick the server role in this test (there is
# no other server on the unique channel). Accept either role so the script stays useful after the
# backend is switched to the server side, but require the log to say which one was used.
if ! grep -q -e "SUYU_GFX CHANNEL role=server" -e "SUYU_GFX CHANNEL role=client" "$GFX_LOG"; then
    print_logs
    fail "channel role marker 'SUYU_GFX CHANNEL role=...' is missing"
fi

grep -q "SUYU_GFX GPU READY backend=null" "$GFX_LOG" ||
    { print_logs; fail "GPU startup marker 'SUYU_GFX GPU READY backend=null' is missing"; }
grep -q "SUYU_GFX SHUTDOWN" "$GFX_LOG" ||
    { print_logs; fail "shutdown marker 'SUYU_GFX SHUTDOWN' is missing"; }
grep -q "SUYU_GFX EXIT code=0" "$GFX_LOG" ||
    { print_logs; fail "clean exit marker 'SUYU_GFX EXIT code=0' is missing"; }
grep -q "CLIENT OK shutdown sent" "$CLIENT_LOG" ||
    { print_logs; fail "client did not report sending Shutdown"; }

if grep -q "<Critical>" "$GFX_LOG"; then
    print_logs
    fail "the suyu_gfx log contains a <Critical> line"
fi

# --- summary --------------------------------------------------------------------------------

note "PASS: headless suyu_gfx process verified"
note
note "  $(grep -m1 'SUYU_GFX STARTUP' "$GFX_LOG" | sed -e 's/\r$//')"
note "  $(grep -m1 'SUYU_GFX CHANNEL' "$GFX_LOG" | sed -e 's/\r$//')"
note "  $(grep -m1 'SUYU_GFX GPU READY' "$GFX_LOG" | sed -e 's/\r$//')"
note "  $(grep -m1 'SUYU_GFX SHUTDOWN' "$GFX_LOG" | sed -e 's/\r$//')"
note "  $(grep -m1 'SUYU_GFX EXIT' "$GFX_LOG" | sed -e 's/\r$//')"
note
note "logs: $LOG_DIR"
exit 0

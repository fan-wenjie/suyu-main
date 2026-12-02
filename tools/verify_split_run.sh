#!/usr/bin/env bash
# SPDX-FileCopyrightText: Copyright 2026 suyu Emulator Project
# SPDX-License-Identifier: GPL-3.0-or-later
#
# Single-process vs split-process (two-process GPU) A/B run.
#
# The split GPU path (SUYU_GFX_PROCESS=1) crashes the guest with PC=0 a few seconds after the
# game boots. The backend log alone cannot explain it, because every nvhost_gpu/nvhost_ctrl_gpu
# ioctl is executed in the frontend process. This script runs the emulator in both modes, keeps
# both logs and prints a side-by-side summary plus a diff of the nvdrv-related lines, so the
# divergence is visible without a full log diff.
#
# Usage (Windows, Git Bash):
#   bash tools/verify_split_run.sh single
#   bash tools/verify_split_run.sh split
#   bash tools/verify_split_run.sh both
#
# Environment:
#   BUILD      build tree                      (default: E:/suyu-build)
#   GAME       game file                       (default: the RichMan11 nsp under E:/suyu-data)
#   DURATION   seconds to run                  (default: 30)
#   OUT_DIR    where the captured logs go      (default: /tmp/split-run)
#
# Exit status: 0 when the run completed (even if the guest crashed - the crash is the finding),
# 1 when the emulator could not be started at all.

set -uo pipefail

BUILD=${BUILD:-E:/suyu-build}
GAME=${GAME:-"E:/suyu-data/0100ACB0187C0000 RichMan11 (US) 1.0.0(v0) (1).nsp"}
DURATION=${DURATION:-30}
OUT_DIR=${OUT_DIR:-/tmp/split-run}

BACKEND_LOG="$BUILD/bin/user/log/suyu_log.txt"
FRONTEND_LOG="$BUILD/bin/user/log/suyu_gfx_log.txt"
# The emulator writes its log next to the user directory configured for this build; probe both.
LOG_CANDIDATES=(
    "$BUILD/bin/user/log/suyu_log.txt"
    "E:/suyu-data/user/log/suyu_log.txt"
)

mkdir -p "$OUT_DIR"

find_log() {
    # $1 = basename. Prints the first existing path.
    for d in "$BUILD/bin/user/log" "E:/suyu-data/user/log"; do
        if [ -f "$d/$1" ]; then
            echo "$d/$1"
            return 0
        fi
    done
    echo ""
}

run_mode() {
    local mode="$1"
    local dur="$2"
    local tag="$OUT_DIR/$mode"

    echo "================ $mode 模式 ================"
    taskkill //F //IM suyu.exe >/dev/null 2>&1
    taskkill //F //IM suyu_gfx.exe >/dev/null 2>&1
    sleep 1

    # Remove every stale log so nothing from a previous run leaks into this one.
    for d in "$BUILD/bin/user/log" "E:/suyu-data/user/log"; do
        rm -f "$d/suyu_log.txt" "$d/suyu_gfx_log.txt" 2>/dev/null
    done

    if [ "$mode" = "split" ]; then
        export SUYU_GFX_PROCESS=1
    else
        unset SUYU_GFX_PROCESS
    fi

    ( cd "$BUILD/bin" && timeout "$dur" ./suyu.exe "$GAME" >/dev/null 2>&1 )
    echo "exit=$?   (124 = 跑满时长；139/3221225477 = 崩溃)"

    local blog flog
    blog=$(find_log suyu_log.txt)
    flog=$(find_log suyu_gfx_log.txt)

    if [ -n "$blog" ]; then
        cp -f "$blog" "$tag-backend.log" 2>/dev/null
    fi
    if [ -n "$flog" ]; then
        cp -f "$flog" "$tag-frontend.log" 2>/dev/null
    fi

    echo "--- 后端日志 ($blog) ---"
    if [ -n "$blog" ]; then
        echo "行数=$(wc -l < "$blog")  Critical=$(grep -cE '<Critical>' "$blog")  Error=$(grep -cE '<Error>' "$blog")"
        echo "  [崩溃点] $(grep -a -E 'Cannot execute instruction|Backtrace @ PC|PC=0' "$blog" | head -3)"
        echo "  [nvdrv]  $(grep -ac 'NVDRV\|nvdrv\|nvhost' "$blog") 行"
    else
        echo "  (缺失)"
    fi

    echo "--- 前端日志 ($flog) ---"
    if [ -n "$flog" ]; then
        echo "行数=$(wc -l < "$flog")  Critical=$(grep -cE '<Critical>' "$flog")  Error=$(grep -cE '<Error>' "$flog")"
        echo "  [nvdrv]  $(grep -ac 'NVDRV\|nvdrv\|nvhost' "$flog") 行"
    else
        echo "  (缺失 —— 前端日志未落盘，见任务 D1)"
    fi
    echo
}

summarize() {
    local b="$OUT_DIR/single-backend.log"
    local s="$OUT_DIR/split-backend.log"
    local sf="$OUT_DIR/split-frontend.log"

    if [ ! -f "$b" ] || [ ! -f "$s" ]; then
        echo "(缺少对照日志，跳过 diff)"
        return 0
    fi

    # The nvdrv ioctl trail is what diverges: extract it, strip timestamps, sort-free compare.
    local key='nvdrv_interface|nvhost_gpu|nvhost_ctrl_gpu|nvhost_as_gpu|nvmap|NVDRV'
    grep -aE "$key" "$b" | sed -E 's/^\[[^]]*\]//' > "$OUT_DIR/single.nvdrv.txt"
    {
        grep -aE "$key" "$s" 2>/dev/null
        [ -f "$sf" ] && grep -aE "$key" "$sf" 2>/dev/null
    } | sed -E 's/^\[[^]]*\]//' > "$OUT_DIR/split.nvdrv.txt"

    echo "================ nvdrv 行为对照 ================"
    echo "单进程 nvdrv 行数: $(wc -l < "$OUT_DIR/single.nvdrv.txt")"
    echo "双进程 nvdrv 行数: $(wc -l < "$OUT_DIR/split.nvdrv.txt")"
    echo
    echo "--- 仅在单进程出现（双进程缺失）---"
    comm -23 <(sort -u "$OUT_DIR/single.nvdrv.txt") <(sort -u "$OUT_DIR/split.nvdrv.txt") | head -40
    echo
    echo "--- 仅在双进程出现 ---"
    comm -13 <(sort -u "$OUT_DIR/single.nvdrv.txt") <(sort -u "$OUT_DIR/split.nvdrv.txt") | head -40
}

case "${1:-both}" in
    single) run_mode single "$DURATION" ;;
    split)  run_mode split  "$DURATION" ;;
    both)
        run_mode single "$DURATION"
        run_mode split  "$DURATION"
        summarize
        ;;
    *) echo "用法: $0 [single|split|both]"; exit 1 ;;
esac
exit 0

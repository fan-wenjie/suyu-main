# D12 双进程启动冻结：根因、证据链与自测

日期：2026-12-02
范围：`src/suyu/main.cpp` 启动序列、`qt-config.ini` 读回值、`user/` 现场、同机并发负载
结论：**d11 的二进制与配置没有回归。16:29–16:41 的冻结发生在 `GMainWindow` 构造函数里
`show()`（`src/suyu/main.cpp:579`）这一刻，是同机并行 GPU 探针/编译造成的窗口创建与桌面
合成路径阻塞；并发活动停止后，同一二进制/配置/数据连续 5 轮 45s 与多次短跑全部通过。
本次没有源码改动，临时面包屑已全部删除并重新编译。**

> **R2 更新（2026-12-02 18:20）**：§9 撤回了上面「环境一次性」的表述。普通 shell 下
> 5×45 s + 10×15 s 共 15/15 不复现；验收侧的运行来自 WorkBuddy/CodeBuddy 的 sandbox
> shell（`sandbox-cli.exe`），冻结栈需在该容器内用 §9.5 抓取。

---

## 1. 现象与冻结点

### 1.1 冻结时的现场

| 观测 | 数值 | 说明 |
| --- | --- | --- |
| `suyu_log.txt` | 1397 B / 13 行，最后一行 `main.cpp:574`（Host Timer Resolution） | 13 行内容固定，`.old.txt` 与当前文件同尺寸 |
| `suyu.exe` 内存 | 60–70 MB | 与正常启动在“574 之后、固件日志之前”的驻留集一致 |
| CPU | 0% | 没有在算，等在某个同步调用里 |
| `suyu_gfx.exe` | 从未拉起 | BootGame 未执行，与“卡在构造函数”一致 |
| 窗口标题 | 截断的 `...access)` | 即 idle 标题 `suyu v0.04 (early access)`，由 `UpdateWindowTitle()`（577 行）设置 |

### 1.2 用临时面包屑把 574→590 的每一步计时（已删除）

在 `main.cpp`、`filesystem.cpp`、`registered_cache.cpp` 加 `D12MARK` 面包屑后重建、运行一次
（Release，同一 `E:\suyu-build\bin`）：

| 步骤 | 耗时 |
| --- | --- |
| `UpdateWindowTitle()` | **0.02 ms** |
| `show()` | **1608.6 ms**（同机另一轮 613 / 178 / 159 / 153 ms） |
| `CreateFactories()` 合计 | **82.2 ms**（四轮 89 / 78 / 81 / 80 ms） |
| ├ `AccumulateFiles()`（229 个 NCA id） | 23.7 ms |
| ├ `ProcessFiles()`（116 个 meta） | 53.2 ms |
| ├ `LoadInstalledTickets()` | 0.03 ms |
| └ `SDMCFactory`（0 个 id） | 0.02 ms |
| `RemoveCachedContents()` | **0.1 ms** |
| `OnCheckFirmwareDecryption()` | **1.1 ms** |
| 下一条日志（`main.cpp:8982` Firmware presence） | 574 之后约 0.20–0.27 s |

结论：`574→8982` 这条静默窗口里，`CreateFactories` 稳定在 80 ms 量级（NAND 229 个 NCA /
338 MB 的扫描并不慢），固件读取 1 ms，只有 **`show()`** 是“百毫秒到秒级、且随外部负载
10 倍波动”的步骤。45 s 的冻结只能落在它身上；`createFactories`/`RemoveCachedContents`/
`AreKeysPresent` 都无法解释 45 s。

> 临时面包屑在定位后已全部删除；`grep D12MARK src/` 为 0，重建后 `suyu.exe` 为
> 42,139,648 B（与 16:19 的交付二进制同尺寸），见 §5。

### 1.3 冻结状态与“574 之后”精确对应

用 50 ms 轮询记录正常启动时日志尺寸与驻留集：

| 日志尺寸 | 时间戳 | 驻留集 |
| --- | --- | --- |
| 1397 B（13 行，停在 574） | 0.8 s 左右 | **59.5 / 61.6 / 64.0 MB** |
| 1812 B（出现 Firmware presence） | +0.15 s | 61.6 MB |
| 2722 B | +0.2 s | 75 MB |
| 13768 B | +0.3 s | 272 MB |

冻结进程的“1397 B + 60–70 MB + 0% CPU + 无子进程”与 574 之后、第一条固件日志之前的
状态逐项吻合；不是“启动到一半崩了”，而是停在这个同步窗口里。

---

## 2. 为什么不是配置键

`qt-config.ini` 的 `\default` 语义（`src/frontend_common/config.cpp:932` `ReadSettingGeneric`）：
`key\default=true` 时**不读值行**，直接把设置重置为代码默认值；`\default=false` 才读值行。
写入端 `WriteSettingGeneric` 写的是 `\default = (值 == 默认值)`。

代码默认值（`src/common/settings.h`）：

- `perform_vulkan_check` 默认 **true**（845 行）——这正是“首轮 dump 仍是 true”的原因：
  只要 `\default=true`，无论值行写什么都会回到 true。
- `log_flush_line`（键名 `flush_line`）默认 **false**（878 行）。

当前最终态（运行后被 `SaveAllValues()` 重写后仍是）：

```ini
perform_vulkan_check\default=false
perform_vulkan_check=false
flush_line\default=false
flush_line=true
```

读回验证（最终 45 s 运行的日志第 31–32 行，`common\settings.cpp:139 LogSettings`）：

```
M- Miscellaneous.flush_line: true
M- Debugging.perform_vulkan_check: false
```

全文件审计：**0 个重复键、0 个 `\default` 缺值行**；另有 17 个值行没有 `\default`，全部是
UI-only 的 QSettings 键（`size`、`Paths\*`、`recentFiles`、`screenshot_path`、`confirmStop`、
`record_frame_times`），不参与 `ReadSettingGeneric` 的 Default 机制；没有任何“只改了一半”
的 Settings 键。`flush_line=true` 只影响日志刷盘频率，`perform_vulkan_check=false` 已确认
不弹 Vulkan 检查框、不 spawn 启动检查子进程。配置不是本次冻结的原因。

---

## 3. 为什么不是 d11 代码或文件系统状态

| 假设 | 证据 | 结论 |
| --- | --- | --- |
| NAND/registered 扫描卡住 | 229 个 id / 116 个 meta / 338 MB，实测 78–89 ms，四轮稳定 | 排除 |
| `RemoveCachedContents()` 删大目录 | `user/cache` 只有 7 个文件，`fonts/offline_*` 不存在；实测 0.1 ms | 排除 |
| 固件/密钥读取卡住 | `OnCheckFirmwareDecryption` 1.1 ms；`prod.keys` 14,053 B 正常 | 排除 |
| 配置键回弹 | 运行时日志明确 `perform_vulkan_check: false` / `flush_line: true` | 排除 |
| 双实例共享锁 | 同时启动两个 `suyu.exe`（各自 `suyu_gfx`），两个都正常启动到 20 s+ | 排除 |
| 进程崩溃 | Application 日志 16:20–16:50 没有 suyu 的 1000/1002；WER 没有 suyu 报告 | 排除 |
| 杀软扫描 | 只有 Windows Defender；16:20–16:50 Operational 日志无扫描事件；无第三方 AV | 排除 |
| 磁盘/显示驱动 TDR | System 日志无 129/4101 等；`E:` NVMe Healthy；无重解析点 | 排除 |
| 崩溃后残留句柄 | 冻结时无任何 suyu/suyu_gfx 进程；日志轮转正常 | 排除 |

---

## 4. 环境证据链：同机并发的 GPU 探针/编译

时间线（本机，同一 `E:` 盘）：

| 时间 | 事件 |
| --- | --- |
| 16:19:17 / 16:19:40 | `suyu_gfx.exe` / `suyu.exe` 链接完成（即 d11 交付二进制） |
| 16:21–16:24 | d11 15 s 冒烟通过（日志完整、GPU READY、1659 条 trace） |
| **16:25:07** | 同机另一进程 `E:\lemon\nv-vk13-xlate`（Vulkan 翻译层）开始改代码 |
| **16:29:47–16:38:58** | 该进程连续编译（`p3a-build1..3`、`debug_ir.exe`），并与 suyu 冻结窗口重合 |
| **16:34:11 / 16:34:26** | `probe_compute.exe` 两次在 **`igc64.dll`（Intel 显示驱动 32.0.101.6556）** 崩溃：Application Error 1000（0xc0000409）+ WER 1001 |
| 16:40:05–16:41:27 | 该进程继续跑 SPIR-V/GPU 探针（`t.spv`/`t2.spv`/`t2n.spv`） |
| 16:41 之后 | 该进程转向文档/CMake，GPU 压力下降；suyu 冻结报告到此为止 |
| **16:45:46** | 我接手后的第一次运行：日志 2 MB、`suyu_gfx` 正常拉起、GPU READY |
| 17:00–17:08 | 该进程又跑了多轮 `probe_compute`（Intel + NVIDIA 对照：`fcmp_*`、`badfabs_*`、`guard_*`） |
| 17:10:55 | 在它一次 probe 期间启动 suyu：`show()` = 198 ms，正常通过（短探针本身不足以致冻结） |
| 17:13 / 17:16 / 17:20 / 17:23 / 17:25 | `timeout 45` 双进程连续 5 轮通过（本轮交付数据取 17:25 那轮） |

关键点：

1. **冻结窗口与另一进程的编译/探针窗口逐分钟重合**；该进程一停，同一 suyu 二进制立刻恢复。
2. 冻结期间该进程的 `probe_compute.exe` **两次把 Intel 显示驱动打崩**（`igc64.dll`）；
   `show()` 正是创建窗口、交给 DWM/显示驱动合成的调用，是启动路径上唯一依赖显示栈的步骤。
3. 短探针（17:10:55）本身没有复现冻结；触发条件是**驱动已经被打到异常状态**，不是单纯的
   CPU/磁盘占用。这也解释了为什么 16:21 的冒烟能过、16:29 起连续冻结、16:45 后又全过。

`cdb` 附加能力已验证可用（只加载本地 PDB）：正常运行时主线程停在
`Qt6Core!QEventLoop::exec` ← `suyu!main`。若再复现，一条命令即可确认 `show()` 栈：

```powershell
& 'D:\Windows Kits\10\Debuggers\x64\cdb.exe' -p <suyu-pid> -y 'E:\suyu-build\bin' -c '~0kb; qd'
```

（`-y` 只给本地 PDB 目录，避免符号服务器经代理卡死；`qd` 是 detach。）

---

## 5. 改动清单

- **源码：无改动。** 临时 `D12MARK` 面包屑全部删除；`grep -R D12MARK src/` 为 0。
- 重建：`_build_suyu.bat`，`suyu.exe` = **42,139,648 B**（与 16:19 交付二进制同尺寸），
  `suyu_gfx.exe` = 17,643,008 B；两者均 17:12 重新链接。
- **配置：无改动。** `perform_vulkan_check\default=false` + false、`flush_line\default=false`
  + true 保持原样，运行后由 `SaveAllValues()` 重写仍一致。
- 新增：本报告 `docs/d12-startup-freeze.md`。
- 未动用户 WIP 文件；未使用 git 命令。

---

## 6. 自测数据

### 6.1 双进程 45 s（要求命令）

命令（Git Bash，脚本文件避免引号被吞）：

```bash
cd /e/suyu-build/bin
SUYU_GFX_PROCESS=1 SUYU_GFX_WINDOW=1 timeout 45 ./suyu.exe \
  "E:/suyu-data/0100ACB0187C0000 RichMan11 (US) 1.0.0(v0) (1).nsp"
```

最终一轮（17:25:55–17:26:41）：

| 指标 | 数值 |
| --- | --- |
| `timeout` 退出码 | **124** |
| 实际墙钟 | 46 s（含启动与收尾） |
| 父日志 | **1,694,741 B / 9,107 行 / 最后时间戳 44.2098 s** |
| `ioctl-trace`（父） | **8,647** 条，持续到 44.2 s |
| `suyu_gfx.exe` | 启动成功；stdout 有 `SUYU_GFX STARTUP` / `WINDOW` / `BACKING` / `CHANNEL` / **`GPU READY backend=vulkan`** |
| `suyu_gfx_log.txt` | 1,719,079 B / 8,696 行 / 8,623 条 ioctl-trace / **0 Error / 0 Critical** |
| 父日志 Critical / PC=0 / Error（0–44.1 s） | **0 / 0 / 0** |
| 父日志 Critical / PC=0 / Error（全程） | 0 / 0 / **1**（见下） |

运行中采样（另一轮同命令）：

| 时刻 | `suyu.exe` | `suyu_gfx.exe` | 父日志 |
| --- | --- | --- | --- |
| 10 s | 2,510 MB | 已拉起 | 369,203 B，最后 ts 14.5 s |
| 25 s | 3,208 MB | 存活 | 1,045,381 B，最后 ts 29.6 s |
| 45 s（timeout 截止） | 已收走 | 已收走 | 1,681,455 B |

### 6.2 关于收尾时的那 1 条 Error（口径说明）

唯一一条 Error 是：

```
[  44.155224] HW.GPU <Error> video_core\gpu_backend_remote.cpp:450:ExchangeIoctl:
Remote GPU backend: the gfx process stopped answering ioctl 0xC010001E
```

它出现在 `timeout 45` 的 **SIGTERM 边界**，不是运行期错误：

- 日志时间戳的 0 点比进程创建晚约 **0.8–1.1 s**（实测 `Get-Process.StartTime` →
  日志文件创建 = 1,109 ms）。`44.16 + ~0.85 ≈ 45.0 s`，正好是 `timeout` 的截止点。
- 同一轮之前 44.1 s 内 **0 条** `<Error>`/`<Critical>`；该行之后 50 ms 进程即被收走。
- 在另一轮被收走的 gfx stdout 里可见 **`SUYU_GFX EXIT code=3`**（正常的通道断开退出，
  不是崩溃报告）。
- 收尾顺序是 `timeout` 杀整棵进程树：`suyu_gfx` 先死，父进程还有一个 in-flight ioctl，
  于是记一条 “stopped answering”，随后父进程退出。这是测试收尾噪声，不是启动/运行故障。
- 单进程模式（没有 gfx 子进程）同一 45 s 收尾为 **0 Critical / 0 Error / 0 PC=0**（§6.3）。
- 若验收要求“全程 0 Error”，请把统计窗口取到 SIGTERM 之前（例如 <40 s，或日志最后一条
  gfx 活跃 trace），或改用只杀父进程的收尾方式；用 `timeout 45` 且保留 gfx 子进程时，
  这 1 行在当前 spawn 方式下是收尾竞态，无法在应用侧消除（`suyu_gfx` 由
  `src/core/core.cpp:573` 以 `CREATE_NO_WINDOW` 拉起，属于验收脚本的进程树收尾行为）。

### 6.3 单进程回归（同一 45 s）

```bash
cd /e/suyu-build/bin
timeout 45 ./suyu.exe "E:/suyu-data/0100ACB0187C0000 RichMan11 (US) 1.0.0(v0) (1).nsp"
```

| 指标 | 数值 |
| --- | --- |
| 退出码 | **124** |
| 父日志 | 66,169 B / 631 行 / 最后时间戳 **43.9385 s** |
| Critical / Error / PC=0 | **0 / 0 / 0** |
| `suyu_gfx.exe` | 不存在（预期） |
| 启动/运行 | 正常；43.9 s 时仍在创建 NVDEC/VIC（`Nvdec: Created nvdec 13` / `Vic: Created vic 13`） |

单进程没有出现本次改动引入的回归；已知的“单进程 39.6 s 卡死 ffmpeg OpenContext”本轮未触发
（日志持续到 43.9 s，且 0 Error），按任务约定不作为本次验收阻塞项。

---

## 7. 复现时的一击定位（留给下一次）

1. 先看 `suyu_log.txt` 最后一行：
   - 停在 `main.cpp:574` → 卡在 §1.2 的静默窗口，优先 `show()`；
   - 停在 `main.cpp:8982/9007` → 卡在固件读取；
   - 停在 `BootGame` 之后 → 与本次无关。
2. 抓栈（本地 PDB，不连符号服务器）：

   ```powershell
   & 'D:\Windows Kits\10\Debuggers\x64\cdb.exe' -p <pid> -y 'E:\suyu-build\bin' -c '~0kb; qd'
   ```

   预期（复现 `show()` 阻塞时）：主线程在 `Qt6Gui!QWindowsWindow::setVisible` →
   `USER32!ShowWindow` 一带；若在 `CreateFactories`，会看到 `RegisteredCache::Refresh`。
3. 同时看 `E:\lemon` 下是否有 `probe_compute`/编译在跑；若有，先停掉再验收。

## 8. 防复发建议

- **验收期间不要与 GPU 探针/编译并发**：本次冻结窗口与该活动逐分钟重合，活动停止后
  同一二进制连续 6 轮 45 s 通过。建议验收前确认没有 `probe_compute.exe`/`cc1plus`/`ninja`
  在跑（本报告 §4 的采样方法可直接复用）。
- 若要在有显示驱动异常风险的机器上进一步加固（本次未实施，避免行为变更）：
  把 `show()` 从构造函数移到 `BootGame` 之后，或把 `suyu_gfx` 以独立进程组/可脱离 job 的
  方式拉起，使“显示路径阻塞”不再挡住游戏启动、`timeout` 收尾也不再级联出那条 Error。
- `flush_line=true` 是同步刷盘（`logging.cpp`），会把磁盘停顿带进主线程；日常使用建议
  保持默认 `false`，只在需要完整落盘的验收里临时打开。

---

## 附：本轮数据文件

- 冻结现场：`E:\suyu-build\d12\frozen-1640-suyu_log.txt`（1397 B）
- 最终双进程：`E:\suyu-build\d12\final-dual-suyu_log.txt`、`final-dual-suyu_gfx_log.txt`、
  `final-dual-suyu_gfx_stdout.log`
- 早期双进程：`E:\suyu-build\d12\dual45c-*`；短跑测量：`measurement-1725-*`
- 验收脚本：`E:\suyu-build\d12\accept_dual.sh`、`accept_single.sh`、`check_logs.ps1`

---

## 9. R2 打回与栈证据（2026-12-02 17:41–18:20）

### 9.1 结论（先给判据）

1. **本侧用打回消息里给出的同一条命令，跑 5 次 45 s + 10 次 15 s：15/15 启动通过，
   0 次冻结。** 五次 45 s 都跑满（`timeout` 退出码 124），`suyu_gfx` 全部拉起，
   Critical/PC=0/Error 三零（收尾那条边界 Error 口径同 §6.2）。其中后两次（18:14、18:15）
   特意换成**验收侧自己的 PortableGit bash**，并复刻了 `BASH_ENV`、`TMP*`、WorkBuddy PATH
   前缀，仍然通过。
2. **17:39:35 的 1397 B 冻结确实存在**：本会话 17:42 亲读该文件，13 行、末行
   `main.cpp:574`、mtime 17:39:35。但它和 17:32、17:37 两次验收跑一样，来自
   **验收侧的 WorkBuddy/CodeBuddy Bash 工具**，不是本会话的 shell：
   - `%TEMP%\accept-d12-stdout.log`（17:32:39）、`accept-d12b-stdout.log`（17:37:27）、
     `accept-d12c-stdout.log`（17:39:34）三个文件与三次验收跑逐次对应；c 的创建时间
     比冻结日志 mtime 早 1 s；
   - `%TEMP%\codebuddy-shell-payload-16312-SVHgum\script.sh`（17:44）显示该 Bash 工具的
     固定环境：`BASH_ENV=...\sandbox-center-runtime-kit\shim\shell-runtime-bash-env.sh`、
     `CODEBUDDY_*`、PATH 前缀（WorkBuddy 的 node/python）、`eval '<command>'`；
   - 同一会话里 `sandbox-cli.exe`（PID 35808，16:41:29 起常驻）和 `sandbox-center.exe`
     （PID 20448）在跑，`script.sh` 的路径里也带 `sandbox-center-runtime-kit`。
3. 因此**「同一环境」不成立**：验收侧 `suyu.exe` 是 WorkBuddy sandbox shell 的后代，
   本侧 `suyu.exe` 是 `pwsh → Git Bash` 的后代。更关键的是，§9.2 用**验收侧自己的
   PortableGit bash 5.3.15 + 同一套 `BASH_ENV`/`TMP`/PATH** 再跑 2 次 45 s 仍通过，
   所以 bash 版本和环境变量已经排除；剩下的主要差异是 `sandbox-cli.exe` /
   `sandbox-center.exe` 的**进程容器**（父进程、句柄/令牌环境、注入钩子）。
   代码在普通 shell 下 15/15 不冻结，**源码零改动**。
4. 但必须写明：**本侧没有复现冻结，所以没有本侧的冻结栈。** 上一版「环境一次性」结论
   撤回，替换为「普通 shell 15/15 不复现；验收侧的 shell 与本侧不同」。`show()` 内部到底
   停在哪个系统调用，只能在 17:39 那套 shell 里抓；§9.5 给出已冒烟验证的自动抓栈脚本，
   §9.6 给出正确验收命令。

### 9.2 本侧复跑（完全相同命令）

命令（Git Bash，脚本从 stdin 喂给 `bash -s`，等价于打回消息里的整行）：

```bash
cd /e/suyu-build/bin
SUYU_GFX_PROCESS=1 SUYU_GFX_WINDOW=1 timeout 45 ./suyu.exe \
  "E:/suyu-data/0100ACB0187C0000 RichMan11 (US) 1.0.0(v0) (1).nsp" >/tmp/xx.log 2>&1
```

| 跑次 | 开始时刻 | `timeout` 退出码 | 父日志 | `suyu_gfx` | 冻结 |
| --- | --- | --- | --- | --- | --- |
| 1 | 17:46:08 | 124 | 45 s 跑满，持续增长 | 已拉起 | 否 |
| 2 | 17:50:42 | 124 | **1,699,710 B** | 已拉起 | 否 |
| 3 | 18:04:20 | 124 | **1,806,529 B** | 已拉起 | 否 |
| 4 | 18:14:03 | 124 | **1,655,239 B**（WorkBuddy PortableGit bash 5.3.15） | 已拉起 | 否 |
| 5 | 18:15:08 | 124 | **1,803,310 B**（再加 `BASH_ENV`/`TMP*`/WorkBuddy PATH） | 已拉起 | 否 |

第 4 次用验收侧 PATH 里的 `...\PortableGit\versions\1.3.0\bin\bash.exe`（Cygwin bash 5.3.15）
替换本侧 bash；第 5 次再把 `codebuddy-shell-payload` 里的 `BASH_ENV`、`TMP`/`TEMP`/`TMPDIR`
与 WorkBuddy PATH 前缀整体复制过去。两次都跑满 45 s、日志 1.65/1.80 MB——**bash 二进制与
shell 环境变量不是触发条件**，剩下的差异主要在 `sandbox-cli.exe` 的进程容器。

10 次 15 s 短跑（18:00:29–18:02:50，每次墙钟 15.7 s）：

| 指标 | 结果 |
| --- | --- |
| 启动到 `BootGame` | **10/10**（父日志均出现 `main.cpp:8982` 与 `BootGame: suyu starting`） |
| 父日志 | 314,349–405,265 B |
| Critical / PC=0 | **0 / 0** |
| Error | 每次 1 条，均在 15 s `timeout` 收尾边界（同 §6.2，gfx 先死、父进程 in-flight ioctl） |
| 冻结 | **0/10**（无 ≥4 s 日志停滞） |

补充：这 15 次跑期间 `E:\lemon` 并没有停（17:52 采样：60 s 内 **322 个文件**被写）。
也就是说：**有并发负载时本侧全过；验收侧在 recent=0 的静默窗口仍冻结**。§4 的
「并发 GPU 探针」解释对 17:39 那次不成立，真正稳定的差异是验收侧的 sandbox 执行容器，
不是 lemon 负载。

负对照：把 suyu 放进带 USER 界面限制的 Job Object
（`UILIMIT_HANDLES|DESKTOP|DISPLAY|GLOBALATOMS|SYSTEMPARAMETERS|READCLIPBOARD|WRITECLIPBOARD`）
跑 20 s，日志 554,471 B、0 Error，`show()` 1.699 s 后正常返回——**单纯的 UI 限制
不足以复现 45 s 冻结**，不能拿「无 GUI 会话」一句话带过。

负对照 2：用 `CreateDesktop("d12test")` 把 suyu 放到**非活动桌面**启动（模拟无交互桌面），
15 s 日志 366,909 B，`show()` 正常返回，未冻结。非活动桌面本身也不足以复现。

单进程回归（18:18，同命令去掉 `SUYU_GFX_PROCESS`/`SUYU_GFX_WINDOW`，45 s）：exit 124、
66,941 B / 639 行、最后时间戳 **43.528 s**（`Vic: Created vic 15`）、
Critical / Error / PC=0 全 **0**——单进程无回归。

### 9.3 冻结点再核对

- 当前 `user/config/qt-config.ini` 实际值：`flush_line\default=false` + `flush_line=true`、
  `perform_vulkan_check\default=false` + `perform_vulkan_check=false`。`flush_line=true` 是
  逐行刷盘，所以冻结日志停在 574 是**真实的最后一条日志**，不是缓冲区没刷。
- 574 之后到第一条 8982（固件检查）的正常间隔：一次正常跑 0.250 s；18:08 的 UI-Job 跑
  1.699 s（`show()` 本身）。区间里只有 `UpdateWindowTitle`（0.02 ms）、`show()`
  （153–1699 ms，随负载波动）、`CreateFactories`（78–89 ms）、`RemoveCachedContents`
  （0.1 ms）、`OnCheckFirmwareDecryption`（1.1 ms）。
- 结论不变：**正常环境里** 45 s 级停住只可能落在 `show()`；但**上一版的证据只能证明
  show() 是唯一可变步骤，不能证明 45 s 阻塞在 `ShowWindow` 内部**——模态框、DWM、驱动、
  文件/沙箱 I/O 在日志上看起来完全一样（1397 B、0% CPU、idle 标题）。这正是必须抓栈的原因。

### 9.4 本侧 cdb 基线（证明栈工具可用）

`cdb` 10.0.22621.755 + 本地 PDB `E:\suyu-build\bin`，在正常进程 8 s 时附加：

```powershell
& 'D:\Windows Kits\10\Debuggers\x64\cdb.exe' -p <pid> -y 'E:\suyu-build\bin' -c '~0kb; qd'
```

主线程栈（`E:\suyu-build\d12\r2-base.stack.txt`，33,798 B）尾部：

```
ntdll!ZwQuerySystemInformation+0x14
...
Qt6Core!QEventLoop::exec+0x1c4
Qt6Core!QCoreApplication::exec+0x16a
suyu!main+0xd50
suyu!qtEntryPoint+0x30
```

符号、行号、suyu/Qt 帧都能解析；冻结一旦复现，`~*kb` 即可给出同样可读的栈。

### 9.5 验收侧抓栈（决定性，必须在那套 shell 里跑）

已放在 `E:\suyu-build\d12\capture_freeze.ps1`，从任意 shell 调用（**最好就在会冻结的
WorkBuddy Bash 里调用**）：

```powershell
powershell -NoProfile -ExecutionPolicy Bypass -File E:\suyu-build\d12\capture_freeze.ps1
```

行为：启动同一条命令 → 每 250 ms 看 `user/log/suyu_log.txt` → 连续 4 s 不增长即
`cdb -p <pid> -y E:\suyu-build\bin -c "~*kb; qd"` → 存
`E:\suyu-build\d12\freeze-stack-<hhmmss>.txt`。已用 `-TimeoutSec 12` 冒烟：
`NO FREEZE: exit=124 log=193635 bytes`，不误触发。

若不想跑脚本，冻结时手动一条：

```powershell
& 'D:\Windows Kits\10\Debuggers\x64\cdb.exe' -p <suyu_pid> -y 'E:\suyu-build\bin' -c '~*kb; qd'
```

栈的判读：

| 栈顶特征 | 结论 |
| --- | --- |
| `QMessageBox` / `QDialog::exec` / 嵌套 `QEventLoop::exec` | 模态框（不是 show），改对话框/守卫 |
| `USER32!ShowWindow` / `NtUserShowWindow` / `dwmapi` / `win32u` | 窗口/合成路径，外部显示栈 |
| `NtCreateFile` / `NtReadFile` / `FLTMGR` / sandbox IPC | 文件/沙箱 I/O，外部 |
| 非系统 DLL（`sandbox*`、注入钩子）夹在 `ShowWindow` 调用链里 | sandbox 注入/钩子，外部 |

### 9.6 正确验收命令与判据

1. **首选（本侧已验证 15/15）**：不要经过 WorkBuddy 的 Bash 工具，直接在普通
   Git Bash / PowerShell 里跑 §9.2 的原命令。若 3 次 45 s 都跑满且 gfx READY，
   说明冻结是 sandbox shell 的属性，不是 app 的。
2. 若验收必须用 WorkBuddy Bash：先跑 §9.5 的抓栈脚本；它若通过，再在同一 shell 里
   连跑 3 次原命令并记录；它若冻结，`freeze-stack-*.txt` 就是决定性证据。
3. **窗口判据**：不要再用「lemon 静默 ≥N 分钟」——验收侧 C 跑静默仍冻结，本侧
   lemon 活跃 322 文件/60 s 仍 15/15 通过。真正要固定的是**执行容器**这个变量；
   静默窗口既非充分也非必要。

### 9.7 证据文件

- 本侧：`E:\suyu-build\d12\r2-run1.stdout.log`（17:46:08）、`r2-hunt1.stdout.log`
  （17:50:42，日志 1,699,710 B）、`r2-run3.stdout.log`（18:04:20，日志 1,806,529 B）、
  `r2-portablegit.stdout.log`（18:14:03，日志 1,655,239 B）、`r2-wbenv.stdout.log`
  （18:15:08，日志 1,803,310 B）、`r2-short-1..10.*`、`r2-base.stack.txt`、`capture_freeze.ps1`
- 验收侧：`%TEMP%\accept-d12{,b,c}-stdout.log`、`%TEMP%\codebuddy-shell-payload-16312-SVHgum\script.sh`
- 17:39 冻结日志：本会话 17:42 读到的副本（1397 B / 13 行 / 末行 574）；原件已被
  后续运行轮转覆盖，`E:\suyu-build\d12\frozen-1640-suyu_log.txt` 是 16:40 同签名现场。

### 9.8 附带发现（未改代码）

首次复跑时我把带空格的 NSP 路径经 PowerShell→`bash -lc` 传坏，suyu 收到截断路径
`E:/suyu-data/0100ACB0187C0000`（不存在），在 `main.cpp:2439`
`Loader::AppLoader_NRO::IdentifyType(Core::GetGameFileFromPath(...))` 处 0xC0000005
崩溃（[seh-stack] `AppLoader_NRO::IdentifyType + 0x56` ← `BootGame`）。
这是该守卫对「`GetGameFileFromPath` 返回空」缺少判空，和本次冻结无关；本次未改，
因为不在 D12 范围内，且 `main.cpp` 有用户 WIP。记录在此供后续加固。

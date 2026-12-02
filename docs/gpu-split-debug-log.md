# 双进程 GPU 切分 —— 调试记录（2026-12-02）

本文记录 P3~P7 之后，双进程模式（`SUYU_GFX_PROCESS=1`）下 guest 崩溃
`PC=0` 的定位过程与结论。

## 1. 现象

双进程能进入游戏流程，随后 guest 崩溃：

```
Core.ARM <Critical> arm_dynarmic_64.cpp:156: ExceptionRaised:
    Cannot execute instruction at unmapped address 0x00000000000000
Core.ARM <Error>    arm_interface.cpp:43: LogBacktrace:
    Backtrace @ PC=0000000000000004
```

单进程（不设 `SUYU_GFX_PROCESS`）跑满 30 秒：`Critical 0 / Error 0 / exit=124`，正常。

`PC=0x4` + 从 0 地址取指，典型形态是**调用了一个空的函数指针**
（guest 从某个结构体里读到了未填充的指针）。

**结论：这是两个串联的独立缺陷**，第一个在前端，第二个在后端。

## 2. 三个并行子任务（D1/D2/D3）与它们各自消除的盲点

| 任务 | 目的 | 结论 |
|---|---|---|
| **D1** | 前端 `suyu_gfx.exe` 日志一行都不落盘（原因为 `FileBackend` 构造函数 rename + 重建，与后端抢同一个 `suyu_log.txt`） | 让前端写自己的 `suyu_gfx_log.txt`，用 `SUYU_LOG_FILE` / `SUYU_LOG_DIR` 覆盖路径；`FileBackend` 增加打开失败保护 |
| **D2** | 逐命令比对单进程与前端的 ioctl 语义差异 | **找到第 1 个根因**：前端 `HandleNvmap` 的分发键错误。见 §4 |
| **D3** | 单进程的 ioctl 轨迹打的是 `LOG_DEBUG`，而日志过滤级别是 **Info**，所以 DEBUG 行根本不落盘 → 后端侧没有任何 ioctl 证据 | 在 `RemoteGpuBackend::ExchangeIoctl` 加 **INFO 级** `ioctl-trace`（12 个 `return` 分支全覆盖，纯新增 76 行，零逻辑改动） |

**D3 是定位到根因的关键。**

## 3. D3 轨迹日志给出的证据

32 条 ioctl，**全部 `result=0x00000000`（Success）**，且 guest 的命令序列与单进程
**逐条一致**：

```
3.301253 fd=0x2000004 group='H' cmd=0x01  SetNVMAPfd           result=0x00000000
3.301617 fd=0x2000004 group='H' cmd=0x1A  AllocGPFIFOEx2       result=0x00000000
3.307677 fd=0x2000004 group='H' cmd=0x09  AllocateObjectContext result=0x00000000
3.308282 fd=0x2000004 group='H' cmd=0x0C  SetErrorNotifier      result=0x00000000
3.308539 fd=0x2000004 group='H' cmd=0x03  ChannelSetTimeout     result=0x00000000
3.321244 fd=0x2000004 group='H' cmd=0x1D  ChannelSetTimeslice   result=0x00000000
```

对应单进程日志里的同三行：

```
nvhost_gpu.cpp:165: SetErrorNotifier: (STUBBED) called, offset=0, size=1000, mem=C
nvhost_gpu.cpp:430: ChannelSetTimeout: called, timeout=0X266
nvhost_gpu.cpp:436: ChannelSetTimeslice: called, timeslice=0X400
```

**由此排除两个此前的怀疑方向：**

1. **不是「guest 走到了另一条分支」**。`/dev/nvhost-prof-gpu` 的拒绝在 service 层
   （`nvdrv_interface.cpp:38`），**在 remote 分支之前**，单/双进程走的是同一段代码；
   guest 之所以去 open 它，是因为更早的能力查询结果不同，而不是因为这段代码有差异。
2. **不是「ioctl 返回值语义不同」**。32 条全部 Success，命令序列与单进程一致。

## 4. 第 1 个根因：前端 nvmap 的分发键错误（D2 修复）

后端转发 ioctl 时，把**完整的 32 位命令字**放进 wire：
`gpu_backend_remote.cpp:382` 写的是 `StoreLE<u32>(..., command.raw)`。
前端 `HandleFrame` 也正确构造了 `Ioctl command{}; command.raw = request->command;`。

但前端的 nvmap 分支把**整个 raw** 当成命令号来比：

```cpp
// 修复前
result = HandleNvmap(request->command, request->input, ...);   // raw = 0xC0080101
...
NvResult NvdrvServer::HandleNvmap(u32 command, ...) {
    switch (command) {                       // ← 比的是 raw
    case GfxIpc::Nvdrv::kNvmapCmdCreate:     // ← kNvmapCmdCreate = 0x1
```

`0xC0080101` 永远不等于 `0x1`，于是 nvmap 的 **6 条命令全部**落到
`default: return NvResult::NotImplemented;`。
单进程的 `nvmap::Ioctl1` 是先看 `command.group == 0x1`、再看 `command.cmd`，所以单进程正常。

**后果链**：

```
guest: IocCreate → NotImplemented
guest: IocAlloc  → NotImplemented
      → 拿不到 GPFIFO / 命令缓冲区
      → GPU channel 建立中止在 BindChannel / AllocGPFIFO 之前
      → 单进程可见的 SetErrorNotifier / ChannelSetTimeout / ChannelSetTimeslice 三条不出现
      → guest 回退到 profiling 设备，去 open /dev/nvhost-prof-gpu
      → 初始化失败留下空回调
      → BLR Xn（Xn=0）→ 从 0 地址取指 → PC=0x0、回溯 PC=0x4
```

**修复**：D2 把 `HandleNvmap` 改成接收完整 `Ioctl`，先校验 `command.group == 0x1`，
再按 `command.cmd` 分发（`nvdrv_server.cpp:1906`）。

**验证**：修复后的实测轨迹里，nvmap 的三条命令全部 `result=0x00000000`：

```
3.293748 fd=0x4000002 raw=0xC0080101 group=0x01 cmd=0x01 in=8  out=8  result=0x00000000
3.294131 fd=0x4000002 raw=0xC0200104 group=0x01 cmd=0x04 in=44 out=32 result=0x00000000
3.294871 fd=0x4000002 raw=0xC00C0109 group=0x01 cmd=0x09 in=12 out=12 result=0x00000000
```

且 guest 的 ioctl 序列从此与单进程**逐条一致**（§3）。

## 5. 第 2 个根因：VI/NVNflinger 路径的 `GetContainer()`（D4 修复中）

修完第 1 个缺陷后，guest 走得更远，撞上第二个缺陷。
D3 的轨迹最后一条 ioctl 在 `3.328746`，紧接着：

```
[   3.346972] Service.AM <Warning>  self_controller.cpp:270:
                 CreateManagedDisplaySeparableLayer: (STUBBED) called
[   3.347003] Debug <Critical> nvdrv.cpp:238:GetContainer:
                 unreachable Module::GetContainer(): the nvmap/Host1x core lives in suyu_gfx
```

调用链（逐行核对）：

```
AM  IApplicationDisplayService::CreateManagedDisplaySeparableLayer
 └─ DisplayLayerManager::CreateManagedDisplayLayer      (am/display_layer_manager.cpp:65)
     └─ m_manager_display_service->CreateManagedLayer(...)   [AM → VI]
         └─ VI Container::CreateStrayLayer               (vi/container.cpp:189)
             └─ VI Container::CreateLayerLocked          (vi/container.cpp:203)
                 └─ SurfaceFlinger::CreateBufferQueue    (nvnflinger/surface_flinger.cpp:134)
                     └─ nvdrv->GetContainer().GetNvMapFile()   ← ★ 崩在这里
```

**架构缺口**：P2~P5 把 nvmap / Host1x 核心搬进了前端，后端的 `Module` 因此不创建
`NvCore::Container`（`container == nullptr`）。但后端的 **VI / NVNflinger** 路径
仍然需要后端本地的 nvmap 表，于是撞上 `Module::GetContainer()` 的 `UNREACHABLE_MSG`。

### 为什么「后端自己建一个 nvmap 表」走不通

- `NvCore::Container` 的构造函数是 `explicit Container(Tegra::Host1x::Host1x&)`
- `NvCore::NvMap` 的构造函数是 `explicit NvMap(Container&, Tegra::Host1x::Host1x&)`
- `Host1x` 在 P4 就划归前端：
  `RemoteGpuBackend::Host1x()` 是 `UNREACHABLE_MSG("... Host1x lives in the gfx process (P4)")`

后端没有任何办法构造出真实的 `NvCore::NvMap`。

### 可复用的既有机制

- **`Module::OpenSession` / `CloseSession` 已经为 remote 模式实现好了**
  （`nvdrv.cpp:243-279`）：单进程转发给 `container`，remote 走后端自己的轻量 session 表。
  → `SharedBufferManager` 里的 `GetContainer().OpenSession(...)` 可以直接换成
  `m_nvdrv->OpenSession(...)`，单进程语义等价。
- **nvmap 的 ioctl 转发通道是通的**（D2 修好分发键之后）：`group=0x01 cmd=0x01/0x04/0x09`
  （IocCreate / IocAlloc / IocFree）在双进程下全部 Success。

## 6. 前端日志（D1 落地后）证实了同一条时间线

```
[2.025953] AllocAsEx:        (remote) AllocAsEx: big_page=0X10000 VA=[0X4000000,0X2000000000)
[2.037806] BindChannel:      (remote) BindChannel: nvhost-gpu token 0X2000004 -> GMMU 0X26D664EF6D0
[2.038330] HandleAllocGpfifo: (remote) AllocGPFIFO: channel bind_id=1 syncpoint=1
[2.044145] HandleNvhostGpu:  (remote stub) SetErrorNotifier
[2.257089] main.cpp:939:      suyu_gfx: Receive() failed; the backend closed the channel
```

前端在 2.257 秒收到后端关闭通道；后端在 3.347 秒崩溃。
两个时间戳各自以本进程启动为 0，前端比后端晚启动约 1.1 秒 → **两者吻合**。

结论：**前端的 GPU 侧（地址空间 / channel / GPFIFO / nvmap）全部工作正常，
唯一的阻塞点就是 VI / NVNflinger 这条后端路径。**

## 7. 后续（任务 D4）

让 VI / NVNflinger 在 remote 模式下真正走通，而不是崩溃：

- `SharedBufferManager`：改用 `Module::OpenSession` / `CloseSession`；
  `GetDevice<Devices::nvmap>(fd)` 在 remote 下返回 nullptr 并触发 `ASSERT`，也要处理。
- `SurfaceFlinger::CreateBufferQueue`：`GetContainer().GetNvMapFile()` 需要一个可用的 nvmap。
  注意 `DuplicateHandle` / `PinHandle` / `UnpinHandle` / `FreeHandle`
  **不是虚函数**，`NvCore::NvMap` 需要先做出可替换的结构。

验收：`bash tools/verify_pc.sh 编译` → `SUYU_GFX_PROCESS=1 bash tools/verify_pc.sh 运行`
不再出现 `unreachable Module::GetContainer()`；单进程回归 `Critical 0 / Error 0 / exit=124`。

## 8. 新增的验收工具

- `tools/verify_split_run.sh` —— 单进程 / 双进程 A/B 运行，保留两份日志并输出
  nvdrv 相关行的差异对照。
- 后端日志里的 `ioctl-trace:` 行（D3）—— 每条 ioctl 一行，
  格式 `method={} fd=0x{:X} raw=0x{:08X} group=0x{:02X}('{}') cmd=0x{:02X} in={} out={} result=0x{:08X}`。

## 9. 诊断日志被节流器吃掉（D7）

### 9.1 现象

D3/D5 落地后，同一轮双进程运行里，前端日志出现了两条互相对不上的曲线：

| 日志 | 调用点 | 本轮条数 | 最后一条 |
|---|---|---|---|
| `ioctl-trace` | `NvdrvServer::HandleFrame()` | **32** | 1.715 s |
| `nvdrv-detail` | `NvdrvServer::HandleNvmap()`（IocAlloc） | 23 | 4.499 s |

`ioctl-trace` 在 1.715 秒之后彻底消失，`nvdrv-detail` 却一直写到 4.499 秒。
只看日志，最自然的结论是"guest 在 1.7 秒之后就不再发 ioctl 了"——**这是错的**。
32 恰好等于节流器的 `BurstPerWindow`，消失的不是事件，是日志。

后端侧也有同样的痕迹：`ioctl-trace` 共 35 条，其中 3 条来自重试分支，
主成功路径正好停在 32 条。

当时差点据此把结论写成"崩溃发生在 detail 之后"，而实际上 detail 之所以还在写，
只是因为它还没数到 32。**同一个时刻，两条日志一条停、一条继续，差别只在调用点。**

### 9.2 机制

`src/common/logging.cpp` 的 `AdmitLogMessage(filename, line_num, out_suppressed)` 是
**每个调用点**的节流器：

- 调用点用 `(filename, line_num)` 识别（`__FILE__`/`__LINE__`，指针比较而非字符串哈希），
  哈希进固定的 **256 个 bucket**；
- 每个调用点每 **5 秒**窗口最多放行 **32 条**（`BurstPerWindow`），其余直接 `return`，
  连 `fmt::vformat` 都不做；
- 下一个窗口的第一条会带 `[N repeats suppressed]` 前缀，N 是上个窗口丢弃的条数；
- 两个调用点撞进同一个 bucket 会**互相节流**（固定表、无锁、relaxed atomics 的取舍）。

它保护的是"guest 卡死时同一条日志原地刷屏"的普通日志，这个设计没有错。
错的是把它用在**轨迹**上：轨迹的价值就是一条不漏，而节流偏偏在事件变密时把它掐断。
更糟的是失效方式是**静默的**——没有错误、没有截断标记、没有 `[N repeats suppressed]`
（那一行要等到下个窗口，而进程可能已经不在），只有"日志没了"。

### 9.3 修法：一条不受节流的诊断通道

新增 `LOG_INFO_UNTHROTTLED(category, ...)`（`src/common/logging.h:83`），
展开为 `FmtLogMessageNoThrottle()` → `FmtLogMessageImplNoThrottle()`
（声明 `logging.h:118-126`，实现 `logging.cpp:626`）。
它与 `LOG_INFO` **共用同一段写日志代码** `WriteLogEntry()`（`logging.cpp:594`）：

- 过滤保留：`logging_instance->filter.CheckMessage()` 照旧生效，
  诊断通道**不是**绕过 `--log-filter` 的后门，`*:Info` 仍然决定它写不写；
- `Entry` 构造、`ForEachBackend()` 写入、`log_flush_line` 逐行 flush 全部复用；
- **唯一区别**：不调用 `AdmitLogMessage()`。因此消息不会丢，也不会出现
  `[N repeats suppressed]` 前缀，消息体与原格式串逐字节一致。

已切换的调用点（都是同一个逻辑轨迹的不同分支/不同行）：

- 后端 `RemoteGpuBackend::ExchangeIoctl()` 里**全部 12 条** `ioctl-trace:`
  （`src/video_core/gpu_backend_remote.cpp:333` 起，覆盖每个 `return` 分支）——
  它们是各自独立的调用点，只切一条只会把别的分支留在节流里；
- 前端 `NvdrvServer::HandleFrame()` 的 `ioctl-trace:`
  （`src/suyu_gfx/nvdrv_server.cpp:468`）；
- 前端**全部 8 条** `nvdrv-detail:`（`src/suyu_gfx/nvdrv_server.cpp:1345` 起）——
  本轮它们只是"还没到 32 条"，再多几次分配/重试同样会消失。

`LOG_INFO` / `LOG_WARNING` / `LOG_ERROR` 等既有宏、以及 `AdmitLogMessage()` 本身
（32 条/5 秒、256 bucket、bucket 共享）**一行未改**。

### 9.4 教训

**诊断日志必须先证明自己不会被吃掉，再去读它的沉默。**

读日志时按顺序排除：

1. **级别**：`LOG_DEBUG` 在默认 `*:Info` 下根本不产生记录（D3 就是栽在这里）；
2. **节流**：数一下同一 `(文件, 行号)` 的条数。等于 32 就该怀疑 `BurstPerWindow`，
   顺便确认有没有 `[N repeats suppressed]`；
3. **轮转/截断**：`FileBackend` 启动时会把旧文件改名为 `*.old.txt` 再重建；
   前端/后端共用一个路径会互相截断（D1）；
4. **落盘**：`log_flush_line` 关闭时最后几行可能还在缓冲区里。

"日志消失"至少和"代码没执行"一样可能，而且前者更难发现：它不需要任何证据，
只需要**不写**。轨迹类日志一律用 `LOG_INFO_UNTHROTTLED`。

判断是否踩坑的经验规则：**两个调用点的日志在时间轴上"分叉"时，先怀疑节流，再怀疑程序行为。**

### 9.5 验证

分别数两个进程的日志：

```bash
grep -c 'ioctl-trace:' suyu_log.txt        # 后端
grep -c 'ioctl-trace:' suyu_gfx_log.txt    # 前端
```

修复后两边都应**明显超过 32**（前端尤其明显：修复前恰好 32，修复后只受实际 ioctl 数限制），
且这些行里不再出现 `repeats suppressed`。

## 10. D8：12 秒后双进程完全停摆

这一节只回答一个问题：**11.18 秒之后那 30 秒，到底是什么停了。**
结论先写：**A**，而且不是"D8 假设里的 A"，是**传输层的 A**——真正握住
`GfxIpc::Channel` 的不是某条 ioctl exchange，而是后端那条 EventPump 线程的 `Receive()`。
B（没有挂起请求、guest 停在 `WaitSynchronization`）被证据链排除；C 不是另一类根因，而是
A 的定位细化。

与 §9 一样，本节把"日志为什么沉默"和"程序做了什么"分开写，因为这次的沉默**同样具有欺骗性**。

### 10.1 判别结论与一句话依据

| 判别 | 结论 | 一句话依据 |
|---|---|---|
| A | **成立**（细化：A3，传输层） | 42.378 s 那行 `the event pump lost the channel` 只有"当前持有 `channel_mutex` 且 `channel` 仍非空"的线程才能打印，而那一刻没有 exchange 在等响应——是 EventPump 自己握着锁卡在 `Receive()` 里 |
| B | **排除** | 若 guest 停在 `WaitSynchronization`，杀前端不会让任何 ioctl "立即失败返回"；而日志显示 42.378 s 之后 trace 成批出现且立刻失败，说明 guest 一直有线程在等这条通道 |
| C | 不需要 | 现有证据已经能把"谁卡住、卡在什么抽象层"定死；剩下的只是 A1/A2/A3 三个子形态，由 10.6 的探针一次运行分开 |

### 10.2 证据链（按强度排序）

**E1（方法论，先排除一个坑）："没有 trace"本身不构成证据。**
后端的 `ioctl-trace:` 在 `ExchangeIoctl()` 的**返回路径**上打印（`src/video_core/gpu_backend_remote.cpp:577`，
以及其余 11 条分支），前端那条在 dispatch 完成之后、`SendResponse()` 之前
（`src/suyu_gfx/nvdrv_server.cpp:487`）。两端都是"处理完才写"。
所以 A 和 B 都长成同一副样子：**trace 沉默**。这与 §9 的节流坑是同一类错误——
谱系上属于"日志的沉默需要被别的证据解释，而不是被当作证据"。

**E2：单进程同构建 45 s 连续跑满。**
排除了"guest 本身停止发 ioctl"和"后端 nvdrv 逻辑写错"。问题只可能落在跨进程的同步/传输上。

**E3：42.378 s 那行日志是全文唯一能定位"锁在谁手里"的证据。**
`EventPumpMain` 的顺序是：

```
src/video_core/gpu_backend_remote.cpp
175:  std::unique_lock lk{channel_mutex, std::try_to_lock};
176-178: if (!lk.owns_lock()) continue;   if (!channel) break;
186:  if (!pump_channel->Receive(header, payload)) { ... }
194:      "the event pump lost the channel (method {})"
```

三层推论：

1. 这条日志出现 ⇒ 打印它的线程**持有 `channel_mutex`**，并且进 `Receive()` 时 `channel` 非空；
2. 若在它之前有人（某条 exchange / capture）先失败并 `channel.reset()`，它会在 176-178 行
   走到 `break` 而**不打印**（`gpu_backend_remote.cpp:180`）——实测打印了，所以那一刻
   **不是**某个 exchange 握着锁；
3. 反过来，若要让它能拿到锁，之前 30 秒那个持锁者必须"释放且不 reset"——把
   `channel_mutex` 的**全部**持有者列一遍（`ExchangeIoctl` `:474`、`RequestComposite` `:291`、
   `GetAppletCaptureBuffer` `:311`、`SendShutdownLocked` `:123`、EventPump `:175`）：
   失败路径几乎都会 `channel.reset()`（于是 pump 走 `break` 而不打印），唯一不 reset 的
   `ParseIoctlResponse` 失败分支（`:560` 附近）**会打印 ERROR + 一条 trace**，与"12.0–42.4 s 零输出"矛盾；
   成功路径也释放且不 reset，但它们持锁只覆盖一次 `Send()`（`RequestComposite` 真正的等待在锁外——
   它等的是前端的回复并不等锁），不可能覆盖 30 秒的静默。
   ⇒ **持锁 30 秒的就是 EventPump 自己。**

> **这条推论的边界**：它依赖"42.378 s 只有这一条失败日志"。如果归档日志的同一时刻还出现
> `the gfx process stopped answering ioctl 0x...`（`gpu_backend_remote.cpp:505`）或
> `...while an applet capture was pending`（`:330`），那说明先失败的是某条 exchange / capture，
> pump 只是随后才发现通道没了——这时结论要改成 **A1**（卡在 handler 里），
> 但 A/B 的判别不变：仍然是 A。

它卡在哪？`Receive()` → `ReadRawFrame()` → `ReadExact()`（`src/gfx_ipc/channel.cpp:301-311`、
`286-299`）：**一个帧的 8 字节 header 到了，payload 没到**。`WaitReadable()` 只保证"有 ≥1 字节"
（`channel.cpp:188-209`，`PeekNamedPipe` 的 `available != 0`），而 `Send()` 是**两次 `WriteFile`**
（`channel.cpp:146-149`）——"可读"和"有整帧"是两件事。

**E4：42.378 s 之后 trace 成批失败，证明 guest 一直在等这条通道。**
`channel.reset()` 之后，`ExchangeIoctl()` 在 `if (!channel)` 处早退
（`gpu_backend_remote.cpp:475-488`），返回 `NotImplemented` 并立即打印 trace。
"成批出现"意味着**guest 真的在发 ioctl**；如果它是停在 `WaitSynchronization`，杀掉前端不会
唤醒任何 KEvent（`Module::SignalRemoteEvent` 只在 method 3000 到达时被调用，
`src/core/hle/service/nvdrv/nvdrv.cpp:452-469`），它只会继续沉默。

### 10.3 为什么"前端日志停在 11.18 s"不能用来指认某个 ioctl

前端只有**一条** reader 线程（`src/suyu_gfx/main.cpp:1409-1464`），它同时服务三类帧：

| 帧 | 处理位置 | 有没有 trace | 会不会阻塞 |
|---|---|---|---|
| ioctl 2000/2001/2002 | `HandleFrame`（`main.cpp:1450`） | 有 | 取决于 handler |
| Composite 1001 | `HandleComposite`（`main.cpp:1432`）→ `gpu->RequestComposite()`（`main.cpp:1148`） | **没有** | **会，且无超时**（`src/video_core/gpu.cpp:276-297` 的 `WaitForSyncOperation`） |
| capture 1002 | `SendCapture`（`main.cpp:1437`）→ `GetAppletCaptureBuffer()` | 没有 | 会（同样等 GPU 线程） |

所以"最后一条 ioctl trace 是 SubmitGPFIFO / EventWait"只能说明**之后没有 ioctl 返回过**，
不能说明"之后到的那一帧是 ioctl"。一个卡在 `RequestComposite` 里的 reader 线程，
和一条卡在 `HandleFrame` 里的 handler，从两边的日志看**完全一样**。
这是本次排查最容易走偏的地方：`HandleFrame` 的 in-flight 探针如果只埋在那里，会报"没有 ioctl 在飞"，
把结论误导到 B。

### 10.4 排序的根因假设

#### H1 ★★★★ 传输层半帧 + 单读者锁（A3，E3 的直接解释）

- **机制**：`Send()` 分两次写 header / payload（`channel.cpp:146-149`）；`WaitReadable()` 把
  "有任何字节"当成"有帧"（`:196-202`）；`Receive()` 在**持锁**状态下阻塞读完一整帧
  （`:301-311`）。而 `channel_mutex` 一次只放一个读者（`gpu_backend_remote.cpp:175`）。
  于是任何持锁方都可能停在"header 已读、payload 没来"，此时：
  所有 exchange 连请求都**发不出去**（`ExchangeIoctl` 的锁在 `:474`，在 `Send` 之前），
  Composite 也发不出去，两端日志同时静默，CPU 空转（pump 不在这里自旋——它阻塞在 `ReadFile`）。
- **支持**：E3 的三层推论；并且它天然解释"为什么杀掉前端就全部恢复"（`ReadFile` 报错）。
- **证伪**：新探针的 `D8 probe: the event pump has owned the stream for N ms inside Receive()`
  出现即确认；若一次 40 s 运行里该行从不出现，H1 出局。
- **最小修复方向**（改动在 `src/gfx_ipc/channel.cpp`，当前 writeScope 之外，见 10.7）：
  把"可读"改成"整帧可读"，或让 `Channel` 内部缓冲整帧后再交付。

#### H2 ★★★ 前端 reader 卡在非 ioctl 路径（A2）

- **机制**：展示路径被挪到了服务 ioctl 的同一条线程上。单进程里 `RequestComposite()` 在
  guest 的呈现线程上阻塞；双进程里它在 reader 线程上阻塞（`main.cpp:1148` → `gpu.cpp:296`），
  并且它等的是"GPU 线程跑到 TickWork"（`gpu_thread.cpp:221-242` 的 `PushCommand` + `gpu.cpp:166-171`）。
- **支持**：不需要任何传输 bug 就能解释 30 秒静默；且与"最后一条 trace 是 ioctl"不冲突。
- **证伪**：前端心跳里 `in-flight=none` 且 `last ioctl exit` 持续增大 → H2 确认；
  若同一时刻 `in-flight=raw=0x...` 则否。
- **最小修复方向**：Composite 从 reader 线程挪走（专用 presentation 线程 + 队列），见 10.7。

#### H3 ★★★ 前端 GPU 线程停止消费（A1 的真正下游）

- **机制**：见 10.5。影子计数在 ioctl 里立刻前进，真实计数只在 GPU 线程上前进。
  GPU 线程一停，真实计数永久落后，guest 用影子值当等待目标，于是 `EventWait` 永远 `Timeout`
  （`nvdrv_server.cpp:1865` 起），guest 进 `WaitSynchronization`——**症状变成 B**。
- **支持**：跨进程独有的新风险全在 GPU 线程的输入上：命令列表来自附录页表
  （`ReadBacking` / `MapRawPages` / `start_offset`），而 `Puller` 里还有两条无界自旋
  （`ProcessSemaphoreAcquire`，`src/video_core/engines/puller.cpp:113-125`；`WaitForIdle`，`:150-152`）。
- **证伪**：心跳里 `shadow` 增长而 `real` 不增长（drift 单调增）→ 确认；drift 恒定 → 否。
- **最小修复方向**：先定格 GPU 线程停在哪一条（自旋 / 渲染器 / 命令流读错），再对症；不要在没定位前改计数逻辑。

#### H4 ★★ 同步点锁被渲染器长调用占用（A1）

- **机制**：`SyncpointManager::Increment()` **持 `guard`** 执行 guest action
  （`src/video_core/host1x/syncpoint_manager.cpp:76-90`）；前端注册的 action 里包含
  `GPU::Impl::RequestComposite()` 的 `executer`，它会调 `renderer->Composite()`
  （`gpu.cpp:281-293`）。同一把 `guard` 也是 `EventWait → RegisterGuestAction` 需要的
  （`nvdrv_server.cpp:1934`）。⇒ reader 可能卡在 `HandleFrame` 内部等 `guard`。
- **证伪**：`in-flight=... phase=event-arm` 或 `phase=events-mutex`。
- **最小修复方向**：别在 syncpoint action 里做展示；把 Composite 投递到 GPU 线程的 TickWork 队列。

#### H5 ★★ `WatchedEvent::armed` 触发后永不清零（B 的制造机）

- **机制**：`armed` 只在 `DisarmEventLocked()` 里清（`EventClearWait` / `ReleaseGpuState`）；
  watcher 触发之后它仍是 `true`（`nvdrv_server.cpp:1920` 置位、`:1934` 注册）。
  下一次同 slot 的 `EventWait` 直接 `BadParameter`（`:1912`），guest 再也 arm 不上 →
  永久 `WaitSynchronization`。**一次合法的 `Timeout` 之后就永久退化。**
- **支持**：纯代码可证；它解释了"即使 H1/H2 修好，第一次真实等待之后也回不来"。
- **证伪**：trace 里出现 `result=0x00000004` 的 EventWait。
- **最小修复方向**：见 10.7 的补丁草案（**建议单独一批做**，因为会改变症状）。

#### H6 ★ 单进程/双进程的命令列表来源差异

`LoadCommandListHeaders()` 的三条取法（inline / cmd 0x8 / 附录页表回读，
`nvdrv_server.cpp:1530` 起）里，只有附录那条依赖共享 backing 与 GMMU。若 `start_offset`
或页表与 guest 的写入不一致，DMA pusher 会读到**另一条命令流**——`BuildIncrementCommandList()`
根本没进拉取器，于是 H3 的 drift 立刻出现。证伪方式同 H3（drift），定位靠 `ReadBacking` 的
一条一次性 ERROR（已有）。

### 10.5 影子计数与真实计数：**没有任何同步保证**

这是本节要专门讲清的一条，因为它决定了"B 型症状"是不是假象。

**影子（`NvdrvServer::SyncpointPool`）**：`SubmitGpfifoImpl()` 在 ioctl 线程上
`params.fence.value = syncpoints_.Increment(device.syncpoint, increment)`
（`nvdrv_server.cpp:1659` → `:277`），`FenceIncrement` 就 `+2`，`IncrementValue` 就 `+value`，
**立刻**返回并原样交给 guest。

**真实（`Tegra::Host1x::SyncpointManager`）**：`syncpoints_guest[]` 只由 `IncrementGuest()` 推进
（`syncpoint_manager.cpp:60-62`），而它的调用者只有 `FenceManager::SignalSyncPoint()`
（`src/video_core/fence_manager.h:108-112`）与渲染器的 fence 路径。`SignalSyncPoint()` 由
`Puller::ProcessFenceActionMethod()` 的 `Increment` 分支调用（`puller.cpp:60-62`），
即**在 GPU 线程上、按命令列表顺序**执行。注意它先 `IncrementGuest`、再经 `SignalFence()`
延后 `IncrementHost`（host 计数是推迟的，guest 计数是即时的）。

**两者之间没有任何等待、回读或上限。** 唯一成立的"保证"是：*如果* GPU 线程按顺序执行到那条
`SyncpointOperation/Increment`，真实计数就恰好 +1；否则影子与真实永久错位，错位量 = 已提交但未执行的增量。

`BuildIncrementCommandList()`（`nvdrv_server.cpp:145` 起）产生的列表**不会被消费/被丢弃**的情形：

| # | 情形 | 代码位置 |
|---|---|---|
| 1 | GPU 线程卡在更早的队列项（同步模式下 `PushCommand` 会直接阻塞调用者） | `gpu_thread.cpp:221-242` |
| 2 | `BuildIncrementWithWfiCommandList()` 前面的 `WaitForIdle` 不返回 | `puller.cpp:150-152` |
| 3 | 列表进了拉取器，但 `SyncpointOperation` 的 op 不是 `Increment` → `default` 静默跳过 | `puller.cpp:63-65` |
| 4 | DMA pusher 从 GMMU 读到错误命令流（附录 `start_offset` / `MapRawPages` / GMMU 未 bind） | `nvdrv_server.cpp:1530-1600`、`nvdrv_server.cpp:2237` 起 |
| 5 | 提交在 `Increment` **之前**早退（无 GPU / 无 GMMU / 无 syncpoint） | `nvdrv_server.cpp:1604-1634` |

第 5 条要单独说明：这些早退发生在 `syncpoints_.Increment()` **之前**，所以**不会**制造 drift
（影子也没动）。真正制造 drift 的只有 1-4。

**推论**：只要 GPU 线程停一次，drift 就是永久的；而 guest 的等待目标取自影子值，
所以它的 `EventWait` 从那一刻起永远 `Timeout`、永远进 `WaitSynchronization`。
**A 的触发会伪装成 B 的症状。** 这正是 D8 必须用"shadow vs real"而不是"guest 还发不发 ioctl"来判的原因。

### 10.6 新增的最小诊断探针

两个进程各一个，全部是 relaxed atomic，可整段删除（注释里带 `D8` 标记）。

**前端 `src/suyu_gfx/nvdrv_server.{h,cpp}`**（`NvdrvServer::StallProbe`）：

- in-flight watchdog：`HandleFrame()` 进入 `Enter(method)`，解析后 `SetRaw(command.raw)`，
  **每条返回路径** `Leave()`；另起一条线程每 500 ms 采样，超过 3 s 就用 `LOG_ERROR`
  打印 raw / method / 已耗时 / `phase`，**每个 raw 只报一次**；
- `phase`：`gpu-channel-mutex` / `push-wait-list` / `push-entries` / `push-increment-list` /
  `events-mutex` / `event-arm` / `send-response`——把"卡在 `HandleFrame`"再细一档；
- 5 s 心跳（`LOG_INFO_UNTHROTTLED`）：窗口内 `ioctls` / `pushes` / `gpu-actions` 增量、
  当前 in-flight、距上一条 ioctl 结束多久、以及 `fence syncpoint=… shadow=… real=… drift=…`；
- `gpu-actions` 来自 `QueueEventSignal()`——它**跑在 GPU 线程上**（`Increment` 的 guest action），
  是这个文件里唯一能碰到 GPU 线程的埋点；
- 额外一条：`in-flight=none` 且 3 s 没有 ioctl 完成 → `LOG_ERROR`，专门点名 H2
  （reader 卡在 `HandleFrame` 之外）。

**后端 `src/video_core/gpu_backend_remote.{h,cpp}`**（`RemoteGpuBackend` 的 transport watchdog）：

- `exchange_started_ns`：`ExchangeScope` 在 `ExchangeIoctl()` 全程置位，≥3 s → 一次 `LOG_ERROR`
  （每个 raw 一次），并说出**谁持有流**（pump 在 `Receive()` 里 / 这条 exchange 自己）；
- `pump_receive_started_ns`：pump 进 `Receive()` 前置位，≥3 s → 一次 `LOG_ERROR`——**这条就是 H1 的判据**；
- 无帧心跳：既没有 exchange 也没有 pump 持锁，且 ≥5 s 没有收到任何帧 → `LOG_INFO_UNTHROTTLED`
  （30 s 一次）。**这条是 B 的直接对照**：B 下必然只剩这一条在刷。

**判读表**（一次 40 s 双进程运行就能定案）：

| 观察 | 结论 | 下一步 |
|---|---|---|
| 前端 `in-flight=raw=… phase=push-entries` | H3/H4：`SubmitGPFIFO` 卡在 push | 对照 drift |
| 前端 `phase=push-increment-list` + drift 增长 | 增量列表没被消费 | H3/H6 |
| 前端 `phase=event-arm` / `events-mutex` | H4：`SyncpointManager::guard` 被占 | 查 `Composite` under guard |
| 前端 `phase=send-response` | 写管道阻塞 | 看后端 pump 是否持锁 |
| 前端 `in-flight=none` 且 exit 秒数持续增长 | H2：reader 卡在 Composite/capture | 挪走 Composite |
| 后端 `event pump … inside Receive()` | **H1 确认** | 修帧边界 |
| 后端 `no frame … no ioctl in flight` | B（KEvent 链没通） | 查 method 3000 → `SignalRemoteEvent` |
| 后端有 exchange 等待、前端无 in-flight | 前端进程卡在别的线程 | 抓前端线程栈 |

运行方式（探针在各自进程的日志里）：

```bash
# 编译 + 双进程运行（agent 执行）
_build_suyu.bat
SUYU_GFX_PROCESS=1 SUYU_GFX_WINDOW=1 bash tools/verify_pc.sh 运行
grep 'D8 probe' suyu_log.txt
grep 'D8 probe' suyu_gfx_log.txt
```

正常时前端 40 s 应出现约 8 条心跳；若一条都没有，说明 `*:Info` 过滤把 `Frontend` 关掉了
（心跳走 `LOG_INFO_UNTHROTTLED`，仍然受 `--log-filter` 约束，见 §9.3）。

> **验收口径**：停摆复现时这些行会以 `ERROR` 出现，这是探针的**输出**，不是新故障；
> 统计 `Critical/Error` 时应把 `D8 probe:` 前缀的行排除。单进程基线完全不受影响——
> 不启动 `suyu_gfx` 就不会构造 `NvdrvServer`，后端的 watchdog 也只活在
> `RemoteGpuBackend`（单进程没有这个对象）。

### 10.7 补丁：为什么现在一个都不加

A 已经确认到"传输层"，但 A1（handler 内）/A2（reader 外）/A3（传输）还需要**一次带探针的运行**才能分开。
现在改任何一处都会把症状挪走，代价是丢失本轮唯一的定位机会。所以：

- **H1**（需扩 scope 到 `src/gfx_ipc/channel.cpp`）：`WaitReadable()` 改成"整帧可读"
  （Peek 到 ≥8 字节后解析 header，要求 `available ≥ 8 + header.size`），或让 `Channel`
  内部缓冲整帧后再交付；顺带把 `Send()` 合成一次 `WriteFile`，缩小半帧窗口。
- **H2**（需扩 scope 到 `src/suyu_gfx/main.cpp`）：reader 线程只把 Composite payload 入队，
  另起 presentation 线程调用 `gpu->RequestComposite()`；teardown 顺序改为
  "停 presentation 线程并 join → `reader.join()` → `ReleaseGpuState()` → 销毁 GPU"。
  capture（1002）必须同步回答，且很少发生，可以留在 reader 线程。
- **H5**（在当前 writeScope 内，但**建议放到 D9**，因为它会改变症状）：
  1. `WatchedEvent` 增加 `std::atomic_bool fired{}`；
  2. watcher（GPU 线程）只做两次原子写：
     ```cpp
     event.handle = syncpoints.RegisterGuestAction(fence_id, params.fence.value, [this, slot] {
         events_[slot].fired.store(true, std::memory_order_release);
         QueueEventSignal(slot);
     });
     ```
  3. `EventWait()` 在 `events_mutex_` 内、arm 之前先收割上一轮的唤醒：
     ```cpp
     if (event.armed && event.fired.exchange(false, std::memory_order_acq_rel)) {
         DisarmEventLocked(slot);   // armed = false，handle 复位
     }
     ```
  **不能在 action 里直接 `DisarmEventLocked()`**：action 是在 `SyncpointManager::guard` 内跑的
  （`syncpoint_manager.cpp:80-88`），而 `DeregisterGuestAction()` 要再拿同一把**非递归**锁 → 自死锁。
  收尾放在 `EventWait()`（锁序仍是 `events_mutex_ → guard`）才安全。

### 10.8 教训

1. **同步 RPC 的"没有日志"永远不等于"没有事件"。** 要证明"谁卡住了"，必须有一个
   **不在这条 RPC 路径上**的观察者（后端 pump 的失败日志之所以价值连城，就是因为它不是 exchange）。
2. **"可读" ≠ "有整帧"。** 单读者 + 单写者的字节流上，这是传输层的基本义务；
   把它交给调用方去猜，代价就是一次 30 秒的全局静默，而且现场没有任何一行日志指向它。
3. **影子计数器必须能和真实计数器并排出现在日志里。** 否则"guest 在等"和"GPU 没跑"
   永远分不开，而这两种情况的最优修复方向完全相反。
4. **每加一条"同步等待"到服务线程上，就等于给整条 IPC 加了一次全局暂停。**
   双进程把展示、capture、ioctl 三种节奏压进了一条 reader 线程，这个耦合是本次停摆的放大器。

---

## 11. D10：NvDec/NvJpg/Vic 整类缺失导致的 PC=0

> 详细实现、逐命令依据与验收判据见 **`docs/d10-nvdec-bridge.md`**。本节只记时间线、判据与结论。
>
> **状态**：补丁已完成，但尚未编译、未跑 45 s 双进程（本次会话的 shell 被沙箱 ACL 挡住，
> 详见 `d10-nvdec-bridge.md` 开头的"验证状态"）。下面的时间线来自**修复前**的现场日志。

### 11.1 时间线（修复前）

| 时刻（进程） | 日志 | 含义 |
|---|---|---|
| 前端 36.170 s | `ioctl-trace: method=2000 kind=7 raw=0x40044801 result=0x00000002` | nvdec fd 上的 `'H'/0x1` 被 `HandleFrame()` 的 default 分支拒了 |
| 前端 36.170 s | `ioctl 0x40044801 on device kind 7 cannot run in this process: device node is not part of the P5 bridge yet` | 一次性说明，指向 `nvdrv_server.cpp` 的 default |
| 后端 38.754109 s | `ioctl-trace: … result=0x00000002` | guest 拿到 `NotSupported` |
| 后端 38.755325 s | `Cannot execute instruction at unmapped address 0x00000000000000` + `PC=0000000000000004` | 1 ms 后走崩溃路径 |

`0x40044801` 解出来是 `group='H' cmd=0x01 length=4 is_in=1 is_out=0`，即
`SetNVMAPfd`（`nvhost_nvdec_common.h:34-37`）。单进程这条命令只做
`nvmap_fd = params.nvmap_fd; return Success;`（`nvhost_nvdec_common.cpp:77-82`）。

### 11.2 判据：这是"缺实现"，不是"返回值不齐"

- 三个设备节点的分发表在单进程里几乎条条有实现：nvdec 7 条 + `'H'/0x1`
  （`nvhost_nvdec.cpp:25-54`）、vic 5 条 + `'H'/0x1`（`nvhost_vic.cpp:25-52`）、
  nvjpg 只有 `'H'/0x1`（`nvhost_nvjpg.cpp:21-36`）。
- 前端把整类回成 `NotSupported(0x2)`——这个值在 guest 驱动里表示"设备存在但不支持该操作"，
  比 `NotImplemented(0x1)` 更容易被当成硬失败。
- 与 `docs/d2-ioctl-diff.md` §4.A 的结论一致：**default 的返回值本身**不是根因
  （guest 正常不会发未实现的命令），但"**整类设备**都落 default"是。

### 11.3 修法（三件事，全部在 `nvdrv_server.{h,cpp}` + `gfx_ipc/nvdrv_wire.h` 内）

1. **分发表**：`HandleFrame()` 的 default 拆成 kind 7/8/9 三个 handler，
   逐条对齐单进程的 group/cmd 两级判断、Ioctl2/3 一律 `NotImplemented`、
   未知命令 `NotImplemented` + 一次性日志。
   失败路径仍然先 `WriteFixed(output, params)`（对齐 `WrapGeneric()` 的回显语义，
   这就是 `docs/d2-ioctl-diff.md` §4.B 那条）。
2. **Submit 通道**：每个 nvdec/vic 令牌在本进程 `Host1x` 里起一个通道
   （`Host1x::StartDevice()` + 自己的 syncpoint + 自己的 worker 线程），
   `Submit` 切片后按 nvmap 句柄的 PA 页列表从共享 backing 读出 cmdlist，
   交给 worker；worker 复刻 `CDmaPusher` 的提交模式状态机，最终落到
   `Tegra::Host1x::Nvdec/Vic::ProcessMethod`。
   **不能**直接调 `Host1x::PushEntries()`：它要的
   `Core::Memory::CpuGuestMemory` 只能用 `Core::Memory::Memory` 构造，而后者需要
   `Core::System` —— 前端进程没有。正确修法是给 `CDmaPusher` 加 `span<const u32>` 重载，
   但那在 `video_core/`，不在本次 writeScope。
3. **低区 GMMU**：`MapBuffer` 回的 `map_address` 不是 SMMU DAddr，而是
   `host1x.gmmu_manager` 的低区 GPUVAddr（`core/nvmap.cpp:170-176`），
   解码器解析寄存器走的就是它（`host1x/codecs/h264.cpp:54`、`host1x/vic.cpp:115`）。
   所以 `PinNvmapHandleLowArea()` 在 B3 的 pin 之上追加一次低区映射，unpin 时**先**拆低区
   **再**拆 SMMU。

### 11.4 与既有修复的关系

| 项 | 是否受影响 |
|---|---|
| RC1（GPU 发布前 `WaitForGpu()`） | 复用同一约定：通道建立也走 `WaitForGpu()` |
| H5（`WatchedEvent::fired` 收割） | 未触碰 |
| H1（`Channel::Send` 整帧） | 未触碰 |
| H2（Composite 独立线程） | 未触碰 |
| D8 `StallProbe` | `Phase` 枚举未加值；worker 是独立线程，不在 reader 的 `HandleFrame()` 里 |
| H3 影子 drift | 不改：`Submit` 只推进既有影子池 `SyncpointPool`，真实计数器仍只由 cmdlist 的 `IncSyncpt` 推进 |

### 11.5 验收信号（修复后应当/不应当出现）

前端：

```
suyu_gfx: nvdrv ioctl server ready (... D10 nvdec/nvjpg/vic)
suyu_gfx: (remote) nvhost-nvdec channel: host1x fd=… type=3 syncpoint=…
ioctl-trace: … kind=7 token=0x7xxxxxxx raw=0x40044801 … result=0x00000000
```

**不应**出现：`cannot run in this process`（kind 7/8/9）、
`device node is not part of the P5 bridge yet`、这三个设备的 `result=0x00000002`、
`(remote) nvdec Submit:` 的任何 ERROR。后端不应再出现
`Cannot execute instruction at unmapped address 0x00000000000000` / `PC=0000000000000004`。

### 11.6 教训

1. **"未桥接设备"不是返回值差异，是功能差异。** 一个设备节点整体回 `NotSupported`，
   等于告诉 guest "这个设备坏了"；guest 的容错只对"未实现"成立。
2. **类型边界会伪装成设计选择。** `Host1x::PushEntries()` 的签名把
   `Core::Memory::Memory` 带了进来，于是"推 cmdlist"这件小事在双进程里没有合法入口。
   这类边界应当在 P5 计划阶段就点名，而不是等到视频路径第一次被走到。
3. **`MapBuffer` 的回值有地址空间语义。** 它回的是低区 GMMU 地址而不是 SMMU 地址，
   只做 B3 的 pin 会让解码器读到空洞——这类"看起来只是 pin 一下"的 ioctl 必须逐字段核对。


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

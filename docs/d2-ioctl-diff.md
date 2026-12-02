# D2：双进程 guest ioctl 序列与单进程不一致 —— 逐命令比对与修复

> 对应问题：`SUYU_GFX_PROCESS=1` 下 guest 在 6.33 s 打开 `/dev/nvhost-prof-gpu`，
> 随后 `PC=0x4` / 跳 0 地址；单进程 4.62 s 正常走到 `SetErrorNotifier` /
> `ChannelSetTimeout` / `ChannelSetTimeslice`。
>
> 比对基准：`src/core/hle/service/nvdrv/devices/*` 的单进程实现（权威语义）。
> 前端：`src/suyu_gfx/nvdrv_server.cpp`。后端转发：`src/core/hle/service/nvdrv/nvdrv.cpp`
> 与 `src/video_core/gpu_backend_remote.cpp`。
>
> 本轮只做代码比对与修复；按任务约定，编译与运行由上层执行。

---

## 1. 一句话结论

**根因在前端 `NvdrvServer::HandleNvmap()` 的 switch 键**：`HandleFrame()` 把
`request->command`（完整的 32 位 ioctl 字，nvmap 的 group 0x1 在 bit 8..15）直接传给
`HandleNvmap(u32 command, ...)`，而该函数拿它和 `kNvmapCmdCreate = 0x1` 等命令号比较。
真实的 `IocCreate` raw 至少带 group 位（典型 **`0xC0080101`**），**永远不可能等于 0x1**，
于是 nvmap 的 6 条命令全部落到 `default: return NotImplemented`。

单进程的 nvmap 是好的（`nvmap::Ioctl1` 先看 `command.group == 0x1`，再看 `command.cmd`），
所以双进程下 guest 的 `IocCreate → IocAlloc` 全部失败，拿不到 GPFIFO/命令缓冲区，GPU channel
建立中止——这正是 `SetErrorNotifier` / `ChannelSetTimeout` / `ChannelSetTimeslice` 三条
ioctl 在双进程里完全消失、guest 改走 profiling 路径的原因。

修复：让 `HandleNvmap()` 接收完整的 `Ioctl`，先校验 group，再用 `command.cmd` 分发
（`src/suyu_gfx/nvdrv_server.cpp:1906` 起）。

> 机械覆盖比对的结果：单进程的 `nvhost_gpu`（Ioctl1 14 条 + Ioctl2 1 条）、
> `nvhost_ctrl_gpu`（Ioctl1 10 条 + Ioctl3 3 条）、`nvhost_as_gpu`（Ioctl1 8 条 +
> Ioctl3 1 条）、`nvmap`（Ioctl1 6 条）、`nvhost_ctrl`（Ioctl1 7 条）在前端的 case 表里
> **都有对应项**；没有“命令号缺失”的情况。真正不生效的是 `nvmap` 的 6 条——case 存在，
> 但分发键用错了（raw 与 cmd），见 §2。

---

## 2. 证据链

### 2.1 已由代码证明的部分

1. `HandleFrame()`（`nvdrv_server.cpp:388-389`）构造 `Ioctl command{ .raw = request->command }`，
   随后 nvmap 分支调用 `HandleNvmap(request->command, ...)`（修复前 `:423`）。
2. `HandleNvmap(u32 command, ...)`（修复前 `:1844`）的 `switch (command)` 直接与
   `GfxIpc::Nvdrv::kNvmapCmdCreate`（`nvdrv_wire.h:464` = `0x1`）等常量比较。
3. `Ioctl` 的位域定义（`src/core/hle/service/nvdrv/nvdata.h:93-100`）：
   `cmd` = bit 0..7，`group` = bit 8..15，`length` = bit 16..29，`is_in` = bit 30，
   `is_out` = bit 31。nvmap 的 `group` 恒为 `0x1`，所以 raw 至少带 `0x100`；真实的
   `IocCreate` 参数块是 8 字节、双向，典型 raw 为 **`0xC0080101`**，更不可能等于 `0x1`。
4. 结果：nvmap 的 `0x1/0x3/0x4/0x5/0x9/0xe` 全部返回 `NvResult::NotImplemented (0x1)`，
   且**不写任何 output**；后端 `Module::TrackRemoteNvmapResult()` 只在 `Success` 时记录，
   所以 `remote_nvmap_handles` 始终为空。guest 即使继续发 `IocAlloc`，后端
   `ForwardRemoteNvmapAlloc()` 也会以 `InvalidAddress` 拒绝。
5. 前端对 nvmap 失败**没有任何日志**（default 分支静默返回），后端只在
   `ForwardRemoteNvmapAlloc` 的查找失败时打 Error。因此现有两份日志里看不到它，完全符合
   “后端 nvdrv 只有 5 行、前端日志丢失”的现场。

### 2.2 由现场推断的部分（guest 二进制不在仓库内）

6. guest 的 nvidia 驱动在 GPU 初始化早期必须先用 nvmap 创建/分配 GPFIFO 与命令缓冲区；
   nvmap 全失败后，NVN 的 channel 建立中止在 `BindChannel`/`AllocGPFIFO` 之前，
   所以单进程可见的 `SetErrorNotifier`（`nvhost_gpu.cpp:163`）、`ChannelSetTimeout`
   （`:429`）、`ChannelSetTimeslice`（`:435`）三条不会出现。
7. 随后 NVN 退回 profiling 设备，打开 `/dev/nvhost-prof-gpu`；该拒绝在
   `nvdrv_interface.cpp:38-44`，两条路径都会走，并不是 remote 专有 bug。
8. 初始化失败在 guest 侧留下未填充的回调/结构体指针，最终 `BLR Xn`（Xn=0）导致
   `PC=0x0`、回溯 `PC=0x4`。这与 P6.1 文档 §9.1 记录的同一签名（空函数指针 → 跳 0）
   一致；具体是哪一条 guest 路径本仓库无法读取，**此处只能标记为推断**。

---

## 3. 逐命令差异表

列说明：

- **单进程**：`src/core/hle/service/nvdrv/devices/*` 的行为与返回值。
- **前端修复前 / 修复后**：`src/suyu_gfx/nvdrv_server.cpp`。
- **走岔**：是否可能改变 guest 的分支。`是（根因）` 表示已证明会让 guest 的初始化失败；
  `可能` 表示返回值/回显不同但无法确定 guest 是否依赖；`否` 表示语义等价。

### 3.1 nvmap（group `0x1`，Ioctl1 only）

| group/cmd | 单进程行为与返回值 | 前端修复前 | 前端修复后 | 走岔 |
|---|---|---|---|---|
| `0x1/0x1` IocCreate | `CreateHandle(AlignUp(size,4K))`；size=0 → `BadValue(0xB)`；否则 Success + handle | default → `NotImplemented(0x1)`（raw 例：`0xC0080101` 永不匹配 `0x1`） | Success / BadValue + 回显 | **是（根因）** |
| `0x1/0x3` IocFromId | id=0 → BadValue；未注册 → BadValue；否则 Duplicate + Success + handle | 同上 NotImplemented | 同单进程 | **是（根因）** |
| `0x1/0x4` IocAlloc | 校验 handle/align/allocated；成功分配并把 guest VA 锁进页表；Success | 同上 NotImplemented | Success / BadValue / InsufficientMemory | **是（根因）** |
| `0x1/0x5` IocFree | handle=0 → Success；未知句柄也 Success；否则减 dupes，最后释放 | 同上 NotImplemented | Success | **是（根因）** |
| `0x1/0x9` IocParam | handle=0/未知 → BadValue；param 1..6 → Success + result（Base 固定 `-22`） | 同上 NotImplemented | 同单进程 | **是（根因）** |
| `0x1/0xe` IocGetId | handle=0 → BadValue；未知 → `AccessDenied(0x30010)`；否则 Success + id | 同上 NotImplemented | 同单进程（本次补上 handle=0 分支） | **是（根因）** |
| 其它 cmd / 其它 group | `NotImplemented(0x1)` | NotImplemented | NotImplemented | 否 |

### 3.2 nvhost-gpu

| group/cmd | 单进程行为与返回值 | 前端修复前 | 前端修复后 | 走岔 |
|---|---|---|---|---|
| `0x0/0x3` GetWaitbase | `value=0`，Success，回显整块 | 同 | 同 | 否 |
| `0x0/其它` | NotImplemented | `NotSupported(0x2)` | NotImplemented | 可能（guest 探测时区分 0x1/0x2） |
| `'H'/0x1` SetNVMAPfd | 只记录 `nvmap_fd`（该字段全树不再被读取），Success | 同（记录 + 回显） | 同 | 否 |
| `'H'/0x3` ChannelSetTimeout | 只打日志，Success | 同 | 同 | 否 |
| `'H'/0x8` SubmitGPFIFO（Ioctl1，headers 在 input 尾部） | 读 `num_entries` 个 header，提交；header 不足 → `InvalidSize(0xA)` | 正常路径同；header 不足时报 `InvalidAddress(0x9)` | 同前（错误码仍为 0x9） | 可能（错误码不同；guest 正常不会发不足的 header） |
| `'H'/0x8` 经 Ioctl2 | `NotImplemented`（Ioctl2 只支持 0x1b） | `NotSupported` | NotImplemented | 可能 |
| Ioctl2 除 `'H'/0x1b` 外的任意命令 | `NotImplemented`（`nvhost_gpu::Ioctl2` 只认 0x1b） | 被当成 Ioctl1 执行，可能返回 Success | NotImplemented（已加方法门） | **是（语义）**（正常 guest 不会这么发） |
| `'H'/0x9` AllocateObjectContext | class 映射 6 类；非法 → BadParameter；重复 → AlreadyAllocated；否则 Success | 结果同，但两个失败分支不回显 | 同 + 失败回显 | 否（结果一致） |
| `'H'/0xb` ZCullBind | 记录 va/mode，Success | 同 | 同 | 否 |
| `'H'/0xc` SetErrorNotifier | 只打 Warning，Success | 同 | 同 | 否 |
| `'H'/0xd` SetChannelPriority | 0x32/0x64/0x96 → 1300/2600/5200，Success；否则 BadParameter | 同，但失败不回显 | 同 + 失败回显 | 否 |
| `'H'/0x18` AllocGPFIFOEx | 已初始化 → AlreadyAllocated；未绑 AS → 只回 fence；否则 InitChannel + fence；Success | 同（`program_id` 传 0） | 同 + 失败回显 | 否（program_id 是渲染 workaround，见 §6） |
| `'H'/0x1a` AllocGPFIFOEx2 | 与 0x18 完全同 | 同 | 同 | 否 |
| `'H'/0x1b` SubmitGPFIFO（Ioctl1 kickoff） | 从 `params.address` 读 header；fence 逻辑逐字节相同 | 后端把 address 翻译成页表附录，前端按 PA 读；语义等价 | 同 | 否（前提：address 是真实 GPFIFO VA） |
| `'H'/0x1d` ChannelSetTimeslice | 1000..5000 → Success；否则 BadParameter | 同，但失败不回显 | 同 + 失败回显 | 否 |
| `'H'/其它` | NotImplemented | NotSupported | NotImplemented | 可能 |
| `'G'/0x14` SetClientData | 记录，Success | 同 | 同 | 否 |
| `'G'/0x15` GetClientData | 返回记录值，Success | 同 | 同 | 否 |
| `'G'/其它` | NotImplemented | NotSupported | NotImplemented | 可能 |
| Ioctl2 `'H'/0x1b` | 从 inline input 读 header；Success | 同 | 同 | 否 |
| Ioctl3 任意 | NotImplemented | NotSupported | NotImplemented | 可能 |

### 3.3 nvhost-ctrl-gpu

| group/cmd | 单进程行为与返回值 | 前端修复前 | 前端修复后 | 走岔 |
|---|---|---|---|---|
| Ioctl1 `'G'/0x1` ZCullGetCtxSize | `size=1`，Success | 同 | 同 | 否 |
| Ioctl1 `'G'/0x2` ZCullGetInfo | 10 个固定字段，Success | 同 | 同 | 否 |
| Ioctl1 `'G'/0x3` ZBCSetTable | type>2 → BadParameter；1/2 更新表；Success；**失败仍回显 input** | 同，且本来就先回显 | 同 | 否 |
| Ioctl1 `'G'/0x4` ZBCQueryTable | 非法 type/index → BadParameter；成功填充；**失败仍回显 input** | 失败分支不回显（guest 看到全零 output） | 已补回显 | 可能 |
| Ioctl1 `'G'/0x5` GetCharacteristics1 | 填充 gc + buf_size=0xA0 + buf_addr=0xdeadbeef，Success | 同（`MakeGpuCharacteristicsArgs()`） | 同 | 否 |
| Ioctl1 `'G'/0x6` GetTPCMasks1 | size≠0 → tcp_mask=3；Success | 同 | 同 | 否 |
| Ioctl1 `'G'/0x7` FlushL2 | no-op，Success | 同 | 同 | 否 |
| Ioctl1 `'G'/0x14` GetActiveSlotMask | slot=7，mask=1，Success | 同 | 同 | 否 |
| Ioctl1 `'G'/0x15` PmuGetGpuLoad | `pmu_gpu_load=100`，Success | 同 | 同 | 否 |
| Ioctl1 `'G'/0x1c` GetGpuTime | `CoreTiming().GetGlobalTimeNs()`，Success | `Gpu()->GetTicks()`（前端是每次调用自增的计数器） | 未改（见 §6） | 可能（值语义不同，未证实） |
| Ioctl1 其它 | NotImplemented | NotSupported | NotImplemented | 可能 |
| Ioctl2 任意 | `NotImplemented`（`nvhost_ctrl_gpu::Ioctl2` 全落 UNIMPLEMENTED） | 被当成 Ioctl1 执行，可能返回 Success | NotImplemented | **是（语义）**（guest 若用 Ioctl2 会得到相反结果） |
| Ioctl3 `'G'/0x5` GetCharacteristics3 | fixed 176 B + inline 160 B gc，Success | 同 | 同 | 否 |
| Ioctl3 `'G'/0x6` GetTPCMasks3 | fixed + inline u32 tcp_mask，Success | 同 | 同 | 否 |
| Ioctl3 `'G'/0x13` | NotImplemented | 同 | 同 | 否 |
| Ioctl3 其它 | NotImplemented | NotSupported | NotImplemented | 可能 |

### 3.4 nvhost-as-gpu

| group/cmd | 单进程行为与返回值 | 前端修复前 | 前端修复后 | 走岔 |
|---|---|---|---|---|
| `'A'/0x1` BindChannel | 直接把 `gmmu` 挂到目标 `nvhost_gpu` 的 `channel_state->memory_manager`，Success | 后端把 fd 改写成前端 token 后做同样的事；额外校验 token/AS，Success | 同 | 否（校验更严；合法请求结果相同） |
| `'A'/0x2` AllocateSpace | 未初始化 → BadValue；page_size 非法 → BadValue；sparse 小页 → NotImplemented；AS 满 → InsufficientMemory；否则 Success | 同 | 同 | 否 |
| `'A'/0x3` FreeSpace | 未初始化/找不到/尺寸不符 → BadValue；否则 Success | 同 | 同 | 否 |
| `'A'/0x5` UnmapBuffer | 未知 offset 也 Success（与单进程怪癖一致） | 同 | 同 | 否 |
| `'A'/0x6` MapBufferEx | remap/fixed/普通三条路径；BadValue / InsufficientMemory / Success | 同 | 同 | 否 |
| `'A'/0x8` GetVaRegions（Ioctl1） | 未初始化 → BadValue；否则 `buf_size=2*0x18` + 2 个 region，Success | 同 | 同 | 否 |
| `'A'/0x8` GetVaRegions（Ioctl3） | 同上 + inline 2 个 region | 同 | 同 | 否 |
| `'A'/0x9` AllocAsEx | 已初始化 → InvalidState；big page 校验；建两个 FlatAllocator + GMMU；Success | 同（Gpu 未发布时先返回 NotInitialized） | 同 | 否（时序见 §6） |
| `'A'/0x14` Remap | 逐条校验 sparse 分配；BadValue / Success；**WrapVariable 回显 entries** | 执行了但完全不写 output | 已补回显 | 可能 |
| `'A'/其它` | NotImplemented | NotSupported | NotImplemented | 可能 |
| Ioctl2 任意 | NotImplemented | NotImplemented（未分发） | NotImplemented | 否 |
| Ioctl3 除 `'A'/0x8` 外的任意命令 | `NotImplemented`（`nvhost_as_gpu::Ioctl3` 只认 0x8） | 被当成 Ioctl1 执行，可能返回 Success | NotImplemented（已加方法门） | **是（语义）**（正常 guest 不会这么发） |

### 3.5 nvhost-ctrl

| group/cmd | 单进程行为与返回值 | 前端修复前 | 前端修复后 | 走岔 |
|---|---|---|---|---|
| `0x0/0x1b` NvOsGetConfigU32 | 生产模式恒 `ConfigVarNotFound(0x30006)`；WrapFixed **回显 387 B fixed input** | 返回 ConfigVarNotFound，但不回显 | 已补回显 | 可能 |
| `0x0/0x1c` ClearEventWait | slot≥64 → BadParameter；否则 Success + 清事件 | 同（清 watcher + 通知后端起 Clear） | 同 | 否 |
| `0x0/0x1d` EventWait（alloc） | fence 已到 → Success + 值；slot 分配；立即 `Timeout`；BadParameter | 同 | 同 | 否 |
| `0x0/0x1e` EventWaitAsync（direct） | 同上，direct 编码逐位复刻 | 同 | 同 | 否 |
| `0x0/0x1f` EventRegister | 已注册先 Free；Busy / BadParameter / Success | 同 | 同 | 否 |
| `0x0/0x20` EventUnregister | 低 8 位；未注册 → Success；在用 → Busy | 同 | 同 | 否 |
| `0x0/0x21` EventUnregisterBatch | 逐位 Free；任一 Busy 立即返回 | 同 | 同 | 否 |
| `0x0/其它` | NotImplemented | NotSupported | NotImplemented | 可能 |
| Ioctl2 / Ioctl3 | NotImplemented | NotSupported | NotImplemented | 可能 |

### 3.6 其它设备节点

| 设备 | 单进程 | 前端修复前 | 前端修复后 | 走岔 |
|---|---|---|---|---|
| `/dev/nvdisp_disp0` | 所有 ioctl 都是 UNIMPLEMENTED → NotImplemented（只有 `Composite` 有实现） | 所有 ioctl → NotSupported | 所有 ioctl → NotImplemented | 本次已对齐 |
| `/dev/nvhost-nvjpg` | `'H'/0x1` SetNVMAPfd → Success | NotSupported | NotSupported（未桥接） | 无法对齐（见 §6） |
| `/dev/nvhost-nvdec` | `0x0/{0x1,0x2,0x3,0x7,0x9,0xa,0x23}` + `'H'/0x1` 有实现 | NotSupported | NotSupported | 无法对齐（见 §6） |
| `/dev/nvhost-vic` | `0x0/{0x1,0x2,0x3,0x9,0xa}` + `'H'/0x1` 有实现 | NotSupported | NotSupported | 无法对齐（见 §6） |

---

## 4. 重点怀疑方向逐条结论

### A. 未知命令的返回值：**部分成立，但不是本次根因**

- 单进程所有设备的 default 都是 `UNIMPLEMENTED_MSG(...); return NvResult::NotImplemented;`
  （`nvhost_gpu.cpp:104-105`、`nvhost_ctrl_gpu.cpp:81-82`、`nvhost_as_gpu.cpp:65-66`、
  `nvmap.cpp:57-58`、`nvhost_ctrl.cpp:66-67`）。
- 前端修复前有多处 default / early-return 返回 `NotSupported(0x2)`。本次已把**设备处理器内**
  的 default 全部改成 `NotImplemented(0x1)`，并把 Ioctl2/3 的“方法不支持”也统一成 0x1。
- 但 guest 实际会发的命令在单进程里**都有实现**（见 §3），所以“default 返回值不同”本身
  不会让 guest 在建 channel 时失败。它是语义对齐问题，不是本次 PC=0 的触发器。
- 例外是 `nvhost_ctrl_gpu` 的 Ioctl2：修复前前端把它当 Ioctl1 执行，可能返回 Success，
  而单进程必回 NotImplemented。这条已修正，但 guest 正常不会用 Ioctl2 发这些命令。

### B. `WrapFixed` 的失败回显：**确实存在差异，已补齐**

单进程 `WrapGeneric()`（`ioctl_serialization.h:78-82`）在 callable 返回**之后**无条件把
`fixed` 写回 output；`WrapVariable()`/`WrapFixedVariable()` 还会把变长参数写回
（`:84-96`）。前端修复前在以下失败路径上直接 return、output 保持全零：

1. `nvmap` 的**所有**失败路径（这次被 nvmap 的 dispatch bug 掩盖，即使 dispatch 修好也存在）；
2. `nvhost_ctrl_gpu` `'G'/0x4` ZBCQueryTable 的非法 type/index；
3. `nvhost_gpu` `'H'/0x9` 非法 class / 重复 context；
4. `nvhost_gpu` `'H'/0xd` 非法 priority、`'H'/0x1d` 非法 timeslice；
5. `nvhost_gpu` `'H'/0x18`、`0x1a`、`0x8`、`0x1b` 的所有失败返回；
6. `nvhost_as_gpu` `'A'/0x14` Remap（`WrapVariable` 回显 entries）；
7. `nvhost_ctrl` `0x0/0x1b` NvOsGetConfigU32（`WrapFixed` 回显 387 B 参数块）。

以上均已补：在 handler 读取 fixed 块之后、任何可失败的校验之前先 `WriteFixed(output, params)`，
成功路径再写最终值。**没有把任何失败改成成功**，只改 output 内容。

### C. Ioctl3 的 inline_output：**实现正确，无需修改**

- `ParseIoctlResponse()`（`gfx_ipc/nvdrv_wire.h:252-269`）要求
  `out_size == expected_output_size` **且** `payload.size() == 8 + out_size`，其中
  `expected_output_size` 由 `ExchangeIoctl()` 传入 `output.size() + inline_output.size()`
  （`gpu_backend_remote.cpp:337,404-405`）。因此
  `parsed->output.data() + output.size()` 处的 `inline_output.size()` 拷贝不会越界。
- 前端 `SendResponse()`（`nvdrv_server.cpp:2251` 起）写出的 `total` 也是
  `output.size() + inline_output.size()`，与后端期望逐字节一致。
- `GetCharacteristics3` 的 fixed/inline 布局、`0xdeadbeef`、gc 字段都与单进程一致
  （`nvhost_ctrl_gpu.cpp:165-210` 对 `nvdrv_server.cpp` 的 `MakeGpuCharacteristicsArgs()`）。
- 结论：C 不是根因，也没有隐藏的越界。**未改。**

### D. 设备 open 的 fd 分配：**两条路径一致，不消耗多余 fd**

- `nvdrv.h:200` 两条路径共用同一个 `DeviceFD next_fd = 1;`。
- 单进程 `Module::Open()`：先查 `builders`，未知设备名在 `next_fd++` **之前**返回
  `INVALID_NVDRV_FD`（`nvdrv.cpp:317-323`）。
- remote `Module::Open()`：先 `RemoteDeviceKindFromName()`，`nullopt` 时在 `next_fd++`
  **之前**返回（`nvdrv.cpp:298-308`）。两条路径的 fd 序列在相同 open 序列下逐值相同。
- `/dev/nvhost-prof-gpu` 在 `NVDRV::Open()`（`nvdrv_interface.cpp:38-44`）就被拦截，
  两条路径都**不会**进入 `Module::Open`，也都不消耗 fd。
- `Close()` 两条路径都不回收 fd 号；remote 分支额外释放 token / per-device KEvent，
  但不影响后续 fd 数值。
- 结论：D 不是差异点。**未改。**

### E. SetNVMAPfd / AllocObjectContext / channel 状态：**没有漏掉的状态**

- `nvhost_gpu::SetNVMAPfd()`（`nvhost_gpu.cpp:137-142`）只做 `nvmap_fd = params.nvmap_fd`；
  该成员在全树**没有任何读取点**（grep 仅定义/赋值），不参与 channel 建立。
- `AllocateObjectContext()`（`:261-299`）把 `ctxObjs[index]` 置位，唯一用途是重复分配时
  返回 `AlreadyAllocated`；前端用 `std::array<bool,6>` 完全等价。
- `nvhost_gpu` 的 channel 真正建立点是：构造函数里的 `AllocateChannel()`/`AllocateSyncpoint()`
  → `nvhost_as_gpu::BindChannel` 挂 `memory_manager` → `AllocGPFIFOEx` 的 `InitChannel`。
  前端在 `ChannelFor()` / `BindChannel()` / `HandleAllocGpfifo()` 中逐步复刻，
  且 `GpuChannel` 按 token 惰性创建，语义等价。
- 结论：E 不是根因。**未改。**

---

## 5. 修复清单

| 文件 | 位置 | 改动 | 理由（单进程依据） |
|---|---|---|---|
| `src/suyu_gfx/nvdrv_server.cpp` | `HandleFrame()` nvmap 分支 | `HandleNvmap(request->command, ...)` → `HandleNvmap(command, ...)` | 修复根因：nvmap 必须以完整 ioctl 字分发 |
| 同上 | `HandleNvmap()` | 签名改为 `Ioctl`；新增 `command.group != 0x1 → NotImplemented`；`switch (command.cmd)` | 对齐 `nvmap.cpp:32-59` 的 group/cmd 两级判断 |
| 同上 | `HandleNvmap()` 各 case | 读 fixed 后立即 `WriteFixed(output, params)`；`IocFromId` 拒绝未分配句柄；Create 的 `align` 初值为 0 | 对齐 `WrapGeneric()` 的失败回显（`ioctl_serialization.h:78-82`）、`Handle::Duplicate()`（`core/nvmap.cpp:57-62`）与 `Handle` 构造（`:23-26`） |
| 同上 | `HandleNvmap()` IocGetId | `handle == 0 → BadValue` | 对齐 `nvmap.cpp:149-152` |
| 同上 | `HandleFrame()` 初值 | `NotSupported` → `NotImplemented` | 对齐各设备 `UNIMPLEMENTED_MSG → NotImplemented` |
| 同上 | `HandleFrame()` CtrlGpu | Ioctl2 不再走 Ioctl1 表，直接 NotImplemented | 对齐 `nvhost_ctrl_gpu::Ioctl2`（`nvhost_ctrl_gpu.cpp:85-89`） |
| 同上 | `HandleFrame()` Disp | 返回 NotImplemented 并打一次日志 | 对齐 `nvdisp_disp0.cpp:41-57`（全部 UNIMPLEMENTED） |
| 同上 | `HandleNvhostCtrlGpu()` | group/default → NotImplemented；ZBCQueryTable 先回显 | 对齐 `nvhost_ctrl_gpu.cpp:81-82,123-210,324-365` |
| 同上 | `HandleNvhostGpu()` | Ioctl3、Ioctl2（除 `'H'/0x1b`）、各 group/default → NotImplemented；0x9/0xd/0x1d 失败回显 | 对齐 `nvhost_gpu.cpp:54-127,169-181,261-299,435-445` |
| 同上 | `HandleAllocGpfifo()` | 读 fixed 后先回显 | 对齐 `WrapFixed`（`nvhost_gpu.cpp:82-84`） |
| 同上 | `HandleSubmitGpfifo()` | 读 fixed 后先回显 | 对齐 `WrapFixedVariable`（`nvhost_gpu.cpp:72,86`） |
| 同上 | `HandleNvhostAsGpu()` | group/default → NotImplemented；Ioctl3 只放行 `'A'/0x8`；Remap 回显 entries | 对齐 `nvhost_as_gpu.cpp:56,65-66,75-92` 与 `WrapVariable`（`ioctl_serialization.h:84-96`） |
| 同上 | `HandleNvhostCtrl()` | group/method/default → NotImplemented；0x1b 回显 | 对齐 `nvhost_ctrl.cpp:62-67,86-90` |
| 同上 | `UnsupportedCommand()` | 新增 `failure` 参数（默认 NotSupported） | 允许 AsGpu/Disp 在不改变未桥接设备语义的前提下对齐 default |
| `src/suyu_gfx/nvdrv_server.h` | `HandleNvmap` / `UnsupportedCommand` 声明 | 同步签名 | 编译一致性 |

**未改动**：`src/core/hle/service/nvdrv/nvdrv.cpp`、`src/gfx_ipc/nvdrv_wire.h`
（本次没有发现必须修改的后端/wire 问题）；单进程设备实现一行未动。

---

## 6. 已知但本次未修复 / 无法确定的差异

1. **`GetGpuTime` 的时间基**
   单进程返回 `CoreTiming().GetGlobalTimeNs()`（`nvhost_ctrl_gpu.cpp:376-380`）；
   前端返回 `Gpu()->GetTicks()`，而在 suyu_gfx 里 `FrontendGfxPlatform::GetGPUTicks()`
   是“每次调用 +1”的计数器（`src/suyu_gfx/main.cpp:511-516`）。两者都是单调值，但量级/语义
   不同。**无法确定 guest 是否依赖它**；把前端改成 host `steady_clock` 会改变 guest 可见的
   时间基，属于猜测，本次不改，只记录。

2. **`AllocGPFIFO` 的 `program_id`**
   单进程传 `session->process->GetProgramId()`（`nvhost_gpu.cpp:194-208`）；
   前端没有 guest 进程，传 `0`。该值只影响 `vk_rasterizer.cpp:1441` 的 D24 depth-bias
   workaround 命中列表，不影响 channel 建立。要精确对齐需要扩展 wire 传 program id，
   本次不做。

3. **GPU 尚未发布时的 B3/B4 时序**
   前端 reader 线程先于 `CreateGPU()` 启动（`src/suyu_gfx/main.cpp:898-911`），
   `Gpu()` 为 null 时 B3/B4 返回 `NotInitialized`。单进程在 guest 跑到这里时 GPU 必然存在。
   正常启动顺序下前端 Vulkan 初始化远早于 guest 6 s 的 nvdrv 初始化，**本次未观察到它触发**；
   如果修复 nvmap 后仍失败，应优先检查 `SUYU_GFX GPU READY` 是否早于 guest 的
   `AllocAsEx`。

4. **未桥接设备**
   `nvhost-nvdec` / `nvhost-vic` / `nvhost-nvjpg` 在单进程有实现，前端整体返回
   `NotSupported`。这需要真正的设备实现，不属于“对齐一个返回值”能解决的差异。

5. **remote `Close()` 不回收 channel syncpoint**
   单进程设备析构会 `FreeSyncpoint()`；前端 state 常驻，syncpoint 不复用。guest 只把
   fence id 当不透明值使用，未发现行为差异，但多次 open/close 会泄漏 id。

6. **后端转发层的短路径不回显**
   `ForwardRemoteNvmapAlloc` / `ForwardRemoteBindChannel` / `ForwardRemoteSubmitGpfifo` /
   `ForwardRemoteCtrlEvent` 的部分非法参数分支在转发前就返回，output 保持零。这些分支对应
   单进程会解引用空设备/断言或 guest 不可能正常发出的请求，本次不改。

---

## 7. 建议的验证顺序

1. 重新编译 `suyu` 与 `suyu_gfx`。
2. 单进程回归：不设 `SUYU_GFX_PROCESS`，确认 30 s 日志仍无 Critical/Error，`SetErrorNotifier`
   / `ChannelSetTimeout` / `ChannelSetTimeslice` 三条仍在 ~4.6 s 出现（单进程一行未改）。
3. 双进程：确认 `suyu_gfx_log.txt` 出现（D1 已落盘），并按顺序检查：
   - `nvdrv_server.cpp` 里有 `nvmap IocCreate` / `IocAlloc` 的 DEBUG 记录或至少不再有
     `NotImplemented` 响应；
   - `(remote) BindChannel: nvhost-gpu token ... -> GMMU ...`（Info）；
   - `(remote) AllocGPFIFO: channel bind_id=... syncpoint=...`（Info）；
   - 后端 `suyu_log.txt` 再次出现 `SetErrorNotifier` / `ChannelSetTimeout` /
     `ChannelSetTimeslice`，且不再出现 `/dev/nvhost-prof-gpu`。
4. 若仍出现 `PC=0x4`：先看前端日志是否走到 `BindChannel`/`AllocGPFIFO`；没走到则查
   `AllocAsEx` 是否返回 `NotInitialized`（GPU 未发布）或 `MapBufferEx` 的
   `could not pin handle`（翻译/页表问题）；走到了则问题在 B4 提交之后，不再是本文件的差异。

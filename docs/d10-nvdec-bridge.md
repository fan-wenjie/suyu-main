# D10：P5 桥补全 NvDec / NvJpg / Vic（消除双进程 PC=0）

> ## 验证记录
>
> | 轮次 | 权限档（实际生效） | 结果 |
> |---|---|---|
> | D10-1 写代码 | workspace-write | 补丁与报告落盘；**未编译** |
> | D10-2 编译验收 | 声称 danger-full-access，实测仍是 workspace-write | 前台 shell 与后台 job 全部被同一处授权错误拦下 → **仍未编译、未运行** |
> | **D10-3 编译 + 调试 + 验收（本轮）** | **danger-full-access（shell 可用）** | **首次编译一次通过；15 s 冒烟 / 45 s 验收全项通过；90 s 长跑暴露并修掉一处「低区映射提前拆除」的 use-after-unmap（§12.4），修复后两次 90 s 干净跑完** |
>
> 本轮的实际结论见 **§12（本轮验证记录）** 与 **§13（剩余风险/未覆盖命令）**。
> §1-§10 保持第一轮写下的**静态核对**内容不变，其中被本轮运行证伪/补强的地方在 §12.6 逐条标注。
> §11 是上一轮留的「待勾选清单」，本轮结果已回填进 §12.3，§11 保留原文作为对照。

---

## 1. 一句话结论

guest 在 36 s 打开 `/dev/nvhost-nvdec` 做视频播放，第一枪是 `0x40044801`（group `'H'`
cmd `0x01` = `SetNVMAPfd`，4 字节输入、无输出）。P5 桥的 `HandleFrame()` default 分支把
kind 7/8/9 整体回成 `NotSupported(0x2)`，而单进程这三个设备**都有实现**；guest 对这个错误值
零容忍，于是 `38.754 s` 拿到 `result=0x2`，`1 ms` 后跳 `PC=0`。

本次补丁在 `src/suyu_gfx/nvdrv_server.{h,cpp}` + `src/gfx_ipc/nvdrv_wire.h` 内实现了
kind 7/8/9 的**全部**命令：`nvhost-nvdec` 的 7 条 group `0x0` 命令 + `'H'/0x1`，
`nvhost-vic` 的同构 5 条 + `'H'/0x1`，`nvhost-nvjpg` 的 `'H'/0x1`。`Submit` 的 cmdlist 不再被
丢弃：它按单进程语义切片、经前端 nvmap 影子解析到 host 页、交给该通道自己的 worker 线程，
最终落到本进程 `Host1x` 里的 `Tegra::Host1x::Nvdec` / `Vic` 上真正解码。

---

## 2. 缺口证据

### 2.1 raw `0x40044801` 解码

`Ioctl` 的位域（`core/hle/service/nvdrv/nvdata.h:93-100`）：

```
raw = 0x40044801
cmd    =  bits 0..7    = 0x01
group  =  bits 8..15   = 0x48 = 'H'
length =  bits 16..29  = 0x004  (4 字节)
is_in  =  bit 30       = 1
is_out =  bit 31       = 0
```

即 **`'H'/0x1`、输入 4 字节、无输出**，对应
`nvhost_nvdec_common::SetNVMAPfd(IoctlSetNvmapFD{s32 nvmap_fd})`
（`nvhost_nvdec_common.h:34-37`、`nvhost_nvdec.cpp:46-53`）。单进程的实现是纯状态记录 + `Success`
（`nvhost_nvdec_common.cpp:77-82`）。`is_out=0` 也解释了为什么这条 ioctl 的 output 是空 span：
`WrapGeneric()` 的失败/成功回显在 `output.size() == 0` 时不写任何字节
（`ioctl_serialization.h:78-82`）。

### 2.2 旧行为为什么致命

| 位置 | 旧行为 |
|---|---|
| `nvdrv_server.cpp` `HandleFrame()` default | `UnsupportedCommand(...)` → `NotSupported(0x2)`，日志 `"device node is not part of the P5 bridge yet"` |
| 单进程同一条 ioctl | `Success(0x0)`，无副作用 |

`0x2`（`NotSupported`）在 guest 驱动里是「设备存在但不支持该操作」，`0x1`（`NotImplemented`）
才是「未实现」。三个设备节点在单进程**每条正常命令都有实现**，所以前端整体回 `0x2` 是纯粹的
语义错误；guest 拿到它以后走进了崩溃路径（`arm_dynarmic_64.cpp:156`，`PC=0x4`）。
这条与 `docs/d2-ioctl-diff.md` §4.A 的结论一致：default 返回值本身不是根因，**但「本该有实现
的设备整类回 0x2」是**。

---

## 3. 实现总览

```
HandleFrame()                             nvdrv_server.cpp
 ├─ DeviceKind::NvDec  → HandleNvhostNvDec    ─┐
 ├─ DeviceKind::Vic    → HandleNvhostVic      ─┴→ HandleNvhostNvDecCommon(kind)
 └─ DeviceKind::NvJpg  → HandleNvhostNvJpg      （只有 'H'/0x1）
```

新增（全部在 `src/suyu_gfx/nvdrv_server.{h,cpp}` 与 `src/gfx_ipc/nvdrv_wire.h`）：

| 单元 | 作用 | 对照的单进程代码 |
|---|---|---|
| `Host1xChannel`（.cpp 内的嵌套 struct） | 一个 nvdec/vic 通道：Host1x `devices[]` 槽位、通道 syncpoint、命令队列、worker 线程、CDmaPusher 的解析状态 | `nvhost_nvdec_common` 实例 + `Host1x::StartDevice()` 造出的 `CDmaPusher` |
| `HandleNvhostNvDec` / `HandleNvhostVic` | 三行转发，设备差异只在 `kind` | `nvhost_nvdec.cpp:23-58` / `nvhost_vic.cpp:23-56` |
| `HandleNvhostNvDecCommon` | 真正的分发表（group `0x0` / `'H'` / Ioctl2-3 / default） | 同上 |
| `HandleNvhostNvJpg` | 只有 `'H'/0x1`，其余 NotImplemented | `nvhost_nvjpg.cpp:19-36` |
| `NvDecSubmit` | cmdlist 提交（切片 / 影子计数 / nvmap 读 / 入队 / 回写 fence） | `nvhost_nvdec_common.cpp:84-129` |
| `NvDecMapBuffer` / `NvDecUnmapBuffer` | 低区 GMMU 映射 / 解除 | `nvhost_nvdec_common.cpp:143-164` |
| `Host1xWorkerMain` / `ExecuteHost1xCommand` | CDmaPusher 的提交模式状态机 + 方法分发 | `video_core/cdma_pusher.cpp:27-127` |
| `ReadNvmapRange` | 从前端 nvmap 影子（PA 页列表）+ 共享 backing 读字节 | `CpuGuestMemory(..., SafeRead)`（`nvhost_nvdec_common.cpp:113-117`） |
| `PinNvmapHandleLowArea` / `UnpinNvmapHandleLowArea` / `ReleaseLowAreaMapping` | SMMU pin **+** Host1x 低区 GMMU 映射（延迟回收，见 §5.2/§12.4） | `NvMap::PinHandle/UnpinHandle/FreeHandle`（`core/nvmap.cpp:163-294`） |
| `SyncpointPool::IsReserved` | 只读查询，让 `IncrementSyncpointMaxExt` 的「未分配 → 0」语义可复刻 | `core/syncpoint_manager.cpp:87-96` |
| `nvdrv_wire.h` `NvDec*` 结构 | 8 个 POD + 4 个命令常量，逐字段 `static_assert` | `nvhost_nvdec_common.h:34-118` |

**没有**新增任何对 `video_core`、`core`、`gfx_ipc/channel.*`、`suyu_gfx/main.cpp` 的改动；
RC1/H5/H1/H2 四处逻辑与 D8 探针一行未动。

---

## 4. 命令覆盖表

依据列给的是**单进程**文件:行号；「返回值」列是前端现在返回的值，未特别说明时与单进程逐值相同。

### 4.1 `/dev/nvhost-nvdec`（kind 7）—— 分发表 `nvhost_nvdec.cpp:25-54`

| group | cmd | 命令 | 前端实现 | 返回 | 依据 |
|---|---|---|---|---|---|
| `0x0` | `0x01` | `Submit` | ✅ `NvDecSubmit` | `Success` / `InvalidState` / `InvalidAddress` / `BadValue` / `InvalidSize` | `nvhost_nvdec.cpp:28-29` → `nvhost_nvdec_common.cpp:84-129` |
| `0x0` | `0x02` | `GetSyncpoint` | ✅ 返回通道 syncpoint | `Success` | `:30-31` → `:131-135` |
| `0x0` | `0x03` | `GetWaitbase` | ✅ `value = 0` | `Success` | `:32-33` → `:137-141` |
| `0x0` | `0x07` | `SetSubmitTimeout` | ✅ stub，不存值 | `Success` | `:34-35` → `:166-169` |
| `0x0` | `0x09` | `MapBuffer` | ✅ 低区 pin，回写 `map_address` | `Success`（pin 失败也 Success + 地址 0） | `:36-37` → `:143-152` |
| `0x0` | `0x0a` | `UnmapBuffer` | ✅ unpin；entry 与 fixed 块清零 | `Success` | `:38-39` → `:154-164` |
| `0x0` | `0x23` | `GetClkRate` | ✅ `clk_rate=614400000, module_id=0` | `Success` | `:40-41` → `:171-176` |
| `'H'` | `0x01` | `SetNVMAPfd` | ✅ 记录 fd（全树无读取点） | `Success` | `:47-52` → `:77-82` |
| 其它 | — | — | ❌ 一次性 ERROR 日志 | `NotImplemented` | `:56-57`（`UNIMPLEMENTED_MSG`）|
| Ioctl2 | — | — | ❌ | `NotImplemented` | `:60-64` |
| Ioctl3 | — | — | ❌ | `NotImplemented` | `:66-70` |

### 4.2 `/dev/nvhost-vic`（kind 9）—— 分发表 `nvhost_vic.cpp:25-52`

与 4.1 相同，**去掉** `0x07` `SetSubmitTimeout` 与 `0x23` `GetClkRate`（VIC 没有这两条，
落 default）。`0x01/0x02/0x03/0x09/0x0a/'H'/0x1` 全部实现，依据 `nvhost_vic.cpp:26-49`。

### 4.3 `/dev/nvhost-nvjpg`（kind 8）—— 分发表 `nvhost_nvjpg.cpp:21-36`

| group | cmd | 前端实现 | 返回 | 依据 |
|---|---|---|---|---|
| `'H'` | `0x01` | ✅ `SetNVMAPfd`（记录 fd） | `Success` | `nvhost_nvjpg.cpp:22-29`、`:53-58` |
| 其它 | — | ❌ 一次性 ERROR | `NotImplemented` | `:34-35` |
| Ioctl2/3 | — | ❌ | `NotImplemented` | `:38-48` |

> NvJpg 在单进程**没有** Host1x 通道、没有 Submit、`OnOpen/OnClose` 都是空函数
> （`nvhost_nvjpg.cpp:50-51`），所以 kind 8 到这里就是完整覆盖。

### 4.4 覆盖结论

**单进程实现过的命令，一条都没有漏**；「未实现」只剩下单进程同样回 `NotImplemented` 的三类：
Ioctl2/Ioctl3、未知 group/cmd、以及 VIC 上不存在的 `0x07`/`0x23`。
没有出现 `NotSupported`/`NotInitialized` 被当作「暂时没有」的情况（唯一的 `NotInitialized`
出现在 `WaitForGpu()` 已经等满 120 s 的失败路径上，与 B3/B4 的 RC1 约定一致）。

---

## 5. Submit 链路的数据流

```
guest  ──ioctl('0x0'/0x1)──▶  backend Module::Ioctl1
                                   │  原样转发（该命令不含 guest VA，
                                   │  ForwardRemoteIoctl1 走默认分支）
                                   ▼
                        method 2000 帧 [token][raw][in][out][payload]
                                   ▼
                    frontend HandleFrame → HandleNvhostNvDecCommon
                                   ▼
                             NvDecSubmit(channel)
   ①  输出 = 请求的完整副本（复刻 WrapGeneric 的回显语义）
   ②  校验 4 个 count × 记录大小 ≤ payload 剩余
   ③  按 CommandBuffer → Reloc → RelocShift → SyncptIncr → FenceThreshold
       的顺序切片（与 SliceVectors 完全同序，nvhost_nvdec_common.cpp:96-100）
   ④  每个 SyncptIncr：syncpoints_.Increment(id, n) → fence_thresholds[i]
   ⑤  每个 CommandBuffer：nvmap_handles_[memory_id]
                             → Handle::physical_pages（B2 IocAlloc 的翻译结果）
                             → ReadNvmapRange(offset, words*4) 从共享 backing 拷出
   ⑥  words 入队 Host1xChannel::pending
   ⑦  fence_thresholds 写回输出 16+n0*12+n1*16+n1*4+n2*20 处
                                   ▼
                    Host1xWorkerMain（每通道一个线程）
   CDmaPusher 状态机：SetClass / Incrementing / NonIncrementing / Mask / Immediate
        ├─ class 0x1（Control）→ Tegra::Host1x::Control::ProcessMethod
        └─ 其它 class        → host1x.devices[host1x_fd] 上的
                               Nvdec::ProcessMethod / Vic::ProcessMethod
           其中 host1x 方法 0x0（IncSyncpt）→ SyncpointManager::IncrementGuest + IncrementHost
```

### 5.1 为什么不是 `host1x.PushEntries(fd, cmdlist)`

单进程的等价调用是 `host1x.PushEntries(fd, std::move(cmdlist))`
（`nvhost_nvdec_common.cpp:117`），参数类型是
`Tegra::ChCommandHeaderList` = `Core::Memory::CpuGuestMemory<Tegra::ChCommandHeader, SafeRead>`
（`video_core/cdma_pusher.h:74-75`、`core/memory.h:554-555`），而
`Core::Memory::GuestMemory` 的**唯一**构造函数要求一个 `Core::Memory::Memory&`
（`core/guest_memory.h:43-65`）。`Core::Memory::Memory` 必须由 `Core::System&` 构造
（`core/memory.cpp:883-885`），而 suyu_gfx 进程里**没有** `Core::System`（这是 P4 的前提，
`src/suyu_gfx/main.cpp:19-21`），所以这个容器在前端无法被合法构造。

两条候选路线：

1. **给 `CDmaPusher` 加一个 `PushEntries(std::span<const u32>)` 重载**（正确修法），
   但 `video_core/` 不在本次 writeScope 内；
2. **在本文件内复刻 `CDmaPusher` 的解析循环**（本次采用），只用公开 API：
   `Host1x::devices[]`（public，`host1x.h:185-189`）、
   `Nvdec::ProcessMethod` / `Vic::ProcessMethod`（public override）、
   `SyncpointManager::IncrementGuest/IncrementHost`、
   `Tegra::Host1x::Control::ProcessMethod`（public，`control.h:26`）。

复刻范围与 `video_core/cdma_pusher.cpp:27-96` 逐分支对应，**唯一有意的差别**是
`thi_regs.reg_array[method]` 加了 `method < NUM_REGS` 边界（见 §8.1）。
如果后续允许改 `video_core`，建议按路线 1 收敛，届时本文件的 `Host1xWorkerMain` 可整段删除，
`Submit` 只需把 words 包成新的 span 重载。

### 5.2 为什么必须自己做低区映射（MapBuffer）

`MapBuffer` 的 `map_address` 不是 SMMU 的 DAddr，而是 Host1x **低区 GMMU** 的 GPUVAddr：
`NvMap::PinHandle(handle, true)` 在 `dh_address` 之外还会
`host1x.Allocator().Allocate(aligned_size)` + `host1x.gmmu_manager.Map(...)` 并返回后者
（`core/nvmap.cpp:170-176`、`:231-238`）。解码器解析 nvdec/vic 寄存器时用的正是
`host1x.gmmu_manager`：

- `host1x/codecs/h264.cpp:54,62,184`：`gmmu_manager.ReadBlock(regs.picture_info_offset.Address(), ...)`
- `host1x/vic.cpp:115,789-790,988-989`：`gmmu_manager.ReadBlock/WriteBlock(...)`

所以前端只做 B3 的 SMMU pin 是不够的：`map_address` 回错，guest 会把错误的偏移写进 nvdec
寄存器，解码读到空洞。`PinNvmapHandleLowArea()` 因此做的是「B3 pin + 低区映射」。

**低区映射的生命周期（D10-3 修正）**：单进程的 `NvMap::UnpinHandle()` **不拆映射**，只把
`pins` 减一、把 handle 挂到 `unmap_queue` 上（`core/nvmap.cpp:242-258`），真正的
`gmmu_manager.Unmap()` 只发生在 `FreeHandle()`（`:288-294`）或 SMMU 空间不足时的回收
（`:211-223`）。第一轮把 Cleanup 写成了「最后一个 pin 释放时立即拆」，这在单进程里看不出问题，
在双进程里却是 use-after-unmap：cmdlist 的 worker 是异步的，guest 可以在自己的 list 还在
`Vic::Execute()` 里跑的时候发 `UnmapBuffer`。本轮按单进程语义改成延迟回收，见 §12.4。

---

## 6. 同步点 / Waitbase

| 语义 | 单进程 | 前端 |
|---|---|---|
| 通道 syncpoint 分配 | `AllocateSyncpoint(false)`，即共享池里第一个空闲（`nvhost_nvdec_common.cpp:64-70`） | `syncpoints_.Allocate()`（同一个 `SyncpointPool`；构造函数已保留 26/27/`0xC`/`0x36`/`0x37`，所以首个分配就是 `1`） |
| `GetSyncpoint` | 回通道 syncpoint（`:131-135`） | 同 |
| `GetWaitbase` | 回 0（`:137-141`） | 同 |
| `Submit` 的增量 | `IncrementSyncpointMaxExt(id, n)` → `counter_max`（`core/syncpoint_manager.cpp:87-96`） | `syncpoints_.Increment(id, n)` → `max_value[id]`，**同一个影子池**，GPU 提交路径也用它 |
| 真实计数器何时动 | cmdlist 里的 host1x 方法 `IncSyncpt` → `IncrementGuest` + `IncrementHost`（`cdma_pusher.cpp:110-117`） | worker 里 `ExecuteHost1xCommand` 的 `ThiMethod::IncSyncpt` 分支 |
| 未分配 syncpoint 的增量 | `ASSERT(false)` 后回 0 | 一次性 WARNING，回 0，**不改任何计数** |

结论：**没有引入新的计数漂移源**。影子池（`SyncpointPool`）与真实
`Tegra::Host1x::SyncpointManager` 的分工与 B4 完全一致：`Submit` 只推进影子
`counter_max` 并把新值作为 fence threshold 交给 guest；真实计数器仍然只由 cmdlist 里的
`IncSyncpt` 推进。H3 的影子/真实 drift 现象因此不受影响（本补丁既不加速也不掩盖它）。
本轮实测也印证了这一点（§12.6：drift 稳定在 0-4，不单调增长）。

---

## 7. 线程模型与关闭顺序

| 线程 | 职责 | 与本次改动的关系 |
|---|---|---|
| reader（`main.cpp`） | 唯一的 `HandleFrame()` 调用者；所有 ioctl 在这里执行 | 新增 `Submit`/`MapBuffer`/`UnmapBuffer`/`GetSyncpoint` 的分发；`Submit` 只做「读 + 入队」，不阻塞 |
| 每通道 worker（新增） | 解析该通道的 cmdlist 并调用 `ProcessMethod` | 等价于单进程 `CDmaPusher` 的 jthread；`WaitSyncpt` 阻塞发生在这里，**不在** reader 上 |
| GPU 线程 | 真实渲染/解码 | 不变 |
| presentation / signal / D8 心跳 | 不变 | 不变 |

关闭顺序（`main.cpp:1644-1669` 未改）：

```
reader.join() → gpu->ShutdownThread() → presentation.join()
              → nvdrv_server.ReleaseGpuState()   ← states_.clear() 析构 Host1xChannel
                                                 → ~Host1xChannel 置 stopping、notify、join
              → gpu.reset()                      ← Host1x 此时才销毁
```

`ReleaseGpuState()` 在 GPU 之前清空 `states_`，所以 worker 线程总是在它调用的
`Host1x`/`devices[]` 还活着时被 join。worker 在处理每条 word 前检查 `stopping`，
撤销一个长 cmdlist 是毫秒级的。

**已知风险**：若某个 cmdlist 里的 host1x `WaitSyncpt` 等一个永远不会到达的值，worker 会停在
`SyncpointManager::WaitHost`（无超时），此时析构会等它——这与单进程 `CDmaPusher`
的 jthread 行为同类（`~CDmaPusher` 也是 join）。正常 nvdec cmdlist 只用 `IncSyncpt`，
VIC 的等待对象是 nvdec 的 syncpoint，由另一条通道的 worker 推进，所以不会自锁。
（本轮 45 s / 90 s 运行的收尾阶段也没有出现析构期卡死。）

---

## 8. 错误语义与有意的防御性偏离

原则：**除非法参数外不用 `NotSupported`/`NotInitialized` 表示「暂时没有」**。
下表是仅有的几处与单进程**行为**不同的地方，全部只在「guest 不可能发出的请求」上生效，
返回值也仍然落在单进程会用的那几个值里。

| # | 位置 | 单进程 | 前端 | 理由 |
|---|---|---|---|---|
| 1 | `Submit`：4 个 count 之和 > payload | 直接按 count 分配，缺的部分被 `SliceVectors` 零填；通常随后 `GetHandle(0)` 失败回 `InvalidState` | `BadValue` + 一次性 ERROR | 不能让 guest 声明的 count 直接决定分配大小 |
| 2 | `Submit`：单条 cmdlist > `kMaxNvDecCommandWords`（0x40000 words = 1 MiB） | 无上限 | `InvalidSize` | 同上；真实 cmdlist 只有几百 word |
| 3 | `Submit`：`offset + words*4` 超出该 handle 的 PA 页列表 | `SafeRead` 读到哪算哪（越界页返回 0） | `InvalidAddress` + ERROR | 前端没有 guest 页表，只能以 handle 的翻译范围为准 |
| 4 | `Submit`：`word_count < 0` | `size_t` 提升成一个巨大值 | `InvalidState` | 同上 |
| 5 | worker：`thi_regs.reg_array[method]`，`method ≥ 0x20` | **越界写**（`cdma_pusher.cpp:108`，`method` 是 12 位字段） | 跳过存储 | 上游是内存破坏 bug；只有 `0x0/0xA/0xB` 三个方法会被读回，跳过不影响合法流 |
| 6 | `Submit` 先读完所有 cmdlist 再入队 | 边循环边 `PushEntries` | 出错时一条都不入队 | 只影响错误路径（不会留下半个提交） |
| 7 | 通道 syncpoint 在**首个需要它的 ioctl** 分配 | 在 `nvhost_nvdec` 构造（= `Open`）时分配 | 同左，但触发点更晚 | P5 没有 Open wire method；若期间 GPU 通道抢走一个 id，值会与单进程不同。guest 把 syncpoint id 当不透明值用 |
| 8 | 通道/槽位/syncpoint 永不回收 | `Close` 时 `StopDevice` + `FreeSyncpoint` | 不回收 | 无 Close 帧；`Host1x::devices` 1024 槽、syncpoint 192 个，本轮最多 6 个通道，量级安全。syncpoint 泄漏已在 `docs/d2-ioctl-diff.md` §6.5 登记 |
| 9 | 仍被低区 pin 的 nvmap 被 `IocFree` | `FreeHandle` 走 unmap 队列 | **D10-3 已修**：`ReleaseLowAreaMapping()` 在 `IocFree` 的最后一个 dupe 上拆低区窗口再还 SMMU，不再泄漏（§12.4） | 第一轮记为「不碰 B2」，本轮按单进程 `FreeHandle` 语义补上 |

`NvDrvServer::UnsupportedCommand()` 只用于「单进程也没实现」的命令，且显式传
`NvResult::NotImplemented`，不再有任何路径回 `NotSupported`。

---

## 9. 未覆盖项与对游戏的预期影响

| 项 | 原因 | 对 RichMan11 的预期影响 |
|---|---|---|
| Ioctl2 / Ioctl3 for kind 7/8/9 | 单进程同样回 `NotImplemented`（`nvhost_nvdec.cpp:60-70` 等） | 无：guest 不会用这两种方法发这些命令（本轮 0 次） |
| VIC 的 `0x07` / `0x23` | VIC 的分发表里没有这两条 | 无 |
| 低区映射的泄漏（`IocFree` 时仍 pin 着） | 第一轮未做；D10-3 已按单进程 `FreeHandle` 补齐（§12.4） | 无 |
| `nvhost-nvjpg` 无 Submit | 单进程也没有 | 无（本作未见 nvjpg 使用，90 s 内 kind 8 计数为 0） |
| H3 影子/真实 drift | 任务明确维持现状 | 与 D8/D9 观测一致，不由本补丁改变 |
| 单进程视频路径在 39.6 s 卡死 | video_core/ffmpeg 既有问题，`suyu.exe` 不含 D10 代码 | 与双进程无关；但意味着「视频正确性」缺少单进程正样本（§12.5） |

---

## 10. 与诊断探针的关系

- D8 `StallProbe` 的 `Phase` 枚举**未新增**任何值（否则就改了探针）。新增的等待点不在
  reader 线程的 `HandleFrame()` 里（worker 是独立线程），所以不会出现「`in-flight` 卡住但
  没有 phase」的新形态。
- `Submit` 不再调用 `note push`（`NotePush()` 的语义是「往 GPU 推了命令列表」，属于 B4 的
  观测口径），worker 的工作不会计入 `pushes` 增量。判读 D8 心跳时请注意：
  nvdec 通道的活动**只**体现在 `ioctls` 增量与后端日志上。
- 新增的 ERROR/WARNING 前缀都以 `(remote) nvdec` / `(remote) nvhost-…` 开头，
  与既有 `(remote)` 约定一致，`grep '(remote) nvdec' suyu_gfx_log.txt` 即可单独取用。
- 本轮 watchdog **一次都没响**（修复前响过，见 §12.4），说明 45 s / 90 s 窗口内没有
  `ExchangeIoctl()` 超 3 s 的情况。

---

## 11. 验收判据（首次编译/运行时请逐条对照）

> 本节是 D10-1 写下的「待勾选清单」，**结果已在本轮全部勾上，见 §12.2/§12.3**。原文保留作为对照。

### 11.1 编译

```bat
C:\Users\fanwenjie\WorkBuddy\2026-12-01-08-57-54\_build_suyu.bat
```

关注两类可能的编译问题（作者无法编译自检，已按最保守写法处理）：

1. `Core::Memory::GuestMemory` 相关**不应**出现在本补丁里——若出现，说明改动越界了；
2. `Tegra::Host1x::Control` / `Tegra::ThiRegisters` / `Tegra::ChClassId` 等类型来自
   `video_core/host1x/{control,cdma_pusher}.h`，本文件已显式 include
   `control.h`、`nvdec.h`、`vic.h`（后两者也被 `host1x.h` 带入）。

### 11.2 双进程 45 s

```bash
cd /e/suyu-build/bin
SUYU_GFX_PROCESS=1 SUYU_GFX_WINDOW=1 timeout 45 ./suyu.exe \
  "E:/suyu-data/0100ACB0187C0000 RichMan11 (US) 1.0.0(v0) (1).nsp"
```

前端 `suyu_gfx_log.txt` 应出现（按时间顺序）：

| grep | 期望 | 含义 |
|---|---|---|
| `nvdrv ioctl server ready` | 尾部含 `D10 nvdec/njpg/vic` | 新构建生效 |
| `kind=7` + `raw=0x40044801` | `result=0x00000000` | 原来 `0x2` 的那条已修 |
| `(remote) nvhost-nvdec channel:` | `host1x fd=… type=3 syncpoint=…` | 通道 + syncpoint 建立（type 3 = `ChannelType::NvDec`） |
| `kind=7` + `raw` 含 `0x4008…`/`0xC0…` | `result=0x00000000` | GetSyncpoint/MapBuffer/Submit |
| `cannot run in this process` | **不应**出现 kind 7/8/9 | 否则说明还有命令落到 default |
| `(remote) nvdec Submit:` | **不应**出现 | 出现即 payload 切片或页列表有问题 |
| `result=0x00000002` | **不应**出现 | `NotSupported` 已从这三个设备彻底移除 |

后端 `suyu_log.txt`：

| grep | 期望 |
|---|---|
| `Cannot execute instruction at unmapped address 0x00000000000000` | **不应**出现（本次的核心验收） |
| `PC=0000000000000004` | **不应**出现 |
| `ioctl-trace:` 时间戳 | 连续到 40 s+，不在 36 s 断层 |
| `Critical` | 0 行 |

### 11.3 如果仍然崩

按这个顺序看，能直接定位到本次补丁的哪一段：

1. `(remote) nvhost-nvdec channel:` **没有**出现 → `WaitForGpu()` 返回了 nullptr（GPU 发布
   超时），或 syncpoint 池/槽位分配失败（会有对应 ERROR）。
2. 出现了但紧接着 `(remote) nvdec Submit:` 报错 → 切片/页列表问题：看报错里的
   `handle`、`offset`、`words` 是否与 guest 的 nvmap 分配对得上。
3. 一切干净但 guest 仍跳 `PC=0` → 说明 36 s 那条不是唯一的错误值来源，回到
   `docs/d2-ioctl-diff.md` §7 的排查顺序，重点看**同一时刻后端 ioctl-trace 里是否有别的
   `result` 非 0**。
4. 若game卡在视频而不是崩：看 worker 是否停在 `WaitSyncpt`（可临时在
   `ExecuteHost1xCommand` 的 Control 分支加一行日志），以及 `MapBuffer` 是否回了 0
   （`(remote) nvdec MapBuffer:` WARNING）。

---

## 12. 本轮验证记录（D10-3：编译 + 冒烟 + 验收）

### 12.1 编译

```bat
C:\Users\fanwenjie\WorkBuddy\2026-12-01-08-57-54\_build_suyu.bat
```

| 项 | 结果 |
|---|---|
| 首次编译（第一轮代码原样） | **一次通过**，`cmake --build` 退出码 0，无 error、无新增 warning |
| §11.1 预判的两个雷 | **都没响**：`Tegra::ThiRegisters` / `Control` 的默认成员初始化在 MSVC 下合法；`gmmu_manager.Map(address, d_address, map_size)` 的 `u32 → GPUVAddr` / `u64 → MapSize` 隐式转换被接受 |
| 越界检查 | `Core::Memory::GuestMemory` 未出现在本补丁里（`grep` 无命中），即未偷偷引入 `Core::System` 依赖 |
| 产物 | `suyu_gfx.exe` 17,647,104 B；`suyu.exe` 42,145,280 B |
| 修 §12.4 后二次编译 | 同样一次通过（`nvdrv_server.h` 变更 → 2 个 TU 重编 + 链接，约 40 s） |

### 12.2 15 s 冒烟

命令（`SUYU_GFX_PROCESS=1 SUYU_GFX_WINDOW=1`，15 s 后 `taskkill`）：

| 检查 | 期望（§11.2） | 实测 |
|---|---|---|
| `nvdrv ioctl server ready` | 尾部含 `D10 nvdec/njpg/vic` | ✅ `… B4 submit + KEvent bridge, D10 nvdec/nvjpg/vic)` |
| 进程是否提前退出 | 否 | ✅ 15 s 到点仍在运行 |
| 前端 ioctl-trace | 有 | ✅ 1971 条，最后一条 13.267 s |
| `(remote) nvhost-nvdec channel:` | 出现 | ❌ **15 s 内不会出现** |
| `kind=7 raw=0x40044801 result=0x0` | 出现 | ❌ **15 s 内不会出现** |

> **修正 §11.2 的一个错误预期**：guest 打开 `/dev/nvhost-nvdec` 是 **38 s 左右**（本轮几次运行
> 分别是 38.348 / 38.672 / 37.739 s），15 s 的窗口根本到不了那里。所以 15 s 冒烟只能证明
> 「新构建生效 + 桥本身没崩」，**nvdec 的判据必须用 45 s 运行**。下面就是 45 s 的结果。

### 12.3 45 s 验收（逐项勾选）

运行：`SUYU_GFX_PROCESS=1 SUYU_GFX_WINDOW=1`，45 s 后 `taskkill`；日志为
`E:/suyu-build/bin/user/log/{suyu_log.txt,suyu_gfx_log.txt}`（`flush_line=true`、
`perform_vulkan_check=false`，运行前已确认并改回）。

| # | 判据（任务书 §3 / 本文 §11.2） | 结果 |
|---|---|---|
| 1 | 跑满 45 s，无提前退出 | ✅ 45 s 到点仍在运行；`taskkill` 后两进程都退出 |
| 2 | 后端无 `Cannot execute instruction at unmapped address 0x00000000000000` | ✅ 0 行 |
| 3 | 后端无 `PC=0000000000000004` | ✅ 0 行 |
| 4 | 后端 `Critical` = 0 | ✅ 0 行（`Critical/Error` 合计也是 0；`D8 probe:` watchdog 本轮一次没响） |
| 5 | 后端 ioctl-trace 连续到 40 s+，在 36 s 不断层 | ✅ 10,312 条，`2.281 s → 43.959 s`；38.0-38.5 s 之间仍有 53 条 trace |
| 6 | 前端无 `UnsupportedCommand` 雪球 | ✅ `cannot run in this process` / `no handler in the P5 bridge` 合计 **0** 行 |
| 7 | 前端 kind 7/8/9 不再出现 `result=0x00000002` | ✅ 0 行 |
| 8 | `(remote) nvhost-nvdec channel:` 出现且带 `type=3` | ✅ `38.672 s host1x fd=1 type=3 syncpoint=2`；本次运行共建 6 个视频通道（2 个 nvdec + 4 个 vic，syncpoint 2-7） |
| 9 | 修复前的 `0x40044801` → 现在是 `0x0` | ✅ `38.348 s kind=7 raw=0x40044801 → result=0x00000000`（`0x2` 已彻底消失） |
| 10 | `(remote) nvdec Submit:` 等一次性报错不出现 | ✅ 0 行（切片 / 页列表 / 负 word_count / 超长 cmdlist 的错误路径一次都没触发） |
| 11 | `MapBuffer` 不出现「回 0」的 WARNING | ✅ 0 行 |
| 12 | 前端 `Error`/`Critical` | ✅ 仅 2 行，都在 `43.288 s`：`Receive() failed` + `failed to send an event signal`，即 `taskkill` 拆管道时的正常收尾 |

**45 s 运行里 guest 实际发出的 kind 7/9 命令（全部 `result=0x00000000`）**：

| kind | raw | 命令 | 次数 |
|---|---|---|---|
| 7 | `0x40044801` | `'H'/0x1` SetNVMAPfd | 4 |
| 7 | `0x40040007` | `0x0/0x7` SetSubmitTimeout | 2 |
| 7 | `0xC0080002` | `0x0/0x2` GetSyncpoint | 2 |
| 7 | `0xC00C0009` / `0xC15C0009` / `0xC16C0009` | `0x0/0x9` MapBuffer（1 / 42 / 44 条 entry） | 2 / 2 / 122 |
| 7 | `0xC15C000A` / `0xC16C000A` | `0x0/0xa` UnmapBuffer | 2 / 122 |
| 7 | `0xC0340001` / `0xC0400001` / `0xC0580001` | `0x0/0x1` Submit（52 / 64 / 88 字节请求） | 2 / 14 / 110 |
| 9 | `0x40044801` | SetNVMAPfd | 4 |
| 9 | `0xC0080002` | GetSyncpoint | 4 |
| 9 | `0xC03C0009` / `0xC03C000A` | MapBuffer / UnmapBuffer（42 条 entry） | 113 / 113 |
| 9 | `0xC04C0001` | Submit（76 字节） | 113 |

未出现：`0x0/0x3` GetWaitbase、`0x0/0x23` GetClkRate、任何 kind 8（nvjpg）命令 —— 对应
§13.1 的「未运行时覆盖」项。

### 12.4 迭代：90 s 长跑暴露的 use-after-unmap（本轮唯一一次改代码）

45 s 达标后继续跑到 75 s / 90 s，出现**可复现**的失败，且**是本次 D10 代码自己的问题**：

| 运行 | 现象 |
|---|---|
| 75 s（修复前） | 前端最后一条日志 `64.906 s`，此后到 `75 s` 被杀都没有任何输出（5 s 一条的心跳也停了）；后端 watchdog `68.875 s` 报 `ioctl raw=0xC010001E … waiting 3246 ms` |
| 90 s（修复前） | 后端 watchdog `60.906 s` 报同一条 `waiting 3257 ms`；前端 `65.877 s` **直接退出**，后端记 `[65.877] Frontend <Critical> suyu_gfx.exe exited while a game was running; stopping emulation` |

前端 `suyu_gfx_stdout.log` 里的崩溃报告给出了准确落点（`thread=0x8378`）：

```
code=0xC0000005 (EXCEPTION_ACCESS_VIOLATION)  write at 0x0000000000000020
  Tegra::MemoryManager::MemoryOperation<…WriteBlockImpl…>
  Tegra::MemoryManager::WriteBlock
  Tegra::Host1x::Vic::WriteDirectY8__V8U8_N420      ← host1x/vic.cpp:789
  Tegra::Host1x::Vic::Execute                        ← host1x/vic.cpp:131
  SuyuGfx::NvdrvServer::ExecuteHost1xCommand         ← 本补丁
  SuyuGfx::NvdrvServer::Host1xWorkerMain             ← 本补丁
```

**根因**：`UnpinNvmapHandleLowArea()` 在 `UnmapBuffer` 时就 `gmmu_manager.Unmap()` +
`Allocator().Free()`。而单进程的 `NvCore::NvMap::UnpinHandle()` **只把 `pins` 减一、把 handle
挂进 `unmap_queue`**（`core/nvmap.cpp:242-258`），真正的 `Unmap` 只发生在
`FreeHandle()`（`:288-294`）或 SMMU 空间不足的回收（`:211-223`）。这个延迟是**有意的**：
cmdlist 的 worker 是异步线程，guest 完全可以在自己的 list 还在 `Vic::Execute()` 里跑的时候
就发 `UnmapBuffer`。窗口被提前拆掉后，VIC 的 `WriteBlock` 在低区 GMMU 里查到页表项 0 →
host 指针 = `0x0 + 偏移` → `write at 0x20`。第一轮 §5.2 把「立即拆」当成正确顺序，只考虑了
净效果、没考虑异步时序。

**旁证（很关键）**：同一个窗口也被解码器读。修复前 `avcodec_send_packet error: Invalid data
found when processing input` 在 45 s 运行出现 17 次、75 s 运行 45 次；改成延迟回收后，
**两次 90 s 运行都是 0 次**。也就是说那批「解码失败」不是素材/游戏的问题，是我们把它的输入
映射拆掉了。

**修法**（全部在 `src/suyu_gfx/nvdrv_server.{h,cpp}`，未碰任何其它文件）：

1. `PinNvmapHandleLowArea()` 创建窗口时取的 SMMU 引用**由窗口自己持有**，直到窗口回收；
   同一 handle 的后续 `MapBuffer` 只累加 `NvmapHandle::low_area_pins` 并复用原地址
   （等价于单进程 `map_low_area` 的 `pin_virt_address == 0` 幂等判断，`core/nvmap.cpp:170-176`）。
2. `UnpinNvmapHandleLowArea()` **只减 `low_area_pins`，不拆映射**（= `UnpinHandle`）。
3. 新增 `ReleaseLowAreaMapping()`：拆低区映射 + 还低区地址 + 还窗口持有的那条 SMMU 引用
   （= `FreeHandle` 的 `UnmapHandle`），由 `nvmap IocFree` 在最后一个 dupe 上调用。
   这同时把第一轮登记为「低区窗口泄漏」的问题（§8 第 9 行）一并修掉。

**复验**：修复后两次 90 s 运行 + 一次 45 s 运行全部干净：

| 项 | 修复前（90 s） | 修复后（90 s ×2） |
|---|---|---|
| 前端崩溃 | 65.877 s 退出 | **0 / 0** |
| 后端 watchdog | 1 次（3257 ms） | **0 / 0** |
| `avcodec_send_packet error` | 17（45 s）/ 45（75 s） | **0 / 0** |
| 前端 ioctl-trace 末条 | 64.406 s | 86.452 s / 88.335 s |
| 后端 `Critical/Error`（排除 `D8 probe:`） | 1 | **0 / 0** |
| 前端心跳 | 停在 60.17 s | 到 85.21 s（每 5 s 一条） |

### 12.5 单进程对照（为什么它不能当基线）

任务书 §4 允许跑单进程比对。本轮跑了两次（45 s、60 s，`SUYU_GFX_PROCESS` 未设置）：

| 项 | 单进程 |
|---|---|
| 进程是否跑满 | 是（两次都活到被 `taskkill`） |
| 日志最后一条 | **`39.393 s` / `39.672 s`**，停在 `ffmpeg.cpp:391 OpenContext: Using decoder h264`（第 2 个解码器），此后到 60 s 无任何输出 |
| `nvhost-nvdec` | `38.858 s` 起 `OnOpen: NVDEC video stream started`，共创建 4 个 nvdec + 1 个 vic |
| `Critical/Error` | 0 / 0（Warning 212） |

结论：**单进程在 `39.6 s` 就卡死在视频初始化的同一段**，而双进程修复后能一路跑到 88 s。
这有两层含义：

1. 单进程**不能**作为「nvdec/vic 数据通路正确性」的正样本——它自己就没走通；
2. 这个单进程卡死与本补丁无关：`nvdrv_server.cpp` 只被 `suyu_gfx` 目标链接，`suyu.exe`
   的代码路径里没有 D10 的任何一行（`nvdrv_wire.h` 的结构体定义不改行为）。它属于
   video_core/ffmpeg 的既有问题，不在 D10 范围（见 §13.2）。

### 12.6 本轮对第一轮静态结论的修正/补强

| 第一轮结论 | 本轮结果 |
|---|---|
| §5.2「最后一个 pin 释放时先拆低区映射再拆 SMMU」 | **错**，改成延迟回收（§12.4） |
| §8 第 9 行「低区窗口泄漏，本次不碰」 | **已修**（`ReleaseLowAreaMapping`） |
| §8 第 1-8 行的防御性偏离 | 一次都没触发（45 s / 90 s 全部 `Success`），仍保持「只在非法请求上生效」 |
| §11.2「15 s 应该能看到 nvdec 通道和 `0x40044801`」 | **错**，guest 38 s 才开 nvdec；15 s 只能证明构建生效 |
| §11.2 其它判据 | 全部通过（§12.3） |
| §10「没有引入新的计数漂移源」 | 成立：D8 心跳里 `drift` 始终在 0-4 之间摆动，不单调增长（`shadow=18630 real=18628 drift=2`）；H3 未被放大 |
| §7 关闭顺序 | 成立：`ReleaseGpuState()` → `states_.clear()` → `~Host1xChannel` join worker，45 s / 90 s 都没有析构期卡死 |

---

## 13. 剩余风险 / 未覆盖命令

### 13.1 未在运行时覆盖的命令（代码已实现，等 guest 用到才会走到）

| 项 | 状态 | 风险 |
|---|---|---|
| `'0x0'/0x3` GetWaitbase（kind 7/9） | 已实现，**本轮未触发** | 低：实现是常量 0，与单进程 `:137-141` 逐字一致 |
| `'0x0'/0x23` GetClkRate（kind 7） | 已实现，**本轮未触发** | 低：常量 `614400000` + `module_id=0` |
| `nvhost-nvjpg`（kind 8）全部 | 已实现 `'H'/0x1`，**本作从未打开该节点**（90 s 内 `kind=8` 计数 0） | 中：只有编译期保证，没有运行时证据；若将来有游戏用 nvjpg，属「首次运行」 |
| VIC 的 `0x0/0x7`、`0x0/0x23` | 按单进程落 default → `NotImplemented` | 低：单进程同样没有 |
| kind 7/8/9 的 Ioctl2 / Ioctl3 | `NotImplemented`（与单进程 `nvhost_nvdec.cpp:60-70` 一致） | 低：本轮 0 次调用 |

### 13.2 已知但不在本任务范围的风险

| 项 | 说明 | 建议 |
|---|---|---|
| 低区地址空间不回收（除 `IocFree` 外） | `Host1x::Allocator()` 的 32 位低区只在 handle 释放时归还；90 s 运行共 2578 次 MapBuffer，地址空间充裕，但长会话（反复开关视频、大量 handle）仍可能耗尽，届时 `MapBuffer` 会回 0 + ERROR | 后续按「引用计数归零即归还」或「按 SMMU 压力回收」再收敛（单进程是后者） |
| 通道 / Host1x 槽位 / syncpoint 永不回收 | P5 没有 Open/Close wire method；90 s 内建了 6 个通道（syncpoint 2-7） | 量级安全（1024 槽 / 192 syncpoint）；要彻底解决需加 Close 帧 |
| worker 的 `Vic::Execute()` / 解码是秒级操作 | 修复前的崩溃运行里，最后一条 ioctl 之后 1.5 s 才崩在 `Vic::Execute()` 内部；期间 reader 仍能服务其它 ioctl（worker 是独立线程） | 若将来出现「视频卡顿」，先看 worker 是否被 `gmmu_manager` 锁串行化 |
| H3 影子/真实 drift | 维持现状（任务明确要求）。本轮 `drift` 稳定在 0-4，没有单调增长 | 与 D8/D9 结论一致，不由本补丁改变 |
| 单进程视频路径在 39.6 s 卡死（`ffmpeg OpenContext`） | 与本补丁无关（`suyu.exe` 不含 D10 代码），但意味着「视频解码正确性」没有可用的单进程正样本 | 需要单独一轮处理 video_core/ffmpeg；在此之前，双进程的解码健康度只能靠「0 次 avcodec 错误 + VIC Submit 全 Success」间接判定 |
| 45 s 之后的长时间行为 | 本轮验证到 90 s（两次干净）；更长的会话（内存增长、片头循环、章节切换）未覆盖 | 若要发布，建议补一次 5 分钟运行 |
| `D8 probe:` 行会被计入 `Error` | 探针口径（`docs/gpu-split-debug-log.md` §10.6 已声明统计时应排除）；本轮 watchdog 0 次，无影响 | 统计脚本记得过滤该前缀 |

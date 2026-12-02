# P5 nvdrv ioctl 跨进程桥 —— 实施状态（P5-C 轮）

> 对应计划：`docs/ioctl-split-pc-plan.md` §P5
> 工作区：`D:/citra-project/suyu-main`
> 状态：**B1（已编译通过）、B2（已编译通过）、本轮完成 B3 全部 8 条 + B4
> 提交/同步路径 + KEvent 桥。** 本轮未编译、未运行（按要求由调度方执行），未提交 git。
> 上一轮（P5-B2）的阻塞点「`DeviceMemoryManager` 没有收 PA 的入口」已按任务书授权消除。
> **P6.1（收尾）**：远程 `QueryEvent` 补齐 `/dev/nvhost-ctrl-gpu`、`/dev/nvhost-gpu` 的固定事件，
> remote `Close` 改为幂等——修掉双进程 ~3 s 跳 0 崩溃。见 §9。
> **D4（本轮）**：VI / NVNflinger 的 `Module::GetContainer()` 崩溃已消除；remote 模式下
> `SharedBufferManager` 的 nvmap 操作真正转发到前端，nvnflinger 的 host 侧引用计数走影子表，
> BufferQueue 由远端 compose 分支持续回收。见 §11。

---

## 1. 一句话结论

这一轮做了四件事：

1. **给 `Core::DeviceMemoryManager` 加了 PA 入口 `MapRawPages()`**（`device_memory_manager.h/.inc`），
   它写 `tracked_entries` 的效果与 `Map()` 后半段逐位相同，但**完全不碰 `registered_processes`**，
   因此不需要 `Core::Memory::Memory`、不需要 `Core::System`，也就不需要把 Kernel/HLE 拖进 suyu_gfx。
2. **B3 八条 ioctl 全部在前端真实执行**：`AllocAsEx` 建 GMMU（`Tegra::MemoryManager`），
   `MapBufferEx` 走「nvmap pin → SMMU `Allocate` + `MapRawPages` → `gmmu->Map`」，
   `BindChannel` 把 GMMU 挂到前端 `ChannelState::memory_manager`。
3. **B4 提交路径打通**：`AllocGPFIFO` 创建/延迟初始化前端 channel，三种形态的 `SubmitGPFIFO`
   都把命令列表压进真 GPU 线程；kickoff 形态的 guest VA 由后端翻译成页列表、前端从共享
   `DeviceMemory` 读指针。
4. **KEvent 桥两端落地**，并且补上了一个上一轮没有注意到、但会直接导致挂死的缺口：
   后端在 guest 睡眠期间**没有任何线程在收帧**，所以 3000 帧以前只能在
   `ExchangeIoctl()` 的等待循环里被消费。本轮在 `RemoteGpuBackend` 里加了 out-of-band
   frame pump（配合 `GfxIpc::Channel::WaitReadable()`），让 3000 在没有 ioctl 在飞时也能被派发。

---

## 2. 交付物 1：PA 入口的确切签名，以及它和 `Map()` 的关系

### 2.1 签名

```cpp
// src/core/device_memory_manager.h，public，紧跟在 Map() 之后
bool MapRawPages(DAddr address, std::span<const PAddr> pages);
```

```cpp
// src/core/device_memory_manager.inc，实现
template <typename Traits>
bool DeviceMemoryManager<Traits>::MapRawPages(DAddr address, std::span<const PAddr> pages);
```

- **输入**：`address` 是设备地址（DAddr），`pages[i]` 是 `address + i*4096` 这一页在共享
  backing 里的**原始物理偏移**（就是 `Core::DeviceMemory::GetRawPhysicalAddr()` 的返回值，
  不是带 `0x80000000` 偏置的 `Common::PhysicalAddress`）。列表必须页对齐。
- **返回**：`false` 表示整批被拒绝（空列表、未对齐、DAddr 越界、物理页超出本进程的物理页表），
  **失败时一个字节都不写**——整批先校验后应用，避免留下无法用 `Unmap()` 描述的半成品。
- **语义**：与 `Map()` 的 `tracked_entries` 填充逐位一致：

  ```cpp
  // Map() 的权威写法（device_memory_manager.inc:237-251）
  auto phys_addr = static_cast<u32>(GetRawPhysicalAddr(ptr) >> YUZU_PAGEBITS) + 1U;
  tracked_entries[start_page_d + i].compressed_physical_ptr = phys_addr;
  InsertCPUBacking(...);                       // ← 需要 guest VA，PA 入口没有
  ... compressed_device_addr 反向表维护 ...    // ← PA 入口原样保留
  ```

  `MapRawPages()` 保留 `compressed_physical_ptr`（`physical_page + 1` 编码）和
  `compressed_device_addr` 反向表（同一物理页被多个 DAddr 引用时的 multi-address 容器），
  但**故意不写 `cpu_backing_address`**：本进程没有 guest VA，写了只会让
  `UpdatePagesCachedCountNoLock()` 去解引用一个不属于这里的地址。留 0 的语义正好是
  「这个设备页没有 CPU 侧映射」，缓存计数逻辑会跳过它。
- **continuity_tracker**：`Map()` 靠 `TrackContinuityImpl()` 逐页比较 guest VA 对应的宿主指针；
  PA 入口没有 guest VA，但页列表本身就能算出连续性：从后往前扫，
  `pages[i] == pages[i-1] + 4096` 就累加，否则重置 1。这样 `GetSpan()`/`WalkBlock()` 的大块
  memcpy 仍然生效（否则 4 KiB 一页地拷贝，DMA pusher 会明显变慢）。

### 2.2 与 `Map()` 的关系

| | `Map(DAddr, VAddr, size, Asid, track)` | `MapRawPages(DAddr, pages)` |
|---|---|---|
| 数据来源 | 查 `registered_processes[asid]` 的 guest 页表 | 调用方已翻译好的 PA 列表 |
| 需要 `Core::Memory` | 是 | **否** |
| 写 `tracked_entries` | 是 | 是（同一编码） |
| 写 `compressed_device_addr` 反向表 | 是 | 是（同一逻辑） |
| 写 `cpu_backing_address` | 是 | 否（本进程无 guest VA） |
| 写 `continuity_tracker` | `TrackContinuityImpl` | 由页列表推导 |
| `t_slot` 失效 | 是 | 是 |
| 单进程路径 | **唯一使用者，行为未改** | 不参与 |

`Map()` 一行没改，`DeviceMemoryManager` 的构造、`Unmap()`、`Map` 的调用点也都没改。
默认（不设 `SUYU_GFX_PROCESS`）时新入口的代码根本不会被调用。

### 2.3 为什么 `Unmap()` 不需要新入口

`Unmap()` 只读写 `tracked_entries`/`compressed_device_addr`，并调用
`device_inter->InvalidateRegion()`；它从一开始就不需要 `Core::Memory`。B3 的
`UnmapBuffer`/`FreeSpace`/`nvmap IocFree` 直接用它。

---

## 3. 交付物 2：B3/B4 每条 ioctl 的最终状态

设备/命令号与 `nvhost_*` 的内核号一致（group 用字符表示）。所有实现都在
`src/suyu_gfx/nvdrv_server.cpp`；线格式在 `src/gfx_ipc/nvdrv_wire.h`（每个结构都有
`static_assert` 尺寸/偏移）。

### 3.1 B3 · nvhost-as-gpu（group `'A'`）——**8/8 实现**

| cmd | 名称 | 状态 | 实现要点 |
|---|---|---|---|
| 0x9 | `AllocAsEx` | **实现** | 校验 big_page_size（2 的幂且属于 `0x30000`），按 `va_range_start/split/end` 建两个 `FlatAllocator`；`gmmu = make_unique<Tegra::MemoryManager>(gpu->Host1x().MemoryManager(), Log2Ceil(end), split, big_page_bits, 12)`；`gpu->InitAddressSpace(*gmmu)` 把 rasterizer 绑上；`vm.initialised` 置位 |
| 0x2 | `AllocateSpace` | **实现** | small/big page 分配器；`Sparse` 走 `gmmu->MapSparse()`；记 `allocation_map`（含 mappings/size/page_size/sparse/big_pages）；固定地址走 `AllocateFixed` |
| 0x3 | `FreeSpace` | **实现** | 校验 `page_size`/`size` 与分配记录一致，逐条 `FreeMappingLocked`（`gmmu->Unmap` 或回到 sparse，nvmap unpin），再释放分配器 |
| 0x6 | `MapBufferEx` | **实现** | remap 分支按已有 mapping 重映射；否则 `PinNvmapHandle()` → `smmu.Allocate(AlignUp(size,64KiB))` + `smmu.MapRawPages(daddr, 页列表)` → `gmmu->Map(gpu_va, daddr+buffer_offset, size, kind, big_page)`；fixed/非 fixed 两条路径与单进程一致；记 `mapping_map`/`map_buffer_offsets` |
| 0x5 | `UnmapBuffer` | **实现** | 未知 offset 与单进程一致地回 Success；释放分配器、`gmmu->Unmap`/`MapSparse`、`UnpinNvmapHandle` |
| 0x8 | `GetVaRegions` | **实现**（Ioctl1 + Ioctl3） | 返回 small/big 两个 VA region：`offset`/`page_size`/`pages`，`buf_size = 2*sizeof(VaRegion)`；Ioctl3 额外写 inline output |
| 0x14 | `Remap` | **实现** | 变长数组，逐条校验落在 sparse 分配内；`handle==0` 回 sparse，否则 pin handle 后 `gmmu->Map` |
| 0x1 | `BindChannel` | **实现** | 后端把 `params.fd`（后端 DeviceFD）改写成前端 **token**；前端按 token 找到/惰性创建 `ChannelState`，把 `memory_manager` 指向本 AS 的 GMMU。`BindChannel` 早于 `AllocGPFIFO` 也能工作 |

**`MapBufferEx` 的落点就是任务书要求的三步：**

```
PinNvmapHandle(handle)
  → smmu.Allocate(AlignUp(handle.aligned_size, 64 KiB))          // 前端自己的 DAddr 分配器
  → smmu.MapRawPages(daddr, handle.physical_pages)               // ← 本轮新增的 PA 入口
gmmu->Map(params.offset, daddr + params.buffer_offset, size, kind, big_page)
```

`handle.physical_pages` 是 B2 时后端逐页翻译好、随 `IocAlloc` 附录送来的 PA 页号，
前端从未见过 guest VA。

### 3.2 B4 · nvhost-gpu 提交（group `'H'`）——**全部实现**

| cmd | 名称 | 状态 | 实现要点 |
|---|---|---|---|
| 0x18 | `AllocGPFIFOEx` | **实现** | 惰性创建 `Tegra::Control::ChannelState`（`gpu->AllocateChannel()`）；分配 channel syncpoint；`memory_manager` 未绑时只回 `fence_out`（与单进程的延迟初始化一致），已绑则 `InitChannel` |
| 0x1a | `AllocGPFIFOEx2` | **实现** | 同上（同一个处理函数，单进程两者行为完全相同） |
| 0x8 | `SubmitGPFIFO`（Ioctl1，headers 在 input 尾部） | **实现** | `WrapFixedVariable` 语义：从 `sizeof(IoctlSubmitGpfifo)` 之后读 `num_entries*8` 字节；压入 GPU 线程 |
| 0x1b | `SubmitGPFIFO`（Ioctl1 kickoff） | **实现** | 后端把 GPFIFO 数组的 guest VA 翻译成页列表（附录，`reserved` 字段带 sub-page offset），前端从共享 `DeviceMemory` 按 PA 读 `CommandListHeader` |
| 0x1b | `SubmitGPFIFO`（Ioctl2，headers 内联） | **实现** | 直接从 `inline_input` 读，无需翻译 |
| 0x1 | `SetNVMAPfd` | 实现（B1） | 仅记录 fd |
| 0x3/0x9/0xb/0xc/0xd/0x1d | 超时/对象上下文/ZCull/错误通知/优先级/时间片 | 实现（B1） | 与单进程同语义 |

`SubmitGPFIFO` 的命令流与单进程 `nvhost_gpu::SubmitGPFIFOImpl()` 逐字节一致：

1. `fence_wait` 且 fence 未到 → 先压 `BuildWaitCommandList(fence)`；
2. `params.fence.id = channel_syncpoint`；
3. `increment = (fence_increment ? 2 : 0) + (increment_value ? params.fence.value : 0)`，
   `params.fence.value = syncpoint_max += increment`；
4. 压入调用方的 `CommandList`；
5. `fence_increment` → 压 `BuildIncrementCommandList()`（或带 WFI 的版本）；
6. `params.flags = 0`，回写整个结构（与 `WrapFixed` 的回显一致）。

> 说明：`BuildWait/Increment*` 是 `nvhost_gpu.cpp` 的静态函数的逐行拷贝，保证送进 GPU 线程的
> 命令流（`SyncpointPayload`/`SyncpointOperation` + `Puller::FenceAction`）与单进程相同。

### 3.3 B4 · nvhost-ctrl 事件（group `0x0`）——**全部实现**

| cmd | 名称 | 前端（suyu_gfx） | 后端（emu） |
|---|---|---|---|
| 0x1c | `IocCtrlClearEventWait` | 注销 syncpoint watcher，回 Success | 清 KEvent（`KEvent::Clear`），清 pending 位 |
| 0x1d | `IocCtrlEventWait`（allocation） | fence 已到 → Success + 当前值；否则选/建 slot、编码 `value`、注册 guest action，**立即回 Timeout（本树的 WouldBlock）** | 转发 +（结果 Success/Timeout 原样回 guest） |
| 0x1e | `IocCtrlEventWaitAsync` | 同上（direct 编码，逐位复刻 `nvhost_ctrl` 的怪癖） | 同上 |
| 0x1f | `IocCtrlEventRegister` | 登记 slot；被占用回 Busy | 先向 guest 回结果，成功则 `ReleaseRemoteEvent` + `EnsureRemoteEvent`（与 `IocCtrlEventRegister` 的「先 Free 再 Create」一致） |
| 0x20 | `IocCtrlEventUnregister` | 注销 slot；armed 回 Busy | 成功后释放 KEvent |
| 0x21 | `IocCtrlEventUnregisterBatch` | 逐位注销 | 成功后按 mask 释放 KEvent |
| NVDRV IPC 4 | `QueryEvent` | — | 从 `event_id` 解 slot（`EventValue::DecodeSlot`，allocation 取低 4 位、direct 取低 16 位），返回该 slot 的 KEvent；KEvent 不存在则惰性创建 |
| NVDRV IPC 4 | `QueryEvent`（ctrl-gpu / gpu，P6.1 补） | — | 按 token 的 device kind 还原单进程设备的固定事件表：`/dev/nvhost-ctrl-gpu` 的 id 1/2、`/dev/nvhost-gpu` 的 id 1/2/3；首次查询惰性创建、`Close(fd)` 释放（§9） |

**没有一条 B3/B4 命令再回「NotSupported 蒙混」**。仍不支持的只剩 NVDEC/VIC/nvdisp 等本就不在
P5 范围内的设备节点，它们各自打印一次具体原因。

---

## 4. 交付物 3：KEvent 桥的两端实现位置

### 4.1 数据流

```
guest: Ioctl(ctrl, 0x1d/0x1e)             guest: QueryEvent(fd, value)      guest: WaitSynchronization
        │                                        │                                   │
        ▼                                        ▼                                   ▼
  Module::ForwardRemoteCtrlEvent ──2000──► NvdrvServer::EventWait            Module::QueryEvent
        │  (原样转发)                            │                                   │
        │                                        ├─ fence 已到 → Success             ├─ EnsureRemoteEvent(slot)
        │                                        └─ 未到 → RegisterGuestAction      │   └─（若有 pending 信号先补 Signal）
        │                                                 │                          ▼
        │                                                 ▼                    返回 KEvent
        │                                        GPU 线程执行 fence action            │
        │                                         → QueueEventSignal(slot)             │
        │                                                 │                          guest 睡眠
        │                                                 ▼
        │                                        signal_thread_（唯一的 3000 发送者）
        │                                                 │ method 3000 {slot}
        ▼                                                 ▼
  RemoteGpuBackend::ExchangeIoctl 或 EventPumpMain ──► DispatchEventSignal(slot)
                                                              │
                                                              ▼
                                              Module::SignalRemoteEvent(slot)
                                                       KEvent::Signal()
                                                              │
                                                              ▼
                                                     guest 被唤醒
```

### 4.2 前端（发 3000）

| 位置 | 内容 |
|---|---|
| `NvdrvServer::EventWait()` | 检查 `Host1x::SyncpointManager::IsReadyGuest()`；未到则 `RegisterGuestAction(fence.id, fence.value, …)`，回调只做 `QueueEventSignal(slot)`。**不在前端阻塞**，立即返回 `Timeout` |
| `NvdrvServer::QueueEventSignal()` | 把 slot 入 `pending_signals_`，`notify_one` |
| `NvdrvServer::SignalThreadMain()` | 等待队列；批量取出后 `SendFrame(kMethodEventSignal, {slot})`。这是**唯一**的 3000 发送者 |
| `NvdrvServer::SendFrame()` | 所有 `Send()` 的唯一入口，`send_mutex_` 串行化 reader thread 的响应与 signal thread 的 3000 |
| 线格式 | `gfx_ipc/nvdrv_wire.h`：`kMethodEventSignal = 3000`，payload `[event_id u32]` |

**为什么必须是单独的发送线程**：`GfxIpc::Channel` 是单写者（`channel.cpp:145-148` 两次 write
不是原子的）。syncpoint 回调跑在 **GPU 线程**上，如果它直接 `Send()`，会和 reader 线程的
ioctl 响应交错，把帧流写坏。回调因此只入队，reader 线程之外的第二个线程只做「写」，
不做「读」，`主 reader 线程仍是唯一接收者` 这条约束保持不变。

### 4.3 后端（收 3000 并 signal）

| 位置 | 内容 |
|---|---|
| `gpu_backend_remote.cpp` `ExchangeIoctl()` 的 3000 分支 | 原「丢弃」改成 `DispatchEventSignalFrame(response)` |
| `gpu_backend_remote.cpp` `GetAppletCaptureBuffer()` | 同样派发 3000（以前是 skip + warning） |
| `gpu_backend_remote.cpp` `EventPumpMain()` | **新增**：out-of-band 帧泵。`WaitReadable(2ms)` 只探测可读、不消费；拿到 `channel_mutex` 后才 `Receive()`；只处理 3000 |
| `nvdrv_wire.h` | `EventSignalHandler` 函数指针 + `SetEventSignalHandler()` + `DispatchEventSignal()`（inline variable，进程内唯一） |
| `nvdrv.cpp` `Module::OnRemoteEventSignal()` | 静态跳板：`remote_signal_target` → 实例 |
| `nvdrv.cpp` `Module::SignalRemoteEvent()` | 查 `remote_events[slot]`；有则 `KEvent::Signal(kernel)`，没有则置 `remote_event_pending` 位（**防丢**） |
| `nvdrv.cpp` `Module::EnsureRemoteEvent()` | `QueryEvent` 时惰性创建 KEvent，并补发 pending 位里的信号 |
| `nvdrv.cpp` `Module::ClearRemoteEvent/ReleaseRemoteEvent` | 0x1c / 0x20 / 0x21 的本地 KEvent 生命周期 |

### 4.4 为什么必须有 out-of-band pump（本轮新增的关键点）

上一轮的判断「reader thread 已经是唯一接收者，3000 由它分派」只对**前端**成立。
**后端**没有任何常驻接收线程：`ExchangeIoctl()` 和 `GetAppletCaptureBuffer()` 是仅有的两个
`Receive()` 调用点，而 guest 在 `WaitSynchronization` 上睡觉时这两个都不会在飞。
结果就是：GPU 完成 → 前端发出 3000 → 帧躺在管道里 → 没有任何人 `Receive()` → guest 永远醒不来。

本轮的做法（`RemoteGpuBackend`）：

1. `Channel` 新增 `WaitReadable(timeout)`：**只探测不消费**。
   Windows 用 `PeekNamedPipe` 轮询，POSIX 用 `poll()`，默认实现返回 false（对不支持的通道安全）。
2. `RemoteGpuBackend` 的 `channel` 从 `unique_ptr` 改成 `shared_ptr`，pump 线程持有一份引用，
   失败路径里的 `channel.reset()` 不会把 pump 正在轮询的对象析构掉。
3. pump 循环：`WaitReadable(2ms)` → `try_lock(channel_mutex)` → **拿到锁才 Receive** →
   3000 就派发，其它方法按「无主响应」记录一次并丢弃。
   - 因为只在「数据已可读」之后才尝试加锁，pump **不会**在持锁状态下阻塞，
     不会给 ioctl 增加等待超时的延迟；
   - 任何 request/response 交换期间 `channel_mutex` 一直被调用线程持有，pump 拿不到锁，
     所以「同一时刻只有一个接收者」这一条仍然成立。

---

## 5. 交付物 4：`SUYU_GFX_PROCESS=1` 能走通到哪一步

按本轮代码，进程拆分后的路径：

1. 后端启动 `suyu_gfx`、连通道，`RemoteGpuBackend` 注册活动实例并**启动 event pump**。
2. `SetupForApplicationProcess` 拿到远程 `gpu_core`。
3. `nvdrv` 的 `Module` 识别远程模式：不建 `Container`、不碰 `System::Host1x()`；
   安装 `SetEventSignalHandler(&Module::OnRemoteEventSignal)`。
4. guest 打开 `/dev/nvhost-ctrl`、`/dev/nvhost-ctrl-gpu`、`/dev/nvhost-gpu`：后端只分配 token。
5. **B1**：GetCharacteristics / GetTPCMasks / ZCull / GetGpuTime / SetNVMAPfd / SetClientData
   等全部由前端回答（method 2000/2002 往返）。
6. **B2**：`/dev/nvmap` 的 `IocCreate → IocAlloc → IocParam`。`IocAlloc` 的 guest VA 由后端逐页
   翻译成 PA 附录，前端保存句柄与页列表。
7. **B3**：`/dev/nvhost-as-gpu` 的 `AllocAsEx → GetVaRegions → AllocateSpace` 全部成功；
   `MapBufferEx` 会把句柄 pin 进前端 SMMU（`MapRawPages` 写 `tracked_entries`）并建立 GMMU 映射。
   日志：
   ```
   suyu_gfx: (remote) AllocAsEx: big_page=0x20000 VA=[0x8000000,0x2000000000) split=0x400000000
   suyu_gfx: (remote) nvmap pin: handle=0x4 -> DAddr=0x1000 (N pages, allocated 0x...)
   suyu_gfx: (remote) BindChannel: nvhost-gpu token 0x2000000 -> GMMU 0x...
   ```
8. **B4**：`AllocGPFIFO` 创建 channel（`bind_id`、syncpoint），`SubmitGPFIFO` 把命令列表
   压进真 GPU 线程。如果是 kickoff 形态，会先看到后端翻译、前端按 PA 读 header。
9. **连续提交**：第 8 步之后 GPU 线程会持续消费 command buffer；
   `fence_increment` 的 increment 命令执行后 `SyncpointManager::IncrementGuest/Host` 推进同步点，
   已挂上的 watcher 触发 → 3000 → 后端 `KEvent::Signal` → guest 被唤醒。
   **这就是本轮预期能达到的最远处：命令流真正开始连续执行，事件等待不再挂死。**
10. 仍然会撞上的下一道墙（不在本轮范围，失败点明确）：
    - ~~`SharedBufferManager::CreateSession()` 在远程模式下 `container == nullptr` →
      `Module::GetContainer()` 的 `UNREACHABLE_MSG`~~：**D4 已修复**，见 §11；
    - nvdisp / NVDEC / VIC 设备节点仍是带原因的 `NotSupported`；
    - 前端没有 `MapSharedMem`（NVDRV IPC cmd 5 未接线），`IocParam(IsSharedMemMapped)` 恒为 0。
    - **D4 之后仍然存在**：远端 `nvdisp_disp0` 合成没有 wire 方法，双进程下 layer 会被回收但
      不会真正显示；这不是崩溃，见 §11.5。

默认（不设 `SUYU_GFX_PROCESS`）时：`Map()` 路径、`nvhost_*` 设备实现、`gpu_backend_remote`
的 3000 分支都不参与，单进程行为不变（`MapRawPages` 只被前端调用；pump 只在
`RemoteGpuBackend` 构造时启动，而该对象只在拆分模式创建）。

---

## 6. 交付物 5：最可能编译/运行失败的 3 个点

### 6.1 运行期最可能先炸：`SubmitGPFIFO` 读到的 GPFIFO 数组与命令 buffer 的映射时序

`SubmitGPFIFO` 只把 header 压进 GPU 线程，**真正的 command buffer 由 guest 通过
`MapBufferEx` 提前映射**。如果 guest 的提交里出现「还没 `MapBufferEx` 就已经被 pusher 读到」的
GMMU 地址，`MemoryManager::ReadBlock` 会走 unmapped 分支（补 0）或者
`MaxwellDeviceMemoryManager::GetPointer()` 返回 null，表现为画面为空 / pusher 读 0，
而**不是**崩溃或明确报错。定位方法：在 `MapBufferEx` 的日志里对照提交用到的 GPUVAddr；
如果日志里根本没有对应映射，问题在 B3 而不是 B4。

（其次是 `AllocAsEx` 的 `Common::Log2Ceil(va_range_end)`：guest 传 0 会退化成默认
`1<<37`；如果某天某个 title 传了非 2 的幂的 `va_range_end`，`MemoryManager` 的
page table 尺寸会算歪。单进程同样存在这个假设，不是本轮引入的。）

### 6.2 编译期最可能先炸：`Tegra::CommandList` / `Puller::FenceAction` 的构造

`BuildWaitCommandList()`/`BuildIncrementCommandList()` 是从 `nvhost_gpu.cpp` 连类型一起拷过来的：

```cpp
boost::container::small_vector<Tegra::CommandHeader, 512> result{
    Tegra::BuildCommandHeader(Tegra::BufferMethods::SyncpointPayload, 1,
                              Tegra::SubmissionMode::Increasing),
    {}};
```

- `Tegra::CommandList{BuildXxx()}` 依赖 `CommandList(boost::container::small_vector<CommandHeader,512>&&)`
  这个 explicit 构造函数；`{fence.value}` 依赖 `CommandHeader` 的 union 聚合初始化
  （`CommandHeader{argument}`）。
- 这些在 `nvhost_gpu.cpp` 里是能编过的（同一个编译器、同一组头文件），所以风险主要在
  **头文件可见性**：`nvdrv_server.cpp` 需要 `video_core/dma_pusher.h`（`CommandList`、
  `BuildCommandHeader`、`BufferMethods`、`SubmissionMode`）和 `video_core/engines/puller.h`
  （`FenceAction`/`FenceOperation`）。两者都已显式 include；如果链接/编译报
  「incomplete type」或「no matching constructor」，先检查这两个 include 是否被上游
  头文件重排掉。

### 6.3 编译期第二可能：`AsGpuState` / `GpuChannel` 的不完整类型

这两个类型在 `nvdrv_server.h` 里只有前置声明，定义在 `.cpp`：

```cpp
struct NvdrvServer::AsGpuState;   // header
struct NvdrvServer::GpuChannel;   // header
std::unique_ptr<AsGpuState> as_gpu;   // DeviceState 成员
```

它们作为 `std::unique_ptr` 的成员，要求**析构点**能看到完整类型。`NvdrvServer` 的析构函数是
out-of-line 的（定义在 `.cpp`，此时两个类型已完整），`main.cpp` 只调用这个 out-of-line 析构，
因此不会在 `main.cpp` 里实例化 `~DeviceState`。如果有人在别的 TU 里按值持有
`NvdrvServer::DeviceState`（或把 `~NvdrvServer` 改成 `= default` 放进头文件），会得到
`invalid application of sizeof to incomplete type`。这是本轮改动里结构上最脆的一处。

（运行期第三可能：`NvdrvServer::SignalThreadMain` 在通道关闭后仍尝试 `SendFrame`，
会打印若干 `failed to send an event signal`。它是 teardown 噪声，不是功能错误；
真正的 teardown 顺序是 main 先 join reader、再析构 `NvdrvServer`（join signal thread），
最后才析构 `channel`。）

---

## 7. 本轮改动文件

| 文件 | 动作 |
|---|---|
| `src/core/device_memory_manager.h` | 新增 `MapRawPages(DAddr, std::span<const PAddr>)` 声明 + 语义注释 |
| `src/core/device_memory_manager.inc` | `MapRawPages` 实现（校验、`tracked_entries`、反向表、continuity） |
| `src/gfx_ipc/nvdrv_wire.h` | B3/B4 参数结构（含 `static_assert`）、`EventValue` 编解码、`EventSignal`/`EventSignalHandler`、`TranslationAppendix::start_offset`、`LoadU64LE` |
| `src/gfx_ipc/channel.h` / `.cpp` | `Channel::WaitReadable(timeout)`（Win32 `PeekNamedPipe` 轮询 / POSIX `poll`） |
| `src/video_core/gpu_backend_remote.h` / `.cpp` | 3000 派发；out-of-band event pump；`channel` 改 `shared_ptr`；capture 等待期间也派发 3000 |
| `src/core/hle/service/nvdrv/nvdrv.h` | 远程 KEvent 表、pending 位、静态跳板、`ForwardRemote{BindChannel,SubmitGpfifo,CtrlEvent}` 声明 |
| `src/core/hle/service/nvdrv/nvdrv.cpp` | KEvent 创建/信号/latch/清理；`QueryEvent` 远程分支；BindChannel fd→token 改写；SubmitGPFIFO kickoff 翻译；ctrl 事件生命周期 |
| `src/suyu_gfx/nvdrv_server.h` | `AsGpuState`/`GpuChannel`/`SyncpointPool`/`WatchedEvent`、B3/B4/事件处理函数声明、`SendFrame` |
| `src/suyu_gfx/nvdrv_server.cpp` | B3 八条、B4 三种 Submit、AllocGPFIFO、事件 watcher、signal thread、nvmap SMMU pin/unpin、共享 backing 读取 |
| `src/suyu_gfx/main.cpp` | `NvdrvServer` 构造参数（`DeviceMemory` + backing size）、capture 改走 `SendFrame` |
| `docs/p5-ioctl-bridge-status.md` | 本文件 |

**未改动**（写入范围约束）：`src/video_core/gpu_backend.h`（42 个虚函数零改动）、
`src/common/**`、`src/suyu/**`、`src/CMakeLists.txt`、`src/video_core/CMakeLists.txt`、
`src/core/hle/service/nvdrv/devices/**`（单进程设备实现一行未动）。
没有新增编译单元，`src/suyu_gfx/CMakeLists.txt` 无需改动。

---

## 8. 验证命令（由调度方执行）

```powershell
ninja -j 8 suyu
ninja -j 8 suyu_gfx
```

单进程回归（不设环境变量）：

```powershell
.\bin\suyu.exe <游戏>
# 期望：与 P5-B2 基线一致；日志中不出现 "remote" 相关输出
```

双进程：

```powershell
$env:SUYU_GFX_PROCESS = "1"
.\bin\suyu.exe <游戏> 2>&1 | Select-String -Pattern "nvdrv: remote|suyu_gfx:|nvmap|AllocAsEx|BindChannel|GPFIFO|AllocGPFIFO|EventWait"
```

期望看到（按顺序）：

1. `nvdrv: remote GPU mode; ... (B1 constants, B2 nvmap, B3 address space, B4 submit/events)`
2. `suyu_gfx: nvdrv ioctl server ready (... B3 address space, B4 submit + KEvent bridge)`
3. B1 常量 ioctl 的 2000/2002 往返（出现在 `SUYU_GFX GPU READY` 之前）
4. `(remote) nvmap IocCreate` / `IocAlloc: handle=... pages=...`
5. `(remote) AllocAsEx: big_page=... VA=[...]`
6. `(remote) BindChannel: nvhost-gpu token 0x... -> GMMU 0x...`
7. `(remote) AllocGPFIFO: channel bind_id=... syncpoint=...`
8. `(remote) nvmap pin: handle=... -> DAddr=...`
9. `(remote) EventWait: slot=... syncpoint=... target=...`
10. 之后如果没有新的错误日志、且 `SUYU_GFX COMPOSITE` 持续出现，说明命令流在连续执行

如果需要确认 3000 真的被后端消费，可临时把 `gpu_backend_remote.cpp` 的
`DispatchEventSignalFrame()` 开头加一行 `LOG_DEBUG(HW_GPU, "event signal {}", ...)`；
正常情况下事件粒度是每帧一次，不会刷屏。

失败时的第一手信息：

- `SubmitGPFIFO: the channel has no address space; BindChannel was not called` →
  guest 的调用顺序与预期不同，先看 `BindChannel` 是否被后端改写成了 token。
- `MapBufferEx: could not pin handle ... into the SMMU` →
  句柄没有 `IocAlloc`（B2）或页列表为空。
- `MapRawPages: physical page ... is outside the ... physical table` →
  两个进程的 `memory_layout_mode` 不一致（前端由 backing 大小推断，后端来自设置）。
- `QueryEvent(...) ... has no event; the in-process device returns none either` →
  guest 要的 event id 在这个设备上本来就不存在（单进程同样返回 `BadParameter`），见 §9.5；
  P5-C 之前这里是一条 `on a non-ctrl device is not bridged` 的 warning，P6.1 已不再拒绝
  ctrl-gpu / nvhost-gpu 的合法 id。

---

## 9. P6.1 收尾修复：双进程 ~3 s 跳 0 崩溃（QueryEvent / Close）

> 本轮**未编译、未运行、未提交 git**（按任务书由调度方执行）。

### 9.1 现象与证据

双进程能跑满 45 s，但 guest 在 2.94 s 左右连续出现：

```
[2.943] Service.NVDRV <Error> nvdrv_interface.cpp:206: QueryEvent: Invalid event request!
[2.951] Service.NVDRV <Error> nvdrv.cpp:779: Close: Could not find remote DeviceFD=0!
[2.955] Core.ARM      <Critical> arm_dynarmic_64.cpp:156: ExceptionRaised:
        Cannot execute instruction at unmapped address 0x0000000000000000
[3.001] Core.ARM      <Error> arm_interface.cpp:43: LogBacktrace: Backtrace @ PC=0000000000000004
```

整段日志 `<Error>` 只有 3 条。P6.1 之前 `Module::QueryEvent` 的 remote 分支只有 5 个返回点，
其中会额外打 `LOG_ERROR` 的正好 3 个：

| 返回点 | 额外日志 | 这次是否出现 |
|---|---|---|
| `fd < 0` | `Invalid DeviceFD=` | 否 |
| `remote_tokens` 里没有这个 fd | `device fd ... was not opened through this Module` | 否 |
| `EnsureRemoteEvent()` 里 KEvent 创建失败 | `could not create a KEvent for slot` | 否 |
| `DecodeDeviceKind(token) != Ctrl` | **只有一条一次性 warning** | ← 只能是这条 |
| 正常返回 | — | — |

也就是说：**fd 是有效的、KEvent 也能建，失败的是「设备不是 ctrl」这个分支**。剩下的
`BadParameter` 返回点（`DecodeSlot` 越界）也静默，但它要求 guest 把一个不属于
`SyncpointEventValue` 两种形态的值交给 ctrl 的 `QueryEvent`——单进程对同一个值会在
`nvhost_ctrl::QueryEvent` 里 `ASSERT` 出一条 `Critical`，而这一轮的单进程回归里没有这条，
所以按现有证据排除。

### 9.2 根因链条

1. guest 在 GPU 初始化 / 错误通知器建立阶段对 `/dev/nvhost-ctrl-gpu`（event id 1、2）或
   `/dev/nvhost-gpu`（event id 1、2、3）调用 `nvdrv:QueryEvent`。
2. 单进程里这些 KEvent 是**设备构造时**就建好的（`nvhost_ctrl_gpu.cpp:20-21` 的
   `CtrlGpuErrorNotifier` / `CtrlGpuUnknownEvent`，`nvhost_gpu.cpp:40-44` 的
   `GpuChannelSMExceptionBreakpointInt` / `...Pause` / `GpuChannelErrorNotifier`），
   `QueryEvent` 只负责把它们发出去；而 P5-C 的 remote 分支只桥了 `nvhost-ctrl` 的 slot 表，
   其它设备一律 `NotSupported`。
3. `NVDRV::QueryEvent` 于是回了一个**不带 copy handle 的失败响应**，guest 拿不到
   `KReadableEvent`（`nvdrv_interface.cpp:199-218` 的 else 分支）。
4. guest 侧的 GPU 错误通知回调只有在拿到事件后才会被填上（guest 侧行为，推断）；事件缺失时该
   指针保持为空，这条路径一被踩到就是 `BLR Xn`（Xn=0）→ 从 0 地址取指，dynarmic 报
   `Cannot execute instruction at unmapped address 0x0`，回溯落在 `PC=0x4`。
5. 同一段清理紧接着调 `nvdrv:Close(0)`。0 是 guest 侧「没有拿到合法 DeviceFD」时的默认值：
   它既可能是这条失败路径的清理，也可能来自更早一次 `Open` 失败（`NVDRV::Open` 失败时回的就是
   0）。无论哪种，关闭一个已经不存在的描述符在硬件上是幂等的，而 remote 分支直接
   `LOG_ERROR + NotImplemented`（旧 `nvdrv.cpp:778-781`），于是同一条路径上又多了第二条 Error，
   并把 guest 的清理推向更深的失败分支。

> 第 4 步的空回调属于 guest 侧 SDK 行为，本仓库读不到；它与第 2、3 步的因果关系由两点确定：
> (a) `QueryEvent` 是整段日志里唯一一个「失败但没有任何后续 Error」的服务调用；
> (b) 2.943（查询失败）→ 2.951（清理时 close 0）→ 2.955（跳 0）只隔 12 ms，是同一条代码路径的
> 三连，而不是三个独立问题。

### 9.3 修复点

| 位置 | 修复 |
|---|---|
| `nvdrv.h` | 新增 `MaxRemoteDeviceEvents = 3`、`remote_device_events`（fd → 每设备事件表 + 互斥锁）、`EnsureRemoteDeviceEvent()`、`ReleaseRemoteDeviceEvents()`、`ReleaseAllRemoteDeviceEvents()` |
| `nvdrv.cpp` `EnsureRemoteDeviceEvent()` | 按 token 的 device kind 还原单进程设备的固定事件表（名字、id 都一致），第一次 `QueryEvent` 时惰性创建，之后复用 |
| `nvdrv.cpp` `QueryEvent()` | ctrl 仍走 slot 桥（并给越界 slot 加一条一次性 warning，原来是静默失败）；**ctrl-gpu / nvhost-gpu 改为返回真实 `KEvent*`**；只有单进程同样返回 `nullptr` 的（as-gpu / nvdisp / nvdec、以及 ctrl-gpu/gpu 的越界 id）才回 `BadParameter` |
| `nvdrv.cpp` `Close()` | remote 分支整体前移到 `fd < 0` 检查之前，并且对「未登记 fd（含 0、-1）」**幂等**：返回 `Success`，日志降到 `LOG_DEBUG`；登记过的 fd 仍然释放 token/session 并 `ReleaseRemoteDeviceEvents(fd)`，与单进程「设备对象析构时释放事件」对齐 |
| `nvdrv.cpp` `~Module()` | `ReleaseAllRemoteDeviceEvents()`，避免 per-device KEvent 泄漏 / 悬垂 |
| `nvdrv_interface.cpp` `QueryEvent()` | 失败日志带上 `fd` / `event_id` / `result`；`Success` 但 `event == nullptr` 按 `BadParameter` 处理，不再解引用空指针 |

### 9.4 语义边界

- 这两个设备的 per-device 事件**全树没有 signal 点**（单进程同样如此，见
  `docs/ioctl-process-split.md` 附录 B），所以修复保证的是「guest 能拿到一个真实、可等待的
  KEvent」，不保证它会被唤醒；这与不设 `SUYU_GFX_PROCESS` 时的行为逐条一致。
- **单进程路径一行未改**：`Close()` 的严格分支、`QueryEvent()` 的 `open_files` 路径、
  `nvhost_*` 设备实现都保持原样；默认关闭时新代码只多几个空容器。
- 未改 `GpuBackend` 的 42 个虚函数；未把 `Core::Memory` / `KProcess` 链接进 `suyu_gfx`
  （新增代码只用到已有的 `Kernel::KEvent` / `ServiceContext`）。

### 9.5 期望结果与再次失败时的读法

```powershell
SUYU_GFX_PROCESS=1 bash tools/verify_pc.sh 运行
# 期望：exit=124（45 s 跑满）、Critical 0、Error 0、4 个检查点 OK
```

如果仍出现 `Invalid event request!`，新日志会直接写清 `fd=...`、`event_id=...`、`result=...`：

- `result=0x4`（`BadParameter`）且 fd 指向 ctrl：另有一条
  `QueryEvent(fd=..., event_id=...) decodes to slot N, outside the 64-slot event table`
  的 warning。说明 guest 传的编码不属于 `SyncpointEventValue` 的两种形态（allocation：低 4 位；
  direct：低 16 位）——那是 guest 与 `nvhost_ctrl` 的直接约定，需要在 `EventValue` 一侧对齐，
  而不是继续放宽 `QueryEvent`。
- `result=0x2`（`NotSupported`）已经不会再出现：非 ctrl 设备现在要么给出事件，要么按单进程
  语义回 `BadParameter` 并打一条 `has no event` 的 warning。

### 9.6 本轮改动文件

| 文件 | 动作 |
|---|---|
| `src/core/hle/service/nvdrv/nvdrv.h` | per-device 事件表 + 3 个私有方法声明 |
| `src/core/hle/service/nvdrv/nvdrv.cpp` | 设备事件表/惰性创建/释放；`QueryEvent` 非 ctrl 分支；`Close` 幂等；析构清理 |
| `src/core/hle/service/nvdrv/nvdrv_interface.cpp` | 失败日志补充 fd/event_id/result；`Success + nullptr` 防御 |
| `docs/p5-ioctl-bridge-status.md` | 本节 + §3.3/§8 的过时说明 |

单进程回归不受影响；`src/gfx_ipc/**`、`src/suyu_gfx/**`、`src/video_core/gpu_backend_remote.*`
本轮没有改动。

---

## 10. D1：前端日志落盘与日志文件布局

### 10.1 问题

双进程排查时最大的盲点是 **`suyu_gfx.exe` 的日志一行都没有落盘**：`nvdrv_server.cpp`
（全部 ioctl）、`main.cpp` 的日志全部消失，只剩后端 `frontend_common/config.cpp` 的 4 行。

根因是 `Common::Log` 的 `FileBackend` 构造语义：它先把已存在的日志 `rename` 成
`<name>.old.txt`，再以 Write 模式重新创建。两个进程都启动时，后启动的前端会试图 rename
正被后端打开的 `suyu_log.txt`——Windows 不允许 rename 打开中的文件，rename 失败后前端再
以 Write 打开同一个文件也会被共享模式挡掉，于是前端的 file backend 什么也没写出去。
同一时刻后端还在写这个文件，日志内容也被互相截断。与此同时 `CreateProcessW` 用
`CREATE_NO_WINDOW` 启动前端，stdout 没有任何去处，崩溃时连 `printf` 的现场也没有。

### 10.2 日志文件布局

| 文件 | 写入者 | 内容 |
|---|---|---|
| `suyu_log.txt` | 后端 `suyu.exe` | 与以前完全一致；启动时旧文件轮转为 `suyu_log.txt.old.txt` |
| `suyu_gfx_log.txt` | 前端 `suyu_gfx.exe` | 前端全部 `LOG_*`，含 `nvdrv_server.cpp` 的 ioctl 记录；旧文件轮转为 `suyu_gfx_log.txt.old.txt` |
| `suyu_gfx_stdout.log` | 前端 stdout/stderr | 每次启动由后端以 `CREATE_ALWAYS` 重新创建；前端崩溃、没走到 `Log::Stop()` 时仍有 `SUYU_GFX STARTUP/BACKING/CHANNEL/EXIT` 等现场 |

三者默认都在 `E:/suyu-data/user/log/`（即后端 `GetSuyuPath(SuyuPath::LogDir)`）。
`suyu_log.txt` 和 `suyu_gfx_log.txt` 是两个独立的轮转链，因此前端启动不会 rename / 截断
后端正在写的文件。

### 10.3 实现

1. **`src/common/logging.cpp`**：`Initialize()` 解析新增的 `SUYU_LOG_FILE` / `SUYU_LOG_DIR`。
   `SUYU_LOG_FILE` 是绝对路径时直接使用，否则相对于 `SUYU_LOG_DIR`（未设置时仍是
   `GetSuyuPath(SuyuPath::LogDir)`）。两者都未设置时路径与轮转行为与改动前一致。另新增
   `SetFileBackendPath()`：进程内覆盖优先于环境变量，供前端使用，保证即使 setenv 失败也
   不会退回到 `suyu_log.txt`。
2. **`src/suyu_gfx/main.cpp`**：新增 `--gfx-log-file <path>`。在 `Common::Log::Initialize()`
   之前调用 `Common::Log::SetFileBackendPath()`，并把路径拆成 `SUYU_LOG_DIR` + `SUYU_LOG_FILE`
   写入自己的进程环境；没有该参数时回退到本进程解析的 `LogDir/suyu_gfx_log.txt`。同时把
   本进程的 `log_flush_line` 打开：前端可能被后端 `TerminateProcess` 或在 `Log::Stop()` 之前
   崩溃，逐行 flush 保证最后一条 ioctl 记录不会留在 4 KiB stdio 缓冲里。
3. **`src/core/core.cpp`**：后端用自己的 `GetSuyuPath(SuyuPath::LogDir)` 构造绝对路径，经
   `--gfx-log-file "..."` 传给前端——前端自己解析的 portable/`%APPDATA%` 目录可能和后端
   配置的自定义用户目录不同，绝对路径是唯一可靠的做法。同时用可继承的 `CreateFileW`
   句柄填 `STARTF_USESTDHANDLES`（`hStdInput` 用 NUL，`hStdOutput`/`hStdError` 指向
   `suyu_gfx_stdout.log`），`CreateProcessW` 返回后父进程立即关掉自己的副本。
4. **`tools/verify_pc.sh`**：`run()` 启动一次运行，`exitrun()` 汇总日志。双进程模式
   （`SUYU_GFX_PROCESS` 非空）会额外读取 `suyu_gfx_log.txt`，打印 Critical/Error 计数、
   `nvdrv_server.cpp` 行数以及最后 25 行；单进程模式前端文件不存在，直接跳过，不报错。

### 10.4 读日志

```bash
# 双进程：两个日志都应该有内容
SUYU_GFX_PROCESS=1 bash tools/verify_pc.sh 运行

# 只看前端 nvdrv 记录
grep 'nvdrv_server.cpp' E:/suyu-data/user/log/suyu_gfx_log.txt | head

# 前端崩溃现场（stdout/stderr）
tail -n 40 E:/suyu-data/user/log/suyu_gfx_stdout.log
```

如果 `suyu_gfx_log.txt` 不存在，先在后端日志里确认 `suyu_gfx log: '<path>' (stdout/stderr
archive: '<path>')` 与 `Started suyu_gfx.exe (pid ...)` 两行都在；如果存在但为空，检查
`--gfx-log-file` 的父目录是否可写。前端日志开头应有 `Logging to '<path>'` 与
`suyu_gfx: logging to '<path>'`，随后是 `suyu_gfx: nvdrv ioctl server ready ...`。

---

## 11. D4：VI / NVNflinger 的 nvmap 路径（`Module::GetContainer()` 修复）

> 本轮**未编译、未运行、未提交 git**（按要求由调度方执行）。

### 11.1 方案对比与选择

| 方案 | 做法 | 结论 |
|---|---|---|
| **A（采用）** | guest 可见的 nvmap 操作（`OpenSession`/`CloseSession`、`IocCreate`/`IocAlloc`/`IocFree`）真转发给前端；nvnflinger 的 host 侧 `GraphicBuffer` 引用计数用 `RemoteNvMap` 影子表；`SurfaceFlinger::ComposeDisplay` 在 remote 下回收 BufferQueue 但不调用 `nvdisp` | 不改 wire、不改前端、单进程零变化；guest 侧语义与单进程对齐。代价是 split 下无真实显示，见 §11.4 |
| **B（哑 nvmap）** | 给 `BufferQueueProducer` 一个所有操作都成功/返回 0 的假 `NvMap`；`SharedBufferManager` 跳过 nvmap | 拒绝。`GetSharedBufferMemoryHandleId` 会把一个前端不存在的 handle 交给 guest，guest 后续 `MapBufferEx`/`IocFree` 对不上；`IocAlloc` 也没有建立前端页表。这是“把失败路径变成成功”，语义和单进程不一致 |
| **C（完整 IPC）** | 新增 nvmap `Pin/Duplicate/Free` 与 `Composite(handle)` 的 wire 方法，前端 `NvMap`/`nvdisp` 执行 | 长期正确，但本轮 `src/suyu_gfx/**` 由 D1 占用、`src/gfx_ipc/**` 由 D2 占用，无法同时改两端；留作后续。D4 不新增 wire 结构 |
| **D（后端自建 Container）** | 后端构造本地 `Container`/`NvMap` | 不可能。`Container`/`NvMap` 的构造函数都要求真实 `Tegra::Host1x::Host1x&`，而 `RemoteGpuBackend::Host1x()` 是 `UNREACHABLE`（P4 已定） |

方案 A 的核心判断是：**区分“guest 可见的 nvmap ioctl”和“host 侧 nvnflinger 内部的 pin/dup”**。
前者必须是真的，后者只影响本进程的显示合成，不影响 guest 的返回值或页表。

### 11.2 三个问题的回答

#### 1. `NvCore::NvMap::PinHandle` 在单进程下做了什么？

`src/core/hle/service/nvdrv/core/nvmap.cpp` 的 `NvMap::PinHandle()`：

1. `GetHandle(handle)`；不存在返回 0。
2. 加 `handle->mutex`。若 `pins == 0`：
   - 若 handle 在 `unmap_queue` 里（之前 `UnpinHandle` 放置的），直接从队列移除并复用已有
     `d_address`；
   - 若 `session->has_preallocated_area` 且 `session->mapper->IsInBounds(vaddress, map_size)`，
     走 `session->mapper->Map(vaddress, map_size)`，并把 `in_heap` 置真；
   - 否则在 `host1x.MemoryManager()`（SMMU）里 `Allocate(AlignUp(map_size, 64 KiB))`，再
     `smmu.Map(address, vaddress, map_size, session->asid, true)`。
3. `low_area_pin == true` 时另外在 `host1x.Allocator()` 里分配 low-area GMMU 地址并
   `host1x.gmmu_manager.Map(...)`。
4. `pins++`，返回 `d_address`（或 low-area 的 `pin_virt_address`）。

所以它确实做 **SMMU / Host1x GMMU 映射**，不是纯引用计数。remote 模式下的等价物只能是
前端 `NvMap::PinHandle`（前端有自己的 Host1x/SMMU），后端没有能返回同一个 DAddr 的 API，也
没有对应的 wire 方法。因此 D4 的 `RemoteNvMap::PinHostHandle()` 只维护影子 pin 计数并返回 0；
它**不能**用于真实合成。

同样的边界也适用于 `DuplicateHostHandle`/`FreeHostHandle`：影子表不把这些内部引用写进
前端 `NvMap`。如果 guest 在 host 仍持有某个 `GraphicBuffer` 时主动 `IocFree` 同一个 handle，
前端会先释放该 handle 的内存；但后端只保存 handle id，既不 pin 也不合成（`nvdisp` 已绕过），
所以不会发生 use-after-free，只是 handle 的前端生命周期比单进程更短。真正要做到与单进程
的 `internal_dupes` 完全一致，需要把 dup/free 也做成 IPC（见方案 C）。

#### 2. guest 在 `CreateManagedDisplaySeparableLayer` 之后会不会真的用这个 layer 的 buffer？

会。`CreateManagedDisplaySeparableLayer` 只是返回 layer id（见
`src/core/hle/service/am/display_layer_manager.cpp:91-103`）。guest 随后通过
`IApplicationDisplayService::OpenLayer()`（`application_display_service.cpp:201-229`）拿到
`NativeWindow{producer_binder_id}`，再走 `IHOSBinderDriver::TransactParcel` 的
`SetPreallocatedBuffer(14)`、`DequeueBuffer(3)`、`QueueBuffer(7)` 等 transaction；
`BufferQueueProducer::Transact`/`SetPreallocatedBuffer` 会把这些请求落实到
`GraphicBuffer(nvmap, buffer)`。只要 title 走 VI/nvnflinger 呈现（本树里这是正常路径），
它就会用到这个 layer 的 buffer。

另一条容易混淆的路径是系统共享 buffer：`IManagerDisplayService::CreateSharedLayerSession`
→ `SharedBufferManager::CreateSession`，以及 `ISystemDisplayService::AcquireSharedFrameBuffer` /
`PresentSharedFrameBuffer`。这条路径用的是 `SharedBufferManager` 自己创建的 nvmap handle，
D4 也一并修复（见 §11.3）。

#### 3. 选定方案下，remote 模式的 layer buffer 能否正常使用？

- **guest 可见的部分：能。** guest 的 nvmap `IocCreate`/`IocAlloc`/`IocFree` 通过
  `Module::Ioctl1()` 真转发到前端，handle 编号就是前端返回的编号；
  `GetSharedBufferMemoryHandleId` 返回的也是同一个 handle。`SetPreallocatedBuffer` /
  `DequeueBuffer` / `QueueBuffer` 的 BufferQueue 语义不变，`GraphicBuffer` 的 host 侧
  duplicate/pin/unpin/free 只是在影子表里记账，不会影响 guest 的返回值。
- **host 显示：不能。** split 模式下 `nvdisp_disp0` 在前端，P5 wire 没有按 nvmap handle
  合成的方法，前端也没有 nvdisp 处理；因此 `nvdisp_disp0::Composite()` 无法调用，
  `PinHostHandle()` 返回的 0 也不该被拿去合成。结果是没有画面输出（P4 前端本来就是
  headless 方向），但 guest 不会因此崩。
- **不崩的保证：** `SurfaceFlinger::ComposeDisplay()` 在 `IsRemote()` 为真时不走
  `GetDevice<nvdisp_disp0>()`（它在 remote 下必然返回 nullptr），而是进入
  `ComposeDisplayRemote()`：每个 vsync 对可见 layer 的 `BufferItemConsumer` 做
  `AcquireBuffer` + `ReleaseBuffer`，让 BufferQueue 的 slot 持续回收。否则 producer 用尽
  slot 后 guest 会阻塞在 `DequeueBuffer` 的等待事件上，表现为“没有崩溃但不再前进”。
  这是明确的降级，不是伪造 guest 返回值：guest 看到的是 BufferQueue 的正常排队/释放，
  只是 host 端没有把它合成上屏。

### 11.3 改动文件与理由

| 文件 | 改动 |
|---|---|
| `src/core/hle/service/vi/shared_buffer_manager.cpp` | `CreateSession` 的 `container.OpenSession` 改为 `m_nvdrv->OpenSession`；`DestroySession` 的 `container.CloseSession` 改为 `m_nvdrv->CloseSession`（`Module` 在单进程下逐字转发给 `Container`，remote 下用轻量 session 表）。新增 `CreateNvMapHandleRemote`/`AllocNvMapHandleRemote`/`FreeNvMapHandleRemote`，用 `Module::Ioctl1()` 发 group `0x1` 的 cmd `0x1`/`0x4`/`0x5`；`AllocateHandleForBuffer`/`FreeHandle` 只在 `IsRemote()` 分支走它们，单进程分支原样保留。`WriteAppletCaptureBuffer` 的 `Host1x().MemoryManager().ApplyOpOnPointer` 在 remote 下跳过并一次性 warning。 |
| `src/core/hle/service/nvdrv/core/nvmap.h` | 新增 `NvMapBackend` 接口（`DuplicateHostHandle`/`PinHostHandle`/`UnpinHostHandle`/`FreeHostHandle`），`NvMap` 继承并实现；新增 `RemoteNvMap` 影子实现。 |
| `src/core/hle/service/nvdrv/core/nvmap.cpp` | `NvMap` 的四个 wrapper 直接转发到原有 `DuplicateHandle`/`PinHandle`/`UnpinHandle`/`FreeHandle`；`RemoteNvMap` 的计数/告警实现。 |
| `src/core/hle/service/nvdrv/nvdrv.h` | 新增 `GetNvMapBackend()` 声明、`remote_nvmap` 成员、`NvMapBackend`/`RemoteNvMap` 前置声明。 |
| `src/core/hle/service/nvdrv/nvdrv.cpp` | remote 构造分支创建 `RemoteNvMap`；`GetNvMapBackend()` 单进程返回 `container->GetNvMapFile()`，remote 返回影子表。 |
| `src/core/hle/service/nvnflinger/surface_flinger.cpp` / `.h` | `CreateBufferQueue` 改用 `GetNvMapBackend()`；`ComposeDisplay` 增加 `IsRemote()` 分支和 `ComposeDisplayRemote()`。 |
| `src/core/hle/service/nvnflinger/buffer_queue_producer.cpp` / `.h` | `NvMap&` → `NvMapBackend&`，其余逻辑不变。 |
| `src/core/hle/service/nvnflinger/ui/graphic_buffer.cpp` / `.h` | `NvMap&` → `NvMapBackend&`；调用四个 host 侧 wrapper，不再直接调用 `NvMap` 接口。 |
| `docs/p5-ioctl-bridge-status.md` | 本节。 |

没有改 `src/gfx_ipc/**`（无新 wire 结构，`static_assert` 无需新增），没有改
`src/video_core/gpu_backend.h` 的任何虚函数，没有改 `src/suyu/**`、`src/android/**`、
`src/suyu_gfx/**`、`src/common/**`。

### 11.4 单进程路径为什么逐条不变

- `NvMap` 的四个 wrapper（`nvmap.cpp:328-344`）是**一行转发**：
  `DuplicateHostHandle` → `DuplicateHandle`，`PinHostHandle` → `PinHandle`，
  `UnpinHostHandle` → `UnpinHandle`，`FreeHostHandle` → `FreeHandle`。参数、返回值、
  异常/告警路径都没有变；`GraphicBuffer` 只是把调用名换成了 wrapper，落到同一实现。
- `SurfaceFlinger::CreateBufferQueue` 的 `GetNvMapBackend()` 在单进程返回
  `container->GetNvMapFile()`，与原来的 `nvdrv->GetContainer().GetNvMapFile()` 是同一个对象。
- `SurfaceFlinger::ComposeDisplay` 的 `IsRemote()` 分支只在 remote 为真时进入；为假时
  下一行仍是原来的 `m_composer.ComposeLocked(..., *GetDevice<nvdisp_disp0>(disp_fd))`，
  连表达式和求值顺序都没变。
- `SharedBufferManager::CreateSession`/`DestroySession` 在单进程下走 `Module::OpenSession`/
  `CloseSession`，而这两个函数的第一行就是 `container->OpenSession/CloseSession`，与原来
  直接调用 `container` 等价（且 `Module::OpenSession` 本来就被 `NVDRV::Initialize` 使用）。
- `AllocateHandleForBuffer`/`FreeHandle` 的 `if (nvdrv.IsRemote())` 之后，单进程分支仍是
  原来的 `GetDevice<nvmap>` + `ASSERT` + `CreateNvMapHandle`/`AllocNvMapHandle`/
  `FreeNvMapHandle` 代码，没有改动。
- `WriteAppletCaptureBuffer` 的 `if (!m_nvdrv->IsRemote())` 为真时仍是原来的
  `ApplyOpOnPointer`；remote 分支只跳过本进程不存在的 Host1x。
- `RemoteNvMap` 只在 `Module` 的 remote 构造分支 `make_unique`；单进程
  `remote_nvmap == nullptr`，`GetNvMapBackend()` 走 `container`，不会触碰它。

### 11.5 预期结果、可能的下一处失败与日志读法

**预期（双进程 30 s）**

1. 不再出现：
   ```
   Critical ... nvdrv.cpp: GetContainer: unreachable Module::GetContainer(): ...
   ```
2. 后端日志会出现一次（且仅一次）：
   ```
   Warning Service.Nvnflinger: split mode: nvdisp composition is not bridged yet; ...
   ```
   这是本方案的已知降级，不是错误。
3. `ioctl-trace` 的最后一条应晚于约 3.347 s；如果 title 继续提交，应该持续看到
   `group='H'` 的 SubmitGPFIFO 和 nvmap 的 Create/Alloc/Free。
4. 单进程 45 s：`Critical 0 / Error 0 / exit=124`；日志中的 nvmap 路径仍走
   `Devices::nvmap`，不出现 `RemoteNvMap` 或 `split mode` 字样。

**可能的下一处失败**

| 现象 | 解读 / 下一步 |
|---|---|
| 仍出现 `unreachable Module::GetContainer()` | 还有一条未改到的调用方；按 backtrace 找 `GetContainer` 的调用点（应在 `shared_buffer_manager.cpp` / `surface_flinger.cpp` 之外）。 |
| `nvmap IocAlloc: handle ... was not created through this Module` | `SharedBufferManager` 的 `IocCreate` 没有成功/没有经过 `TrackRemoteNvmapResult`；先看同一 fd 的 `ioctl-trace` 是否有一条 `group=0x01 cmd=0x01`。 |
| `nvmap IocAlloc: guest VA ... is not backed by guest DRAM` / `InvalidAddress` | `GetRawPhysicalPageList()` 对 `MapSharedBufferIntoProcessAddressSpace()` 的 `IoMemory` 页没有返回 PA；先确认 `SharedBufferManager::CreateSession` 的失败结果，再看 `GetSharedBufferMemoryHandleId` 是否被 guest 调用。 |
| 没有 Critical，但 3.35 s 后 `ioctl-trace` 不再增长 | guest 可能卡在 BufferQueue 等待。查 `BufferQueueProducer::DequeueBuffer` / `QueueBuffer` 的 debug 日志、`ComposeDisplayRemote` 是否每个 vsync 都执行、以及 `suyu_gfx_log.txt` 是否仍在收帧。 |
| `RemoteNvMap: pin count imbalance` / `dupe imbalance` | host 侧 `GraphicBuffer` 生命周期异常（重复 `SetPreallocatedBuffer`、析构顺序）；通常不致命，但会说明某个 slot 被替换时旧 buffer 未释放。 |
| 前端日志里出现 `nvdisp`/`NotSupported` | 本方案不会主动调用远端 nvdisp；如果出现，说明还有一条 `GetDevice<nvdisp_disp0>` 路径没被 `IsRemote()` 保护，按调用点补。 |

**读日志**

```bash
SUYU_GFX_PROCESS=1 DURATION=30 bash tools/verify_pc.sh 运行
grep -n "unreachable Module::GetContainer\|ioctl-trace\|nvmap IocAlloc\|split mode" \
  E:/suyu-data/user/log/suyu_log.txt | tail -n 40
grep -n "CreateManagedDisplaySeparableLayer\|CreateBufferQueue\|SetPreallocatedBuffer\|DequeueBuffer\|QueueBuffer" \
  E:/suyu-data/user/log/suyu_log.txt | head -n 40
```

单进程回归时同样的 grep 不应匹配到 `split mode` / `RemoteNvMap`；若匹配到，说明
`IsRemote()` 判断或 `remote_nvmap` 初始化有误。



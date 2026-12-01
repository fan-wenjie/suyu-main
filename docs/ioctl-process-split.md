# 以 NVDRV Ioctl 为进程边界重划前后端职责

> 研究范围：Android 分支双进程架构。本文只做读码/设计，不改源码。
>
> **前置说明（与任务描述的差异，先说明免得误读）**
>
> 1. 本树中找不到 `docs/ioctl-boundary-spike.md`（`docs/` 下也没有任何 ioctl 相关文档）。因此上一轮 spike 的原文无法逐条复核；下文只把任务描述里“状态不可迁移”的结论当作背景，不引用其细节，也不把它的否定结论当作前提。
> 2. `src/android/app/src/main/proto/suyu_ipc.proto` 在本树里实际是 **218 个 `BackendMethod`（1..218） + 21 个 `FrontendMethod`（1..21）**，见 `suyu_ipc.proto:185-430`；任务描述与 `docs/Android-IPC.md:51-53` 的计数本身也不一致（219/22 vs 218/21）。这不影响任何结论，下文按“约 218 个方法”表述。
> 3. 这 218 个方法**不是 nvdrv ioctl 的 1:1 封装**，而是 App 控制面（`NativeLibrary_*` / `NativeInput_*` / `NativeConfig_*` / `Log_*` …）。nvdrv ioctl 目前在 backend 进程内部由 guest 直接触发，完全不经过 proto。因此本方案不是在“替换 218 个方法”，而是在 UI 进程与 guest 进程之间**新增一条图形 ioctl 通道**；控制面是否瘦身是另一个问题（见 §12.8）。

---

## 0. 结论速览

| 问题 | 结论 | 置信度 |
|---|---|---|
| **Q1 地址空间** | **前端不需要 2^38 预留。** 它只需要把后端创建的 guest DRAM memfd（4–12 GiB 的单块 `ASharedMemory`）以任意基址 `MAP_SHARED` 映射进来，再把后端解析出的 guest PA 填进自己的 SMMU 表。GPU 能碰的地址集合恰好是 GMMU 页表里指向 nvmap 句柄的那些映射，而 nvmap 句柄全部落在同一个 memfd 内。 | 高（读码可证）；“UI 进程内能否映射 12 GiB”需实测（§2.6） |
| **Q2 内存共享** | memfd + 任意基址映射成立，**不需要“同址”**。后端创建并持有 memfd，经现有 `SCM_RIGHTS` 通道把 fd 交给前端。必须共享的只有主 RAM；nvmap buffer 是主 RAM 的子区间；SMMU/GMMU 页表是前端私有元数据；MMIO 影子与 GPU 无关。前端必须可写（render target 在 guest DRAM 内），共享页天然完成写回。 | 高 |
| **Q3 KEvent** | KEvent 必须留在后端；前端设备表只保存 64-bit `EventToken`。GPU 完成时前端写一条 `u64 token` 的 signal pipe，后端泵线程调用 `KEvent::Signal`。`EventWait` 继续返回 `NvResult::Timeout`（已有 would-block 语义），**不需要新增 NvResult**。 | 高（机制）；竞态细节需实现时处理 |
| **Q4 DeviceFD** | 必须跨进程的只有 `Open/Close/Ioctl1/2/3/QueryEvent` + `Initialize`/`CloseSession`。`VerifyFD` 无调用者可删；`GetContainer` 必须拆成窄接口。fd 单调不复用，跨连接需要 `(generation, fd)`；前端持 fd 表，后端留 shadow set 做校验与清理。 | 高 |
| **Q5 inline buffer** | 全树只有 4 个 inline 命令；最大的是 SubmitGPFIFO Ioctl2 的 GPFIFO entry 数组，受 cmif `X` descriptor 的 64 KiB 上限约束，实际 4 KiB 量级；全部可随 ioctl 消息携带，不需要共享内存。 | 高 |
| **Q6 搬迁边界** | 可搬，但边界不止 nvdrv：10 个 device `.cpp`、4 个 core `.cpp`、159 个 video_core `.cpp`、203 个 shader_recompiler `.cpp`（后者零 Core 依赖）要进前端；后端保留 cmif 层、KEvent/页表/会话服务。真正的阻塞点是 **VI/NVNflinger 对 nvmap/nvdisp 的直接引用**，以及 **`Core::Memory` ↔ `GPU` 的缓存一致性契约**（低频，但方向相反、且涉及页表归属），不是 ioctl 本身。 | 高 |
| **Q7 频率/延迟** | 按代码结构推断，一帧约 4–8 次 guest ioctl（SubmitGPFIFO 1–3、EventWait 1–2、nvmap/MapBufferEx 0–2）+ 1 次 composite RPC，10 µs/次约 50–90 µs，占 16.6 ms 的 0.3–0.5%。真正风险是 SubmitGPFIFO/Composite 的同步等待与一致性 RPC，不是次数。 | 中（推断，需 trace 验证） |
| **Q8 退路** | 不是“在 SubmitGPFIFO 处遍历命令流”这么小：需要一整套 gfxstream 式资源模型。仅地址间接层约 600–1500 LOC，描述符/内联数据序列化再 800–1500 LOC；若不能保持 host 指针连续性，缓存层要重写（3k–6k LOC）。SMMU 不能完全去掉，只能去掉 host-pointer 快路径。不建议作为首选。 | 中高 |

---

## 1. 现状基线（读码事实）

### 1.1 两个进程各自有什么

- backend：`libsuyu.so`，`fork()+fexecve()` 启动（`android_jni.cpp:61-98`），入口 `src/android/app/src/main/jni/main.cpp:71-84`；它链接 `core` / `video_core` / `audio_core`（`jni/CMakeLists.txt:103-147`），构造 `Core::System`，并运行全部 HLE 服务。
- frontend：APK 进程，只加载 `yuzu-android`（`android_jni.cpp` + `android_protocol.h`，`jni/CMakeLists.txt:162-167`）；Kotlin 侧通过 `Backend.kt` 的 socket 循环调用 backend。
- 画面路径目前是“backend 渲染到 `AImageReader` 的 `ANativeWindow`，把 `AHardwareBuffer` fd 发给 frontend，frontend 再 `drawBitmap` 到 SurfaceView”：
  - backend：`BackendWindow` 用 `AImageReader_newWithUsage` 建 producer（`emu_window/backend_window.cpp:6-13`），`OnImageUpdate` 把 buffer handle 发到 unix socket（`main.cpp:57-59`）；
  - frontend：`recvHardwareBuffer`（`android_jni.cpp:17-23`）→ `Backend.kt:72-84` 绘制到 `SurfaceHolder`。

这个现状有两个含义：**（a）** 图形栈已经在 backend，和 guest 内核同进程；**（b）** 如果图形栈搬到 UI 进程，画面路径反而可以去掉一次 AHardwareBuffer 拷贝（见 §10.3）。

### 1.2 nvdrv 调用链（本方案要切的边界）

```
guest 线程（backend）
  → NVDRV::Open/Ioctl1/2/3/Close/QueryEvent/Initialize   nvdrv_interface.cpp:22-273
  → Module::Open/Ioctl1/2/3/Close/QueryEvent/VerifyFD     nvdrv.cpp:110-229
  → open_files[fd]->Ioctl1/2/3(...)                       nvdrv.cpp:147-188
  → nvhost_* / nvmap / nvdisp 设备实现
```

`Module::Ioctl1` 只有 15 行（`nvdrv.cpp:140-155`），确实只是 fd 校验 + 转发；`NVDRV::Ioctl1` 是 cmif 反序列化（`nvdrv_interface.cpp:58-82`）。这条链路是干净的，适合做边界。

### 1.3 与 218 方法 IPC 的关系

- 218 个方法是 **App 控制面**：游戏目录、按键、设置、用户、网络、日志、GPU 驱动查询等（`suyu_ipc.proto:185-404`）。
- nvdrv ioctl 是 **guest 内部驱动面**：由 guest 里的 `nvdrv` 客户端通过 HLE 服务调用，参数是二进制 ioctl 结构，不是 proto 消息。
- 所以本方案落地后会是“**两条 IPC 并存**”：控制面继续走 proto（可以后续再瘦身），图形面走新的紧凑二进制 ioctl 通道。把两者混为一谈会导致错误的迁移工作量估计。

---

## 2. Q1 地址空间

### 结论

**前端不需要完整 2^38 预留。** GPU 的每一次访存都经过 `GPUVAddr → DAddr → PA → memfd 偏移` 两级翻译，落点一定是 nvmap 句柄；nvmap 句柄又全部从 guest DRAM 分配，而 guest DRAM 是**一块** 4–12 GiB 的 `ASharedMemory`。前端只需映射这块 memfd（任意基址），加上一个“VAddr→PA”解析服务；256 GiB 的 `MAP_FIXED_NOREPLACE` 在 zygote UI 进程里不仅做不到，而且不再是前置条件。**因此 Q1 不要求独立 preload 进程**；只有在 §2.6 的 12 GiB memfd 映射也失败时，才退回 §10.4 的三进程形态。

### 2.1 guest 物理内存：单 arena，不是分块 pool

读码链条如下：

1. `Core::DeviceMemory` 的构造函数只创建一个 `Common::HostMemory`：
   ```cpp
   DeviceMemory::DeviceMemory()
       : buffer{KSystemControl::Init::GetIntendedMemorySize(), VirtualReserveSize} {}
   ```
   `src/core/device_memory.cpp:15-17`。
2. `GetIntendedMemorySize()` 返回 **4 / 6 / 8 / 10 / 12 GiB**（默认 4 GiB）：
   `src/core/hle/kernel/board/nintendo/nx/k_system_control.cpp:85-99`。
3. `VirtualReserveSize` 在 `HAS_NCE` 下是 `1ULL << 38`，否则 `1ULL << 39`：
   `src/core/device_memory.cpp:9-13`。
4. `HostMemory::Impl::Init()` 在 Android 上创建**一个** `ASharedMemory`：
   ```cpp
   fd = ASharedMemory_create("HostMemory", backing_size);
   ```
   `src/common/host_memory.cpp:550-553`；随后把它 `mmap` 成 `backing_base`（`host_memory.cpp:594`）。
5. guest 虚拟地址只是这块 memfd 的**稀疏窗口**：`HostMemory::Map(virtual_offset=guest VA, host_offset=guest PA-0x80000000, ...)` 用 `MAP_FIXED` 把 memfd 的对应偏移映射到 guest VA：
   `host_memory.cpp:641-671`；`Core::Memory::MapMemoryRegion` 调它（`src/core/memory.cpp:97-103`）。
6. guest PA 到 host 指针的换算只做一次减法：
   ```cpp
   return reinterpret_cast<T*>(buffer.BackingBasePointer() +
                               (GetInteger(addr) - DramMemoryMap::Base));
   ```
   `src/core/device_memory.h:40-44`，其中 `DramMemoryMap::Base = 0x80000000`（`device_memory.h:11-17`）。

所以：

- **物理内存组织 = 单个大 arena**（一块 ashmem/memfd，大小 = intended DRAM size）。
- **实际映射的区间** = guest 页表映射到的那部分窗口；`DeviceMemory` 的虚拟预留是 2^38（PROT_NONE），但真正 `MAP_SHARED` 的页只有 guest 用到的那些。默认 4 GiB 布局下 backing 就是 4 GiB。
- 不存在按块的 pool；`DeviceMemoryManager` 的“分块”只是 **device address（DAddr）分配器**，不是物理内存池（见 §2.2）。

### 2.2 GPU 地址集合 = GMMU 映射集合

GPU 侧有两级翻译，全部是 host 侧软件表，不在 guest 内存里：

```
GPU VA (app, 37-bit)  --nvhost_as_gpu::gmmu-->  DAddr (34-bit)
GPU VA (low area, 32-bit) --Host1x::gmmu_manager--> DAddr
DAddr --MaxwellDeviceMemoryManager::tracked_entries--> PA --memfd--> bytes
```

证据：

1. `MaxwellDeviceTraits::device_virtual_bits = 34`，`MaxwellDeviceMemoryManager` 就是 `DeviceMemoryManager<MaxwellDeviceTraits>`：
   `src/video_core/host1x/gpu_device_memory_manager.h:16-22`。
2. `DeviceMemoryManager` 的 `physical_base` 直接取 `DeviceMemory` 的 backing base：
   `src/core/device_memory_manager.inc:173-177`；`GetPointer<u8>(DAddr)` 通过 `tracked_entries[DAddr>>12].compressed_physical_ptr` 找到 PA，再 `physical_base + PA`：
   `device_memory_manager.inc:345-352`。
3. `Tegra::MemoryManager`（GMMU）把 `GPUVAddr` 翻译成 `DAddr`：
   `src/video_core/memory_manager.cpp:214-231`（`GpuToCpuAddress`）、`:280-296`（`GetPointer`）。
4. GMMU 的写入者**只有** `nvhost_as_gpu`：`AllocateSpace` 的 sparse（`nvhost_as_gpu.cpp:186-188`）、`Remap`（`:254-298`）、`MapBufferEx`（`:300-381`）；以及 `nvmap::PinHandle` 的 low-area 映射（`src/core/hle/service/nvdrv/core/nvmap.cpp:170-176`）。
5. `MapBufferEx` 的 `device_address` 来自 `nvmap.PinHandle(...) + buffer_offset`：
   `nvhost_as_gpu.cpp:336`；`PinHandle` 把 nvmap 句柄映射进 SMMU：
   `nvmap.cpp:201-228`。
6. nvmap 句柄的 `address` 是 guest CPU VA（`nvmap.h:70-71`），`d_address` 是 SMMU DAddr（`nvmap.h:80-81`）；分配时由 guest 传入 CPU 地址（`devices/nvmap.cpp:100-143`）。也就是说 **nvmap 的字节全部在 guest DRAM 内**（或 guest transfer memory，仍属 guest 内存），不存在“nvmap 在另一块 host 内存”的情况。

因此：**GPU 能访问的地址集合 = GMMU 页表的 mapped 项集合**，而每个 mapped 项都指向一个 nvmap 句柄 → 一块 guest DRAM 子区间 → 同一个 memfd。GMMU 之外的 GPU VA 在 `GpuToCpuAddress` 里直接返回 `nullopt`，GPU 访存会失败/零填（`memory_manager.cpp:214-231`）。

### 2.3 前端实际需要映射什么

不是“MapBufferEx 覆盖过的区间”，而是更简单：**整块 memfd，一次映射**。

- 需要的字节 = guest DRAM 的 backing（4–12 GiB），mmap 在任意基址即可；
- 前端不需要 guest VA，因为 `DeviceMemoryManager` 用的是 `physical_base + PA`，PA 是 memfd 偏移（`device_memory_manager.inc:345-352`）；
- 也不需要按 MapBufferEx 动态 mmap/munmap：MapBufferEx 改变的是 GMMU 页表，不是 memfd 映射；
- 唯一需要动态同步的是 **PA 列表**：SMMU 的 `tracked_entries` 在 `Map` 时把 DAddr 绑到 PA（`device_memory_manager.inc:218-257`）。前端可以从后端拿到 PA run，然后走一个新的 `MapPhysical(DAddr, PA runs)`（见 §3.5 的“PA 列表”方案），不需要 `process_memory->GetPointerSilent`（`device_memory_manager.inc:220-232`）。

如果 12 GiB 整块映射失败（见 §2.6），退一步可以只映射 **nvmap 句柄覆盖的 memfd 子区间**：在 `IocAlloc`/`IocFree` 和 `MapBufferEx`/`UnmapBuffer` 时增删 `mmap`，基址仍然任意，PA 偏移不变。这不是替代方案（仍然不需要 guest VA），只是内存压力下的优化；代价是映射管理复杂度和 `mmap` 次数增加。

需要的前端元数据量（默认 4 GiB 布局，粗算）：

| 结构 | 大小 | 出处 |
|---|---|---|
| `tracked_entries`（2^(34-12) × 16 B） | 64 MiB | `device_memory_manager.h:176-182`，`device_memory_manager.inc:177-187` |
| `compressed_device_addr`（2^(32-12) × 4 B） | 4 MiB | 同上 `:176`，`:188-191` |
| `cached_pages`（2^(34-12)/8 × 8 B） | 4 MiB | `device_memory_manager.h:233-236` |
| GMMU `entries`（37-bit / 4 KiB / 32） | 8 MiB | `memory_manager.cpp:42-52` |
| GMMU `big_page_table_dev` | 4 MiB | `memory_manager.cpp:49-52` |
| GMMU `big_entries` + continuity | ~0.4 MiB | `memory_manager.cpp:49-51` |

合计约 84 MiB/地址空间，对 UI 进程完全可接受；真正大的只有 4–12 GiB 的 memfd 虚拟映射。

### 2.4 动态性：每帧变的是内容，不是映射

- GMMU 映射集合只在 `MapBufferEx` / `UnmapBuffer` / `Remap` / `AllocateSpace` 时变化（`nvhost_as_gpu.cpp:254-412`）。典型 NVN 用法是加载期建立、运行期复用；流式纹理/环形 buffer 可能每帧 `Remap`，但即便每帧几次，也是 **ioctl 级**变化，不是逐 draw。
- 内容每帧变（command buffer / texture / RT），但字节在 memfd 里，前端不需要任何“映射同步”。
- memfd 本身在一次 guest 运行内固定；只有内存布局设置变化导致 `DeviceMemory` 重建时才会换 fd（`src/core/core.cpp:144-162` 的 `ReinitializeIfNecessary` + `:118` 的 `device_memory.emplace()`）。这时后端需要把新 fd 重新推给前端（见 §3.6）。

**结论：不需要 mmap/munmap 通知机制，也不需要预映射“被 MapBufferEx 覆盖的区间”；一次 memfd 映射 + 按需 PA 列表即可。**

### 2.5 在 zygote UI 进程里做 256 GiB 预留的实测方法

**先说预期**：`preload.cpp` 的循环从 4 KiB 到 2 MiB 依次尝试 `mmap(i, 2^38 - i, PROT_NONE, MAP_NORESERVE|MAP_FIXED_NOREPLACE|...)`（`src/preload/preload.cpp:25-28`）。zygote 派生的 app 进程在低地址已经有自己的映射（`app_process64`、ART heap、bionic/apex 库等），`MAP_FIXED_NOREPLACE` 会返回 `EEXIST`；即使从 4 KiB 开始也躲不开。**不要在生产构建里跑**：老内核可能不实现 `MAP_FIXED_NOREPLACE`，会退化成 `MAP_FIXED` 直接覆盖。

**推荐实测位置**：`src/android/app/src/main/jni/android_jni.cpp` 的 `JNI_OnLoad`（`:100-118`）。这是 UI 进程最早能执行我们自己代码的地方；在 `createBackend()`（`:110`）之前插入一个 `#ifdef SUYU_VA_PROBE` 的 fork 子进程做探测（子进程里做，避免污染 UI）。下面的片段需要 `#include <android/log.h>`、`<android/sharedmem.h>`、`<sys/mman.h>`、`<unistd.h>`：

```cpp
// 仅用于验证，不进入产品构建
static void ProbeGuestReservation() {
    constexpr uintptr_t kReserve = 1ULL << 38;  // 与 preload.cpp:17 一致
    // (a) 打印 [0, 2^38) 内已有的映射
    FILE* f = fopen("/proc/self/maps", "re");
    char line[512];
    while (f && fgets(line, sizeof(line), f)) {
        unsigned long long lo, hi;
        if (sscanf(line, "%llx-%llx", &lo, &hi) == 2 && lo < kReserve)
            __android_log_print(ANDROID_LOG_INFO, "suyu-va", "%s", line);
    }
    if (f) fclose(f);

    // (b) 完全复刻 preload.cpp:26-28
    for (uintptr_t i = 0x1000; i <= 0x200000; i <<= 1) {
        void* p = mmap((void*)i, kReserve - i, PROT_NONE,
                       MAP_NORESERVE | MAP_FIXED_NOREPLACE | MAP_PRIVATE | MAP_ANON, -1, 0);
        __android_log_print(ANDROID_LOG_INFO, "suyu-va",
                            "reserve hint=%p -> %p errno=%d (%s)",
                            (void*)i, p, errno, strerror(errno));
        if (p != MAP_FAILED) { munmap(p, kReserve - i); break; }
    }

    // (c) 前端真正需要的映射：4/12 GiB anon + ASharedMemory
    for (size_t s : {size_t{4} << 30, size_t{12} << 30}) {
        void* p = mmap(nullptr, s, PROT_NONE,
                       MAP_NORESERVE | MAP_PRIVATE | MAP_ANON, -1, 0);
        __android_log_print(ANDROID_LOG_INFO, "suyu-va", "anon %zu -> %p errno=%d",
                            s, p, errno);
        if (p != MAP_FAILED) munmap(p, s);

        int fd = ASharedMemory_create("suyu-va-probe", s);
        void* q = (fd >= 0) ? mmap(nullptr, s, PROT_READ | PROT_WRITE,
                                   MAP_SHARED, fd, 0) : MAP_FAILED;
        __android_log_print(ANDROID_LOG_INFO, "suyu-va",
                            "ashmem %zu fd=%d -> %p errno=%d", s, fd, q, errno);
        if (q != MAP_FAILED) munmap(q, s);
        if (fd >= 0) close(fd);
    }
}
```

调用方式（子进程，避免老内核 `MAP_FIXED_NOREPLACE` 退化的风险）：

```cpp
// JNI_OnLoad 里、createBackend() 之前
#ifdef SUYU_VA_PROBE
if (fork() == 0) { ProbeGuestReservation(); _exit(0); }
#endif
```

严格说，`fork()` 后的子进程只应调用 async-signal-safe 函数，而 `__android_log_print` 不保证；这仅是调试构建的权宜做法。更稳妥的是打包一个独立的 probe 可执行文件（或利用 `posix_spawn`），在全新进程里做同样的 mmap 探测。另一个非破坏性替代是：用 `mmap(hint, size, PROT_NONE, MAP_NORESERVE|MAP_PRIVATE|MAP_ANON)` **不带** `MAP_FIXED`，检查返回地址是否等于 hint；相等说明 hint 区间空闲，不等说明被占用。它不能证明 `MAP_FIXED_NOREPLACE` 的具体 errno，但不会覆盖任何东西。

**怎么读结果**：

- (a) 会显示冲突区（通常是 `app_process64`、`[anon:dalvik-main space]`、`/apex/...`）。只要 (b) 的每次尝试都 `EEXIST`，就证明“UI 进程做 2^38 预留”不可行。
- (b) 如果某个 hint 成功，说明该 hint 以下没有映射；但成功也**不要**用它——它会把 UI 进程自己后续的 lib 加载空间挤掉，正确做法仍是“前端不要 2^38”。
- (c) 是真正的可行性验证：`anon 12 GiB` 成功说明 39-bit VA 够用；`ashmem 12 GiB` 成功说明 memfd 映射可行。若 `ashmem` 失败但 `anon` 成功，说明是 ashmem 尺寸限制，不是 VA 限制，退路是“后端小块 pool + 分块共享”（工作量更大）。

**不要用** gdbstub 的 `fastmem` 命令回答这个问题：它跑在 backend，报告的是 backend 的 identity 区间（`src/core/debugger/gdbstub.cpp:656-677`），对 UI 进程没有任何信息量。

### 2.6 风险

1. **12 GiB ashmem 在 UI 进程能否 `mmap`**：未实测。Android 的 `RLIMIT_AS`、`vm.max_map_count`、厂商 ashmem 限制都可能影响；用 §2.5 的 (c) 验证。
2. **内存布局重建**：`ReinitializeIfNecessary` 会重建 `DeviceMemory`（`core.cpp:144-162`），前端必须能重新导入新 fd；否则会拿着旧映射。
3. **`ASharedMemory_create` 失败**：`HostMemory` 会退化成私有 anon（`host_memory.cpp:586-595`），此时无法共享。必须把“共享 fd 可用”提升为和 preload 同级的启动前置条件，失败就拒绝启动，而不是静默退化。
4. **页表 pin 的时序**：前端拿到的 PA 列表必须与 `LockForMapDeviceAddressSpace` 的生命周期一致（`devices/nvmap.cpp:136-141`、`:245-251`），否则 guest 重映射后 PA 会失效。

---

## 3. Q2 guest 内存共享

### 结论

**memfd + 两侧 `MAP_SHARED` 成立，但不需要 `MAP_FIXED` 同址。** 后端创建唯一的 guest DRAM memfd；前端在任意基址映射同一 fd，用 PA 偏移访问。必须共享的只有主 RAM；nvmap buffer 是主 RAM 子区间；SMMU/GMMU 页表不需要共享；MMIO 影子与 GPU 无关。前端必须是可写方（render target 就在 guest DRAM 里），共享页保证写回；真正的难点不是“写回”，而是 §7.5 的 CPU↔GPU 缓存一致性。

### 3.1 谁创建、谁传 fd

- **创建者：后端**。`DeviceMemory` → `HostMemory` → `ASharedMemory_create("HostMemory", backing_size)`（`host_memory.cpp:550-553`）。它是 `Core::System::Impl::device_memory`（`core.cpp:118`），生命周期跟 `System` 走。Android 上这是 **ASharedMemory（ashmem）**，不是 Linux 桌面路径的 `memfd_create`（`host_memory.cpp:568`）；下文统称 memfd。
- **传递者：后端 → 前端**。现有传输层已经有 `SCM_RIGHTS` 原语：`sendFileDescriptor` / `recvFileDescriptor`（`android_protocol.h:52-85`），并且 `main.cpp:79-82` 已经用它在启动时传 `hardwareBufferFd`/`vibratorFd`。新增一个启动/重初始化消息 `GetGuestMemory -> {fd, backing_size, base_pa}` 即可。
- **前端导入**：`mmap(fd, backing_size, PROT_READ|PROT_WRITE, MAP_SHARED, 0)`，基址任意；把该基址作为前端 `DeviceMemory` 的 `BackingBasePointer()`，即 `DeviceMemoryManager::physical_base`（`device_memory_manager.inc:173-174`）。

当前代码**没有**现成的导入路径：

- `HostMemory::Impl::fd` 是 private（`host_memory.cpp:791`），没有 getter；
- `HostMemory` 构造函数无条件创建自己的 memfd，并走 2^38/2^39 的通用预留路径（`host_memory.cpp:797-836`）；它不会 adopt 外部 fd。预留本身可能落在 UI 进程的空洞、也可能失败后退化成私有 anon（`:828-834`），但无论哪种，**都不是“导入后端 memfd”的语义**；
- 因此需要新增一个“adopt 外部 fd”的构造路径（`HostMemory(int fd, size_t backing_size)` 或 `HostMemory::Import`），跳过 `ASharedMemory_create` 和虚拟预留，只保留 `backing_base`。这是 Q2 的第一项代码改动。

### 3.2 同址映射：不需要，也不建议

“两侧 `MAP_FIXED` 同址”在当前 backend 里是为了 **CPU fastmem**：guest VA 就是 host VA，dynarmic 的 `Xfastmem` 基址为 0（`docs/Android-IPC.md:211-230`；`preload.cpp:25-28`）。但：

- GPU 栈不使用 guest VA：它用 GMMU→DAddr→PA→`physical_base+PA`（§2.2）。
- 前端如果强行在 guest VA 上映射 memfd，会和 UI 进程自己的库/堆/栈冲突（同 §2.5 的 (a)），而且要做逐页 `MAP_FIXED` 的页表同步，复杂度高、收益为零。
- 只有把 `Handle::address`（guest VA）当 host 指针用的代码才需要同址；这些代码可以在前端改成“用句柄的 PA 列表”（见 §3.5）。

**结论：前端用任意基址；同址映射既不成立也不必要。**

### 3.3 哪些区间必须共享

| 区间 | 是否共享 | 理由 / 证据 |
|---|---|---|
| **guest DRAM（整块 memfd）** | **是** | command buffer、texture、RT、nvmap buffer、guest 堆全在这块；`HostMemory` 一块 memfd（`host_memory.cpp:550-605`），`DeviceMemory` 一块 backing（`device_memory.cpp:15-17`） |
| **nvmap 分配的 buffer** | **是（同一 memfd 的子区间）** | nvmap 只记录 guest VA/PA 映射，不另分配 host 内存：`Handle::Alloc` 接收 guest `pAddress`（`nvmap.cpp:28-55`），`PinHandle` 映射它（`:163-240`），`GetPointer()` 只是 `reinterpret_cast<u8*>(address)`（`nvmap.h:101-108`，且全树几乎没有调用者） |
| **SMMU 页表（`tracked_entries`）** | **否** | 纯 host 元数据，前端私有；`DeviceMemoryManager` 的 `physical_base` 指向 memfd（`device_memory_manager.inc:173-177`） |
| **GMMU 页表** | **否** | 纯 host 元数据，前端私有（`memory_manager.cpp:29-53`） |
| **MMIO 影子** | **否** | GPU 不访问 MMIO；CPU 侧 MMIO 由 backend 的 `Core::Memory` 处理，和图形栈无关 |
| **KProcess CPU 页表** | **否（后端私有）** | 前端只需要按范围的 PA 结果，不需要页表本身 |

### 3.4 写回路径与 render target

- **前端必须是可写方**：render target 的 `RenderTargetConfig::Address()`（`maxwell_3d.h:1122-1145`，寄存器 0x0800，`maxwell_3d.h:2684`）是 GPUVAddr，经 nvmap 落到 guest DRAM；host Vulkan 的渲染结果最终要 flush/下载到这些页（`TextureCache`/`FlushRegion` 路径），所以 `PROT_READ|PROT_WRITE`。
- **没有“前端只读 + 后端写回”这回事**：如果前端只读，所有 RT 都要 copy-back，等于每个 RT 多一次全量拷贝，且和 fence 语义纠缠。共享 memfd 让 GPU 写直接落在 guest 可见页上，**写回是零成本的**。
- **一致性不是“写回”问题**：两个进程映射同一物理页，页缓存一致；需要显式处理的只有 **shader code 页的 CPU/GPU 可见性**（`RasterizerCachedMemory`）和 **GPU barrier 的脏页批处理**。这是 §7.5 的主题；它的难点是方向（前端→后端改页表），不是频率。

### 3.5 PA 列表：前端如何拿到 guest PA

前端有 memfd，但**没有 CPU 页表**，所以不能自己把 guest VAddr 翻成 PA。`NvMap::PinHandle` 现在依赖 `process_memory->GetPointerSilent(vaddr)`（`device_memory_manager.inc:220-232`）来拿 backing 指针，再 `GetRawPhysicalAddr` 得到 PA；这一步必须换成后端提供的 PA。

两种可行方案：

**方案 A（可选优化）：`IocAlloc` 时把 PA run 随回复带给前端。**

- 后端在 `nvmap` 的 `IocAlloc`（`devices/nvmap.cpp:129-141`）里已经拿到了 handle 的 `address` / `size`，并且紧接着就 `LockForMapDeviceAddressSpace`（`:137-141`）。此时遍历该范围、用 `Memory::GetPointerSilent(vaddr)` 得到 backing 指针、用 `DeviceMemory::GetRawPhysicalAddr(ptr)`（`device_memory.h:34-38`）得到 memfd 偏移，按连续 PA 合并成 run。
- 回复里带 `{handle, address, size, pa_runs[]}`；前端 `NvMap::Handle` 存 `pa_runs`（`nvmap.h:43-109` 加字段）。`PinHandle` / `HeapMapper::Map` 改用 `MapPhysical(DAddr, pa_runs)`，不再调用 `GetPointerSilent`。
- PA 在 `LockForMapDeviceAddressSpace` 的生命周期内稳定（`devices/nvmap.cpp:137-141` 到 `:248-251` 的 unlock），所以 `IocAlloc` 时解析一次就够。
- 体积：worst case 12 GiB / 4 KiB = 3M 页 × 4 B = 12 MiB，但按连续 run 压缩后通常只有几十 KB；且只对 live nvmap 句柄保存。
- 代价：后端要解析 nvmap 的 ioctl 私有结构（`IocAllocParams`），等于在 backend 复制一份 nvmap ABI 知识。

**方案 B（推荐）：前端在 `PinHandle` 时反向 RPC `TranslateRange(vaddr,size)`。**

- 前端调后端，请求带 `SessionToken` + `vaddr/size`；后端用该 session 的 `KProcess` 页表遍历返回 PA run，前端再 `MapPhysical`。
- 好处：后端不需要理解 nvmap 的 ioctl 结构，只提供通用的 `VAddr→PA` 服务；PA 副本只存在于前端，状态单一。
- 坏处：需要一条 frontend→backend 的同步 RPC。**但这条反向通道本来就要有**（§7.5 的 `MarkRegionCached` 是前端→后端；§4.6 的 `Stall/Unstall` 也可能需要），所以不是额外基础设施。每次 pin 多一跳，pin 频率低于 draw，可接受。

**推荐 B 作为默认，A 作为优化**：如果 trace 显示 `IocAlloc`/`PinHandle` 的 `TranslateRange` RPC 成为热点（例如一次性分配几百 MB 纹理），再把 PA run 批量附加到 alloc 回复里，避免逐句柄往返。

无论 A/B，`DeviceMemoryManager` 都需要一个新的 `MapPhysical(DAddr address, std::span<const PaRun> runs, size_t size)`：它直接写 `tracked_entries[].compressed_physical_ptr` 和 `compressed_device_addr`（`device_memory_manager.inc:218-257` 现在由 `Map` 做这两件事），并按 PA run 长度填 `continuity_tracker`（`device_memory_manager.inc:288-308`），跳过 `GetPointerSilent`。`HeapMapper`（`core/heap_mapper.cpp:38-61`）也改成收集 PA run 后调用它。

### 3.6 生命周期：内存布局重建

- `Core::System::Impl::Initialize` 在 `!device_memory` 或内存布局设置变化时 `device_memory.emplace()`（`core.cpp:117-162`），即**换一块新 memfd、大小可能不同**。
- 前端必须收到“memory changed”事件：旧映射 `munmap`、导入新 fd、重建 `DeviceMemoryManager`/GMMU/SMMU（这些表的尺寸依赖 PA 位宽：`device_memory_manager.inc:176-191` 用 `memory_layout_mode` 选择 32/33 位）。
- 如果前端还持有旧 memfd 的指针（例如 texture cache 里的 host pointer），必须先停 GPU 线程、清空缓存，再切换。推荐在 `DeviceMemory` 重建时把 frontend 的 GPU 线程 pause，做完切换再 resume。
- 重建后所有 nvmap 句柄的 PA 列表要重新解析；如果 guest 没有重新 `IocAlloc`，前端必须主动 `TranslateRange` 刷新（或让后端在回复“memory changed”时把所有 live handle 的 PA 列表一起推过来）。

### 3.7 风险

1. **共享 fd 不可用**：`ASharedMemory_create` 失败会静默 fallback 到私有 anon（`host_memory.cpp:586-595`），必须改成硬失败。
2. **12 GiB 映射**：见 §2.6。
3. **`HostMemory` 的 `Map/Protect` 语义**：前端如果直接复用 `HostMemory`，它的 `Map` 期望 guest VA（`host_memory.cpp:641-671`）；前端应该绕过它，只使用 `BackingBasePointer()`，不要在前端调用 `Map/Unmap/Protect`。
4. **双进程写同一页的 TLB/缓存**：ARM 正常内存是硬件一致的；但如果前端用非 cacheable 映射、或 host GPU 用 uncached 映射，会出现性能/可见性问题。统一用 `MAP_SHARED` 默认 cacheable。

---

## 4. Q3 KEvent 跨进程桥接

### 结论

**KEvent 留在后端，前端设备表只存 64-bit token。** GPU 完成时前端写 signal pipe，后端泵线程 `KEvent::Signal`；`EventWait` 继续返回 `NvResult::Timeout`（已有 would-block 语义），**不需要新增 NvResult**。eventfd 可以用，但“一条 pipe + u64 token”比“每事件一个 eventfd”更简单；`sync_file`/Android Fence 不适合这条路径。

### 4.1 29 处 KEvent 用法的分类

`grep KEvent src/core/hle/service/nvdrv` 恰好 29 行：18 行是头文件里的类型声明/成员/签名，11 行是 `.cpp` 里的函数签名（`nvdrv_interface.cpp:195`、`nvdrv.cpp:36,37,41,211`、`nvhost_ctrl.cpp:300`、`nvhost_ctrl_gpu.cpp:382`、`nvhost_gpu.cpp:447`、`nvhost_as_gpu.cpp:475`、`nvdisp_disp0.cpp:94`、`nvhost_nvdec_common.cpp:178`）。真正的 **API 调用**（`CreateEvent/FreeEvent/Signal/Clear/GetReadableEvent`）不在这些行里，共 16 个调用点；另有 7 个 `QueryEvent` 定义。逐处清单见附录 B。分类如下：

| 类别 | 数量 | 位置 |
|---|---|---|
| `CreateEvent` | 6 | `nvhost_ctrl.cpp:335`；`nvhost_ctrl_gpu.cpp:20,21`；`nvhost_gpu.cpp:41,43,44` |
| `FreeEvent` | 7 | `nvhost_ctrl.cpp:37,349`；`nvhost_ctrl_gpu.cpp:24,25`；`nvhost_gpu.cpp:48,49,50` |
| `Signal` | 1 | `nvhost_ctrl.cpp:206` |
| `Clear` | 1 | `nvhost_ctrl.cpp:295` |
| `GetReadableEvent` | 1 | `nvdrv_interface.cpp:201` |
| `QueryEvent` 返回 `KEvent*` | 7 | `nvhost_ctrl.cpp:300`；`nvhost_ctrl_gpu.cpp:382`；`nvhost_gpu.cpp:447`；`nvdisp_disp0.cpp:94`；`nvhost_as_gpu.cpp:475`；`nvhost_nvdec_common.cpp:178`；基类 `nvdevice.h:74` |

关键事实：

- **只有 `nvhost_ctrl` 的事件会被 signal/clear**。`nvhost_ctrl_gpu` 的 2 个和 `nvhost_gpu` 的 3 个事件在构造时创建、QueryEvent 时发出、析构时释放，但全树没有任何 signal 点（它们的名字只在创建处出现）。`nvdisp_disp0`/`nvhost_as_gpu`/`nvhost_nvdec_common` 的 QueryEvent 永远返回 `nullptr`。
- 所以桥接的“热路径”只有 **64 个 NVCTRL 事件槽**（`MaxNvEvents = 64`，`nvdata.h:14`）。

### 4.2 事件路径（现状）

1. `IocCtrlEventRegister`（`nvhost_ctrl.cpp:232-249`）→ `CreateNvEvent`（`:330-342`）→ `EventInterface::CreateEvent`（`nvdrv.cpp:36-39`）→ `ServiceContext::CreateEvent`，在 emulated nvservices 进程上创建 `KEvent`。
2. `IocCtrlEventWait`（`nvhost_ctrl.cpp:92-211`）：
   - 若 fence 已过，直接 `Success`（`:110-130`）；
   - 否则选槽、设 `Waiting`，向 Host1x syncpoint manager 注册 host action（`:201-209`），返回 `NvResult::Timeout`（`:210`）。
3. GPU 线程 increment syncpoint → `Host1x::SyncpointManager::Increment` 执行 host action（`video_core/host1x/syncpoint_manager.cpp:76-90`）→ lambda（`nvhost_ctrl.cpp:202-209`）→ `KEvent::Signal(system.Kernel())`。
4. guest 通过 `QueryEvent` 拿到 `KReadableEvent` 的 handle（`nvdrv_interface.cpp:195-203`），然后在 guest 内核里 `svcWaitSynchronization`；**没有 host 线程阻塞在 KEvent 上**（除了 `fails > 2` 的 `WaitHost` fallback，`nvhost_ctrl.cpp:148-159`，它阻塞的是 nvservices host 线程并 `StallApplication`）。
5. `QueryEvent` 的 handle 是在**调用者的 guest 进程 handle table** 里铸出来的：`PushCopyObjects`（`ipc_helpers.h:255-269`）→ `AddCopyObject` → `WriteToOutgoingCommandBuffer` 里 `handle_table.Add(kernel, &handle, object)`（`hle_ipc.cpp:276-297`）。这是 KEvent 不能离开 backend 的根本原因：它必须由拥有 guest 内核的进程创建和铸 handle。

### 4.3 桥接设计：token + signal pipe

**前端（图形进程）**：

- `EventInterface` 从“直接调用 `ServiceContext`”变成“后端 RPC 代理”：
  - `CreateEvent(name) -> u64 token`（同步；在设备构造/`EventRegister` 时调用）
  - `FreeEvent(token)`（同步或 fire-and-forget）
  - `Signal(token)`（**异步、单向**）
  - `Clear(token)`（同步）
- `nvhost_ctrl::InternalEvent::kevent`（`nvhost_ctrl.h:63`）改成 `u64 kevent_token`。
- `nvhost_ctrl.cpp:206` 改成 `events_interface.Signal(event_.kevent_token)`；`:295` 改成 `events_interface.Clear(event_.kevent_token)`。
- `Module::QueryEvent` 改成返回 `std::optional<u64>`（token），不再返回 `KEvent*`。
- `nvhost_ctrl_gpu`/`nvhost_gpu` 的 5 个事件同样只存 token；因为它们从不 signal，桥接成本近似为零。

**后端（guest 进程）**：

- 新增 `EventRegistry`：
  - `u64 Create(name)`：`ServiceContext::CreateEvent` + 存入 `unordered_map<u64, Kernel::KEvent*>`；
  - `KEvent* Get(u64)`；
  - `Free(u64)`；
  - `Signal(u64)` / `Clear(u64)`：`KEvent::Signal/Clear(kernel)`。
- `NVDRV::QueryEvent`（`nvdrv_interface.cpp:184-210`）改成：
  1. 先向前端发 `QueryEvent(fd, event_id)`，拿到 `u64 token`；
  2. 用 token 在 backend `EventRegistry` 里查 `KEvent*`；
  3. `event->GetReadableEvent()` + `PushCopyObjects`（保持现有 `:199-203` 不变）。
- **signal 泵**：一条 `socketpair(AF_UNIX, SOCK_DGRAM)` 或 pipe，前端写 8 字节 token，后端专用线程（或 `ServerManager` 的 host 线程）`poll`/`read` 后 `KEvent::Signal`。批量优化：一次写多个 token。
- `EventWait` 的 `fails > 2` fallback（`nvhost_ctrl.cpp:148-159`）留在前端：它需要 `Host1x::SyncpointManager::WaitHost`，而 Host1x 在前端。它阻塞的是前端的 ioctl 服务线程，不是 guest 线程；语义上等价于“stall 应用”，可以接受。

**为什么不用 eventfd**：

- eventfd 是计数器，不能携带 token；要么每事件一个 eventfd（最多 64×N 个 fd，注册/注销时传 fd，生命周期复杂），要么 eventfd 只做唤醒 + 另一块共享环存 token。pipe 直接携带 u64 token，更简单。
- `sync_file` / Android Fence 需要 `sw_sync` 或显示驱动来创建 fence；app 进程通常没有 `/dev/sw_sync` 权限（SELinux），而且 fence 是 one-shot，不适合 64 个可复用事件槽。
- futex 需要共享内存 + 后端等待线程，仍有丢失唤醒/优先级反转问题；相比 pipe 没有优势。
- **推荐：一条 `SOCK_DGRAM` socketpair（或 pipe）+ 8 字节 token；需要批量时一次写 N×8 字节。** 如果未来要统一 poll，可以在 pipe 旁加一个 eventfd 做唤醒，但 token 仍走 pipe。

### 4.4 would-block 语义与 NvResult

`NvResult` 枚举（`nvdata.h:25-80`）里没有“would block”。但**不需要新增**：

- `IocCtrlEventWait` 已经用 `NvResult::Timeout = 0x5` 表示“等待已武装、fence 未到”（`nvhost_ctrl.cpp:165-170,210`）。guest 收到 `Timeout` 后本来就会去等 `QueryEvent` 拿到的 KEvent handle。
- 其他 ioctl（MapBufferEx、SubmitGPFIFO、nvmap）在 guest 语义里是同步完成的；前端不应向 guest 返回 would-block。前端内部如果需要等后端（PA 解析、event 创建），就在 RPC 上阻塞，保持 ioctl 的同步语义。
- `NvResult::Busy = 0xE` 只用于“注销一个仍在使用的 event”（`nvhost_ctrl.cpp:224-226`），不要拿它当 would-block。
- 如果未来某个 ioctl 真的需要异步（例如 GPU 侧资源未就绪），正确做法是**在前端内部等待**，而不是改 guest ABI；retail 游戏的 nvdrv 客户端不认识新错误码。

### 4.5 新增代码点清单

| 侧 | 文件/位置 | 改动 |
|---|---|---|
| 前端 | `nvdrv.cpp:32-43`（`EventInterface`） | 改成后端代理；新增 `Signal/Clear` 异步路径 |
| 前端 | `nvdrv.h:45-58` | `EventInterface` 持 signal pipe fd + token 分配 |
| 前端 | `nvhost_ctrl.h:59-80` | `InternalEvent::kevent` → `u64 kevent_token` |
| 前端 | `nvhost_ctrl.cpp:201-209` | `kevent->Signal` → `Signal(token)` |
| 前端 | `nvhost_ctrl.cpp:295` | `kevent->Clear` → `Clear(token)` |
| 前端 | `nvhost_ctrl.cpp:300-324` | `QueryEvent` 返回 token |
| 前端 | `nvhost_ctrl_gpu.cpp:20-25,382-392` | 同上（只创建/释放，不 signal） |
| 前端 | `nvhost_gpu.cpp:41-50,447-459` | 同上 |
| 前端 | `nvdrv.cpp:211-229` | `Module::QueryEvent` 返回 token |
| 后端 | `nvdrv_interface.cpp:184-210` | `NVDRV::QueryEvent` 查 registry、铸 handle |
| 后端 | 新文件（`nvdrv_event_bridge.{h,cpp}`） | `EventRegistry`、signal 泵、pipe 协议 |
| 后端 | `nvdrv.cpp:36-43` | `EventInterface` 的后端实现（或从 Module 拆出） |
| 后端 | `nvdrv_interface.cpp:268-273` | 连接析构时释放该 session 的所有 token |
| 共享 | 新 IPC 消息 | `CreateEvent/FreeEvent/Signal/Clear` + token 定义 |

注意一个时序细节：`nvhost_gpu`/`nvhost_ctrl_gpu` 的**构造函数**就调用 `CreateEvent`（`nvhost_gpu.cpp:41-44`、`nvhost_ctrl_gpu.cpp:20-21`），而 `OnOpen(session_id, fd)` 是在构造之后才调用的（`nvdrv.cpp:131-135`）。因此 `EventInterface` 在 ctor 时还不知道 session token；可以在 `Module::Open` 里设置 thread-local current session，或把 token 作为 builder 参数传进去，否则后端无法把事件归到某个 session 做清理。`nvhost_ctrl` 的 `OnOpen` 现在是空的（`nvhost_ctrl.cpp:82`），在 split 里它必须把 `SessionToken` 存到设备上，供后续 `EventRegister` 使用。

### 4.6 风险

1. **signal 丢失/顺序**：`KEvent::Signal` 是幂等的（已经是 signalled 再 signal 不会出错），但 `Clear` 与 `Signal` 的竞态要定义清楚：建议后端串行处理 pipe 里的 token，`Signal` 与 `Clear` 走同一条队列。
2. **token 生命周期**：前端 `FreeEvent` 后，pipe 里可能还有该 token 的旧 signal；后端 `EventRegistry` 用 generation 或“free 后延迟回收”避免 ABA。token 用 `u64`，低 32 位做 slot、高 32 位做 generation，是最便宜的做法。
3. **guest handle 先关**：guest 可能先关闭 `KReadableEvent` handle，再 `EventUnregister`；后端 `KEvent` 仍在 registry 里，signal 不会崩，但要保证 `Free` 时不再有 pump 线程持有裸指针（用 `shared_ptr` 或锁）。
4. **`fails > 2` fallback 的 `StallApplication`**：它现在在前端；`StallApplication` 是 backend 的 `System` 方法（`core.cpp:237-249`）。如果保留这个 fallback，需要一条 frontend→backend 的 `Stall/Unstall` RPC；更简单的做法是把 `fails` 计数和 fallback 移到后端（`EventWait` 的 arm 仍然在前端，但“连续失败 3 次”这个决策由后端做）。这是一个设计选择，见 §12 未决问题。

---

## 5. Q4 DeviceFD 生命周期

### 结论

**跨进程的只有 `Open/Close/Ioctl1/2/3/QueryEvent` + `Initialize`/`CloseSession`。** `VerifyFD` 全树无调用者可删；`GetContainer` 返回 C++ 引用，不能跨进程，必须拆成窄 RPC。fd 单调递增、`Close` 不回收编号，所以同一会话内无 ABA；跨连接/前端重启需要 `(generation, fd)`。前端持有 fd 表，后端保留 shadow fd set 做校验与清理。

### 5.1 `Module` 的对外表面与调用者

| 成员 | 位置 | 调用者 |
|---|---|---|
| `Module(Core::System&)` | `nvdrv.h:62`，`nvdrv.cpp:68-106` | `LoopProcess`（`nvdrv.cpp:47`） |
| `~Module()` | `nvdrv.h:63`，`nvdrv.cpp:108` | 空实现 |
| `GetDevice<T>(fd)` | `nvdrv.h:66-72` | `nvhost_as_gpu.cpp:417`（内部）；`vi/shared_buffer_manager.cpp:142,158`；`nvnflinger/surface_flinger.cpp:48` |
| `VerifyFD(fd)` | `nvdrv.h:74`，`nvdrv.cpp:110-122` | **无调用者** |
| `Open(name, session)` | `nvdrv.h:77`，`nvdrv.cpp:124-138` | `nvdrv_interface.cpp:46`；`vi/shared_buffer_manager.cpp:247`；`nvnflinger/surface_flinger.cpp:24` |
| `Ioctl1/2/3` | `nvdrv.h:80-86`，`nvdrv.cpp:140-189` | 仅 `nvdrv_interface.cpp:74,101,128` |
| `Close(fd)` | `nvdrv.h:89`，`nvdrv.cpp:191-209` | `nvdrv_interface.cpp:150`；`vi/shared_buffer_manager.cpp:297`；`nvnflinger/surface_flinger.cpp:28` |
| `QueryEvent(fd,id,KEvent*&)` | `nvdrv.h:91`，`nvdrv.cpp:211-229` | 仅 `nvdrv_interface.cpp:196` |
| `GetContainer()` | `nvdrv.h:93-95` | `nvdrv_interface.cpp:177,270`；`vi/shared_buffer_manager.cpp:245,300`；`nvnflinger/surface_flinger.cpp:135` |

`Initialize` 不是 `Module` 的方法，而是 `NVDRV` 的 IPC handler（`nvdrv_interface.cpp:157-182`）：它取 guest `KProcess` handle（`:171,178`），`container.OpenSession(process)`（`:179`），设置 `session_id`。

### 5.2 哪些方法必须跨进程

| 方法 | 是否跨 | 说明 |
|---|---|---|
| `Open` | 是 | fd 由前端分配；后端需要 fd 号做 cmif 回复 |
| `Close` | 是 | 前端销毁设备、释放事件/同步点 |
| `Ioctl1/2/3` | 是 | 核心通道 |
| `QueryEvent` | 是（只传 token） | KEvent 在后端铸 handle；前端只决定 event_id→token |
| `Initialize` | 是（后端起头） | 后端取 `KProcess*`、`program_id`、heap 区间，发 `SessionToken` 给前端 |
| `CloseSession` | 是 | 连接销毁时前端清理该 session 的所有 fd/句柄 |
| `VerifyFD` | 否（删除） | 无调用者；后端 shadow set 可本地校验 |
| `GetContainer` | **否** | 返回引用；拆成 `OpenSession/CloseSession/GetNvMapFile` 等窄 RPC |
| `GetDevice<T>` | **否** | 返回 `shared_ptr`；只有 VI/SurfaceFlinger 跨进程使用，改成 RPC |

### 5.3 fd 分配、复用、溢出

- `using DeviceFD = s32;`（`nvdata.h:15`），`INVALID_NVDRV_FD = -1`（`:17`）。
- `next_fd` 从 1 开始（`nvdrv.h:103-104`），`Open` 里 `const DeviceFD fd = next_fd++;`（`nvdrv.cpp:131`）。
- `Close` 只 `open_files.erase(itr)`（`nvdrv.cpp:206`），**不回收编号**；没有 free list。所以同一 Module 生命周期内 fd 不复用，**不需要 generation 防 ABA**。
- 溢出：`s32` 在 2^31 次 Open 后 `++` 是有符号溢出 UB；所有入口先检查 `fd < 0`（`nvdrv.cpp:111,142,159,176,192,212`），回绕后新 fd 不可用，但 `Open` 仍向 guest 返回“成功”。这是一个已存在的 bug；拆分时顺便改成 `u32` 或显式检查。
- **跨进程映射表**：如果 fd 表放前端，前端 `next_fd` 仍然是单调的；后端 shadow set 只记 `fd -> session_token`。跨“前端图形库重启”时，前端 `next_fd` 归 1，会和后端 shadow set 里的旧 fd 冲突；因此 key 必须是 `(generation, fd)`，generation 由后端在每次 `OpenGraphicsSession` 时分配并随所有 RPC 携带。

### 5.4 崩溃清理

**前端崩、后端活**：

- 如果前端 = UI 进程（§10），前端崩 = App 进程死，后端有 `PR_SET_PDEATHSIG = SIGKILL`（`main.cpp:73`），会被内核杀掉；不需要清理逻辑，但**所有 guest 状态一起消失**，这是可接受的（App 已经没了）。
- 如果前端 = 独立图形进程，后端需要监督：检测 graphics channel EOF → 停 guest、`CloseAllSessions`、释放 KEvent/同步点；否则 `open_files`/`EventRegistry` 里会留陈旧项。

**后端崩、前端活**：

- 前端检测 socket EOF（`android_protocol.h:29-34` 返回 0；`Backend.kt:125,152` 抛 `RemoteException`）。新图形栈必须做同样的事：停 GPU 线程、销毁 renderer、释放 Surface、通知 Kotlin 退出，而不是继续渲染。
- 后端侧没有反向的 `PDEATHSIG`（只有父→子），所以后端不会因前端图形库单独崩溃而自动退出，除非前端是父进程。

**陈旧 fd 清理策略（推荐）**：

1. 后端在每个 `NVDRV` 连接（`NVDRV` handler 实例）析构时，调用前端 `CloseSession(session_token)`；前端遍历该 session 的 fd 表，逐个 `OnClose` + 释放事件/同步点，然后删除 session。
2. 后端保留 shadow `fd -> {session_token, device_kind}`；`Ioctl` 到达时先校验 shadow，避免把过期 fd 转发给前端。
3. 前端对未知 fd 返回 `NvResult::InvalidState`（与现有 `nvdrv.cpp:142-145` 一致），不要 ASSERT。
4. `next_fd` 的 generation 见 §5.3；session token 本身也带 generation。
5. `Module::~Module()` 现在是空的（`nvdrv.cpp:108`），`NVDRV::~NVDRV` 只 `CloseSession`（`nvdrv_interface.cpp:268-273`）；**不要**指望析构顺序清理 fd。显式 `CloseAllSessions` 是必须的。

### 5.5 风险

1. **VI/SurfaceFlinger 的 `GetContainer()` 调用**：拆分后它们需要 `OpenSession`/`GetNvMapFile` 等 RPC；`SessionId{0}`（`surface_flinger.cpp:24`）当前是合法 session 0，容易误用，建议改成显式 `InvalidSession`。
2. **`nvhost_ctrl::OnClose` 不释放事件**：它现在是空实现（`nvhost_ctrl.cpp:84`），事件只在析构时释放（`:32-39`）。如果 fd 表在前端，`Close(fd)` 必须触发 `OnClose` 并释放该 fd 的 64 个事件槽，否则泄漏。
3. **`Module` 被多个服务共享**：`SurfaceFlinger`/`SharedBufferManager` 持有 `shared_ptr<Module>`（`surface_flinger.h:69`，`shared_buffer_manager.h:84`）。拆分后它们是 backend 侧对象，不能持有前端 `Module` 的 `shared_ptr`；改成“前端 Module 的代理 + session token”。

---

## 6. Q5 Ioctl2 / Ioctl3 的内联 buffer

### 结论

**全树只有 4 个 inline 命令**：1 个 inline input（SubmitGPFIFO 的 GPFIFO entry 数组）和 3 个 inline output（GetVARegions、GetCharacteristics、GetTPCMasks）。最大的是 SubmitGPFIFO，受 cmif `X` descriptor 的 64 KiB 上限约束，实际 4 KiB 量级；**全部可以随 ioctl 消息携带，不需要共享内存**。

### 6.1 清单

cmif 约定：Ioctl2 的 input 在 descriptor 0、inline input 在 descriptor 1、output 在 write descriptor 0（`nvdrv_interface.cpp:96-104`）；Ioctl3 的 output 在 write descriptor 0、inline output 在 descriptor 1（`:123-132`）。

| 设备 | group/cmd | ioctl | inline 内容 | 元素/数量 | 大小 |
|---|---|---|---|---|---|
| `nvhost_gpu` | `'H'`/0x1b | SubmitGPFIFO（**仅 Ioctl2**） | GPFIFO entry 数组 | `Tegra::CommandListHeader` 8 B（`dma_pusher.h:77-87`）；数量 = `inline_input.size()/8`（`ioctl_serialization.h:62`），并要求 ≥ `params.num_entries` | guest 决定，受 64 KiB 上限 |
| `nvhost_as_gpu` | `'A'`/0x8 | GetVARegions（**Ioctl3**） | 2 × `VaRegion` | `VaRegion` 0x18 B（`nvhost_as_gpu.h:67-73`）；`min(2, size/0x18)`（`:467-470`） | 固定 0x30 |
| `nvhost_ctrl_gpu` | `'G'`/0x5 | GetCharacteristics（**Ioctl3**） | `IoctlGpuCharacteristics` | 160 B（`nvhost_ctrl_gpu.h:45-83`）；只写 `front()`（`:206-208`） | 固定 0xA0 |
| `nvhost_ctrl_gpu` | `'G'`/0x6 | GetTPCMasks（**Ioctl3**） | 1 × `u32` | 只写 `front()`（`:225-227`） | 固定 4 |

其余命令全部 `UNIMPLEMENTED`：`nvhost_as_gpu` 的 Ioctl2（`nvhost_as_gpu.cpp:68-72`）、`nvhost_gpu` 的 Ioctl3（`nvhost_gpu.cpp:123-127`），以及 `nvdisp_disp0.cpp:47-57`、`nvhost_ctrl.cpp:70-80`、`nvmap.cpp:61-71`、`nvhost_nvdec.cpp:60-70`、`nvhost_vic.cpp:58-68`、`nvhost_nvjpg.cpp:38-48` 的 Ioctl2/3。

### 6.2 SubmitGPFIFO 的三种形态

固定结构 24 B：`address(u64) + num_entries(u32) + flags(u32) + NvFence(8)`（`nvhost_gpu.h:156-170`）。

| 形态 | 入口 | entries 来源 | `params.address` |
|---|---|---|---|
| Ioctl1 0x8 | `WrapFixedVariable(..., SubmitGPFIFOBase1, ..., false)`（`nvhost_gpu.cpp:71-72`） | input 尾部 `memcpy`（`:402-403`） | 不使用 |
| Ioctl1 0x1b | 同上，`kickoff=true`（`:85-86`） | `system.ApplicationMemory().ReadBlock(params.address, ...)`（`:397-400`） | guest VA |
| Ioctl2 0x1b | `WrapFixedInlIn(..., SubmitGPFIFOBase2, ...)`（`:113-115`） | `inline_input` `memcpy`（`:409-418`） | 仅日志（`:342`） |

注意 Ioctl1 0x1b 在 kickoff 之前仍然检查 `params.num_entries > commands.size()`（`:392-395`）——也就是说即使走 guest 地址，input 尾部也必须够大，否则 `InvalidSize`。跨进程时后端可以替前端把 `params.address` 指向的表读出来，作为 inline 数据一起转发；这样前端不需要 guest VA。

### 6.3 大小上界

- `Tegra::CommandList` 的 inline `small_vector` 容量是 512 entries = 4 KiB（`dma_pusher.h:115`），这是代码自己预期的量级。
- 1 MiB inline input 需要 131,072 个 entry；没有任何代码路径会产生这种提交。
- cmif 的 `X` descriptor 是 16-bit size，上限 65,535 B（`src/core/hle/ipc.h:98-126`）；`A` descriptor 是 36-bit（`:128-152`）。suyu 接受 `A` 或 `X`（`hle_ipc.cpp:360-387`），所以最坏情况是 guest 自己声明的 `A` 大小；设计上按 **64 KiB/inline buffer 上限** 做校验即可。
- 三个 inline output 都是固定小结构，没有上界问题。

### 6.4 传输方式

- **不需要共享内存**。SubmitGPFIFO 的 inline 数据（典型 4 KiB，上限 64 KiB）直接跟在 ioctl RPC 消息后面即可；控制面用 protobuf 也无所谓，但图形面建议用紧凑二进制布局（见 §10.2）。
- 如果未来某个 ioctl 真的超过 64 KiB，再引入“共享环 + 偏移/长度”字段；当前没有这个需求。
- 注意 `WrapGeneric` 会把 inline 数据再 `memcpy` 进 `std::vector`（`ioctl_serialization.h:62-72`），跨进程后是“guest → cmif scratch → RPC → 前端 vector → CommandList”四跳；可以在前端直接 `span` 化，减少一次拷贝。

### 6.5 风险

1. **输出容量是 guest 声明的、没有上限**：`GetWriteBufferSize` 直接返回 `B`/`C` descriptor 的 size，不做上界检查（`hle_ipc.cpp:472-487`），`resize_destructive` 会按 guest 声明分配（`nvdrv_interface.cpp:71,98,124-125`）。跨进程后必须在 RPC 层加一个硬上限（例如 64 KiB），否则一个恶意/损坏的 guest 可以让前端分配巨大 buffer。
2. **handler 不可重入**：`NVDRV` 的 `output_buffer`/`inline_output_buffer` 是成员（`nvdrv_interface.h:43-44`），当前同一连接串行调用；跨进程后如果多条 guest 线程并发 ioctl，必须每请求独立 buffer，或按连接加锁。
3. **inline 数据的四次拷贝**：见 §6.4；对 4 KiB 的 SubmitGPFIFO 不是问题，但如果未来出现更大的 inline 数据，应该改成共享环 + `span`。

---

## 7. Q6 搬迁边界与依赖倒置

### 结论

**可搬，但边界不止 nvdrv。** 必须进前端的是 10 个 device `.cpp`、4 个 core `.cpp`、159 个 `video_core` `.cpp`、203 个 `shader_recompiler` `.cpp`（后者零 `Core::System`/`Kernel` 依赖）；后端保留 cmif 层、KEvent/页表/会话服务。真正的阻塞点不是 ioctl，而是 **VI/NVNflinger 对 nvmap/nvdisp 的直接引用**，以及 **`Core::Memory` ↔ `GPU` 的缓存一致性回调**（§7.5）。

### 7.1 必须搬到前端的文件

**nvdrv 设备层（10 个 .cpp）**：

```
src/core/hle/service/nvdrv/devices/ioctl_serialization.h
src/core/hle/service/nvdrv/devices/nvdevice.h
src/core/hle/service/nvdrv/devices/nvdisp_disp0.{h,cpp}
src/core/hle/service/nvdrv/devices/nvhost_as_gpu.{h,cpp}
src/core/hle/service/nvdrv/devices/nvhost_ctrl.{h,cpp}
src/core/hle/service/nvdrv/devices/nvhost_ctrl_gpu.{h,cpp}
src/core/hle/service/nvdrv/devices/nvhost_gpu.{h,cpp}
src/core/hle/service/nvdrv/devices/nvhost_nvdec.{h,cpp}
src/core/hle/service/nvdrv/devices/nvhost_nvdec_common.{h,cpp}
src/core/hle/service/nvdrv/devices/nvhost_nvjpg.{h,cpp}
src/core/hle/service/nvdrv/devices/nvhost_vic.{h,cpp}
src/core/hle/service/nvdrv/devices/nvmap.{h,cpp}
```

**nvdrv core（4 个 .cpp，需拆分）**：

```
src/core/hle/service/nvdrv/core/container.{h,cpp}      // Session/KProcess 部分留后端
src/core/hle/service/nvdrv/core/nvmap.{h,cpp}          // 句柄表/PA 解析，前端
src/core/hle/service/nvdrv/core/syncpoint_manager.{h,cpp} // Host1x，前端
src/core/hle/service/nvdrv/core/heap_mapper.{h,cpp}    // SMMU 预分配区，前端
```

**video_core（159 个 .cpp，源码树 glob 计数；实际编译子集会略少）**：全部，但 `Core::System` 依赖要拆（§7.2）。
**shader_recompiler（203 个 .cpp，同上）**：全部；`grep Core::System|Kernel::` 在 `.cpp`/`.h` 中**零命中**，它可以原样搬，这是最大的有利事实。
**SMMU 本体**：`src/core/device_memory.h`、`src/core/device_memory_manager.h`、`src/core/device_memory_manager.inc` 需要在前端可用（它们目前属于 core，但只依赖 `Core::Memory::Memory*` 做 VA→PA 解析；改成 PA 接口后即可前端化）。

### 7.2 依赖点逐个列（Core::System / Kernel）

| 文件:行 | 依赖 | 倒置方案 |
|---|---|---|
| `devices/nvdevice.h:27,79` | 所有设备持有 `Core::System&` | 改成窄接口 `IGraphicsSystem&`（GPU/Host1x/DeviceMemory/CoreTiming/PerfStats/SpeedLimiter） |
| `devices/nvhost_ctrl.h:38,63`；`nvhost_ctrl.cpp:132,288` | `KEvent*`；`system.Host1x().GetSyncpointManager()` | KEvent → token（§4）；Host1x 在前端，直接用 |
| `nvhost_ctrl.cpp:151,153` | `system.StallApplication()/UnstallApplication()` | backend RPC（或把 `fails>2` 决策移到后端，§4.6） |
| `nvhost_ctrl.cpp:206,295` | `KEvent::Signal/Clear(system.Kernel())` | token + signal pipe（§4） |
| `nvhost_gpu.h:56,218-220` | 3 个 `KEvent*` | token（从不 signal，成本为零） |
| `nvhost_gpu.cpp:38` | `system.GPU().AllocateChannel()` | 前端 GPU，直接调用 |
| `nvhost_gpu.cpp:41-44` | `EventInterface::CreateEvent` | 前端代理 RPC |
| `nvhost_gpu.cpp:196,229` | `session->process->GetProgramId()` | `SessionInfo.program_id`（后端在 `Initialize` 时发来） |
| `nvhost_gpu.cpp:208,241,351` | `system.GPU().InitChannel` | 前端 GPU |
| `nvhost_gpu.cpp:345,373,377,380` | `gpu.PushGPUEntries` | 前端 GPU |
| `nvhost_gpu.cpp:399` | `system.ApplicationMemory().ReadBlock(params.address)` | 后端在转发 Ioctl1 0x1b 前把表读出来，作为 inline 数据 |
| `nvhost_as_gpu.cpp:141-142` | `Tegra::MemoryManager(system,...)` + `GPU().InitAddressSpace` | 前端构造（`MemoryManager` 的 `System&` 改成 `IGraphicsSystem&`） |
| `nvhost_as_gpu.cpp:417` | `module.GetDevice<nvhost_gpu>` | 前端 Module 内部调用，保留 |
| `nvhost_ctrl_gpu.cpp:20-25` | `KEvent*` | token |
| `nvhost_ctrl_gpu.cpp:378` | `system.CoreTiming()` | `IGraphicsSystem::CoreTiming()` |
| `nvdisp_disp0.cpp:88-91` | `GPU().RequestComposite`、`SpeedLimiter`、`CoreTiming`、`PerfStats` | 前端；PerfStats 可共享 |
| `nvhost_nvdec_common.cpp:61` | `system_.Host1x()` | 前端 Host1x |
| `nvhost_nvdec_common.cpp:115` | `session->process->GetMemory()` | 用 nvmap 句柄的 PA 列表构造 memory view（§3.5） |
| `nvhost_nvdec_common.cpp:117` | `host1x.PushEntries` | 前端 |
| `nvhost_nvdec.cpp:74,82` | `system.SetNVDECActive` | `IGraphicsSystem` 回调/共享 flag |
| `nvhost_nvdec.cpp:76,81`；`nvhost_vic.cpp:72,76` | `host1x.StartDevice/StopDevice` | 前端 Host1x |
| `nvhost_nvjpg.cpp` | 只有基类 `Core::System&`，未使用 | 随基类改接口即可 |
| `devices/nvmap.cpp:136-141` | `process->GetPageTable().LockForMapDeviceAddressSpace` | 后端在转发 nvmap Ioctl 时做 lock/unlock（见 §7.3） |
| `devices/nvmap.cpp:245-251` | `UnlockForDeviceAddressSpace` | 同上（用前端返回的 address/size） |
| `core/container.h:38,47,60`；`container.cpp:43-115` | `KProcess*`、`KProcessAddress`、页表遍历 | 后端 `SessionManager` 保留；前端只收 `SessionInfo`（token/program_id/heap_start/heap_size） |
| `core/container.cpp:57-59` | `smmu.RegisterProcess(process->GetMemory())` | 前端 `CreateAddressSpace(session)`（不再持 `Memory*`） |
| `core/nvmap.cpp:92,94,102,172,173,202` | `host1x.MemoryManager()/Allocator()/gmmu_manager` | 前端 Host1x |
| `core/heap_mapper.cpp:14` | `host1x.MemoryManager()` | 前端；`Map` 改成 PA 列表 |
| `core/syncpoint_manager.cpp` | `Host1x&` | 前端 |
| `video_core/gpu.cpp:44-45,311` | `Core::System&` | `IGraphicsSystem&` |
| `video_core/gpu.cpp:138` | `system.GatherGPUDirtyMemory` | 见 §7.5 |
| `video_core/macro.cpp`（47 处） | `Core::System&` 透传 | `IGraphicsSystem&`；这是 video_core 里最集中的一处（70/139 匹配） |
| `video_core/host1x/host1x.cpp:14-17` | `Core::System&`、`system.DeviceMemory()` | 改成 `Host1x(DeviceMemory&, IGraphicsSystem&)` |

### 7.3 必须留在后端的

- `src/core/hle/service/nvdrv/nvdrv_interface.{h,cpp}`：cmif 反序列化/回复。它需要 `is_initialized`、`session_token`、输出 buffer，以及一个 `INvdrvClient`（前端代理），不再需要 `Module`/`GetContainer()`。
- `src/core/hle/service/nvdrv/nvmemp.{h,cpp}`：纯 stub（`nvmemp.cpp:13-28`），留在后端。
- `src/core/hle/service/nvdrv/nvdrv.cpp` 的 `LoopProcess`/`ServerManager` 注册（`:45-66`）：服务注册必须在 guest 进程。
- **`Module` 的后端影子**：建议保留一个极薄的 `NvdrvSession`（`session_token`、`fd -> session` shadow、`EventRegistry`），而不是完整的 `Module`。
- **KEvent 创建/信号/清理**（`EventInterface` 后端侧）。
- **`KProcess` 页表**：`LockForMapDeviceAddressSpace/Unlock`、`TranslateRange`。
- **`Core::Memory`、CPU、内核、HLE 服务、VI/NVNflinger**。

### 7.4 周边服务：VI / NVNflinger 是真正的隐藏依赖

这两组服务是 HLE 服务，必须留后端，但它们**直接操作 nvdrv 设备表**：

| 位置 | 行为 | 拆分后的处理 |
|---|---|---|
| `vi/shared_buffer_manager.cpp:142,158` | `nvdrv.GetDevice<nvmap>(fd)` | 改成前端 `nvmap` 代理 |
| `vi/shared_buffer_manager.cpp:245-251` | `GetContainer().OpenSession`、`Open("/dev/nvmap")`、`IocCreate/IocAlloc` | 后端 session + 前端 nvmap RPC；`IocAlloc` 的 page-table lock 由后端包住 |
| `vi/shared_buffer_manager.cpp:294-301` | `FreeHandle`、`Close`、`CloseSession` | 前端 nvmap RPC + 后端 session |
| `vi/shared_buffer_manager.cpp:425-427` | `GPU().Host1x().MemoryManager()`、`GPU().InvalidateRegion` | 前端 GPU/ Host1x RPC（或把 capture buffer 逻辑移到前端） |
| `nvnflinger/surface_flinger.cpp:23-28` | `GetModule()`、`Open/Close("/dev/nvdisp_disp0")` | 前端 `nvdisp_disp0` 代理 |
| `nvnflinger/surface_flinger.cpp:48` | `GetDevice<nvdisp_disp0>` | 同上 |
| `nvnflinger/surface_flinger.cpp:135` | `GetContainer().GetNvMapFile()` | 前端 nvmap 代理 |
| `nvnflinger/ui/graphic_buffer.cpp:20-34` | `NvMap*` 的 `DuplicateHandle/PinHandle/UnpinHandle/FreeHandle`（构造/析构） | 每个 buffer 的 pin/unpin 变成 RPC；析构必须容错（前端已死时忽略） |
| `nvnflinger/buffer_queue_producer.h:92` | 持有 `NvMap&` | 改成 `INvMapClient&` |

这些是“**第三方/周边代码依赖 video_core 之外的 core 内部状态**”的实例：`nvmap` 的句柄表被 VI/NVNflinger 当作普通容器使用。它们不会阻止搬迁，但会把改动面从 nvdrv 扩散到 `vi/`、`nvnflinger/`。

**为什么不让 nvmap 留在后端、只把 SMMU 搬前端？** 因为 `NvMap::PinHandle` 必须调用 `host1x.MemoryManager()` 分配 DAddr 并建立 DAddr→PA 映射（`core/nvmap.cpp:201-228`）。如果 nvmap 在后端、SMMU 在前端，每次 pin 都要把“句柄→DAddr→PA”拆成两段跨进程状态，正是上一轮失败的模式。把 nvmap 整体搬前端，换来的是 VI/NVNflinger 的几条 RPC；这是本方案刻意选择的 tradeoff。

### 7.5 比 ioctl 更难的边界：CPU↔GPU 的缓存一致性契约

这一节的结论和直觉相反：**回调次数不高，但方向是反的，而且它决定了 `Common::PageTable` 归谁。**

先把调用链读准：

1. 只有 `PageType::RasterizerCachedMemory` 的页才会触发 `Core::Memory` 的 GPU 回调（`memory.cpp:666-699`：`GetPointerImpl` 只在 type 为 `RasterizerCachedMemory` 时调 `on_rasterizer`；`WalkBlock` 同理，`:290-311`）。
2. 这些页由 `RasterizerMarkRegionCached`（`memory.cpp:535-616`）标记；它唯一的上游是 `DeviceMemoryManager::UpdatePagesCachedCount`（`device_memory_manager.inc:551-627`），而 `UpdatePagesCachedCount` 只被 `ShaderCache::Register` / `ShaderCache::UnmarkMemory` 调用（`shader_cache.cpp:149,229`）。
3. 也就是说：**被跨进程回调的不是 texture/RT，而是 shader code 页**。shader 发现/卸载是加载期与“新 pipeline 首次出现”级别的事件，不是每 draw。
4. 对这批页，CPU 读写会走：
   - `HandleRasterizerDownload`（`memory.cpp:784-799`）→ `GPU::OnCPURead`（`gpu.cpp:235-247`），内部 `RequestSyncOperation + WaitForSyncOperation`；
   - `HandleRasterizerWrite`（`memory.cpp:802-839`）→ `GPU::OnCPUWrite`（`gpu.cpp:254-256`）+ `GPUDirtyMemoryManager::Collect`（`core/gpu_dirty_memory_manager.h:26-48`）；
   - 显式 `dc ivac/cvac/civac` 也走 `PerformCacheOperation`（`memory.cpp:433-471`），但同样只命中已标记页（`WalkBlock` 的 rasterizer 回调只对 `RasterizerCachedMemory` 触发）。
5. 另一条方向是 `GPU::InvalidateGPUCache`（`gpu.cpp:134-139`）→ `GatherGPUDirtyMemory`（`core.cpp:667-671`）→ `OnCacheInvalidation(PAddr)`；它由 GPU 的 cache barrier 触发（`puller.cpp:169`、`maxwell_3d.cpp:365`、`fence_manager.h:105`），频率是“每个 barrier”，不是每 draw。

真正麻烦的是 **方向**：`ShaderCache` 在前端，`RasterizerMarkRegionCached` 在后端；它要改 backend 的 `Common::PageTable` 页类型并对 memfd 做 `mprotect`（`memory.cpp:540-560`）。这是 **前端→后端** 的同步调用，和 ioctl 的“后端→前端”相反；而且它必须在 CPU 下一次访问该页之前生效，不能简单批处理。

**推荐方案**：

1. **把“页类型/保护”做成后端服务**：前端 `ShaderCache` 在 register/unregister 时发一条 `MarkRegionCached(vaddr, size, cached)` RPC；后端执行原来的 page-table + `mprotect`。频率 = shader 发现次数，可接受。
2. **`OnCPURead` 保持同步 RPC**：它是“CPU 要读 GPU 刚写过的 shader code”的强同步点，频率低，直接跨进程等待即可。
3. **`GPUDirtyMemoryManager` 留在后端**（它存的就是 PA，`gpu_dirty_memory_manager.h:68-69`），每帧/每 barrier 把 PA run 打包发给前端，前端用 `compressed_device_addr` 反查 DAddr 再 `OnCacheInvalidation`。这样 `HandleRasterizerWrite` 不需要逐次 RPC。
4. **不要在 UI 进程重建一份 `Common::PageTable`**：页表是 guest 内核状态，复制一份会回到上一轮“状态劈开”的老问题；只把“哪些 VAddr 被标记为 GPU-cached”作为一条窄 RPC 传给后端。

**结论**：这一块的改动量不大（2–3 条 RPC + 一个 PA 批处理环），但它决定了“`Core::Memory` 必须留在后端、且必须提供 page-table 标记服务”。如果试图把 `Core::Memory` 也搬前端，就会重新陷入地址空间/页表分裂。

### 7.6 规模

| 范围 | `.cpp` 数 | `Core::System` 引用 |
|---|---|---|
| `nvdrv/devices` | 10 | 大多数（基类 `nvdevice.h:27,79`） |
| `nvdrv/core` | 4 | 0 个直接引用 `Core::System`；但 `container.cpp` 依赖 `KProcess`/页表，`nvmap.cpp`/`heap_mapper.cpp` 依赖 `Host1x`，仍需按 §7.2 拆分 |
| `nvdrv` 全部 | 17 | 13/17 |
| `video_core` | 159 | 28 个文件、139 处匹配；`macro.cpp` 独占 47 处（70/139 在 `macro.*`） |
| `shader_recompiler` | 203 | 0 |

结论：**shader_recompiler 可以零改动搬；video_core 的 System 依赖集中在 `macro.*` 和 `gpu/host1x/memory_manager` 几个文件；nvdrv 设备层几乎每个文件都要改基类接口。** 这是一次“大手术”，但不是“不可搬”。

### 7.7 风险

1. **`Core::System` 拆分是最大的单点**：`System::Impl` 把 `device_memory`/`host1x_core`/`gpu_core` 和 `kernel`/`cpu_manager`/`services` 放在同一个对象里（`core.cpp:110-142,273-288`）。拆错会导致生命周期顺序问题（尤其是 `core.cpp:446-461` 的 shutdown 顺序）。
2. **VI/NVNflinger 的改动会外溢**：`GraphicBuffer` 在构造/析构里 pin/unpin nvmap（`graphic_buffer.cpp:20-34`），这些对象可能在前端已死时析构；RPC 必须容错。
3. **页表方向反转**：`MarkRegionCached` 是前端→后端改页表 + `mprotect`（`memory.cpp:535-560`），不能简单 fire-and-forget；必须保证在 CPU 下一次访问前生效。
4. **UI 进程承载 Vulkan + JIT + 12 GiB 映射**：对 Android 的 native 内存/VA 限制是未知数，必须先用 §2.5 的 probe 验证。

---

## 8. Q7 频率与延迟

### 结论

按代码结构推断，一帧约 **4–8 次 guest ioctl**（SubmitGPFIFO 1–3、EventWait 1–2、nvmap/MapBufferEx 0–2），外加 1 次 composite RPC；10 µs/次约 **50–90 µs**，占 60 fps 预算（16.6 ms）的 **0.3–0.5%**。即使悲观到 15 次/帧，也只有 150 µs（0.9%）。**真正的风险是 SubmitGPFIFO/Composite 的同步等待和 §7.5 的一致性 RPC，不是 ioctl 次数。**

### 8.1 典型帧序列（推断）

| 顺序 | ioctl / 调用 | 次数/帧 | 证据/说明 |
|---|---|---|---|
| 1 | `nvhost_ctrl` `IocCtrlEventWait`（等上一帧 fence） | 1–2 | 唯一的 guest 等待入口（`nvhost_ctrl.cpp:92-211`）；NVN 通常在复用 command buffer 前等 fence |
| 2 | `nvhost_gpu` `SubmitGPFIFO`（3D channel） | 1–2 | `nvhost_gpu.cpp:341-388`；NVN 一般每帧一次主提交，计算/异步队列再加 0–1 |
| 3 | `nvhost_as_gpu` `MapBufferEx` / `Remap` | 0–2 | `nvhost_as_gpu.cpp:300-381`；加载期多，运行期流式纹理/环形 buffer 才有 |
| 4 | `nvmap` `IocCreate/IocAlloc/IocFree` | 0–2 | `devices/nvmap.cpp:83-143,237-261`；多数在加载期 |
| 5 | `nvhost_gpu` `AllocGPFIFOEx` / `SetClientData` 等 | ≈0 | 初始化/偶尔 |
| 6 | `nvdisp_disp0::Composite`（不是 ioctl） | 1 | `nvnflinger/surface_flinger.cpp:39-50` → `nvdisp_disp0.cpp:62-92`；每 present 一次 |

**说明**：这是从代码结构 + NVN 常见行为做的推断，不是实测。精确计数方法见 §8.4。

### 8.2 同步阻塞点

| 点 | 行为 | 最坏影响 |
|---|---|---|
| `SubmitGPFIFOImpl` → `PushGPUEntries` | 若 `use_asynchronous_gpu_emulation` 关闭，`ThreadManager::PushCommand` 阻塞到 GPU 线程处理完（`gpu_thread.cpp:114-135`） | 一帧的 GPU 执行时间 |
| `GPU::RequestComposite` | `RequestSyncOperation` + `WaitForSyncOperation`（`gpu.cpp:263-298`） | 等到所有 fence + composite 完成；present 的固有成本 |
| `GPU::OnCPURead` | `WaitForSyncOperation`（`gpu.cpp:235-247`） | 一次 shader code readback 的 flush（只对 `RasterizerCachedMemory` 页） |
| `IocCtrlEventWait` | **不阻塞**，arm 后返回 `Timeout`（`nvhost_ctrl.cpp:210`） | 无 |
| `MapBufferEx` | 前端可能需要 PA 解析 RPC | 一次 RPC（10 µs 级） |

最坏情况单帧会阻塞：1 次 SubmitGPFIFO 同步 + 1 次 Composite 同步 + 若干次 readback；这些在单进程里也存在，跨进程只是把“线程同步”换成“RPC + 线程同步”，增量是 RPC 的 10 µs 级，不是数量级。

### 8.3 预算

| 场景 | ioctl 数/帧 | 10 µs/次 | 占 16.6 ms |
|---|---|---|---|
| 典型 | 4–8 | 40–80 µs | 0.24–0.5% |
| 悲观 | 15 | 150 µs | 0.9% |
| 极端（每 draw 一次 MapBufferEx） | 100+ | 1 ms+ | 6%+ |

**关键判断**：ioctl 边界本身不是性能问题；如果出现“每 draw 一次 MapBufferEx”，那是 guest 行为，单进程也一样慢。真正要监控的是 §7.5 的一致性 RPC 次数。

### 8.4 如何实测（交给下一轮）

1. 在 `NVDRV::Ioctl1/2/3`（`nvdrv_interface.cpp:58,84,111`）加 per-command 原子计数，每 60 帧 `LOG_INFO` 一次；或在新的前端 ioctl handler 里加同样计数。
2. 用 `SubmitGPFIFO` 的 `num_entries` 分布统计 inline 大小（验证 §6.3 的 4 KiB 量级）。
3. 记录每次 `RequestComposite`/`OnCPURead` 的等待时长，单独统计“跨进程增量”。

### 8.5 风险

1. **本节的次数是推断**：NVN 的真实提交模式没有在本树里可测；如果某个引擎每帧多次 `Remap`/`Submit`，数字会变大。必须用 §8.4 的计数验证。
2. **同步阻塞的增量**：跨进程把“线程同步”变成“RPC + 线程同步”；如果 `SubmitGPFIFO` 恰好落在一个正在等后端的 GPU 线程上，最坏情况会串联两次等待。建议给 RPC 设超时/看门狗，避免死锁。
3. **一致性 RPC 的次数比 ioctl 更难预测**：`MarkRegionCached` 只在 shader 发现时触发，但新 pipeline 爆发式增长的游戏可能每秒几十次；`InvalidateGPUCache` 的频率取决于 guest 的 barrier 使用。

---

## 9. Q8 退路评估（gfxstream 模式）

### 结论

如果 Q1 失败（前端拿不到 memfd 映射），退路**不是**“在 SubmitGPFIFO 处遍历命令流”这么小：它需要一整套 gfxstream 式资源模型（guest 资源 → host 资源句柄、命令流序列化、同步对象）。仅“地址间接层”约 **600–1500 LOC**；“描述符/内联数据序列化”再 **800–1500 LOC**；如果前端不能保持 host 指针连续性，`buffer_cache`/`texture_cache` 要重写（**3k–6k LOC**）。SMMU 不能完全去掉，只能去掉 host-pointer 快路径。**不建议作为首选，只作为 Q1 实测失败后的 Plan B。**

### 9.1 命令流路径与改动面

现状：

- `SubmitGPFIFO` 把 `Tegra::CommandList` 交给 `Scheduler::Push`（`scheduler.cpp:16-29`），`DmaPusher::Step` 从 `CommandListHeader.addr`（GPU VA，`dma_pusher.h:77-87`）取一段命令，用 `GpuGuestMemory` 一次性读进来（`dma_pusher.cpp:68,84-89`）。
- `GpuGuestMemory` → `Core::Memory::GuestMemory` → `MemoryManager::GetSpan`（`memory_manager.cpp:764-784`）→ `DeviceMemoryManager::GetSpan`（`device_memory_manager.inc:310-327`）。
- 命令解码在 `DmaPusher::ProcessCommands`（`dma_pusher.cpp:110-163`），引擎 dispatch 在 `puller.cpp:197-222`，Maxwell3D 的 method 是 `Regs::reg_array` 的原始下标（`maxwell_3d.h:3031`），没有 `method_offsets` 表。

改动面（如果前端只拿到“命令流字节”而拿不到 guest 内存）：

| 文件 | 需要加什么 |
|---|---|
| `dma_pusher.cpp` | 把 `GpuGuestMemory` 换成 `ICommandStreamProvider`（拿一段命令字节 + 其 GPU VA 基址） |
| `puller.cpp` | semaphore/syncpoint 的 VA 读写（`:75,80,110,116`）改成“命令流内的地址标记 + 资源 ID” |
| `maxwell_3d.cpp` | TIC/TSC 描述符（`:642,650`）、CB（`:594,613`）、macro 参数（`:235`）、query（`:471-477`）、conditional render（`:540-553`） |
| `engine_upload.cpp` | inline upload 的目标地址（`:51-57`） |
| `maxwell_dma.cpp` | guest→guest 拷贝（`:217-219,335-337`） |
| `kepler_compute.cpp` | launch descriptor + TIC/TSC（`:98-115`） |
| `fermi_2d.cpp` | surface 地址（`:62,104`） |
| `memory_manager.{h,cpp}` | VA→资源 ID 的映射，替代 VA→DAddr→host 指针 |
| `buffer_cache/buffer_cache.h` | `ObtainBuffer`（`:277-284`）和稳定 host 指针假设（`:1966-1969`） |
| `texture_cache/texture_cache.h` | `FindImage/InsertImage/FindOrInsertRenderTarget`（`:1324,1626,2106`） |
| `query_cache/query_cache.h` | semaphore/query 写入（`:244`） |
| `shader_cache.cpp` | program region + pipeline offset（`:56-70,94-97`） |
| `rasterizer_interface.h` + `renderer_*` | `OnCPUWrite`/`OnCacheInvalidation`/`ModifyGPUMemory` 契约 |
| `control/scheduler.cpp`、`nvhost_gpu.cpp` | 提交边界（`scheduler.cpp:27`、`nvhost_gpu.cpp:341`） |

### 9.2 携带地址的 Maxwell 方法（opcode 级清单，节选）

**先澄清“解析表”**：本树的 Maxwell3D 没有独立的 opcode 表；method 编号就是 `Regs` 结构里的寄存器偏移/4（`MAXWELL3D_REG_INDEX`，`maxwell_3d.h:54`），最终落到 `Regs::reg_array`（`maxwell_3d.h:3031`）。所以下表的“偏移”就是 ioctl 命令流里的 method id，不需要另找表。

| 寄存器/结构 | 偏移 | 地址字段 | 出处 |
|---|---|---|---|
| `Regs::rt[i]` | 0x0800 | `RenderTargetConfig::Address()` | `maxwell_3d.h:2684,1122-1145` |
| `Regs::zeta` | 0x0FE0 | `Zeta::Address()` | `maxwell_3d.h:2753,1560` |
| `Regs::tex_header` | 0x1574 | `TexHeader::Address()` | `maxwell_3d.h:2901,1937-1945` |
| `Regs::tex_sampler` | 0x155C | `TexSampler::Address()` | `maxwell_3d.h:2897,1927-1935` |
| `Regs::vertex_streams[i]` | 0x1C00 | `VertexStream::Address()` | `maxwell_3d.h:3010,2474-2490` |
| `Regs::vertex_stream_limits[i]` | 0x1F00 | `VertexStreamLimit::Address()` | `maxwell_3d.h:3012,2493-2505` |
| `Regs::index_buffer` | 0x17C8 | `IndexBuffer::StartAddress()` | `maxwell_3d.h:2959,2209-2245` |
| `Regs::const_buffer` | 0x2380 | `ConstantBuffer::Address()` | `maxwell_3d.h:3016,2538-2548` |
| `Regs::bind_groups[i]` | 0x2400 | `BindGroup::Address()` | `maxwell_3d.h:3018,2550-2560` |
| `Regs::pipelines[i]` | 0x2000 | `Pipeline::offset`（shader VA = base+offset） | `maxwell_3d.h:3013,2512-2536` |
| `Regs::program_region` | 0x1608 | `ProgramRegion::Address()` | `maxwell_3d.h:2920,2035` |
| `Regs::report_semaphore` | 0x1B00 | `ReportSemaphore::Address()` | `maxwell_3d.h:3008,2469` |
| `Regs::zcull_region` | 0x07C0 | `StorageAddress()` | `maxwell_3d.h:2681,523-540` |
| `Regs::shader_local_memory` | 0x077C | `Address()` | `maxwell_3d.h:2676,505-520` |
| `Regs::load_mme.start_address` | — | macro 代码地址 | `maxwell_3d.cpp:319` |
| `Regs::upload` / `launch_dma` / `inline_data` | 0x01B0 | destination address | `maxwell_3d.h:2628-2629`, `engine_upload.h:42,65-73` |
| Puller `SemaphoreAddressHigh/Low`、`SemaphoreOperation/Acquire/Release`、`SyncpointOperation` | — | semaphore VA | `dma_pusher.h:56-70`, `puller.cpp:75,80,110,116` |

### 9.3 这条退路下 SMMU 还需要吗？

- **需要 VA 簿记**：命令流里的纹理/RT/vertex buffer 仍然是 GPU VA；前端必须知道每个 VA 对应哪个资源（或由后端把 VA 翻译成资源 ID）。所以 `Tegra::MemoryManager` 的 **GPUVAddr→资源** 映射仍然需要，只是不再需要 `GpuToCpuAddress`→host 指针。
- **可以去掉**：`DeviceMemoryManager` 的 host 指针快路径（`GetPointer`/`GetSpan`，`memory_manager.cpp:280,764`）、big-page 连续性检测（`:98-109,153-168`）、`IsMemoryDirty`（`:498-525`）以及 SMMU 的 PA 表。省掉的是 SMMU 约 72 MiB 元数据和“前端映射 memfd”的需求。
- **不能去掉**：VA 的合法性校验、映射生命周期、资源 ID 分配。也就是说 SMMU 从“两级页表 + host 指针”退化成“VA→资源表”，仍然存在。
- **代价**：如果资源内容也要跨进程（texture/RT/vertex data），每次 GPU 访问都要 copy-in/copy-out；retail 游戏的 NVN 不会配合改成 host-visible 分配，所以只能由模拟器在 nvmap 层做 shadow + 同步，这比共享 memfd 复杂一个数量级。

**结论：Q8 是“能做但代价不成比例”的退路；只有 Q1 实测失败（12 GiB memfd 无法在 UI 进程映射）才考虑。**

### 9.4 风险

1. **资源 shadow 的语义**：guest 的 nvmap 分配/释放、CPU 写、GPU 写、cache op 都要在 shadow 上重放；任何漏掉的路径都会表现为花屏/数据损坏，而且很难定位。
2. **host 指针稳定性**：`buffer_cache` 依赖 `ObtainBuffer` 返回稳定 host 指针（`buffer_cache.h:1966-1969` 的连续性检查）；如果前端只能按需 copy，缓存层要重写。
3. **性能**：texture/RT 的 copy-in/copy-out 会随分辨率/带宽线性增长；在 1080p 以上很可能不可接受。
4. **与 Q1 的耦合**：Q8 是 Q1 失败后的 Plan B；如果 Q1 只是“12 GiB 映射失败”但 4 GiB 可行，优先考虑“降低内存布局”而不是 gfxstream。

---

## 10. 推荐形态

### 10.1 两进程：UI 进程承载图形栈

**推荐：保留现有“UI 进程 + backend guest 进程”的两进程结构，把 `nvdrv` 设备层 + `video_core` + `shader_recompiler` 编译进 UI 进程的一个新 C++ 图形库（例如 `libsuyu_gfx.so`），由 Kotlin 在进入模拟时加载。**

理由：

1. **Q1 不需要 2^38**，所以不需要像 backend 那样 `fork+fexecve` 一个“干净地址空间”的进程；UI 进程的 39-bit VA 足够映射 4–12 GiB memfd（需 §2.5 实测）。对应的代码改动是 `System::SetupForApplicationProcess`（`core.cpp:273-288`）不再创建 `host1x_core`/`gpu_core`，改由前端图形库创建；`audio_core`、`service_manager`、`services` 留在后端。
2. **Surface 天然在 UI 进程**：可以直接 `ANativeWindow_fromSurface` 创建 swapchain，去掉现在 backend→ImageReader→AHardwareBuffer→frontend `drawBitmap` 的一整跳（`backend_window.cpp:6-13`、`main.cpp:57-59`、`Backend.kt:72-84`）。这反而是性能收益。
3. **少一个进程**：三进程会把 ioctl RPC、Surface 传递、生命周期、崩溃监督都变复杂；两进程只多一条 graphics↔backend 通道。
4. **Kotlin 控制面已经在 UI 进程**：设置、输入、Surface 回调都在本地，图形库可以直接读 `Settings::values`，不需要把设置再 RPC 一圈。

**代价/风险**：

- UI 进程的图形栈崩溃会带崩 App；但图形栈本来就在渲染，崩溃通常也意味着模拟无法继续。可接受。
- UI 进程的 VA 布局受厂商 lib/ASLR 影响；memfd 映射用任意基址，不受影响。
- Android 生命周期（后台/内存压力）会同时影响 UI 和图形；这本来就是用户可见的行为。
- **Settings 要双写**：现在 `NativeConfig_*` RPC 只改 backend 的 `Settings::values`（`suyu_ipc.proto:312-359`）；图形库需要同一份设置。两种做法：Kotlin 在改设置时同时调用图形库的 `ApplySettings`，或让图形库成为设置源、backend 只读。推荐前者（改动小）。

### 10.2 启动时序草案（两进程）

```
[UI 进程]
  1. Kotlin 进入模拟，System.loadLibrary("suyu_gfx")
  2. 由 `yuzu-android`（或合并后的图形库）的 JNI_OnLoad：
       - 通过现有 bootstrap 通道启动 backend（复用 createBackend，android_jni.cpp:61-98）
       - 创建 graphics control channel（socketpair），一端留给图形库
  3. NativeLibrary_initializeSystem（RPC → backend）
       - backend: System::Initialize → DeviceMemory（memfd 4–12 GiB）
       - backend: 返回 {memfd fd, backing_size, base_pa=0x80000000}（SCM_RIGHTS）
  4. 图形库：mmap(memfd) → FrontendDeviceMemory
       - 应用本地 Settings（图形库自己读 Settings::values，不走 backend RPC）
       - 加载 GPU 驱动（adrenotools 从 backend 移到图形库，因为 Vulkan 在这里）
       - 构造 Host1x（SMMU + syncpoint manager）、GPU、Renderer（ANativeWindow）
       - 构造 NvCore::Container / Module / device table（前端）
  5. Kotlin surfaceChanged(Surface,w,h) → JNI → 图形库
       - ANativeWindow_fromSurface → 重建/调整 swapchain
  6. NativeLibrary_run（RPC → backend）
       - backend: guest CPU 开始执行
       - guest nvdrv Initialize → backend 发 SessionInfo{token, program_id, heap_start, heap_size}
       - 随后 nvdrv Open → backend 转发到前端 Module::Open → fd
  7. 每帧：
       - guest ioctl → backend NVDRV::Ioctl* → graphics channel → 前端设备
       - 前端 GPU 线程执行 command list / 渲染
       - 后端 SurfaceFlinger::ComposeDisplay → 前端 nvdisp_disp0::Composite → GPU::RequestComposite
       - 前端直接渲染到 Surface
  8. 退出：
       - backend 停 guest → 关闭所有 NVDRV 连接 → 前端 CloseSession/CloseAll
       - 前端停 GPU 线程、销毁 renderer、munmap memfd
```

关键新增接口（建议用紧凑二进制，不用 protobuf）：

```
OpenGraphicsSession() -> {generation}
GetGuestMemory() -> {fd, size, base_pa}
Open(name, session_token) -> {fd}
Close(fd)
Ioctl1/2/3 {fd, raw, input, inline_in, output_capacity, inline_out_capacity} -> {result, output, inline_out}
QueryEvent(fd, event_id) -> {token}
CreateEvent(name) -> {token} / FreeEvent(token) / Signal(token) / Clear(token)
CreateSession(process_info) -> {token, program_id, heap_start, heap_size}
CloseSession(token)
TranslateRange(vaddr, size) -> {pa_runs}     // 仅在需要时
LockDeviceAddressSpace(vaddr,size) / UnlockDeviceAddressSpace(vaddr,size)
```

### 10.3 Surface 如何传递

- **两进程（推荐）**：Surface 在 UI 进程内，图形库通过 `ANativeWindow_fromSurface(JNIEnv*, jobject)` 直接拿 `ANativeWindow*`；`surfaceChanged` 只是同一个进程里的 JNI 调用，不需要跨进程传 Surface。
- **三进程（备选）**：复用现有呈现路径——图形进程用 `AImageReader`（`backend_window.cpp:6-13`）渲染，`AHardwareBuffer_sendHandleToUnixSocket`（`main.cpp:57-59`）把 buffer 发给 UI 进程，UI 用 `AHardwareBuffer_recvHandleFromUnixSocket`（`android_jni.cpp:17-23`）+ `Backend.kt:72-84` 绘制。这条路径已经在生产使用，不需要 Binder Surface 传递；代价是每帧一次 buffer handle 传递和一次 GPU→GPU 拷贝。
- **不推荐**：从 native preload 进程通过 Binder 传 `Surface`（需要 libbinder/NDK 的 `ASurfaceControl` 或 Java Parcelable 桥，复杂且厂商兼容性未知）。

### 10.4 三进程对比

| 维度 | 两进程（UI+backend） | 三进程（UI+graphics+backend） |
|---|---|---|
| Q1 地址空间 | 不需要 2^38；需实测 12 GiB memfd | graphics 进程可自由预留（甚至 2^38），但没必要 |
| Surface | 同进程，最简 | 复用 AImageReader/AHardwareBuffer（已有代码） |
| IPC 跳数 | ioctl 1 跳 | ioctl 2 跳（graphics↔backend）或 1 跳（如果 UI 只做显示） |
| 生命周期/崩溃 | UI 崩 = 全崩 | graphics 崩可重启；但需要监督、重连、资源重建 |
| 实现成本 | 低 | 高（多一套进程管理/通道） |
| 适用 | 默认 | 需要 GPU 隔离、或 UI 进程 VA 不够时 |

**推荐先做两进程；把“图形栈”做成一个独立库 + 清晰的 `IGraphicsSystem`/`INvdrvClient` 接口，未来要拆三进程时只换进程边界，不重写逻辑。**

---

## 11. 验证清单（交给下一轮实测）

### 11.1 Q1 必测

1. §2.5 的 JNI probe：在目标设备（至少一台 Android 10/11 + 一台 Android 13+）上跑，记录：
   - `[0, 2^38)` 的 `/proc/self/maps` 冲突区；
   - `MAP_FIXED_NOREPLACE` 每个 hint 的 errno；
   - `anon 4/12 GiB`、`ashmem 4/12 GiB` 的 mmap 结果。
2. 后端 `ASharedMemory_create` 的实际 size（4/6/8/10/12 GiB 布局各测一次）和前端 `mmap` 成功与否。
3. 前端 `mmap` 后，用 `memfd` 的同一页做双向读写测试（后端写、前端读；前端写、后端读），确认 `MAP_SHARED` 一致性。

### 11.2 Q2 必测

1. 前端 map 12 GiB 后，`/proc/<pid>/smaps` 的 `Rss/Pss` 是否只计实际触碰页（确认没有预分配）。
2. `DeviceMemory` 重建（改内存布局）时，前端能否在 100 ms 内完成重新导入（停 GPU→munmap→mmap→重建表→resume）。
3. 前端写 render target 后，后端 guest 读同一页是否立即可见（memfd 一致性）。

### 11.3 Q3 必测

1. 64 个 NVCTRL 事件槽的 signal 延迟分布（GPU increment → 后端 `KEvent::Signal` → guest 唤醒），目标 < 100 µs。
2. 高频 signal（例如 1000/s）下 pipe 是否成为瓶颈；如果会，改成批量写。
3. `Clear`/`Signal` 竞态测试：guest 在 signal 到达前 unregister/clear。

### 11.4 Q4 必测

1. 打开/关闭 10 万个 fd 后 `next_fd` 的行为（确认没有回绕）。
2. 前端图形库重启（同一 UI 进程内）时，后端 shadow set 的清理是否彻底。
3. VI/SurfaceFlinger 的 `Open/Close/GetDevice` 路径在 nvmap 前端化后是否仍然工作（这是最可能回归的地方）。

### 11.5 Q7 必测

见 §8.4：per-command 计数 + 60 帧日志 + `SubmitGPFIFO` 的 `num_entries` 分布 + `RequestComposite`/`OnCPURead` 等待时长。

### 11.6 Q8 必测（仅当 Q1 失败）

1. 在 `dma_pusher.cpp:84-89` 处把命令字节换成“从后端 ring 读取”，测 `SubmitGPFIFO` 的端到端延迟。
2. 统计一帧内 `GpuToCpuAddress` 的调用次数（决定地址翻译层的大小）。
3. texture/RT 的 copy-in/copy-out 带宽（决定 gfxstream 模式是否可行）。

---

## 12. 未决问题（读码无法判断，需要实现/实测）

1. **UI 进程能否稳定映射 12 GiB ashmem**：见 §2.6；这是两进程方案的唯一硬前提。
2. **`ASharedMemory` 的 fd 能否在 `fork+fexecve` 的 backend 和 UI 之间长期共享**：理论上可以（fd 是进程无关的），但 Android 的 ashmem 生命周期/`ASharedMemory_setProt` 行为需要实测。
3. **`fails > 2` fallback 放前端还是后端**：放前端需要 `Stall/Unstall` RPC；放后端需要把 arm 状态复制到后端。两者都可以，取决于实现成本。
4. **`MarkRegionCached` RPC 的频率是否可接受**：它只在 shader 发现/卸载时触发；如果某些游戏新 pipeline 爆炸式增长，考虑把多条标记合并成一次 RPC，或改成“后端共享位图 + 前端批量写”。
5. **VI/NVNflinger 的 nvmap RPC 在 buffer 析构时的容错**：`GraphicBuffer::~GraphicBuffer`（`graphic_buffer.cpp:29-34`）在前端已死时不能阻塞/崩溃；需要 fire-and-forget + 超时。
6. **`NVDRV::QueryEvent` 的 token 在 guest 先 close handle 再 unregister 时的生命周期**：见 §4.6；需要 generation 或延迟回收。
7. **`Core::System` 拆分的具体形态**：是新建 `GraphicsSystem` 还是给 `Core::System` 加一个 `IGraphicsSystem` 接口？本文建议新建一个只暴露 GPU/Host1x/DeviceMemory/CoreTiming/PerfStats/SpeedLimiter 的 `IGraphicsSystem` 窄接口，而不是继续给庞大的 `Core::System` 加方法。
8. **现有 218 方法控制面是否顺带瘦身**：本文不展开；但 `NativeConfig_*` 的逐字段 RPC（`suyu_ipc.proto:312-359`）确实是独立于本方案的另一个优化点。

---

## 附录 A：关键代码位置索引

| 主题 | 位置 |
|---|---|
| guest 内存单 arena | `src/core/device_memory.cpp:9-17`；`src/common/host_memory.cpp:550-605,641-671` |
| guest PA 基址 | `src/core/device_memory.h:11-17,40-44` |
| SMMU/DeviceMemoryManager | `src/core/device_memory_manager.inc:173-177,218-257,345-352`；`src/video_core/host1x/gpu_device_memory_manager.h:16-22` |
| GMMU | `src/video_core/memory_manager.cpp:29-53,214-231,280-296,764-784` |
| MapBufferEx / Remap | `src/core/hle/service/nvdrv/devices/nvhost_as_gpu.cpp:254-381` |
| nvmap pin | `src/core/hle/service/nvdrv/core/nvmap.cpp:163-240` |
| nvmap page-table lock | `src/core/hle/service/nvdrv/devices/nvmap.cpp:100-143,237-261` |
| KEvent 创建/信号 | `src/core/hle/service/nvdrv/nvdrv.cpp:32-43`；`nvhost_ctrl.cpp:92-211,295,330-355` |
| QueryEvent 铸 handle | `src/core/hle/service/nvdrv/nvdrv_interface.cpp:184-210`；`src/core/hle/service/ipc_helpers.h:255-269`；`src/core/hle/service/hle_ipc.cpp:276-297` |
| fd 分配 | `src/core/hle/service/nvdrv/nvdrv.h:103-108`；`nvdrv.cpp:124-138,191-209` |
| SubmitGPFIFO | `src/core/hle/service/nvdrv/devices/nvhost_gpu.cpp:341-420` |
| 命令流解码 | `src/video_core/dma_pusher.cpp:43-163`；`src/video_core/engines/puller.cpp:130-222` |
| CPU↔GPU 一致性 | `src/core/memory.cpp:535-616,784-864`；`src/video_core/gpu.cpp:134-139,235-298`；`src/core/gpu_dirty_memory_manager.h:26-75` |
| VI/NVNflinger 耦合 | `src/core/hle/service/vi/shared_buffer_manager.cpp:139-162,245-301,425-427`；`nvnflinger/surface_flinger.cpp:21-50,134-142`；`nvnflinger/ui/graphic_buffer.cpp:20-34` |
| 现状呈现路径 | `src/android/app/src/main/jni/emu_window/backend_window.cpp:6-33`；`main.cpp:57-59`；`Backend.kt:72-84` |
| 启动/fork | `src/android/app/src/main/jni/android_jni.cpp:61-98`；`main.cpp:71-84` |

## 附录 B：KEvent 逐处分类

**16 个 API 调用点：**

| # | 位置 | 调用 | 分类 |
|---|---|---|---|
| 1 | `nvhost_ctrl.cpp:335` | `CreateEvent("NVCTRL::NvEvent_<id>")` | 创建并交给 guest（`QueryEvent` 时铸 handle） |
| 2 | `nvhost_ctrl_gpu.cpp:20` | `CreateEvent("CtrlGpuErrorNotifier")` | 创建；**从不 signal** |
| 3 | `nvhost_ctrl_gpu.cpp:21` | `CreateEvent("CtrlGpuUnknownEvent")` | 创建；**从不 signal** |
| 4 | `nvhost_gpu.cpp:41` | `CreateEvent("GpuChannelSMExceptionBreakpointInt")` | 创建；**从不 signal** |
| 5 | `nvhost_gpu.cpp:43` | `CreateEvent("GpuChannelSMExceptionBreakpointPause")` | 创建；**从不 signal** |
| 6 | `nvhost_gpu.cpp:44` | `CreateEvent("GpuChannelErrorNotifier")` | 创建；**从不 signal** |
| 7 | `nvhost_ctrl.cpp:37` | `FreeEvent`（析构） | 释放 |
| 8 | `nvhost_ctrl.cpp:349` | `FreeEvent`（`FreeNvEvent`） | 释放 |
| 9 | `nvhost_ctrl_gpu.cpp:24` | `FreeEvent` | 释放 |
| 10 | `nvhost_ctrl_gpu.cpp:25` | `FreeEvent` | 释放 |
| 11 | `nvhost_gpu.cpp:48` | `FreeEvent` | 释放 |
| 12 | `nvhost_gpu.cpp:49` | `FreeEvent` | 释放 |
| 13 | `nvhost_gpu.cpp:50` | `FreeEvent` | 释放 |
| 14 | `nvhost_ctrl.cpp:206` | `kevent->Signal(system.Kernel())` | **等待/信号**：GPU 线程 syncpoint host action |
| 15 | `nvhost_ctrl.cpp:295` | `kevent->Clear(system.Kernel())` | 清除等待 |
| 16 | `nvdrv_interface.cpp:201` | `event->GetReadableEvent()` | 交给 guest（`PushCopyObjects` 铸 handle） |

**7 个 `QueryEvent` 定义**：`nvhost_ctrl.cpp:300`（真实事件）、`nvhost_ctrl_gpu.cpp:382`（从不 signal 的 2 个）、`nvhost_gpu.cpp:447`（从不 signal 的 3 个）、`nvdisp_disp0.cpp:94`（永远 `nullptr`）、`nvhost_as_gpu.cpp:475`（永远 `nullptr`）、`nvhost_nvdec_common.cpp:178`（永远 `nullptr`）、基类 `nvdevice.h:74`（默认 `nullptr`）。

**结论**：真正需要跨进程 token/等待语义的是第 1、14、15、16 这 4 个点（NVCTRL 的 64 个事件槽）；第 2–6 只是创建（且从不 signal），第 7–13 只是释放 token，共 12 个点不需要信号桥接。

## 附录 C：一句话回答“上一轮为什么失败、这一轮为什么不同”

按任务描述，上一轮把 `video_core` 单独切出去，而 nvmap 句柄表、SMMU 页表、syncpoint 留在原地，导致 GPU VA→DAddr→PA 这条链在进程边界被砍断；这一轮把 `nvmap + SMMU + GMMU + syncpoint + device 表` 作为一个整体搬到图形侧，边界落在 **ioctl 参数 + guest DRAM memfd** 上，链不断。代价是 `Core::System` 要拆、VI/NVNflinger 要 RPC、CPU↔GPU 一致性要重新设计——但这些是“可枚举的工程问题”，不是“状态不可迁移”的结构性否定。

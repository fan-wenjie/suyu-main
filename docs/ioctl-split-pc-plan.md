# 在 nvdrv ioctl 处切分进程 —— PC 侧实施方案

> 状态：计划稿，待执行
> 仓库：`D:\citra-project\suyu-main`（分支 `android-protobuf-buildsystem`）
> 目标平台：**Windows x64 优先**，Android 后续复用同一套接口
> 编写依据：`docs/ioctl-process-split.md`（92KB）+ 本轮代码复核

---

## 0. 目标与边界

### 目标

把 `nvdrv` 的 ioctl 做成进程边界：

- **后端进程**：guest CPU、Kernel、HLE 服务、file_sys、crypto、VI、NVNflinger
- **前端进程**：`nvdrv` 设备实现、`Host1x`、`GMMU/nvmap 表`、`video_core`、`shader_recompiler`

后端通过 ioctl 转发桩把 GPU 请求送前端执行，前端完成后回送结果与同步信号。

### 本方案不做的事（避免范围蔓延）

1. **不搬 VI / NVNflinger**。已核实边界不在那里，理由见 §2.3。
2. **不改 218 个 Android IPC 方法**。那是控制面，与 ioctl 正交（见上轮结论）。
3. **不做 Android 真机验证**。PC 侧先跑通再移植。
4. **不做零拷贝优化**。第一版允许跨进程拷贝命令流，正确性优先。

---

## 1. 已核实的事实（执行时可直接采信，不必重新调研）

### 1.1 依赖面极小

| 范围 | 总文件 | 引用 `System` 的文件 | 实际调用点 |
|---|---|---|---|
| `src/video_core/` | 361 | 28 | **17 处** |
| `src/core/hle/service/nvdrv/` | — | 27 | 15 处 |

`video_core` 用到的 `System` 接口只有 8 个：

```
IsPoweredOn()            dma_pusher.cpp:34
GPU()                    dma_pusher.cpp:39,40 / maxwell_3d.cpp:474 / gpu_thread.cpp:47,49,105
Host1x()                 gpu.cpp:124,125,278,416,421 / video_core.cpp:30
CoreTiming()             gpu.cpp:183
GetPerfStats()           gpu.cpp:195
GatherGPUDirtyMemory()   gpu.cpp:138
RegisterHostThread()     gpu_thread.cpp:34
DeviceMemory()           host1x.cpp:17
```

**结论**：前端只需要一个 8 方法的窄接口，不需要 `Core::System` 整体。这是整个方案可行性的关键前提。

### 1.2 边界已经是可序列化的扁结构

`nvdisp_disp0.cpp:88`：

```cpp
system.GPU().RequestComposite(std::move(output_layers), std::move(output_fences));
```

- `Tegra::FramebufferConfig`（`src/video_core/framebuffer_config.h:23`）是 9 个纯标量：`DAddr address` + offset/width/height/stride/pixel_format/transform_flags/crop_rect/blending
- `Service::Nvidia::NvFence`（`nvdata.h:19`）是 `{s32 id; u32 value;}`，8 字节
- `address` 是 `nvmap.GetHandleAddress()` 翻译后的 **DAddr**，不是 nvmap handle

### 1.3 video_core 对 nvmap 零依赖

`grep -rln "NvMap\|nvmap" src/video_core/` → 空。

意味着前端渲染器不需要 nvmap 表就能工作，只要 DAddr 到宿主内存的映射成立。

### 1.4 物理内存已是共享友好形态

`src/common/host_memory.cpp:165`（Windows）：

```cpp
backing_handle = pfn_CreateFileMapping2(INVALID_HANDLE_VALUE, nullptr, ...)
```

pagefile-backed section，`backing_base` 通过 `VirtualAlloc2` + `MEM_REPLACE_PLACEHOLDER` 预留，再 `MapViewOfFile3` 填充。

- **跨进程改造点**：`Impl::backing_handle`（`host_memory.h:400`）是现成的 HANDLE，可 `DuplicateHandle` 给子进程；子进程用 `MapViewOfFile3` 映射到自己选的 base。
- **地址换算**：两侧都是 `backing_base + (PA - 0x80000000)`（`core/device_memory.h:40`），base 不同不影响正确性。
- Android 侧同一位置已是 `memfd_create` / `ASharedMemory_create`，语义一致。

### 1.5 headless 渲染路径已存在

`renderer_vulkan.cpp:213`：

```cpp
void RendererVulkan::Composite(std::span<const Tegra::FramebufferConfig> framebuffers) {
    if (is_headless) {
        RenderAppletCaptureLayer(framebuffers);
        CompositeHeadless(framebuffers);
        return;
    }
    ...
}
```

且 `GPU::GetAppletCaptureBuffer()`（`gpu.cpp:469`）能取出画面字节。

**结论**：第一版前端进程可以**不建窗口**，用 headless 渲染 + capture buffer 存 PNG 验收。窗口问题延后到 P6。

### 1.6 切分点位置

`src/core/core.cpp:274-278`：

```cpp
LOG_INFO(Core, "SetupForApplicationProcess: host1x_core");
host1x_core.emplace(system);
LOG_INFO(Core, "SetupForApplicationProcess: CreateGPU");
VideoCore::CreateGPU(gpu_core, emu_window, system);
if (!gpu_core) return SystemResultStatus::ErrorVideoCore;
```

这里就是后端决定「自己造 GPU 还是连远程 GPU」的分叉点。

---

## 2. 进程形态

### 2.1 两条通道，不是一条

| 通道 | 方向 | 内容 | 频率 |
|---|---|---|---|
| **ioctl 通道** | 后端 guest 线程 → 前端 | `Module::Open/Close/Ioctl1/2/3/QueryEvent` | 高（每帧数十~数百） |
| **控制通道** | 后端内部服务 → 前端 | `nvdisp_disp0::Composite`、`CreateGPU`、`Shutdown` | 低（每 vsync 一次） |

两条通道共用同一套帧格式与传输层，只是 method 编号不同。

### 2.2 跨界数据

```
ioctl 帧：{ method, fd_token, ioctl_cmd, input_blob, output_size }   → 返回 { result, output_blob }
```

关键：`SubmitGPFIFO` 的 input 里装的是 **command buffer 的 DAddr**，不是内容。所以 ioctl 帧本身很小（几十字节），大数据靠共享内存间接访问。

### 2.3 为什么 VI / NVNflinger 一行不改

后端 `SurfaceFlinger::ComposeDisplay`（`surface_flinger.cpp:39`）里：

```cpp
m_composer.ComposeLocked(..., *nvdrv->GetDevice<Nvidia::Devices::nvdisp_disp0>(disp_fd));
```

`nvdisp_disp0` 是 nvdrv 的一个 device。nvdrv 搬前端后，这行自动变成远程 device 调用。VI/NVNflinger 仍然后端跑纯 CPU 逻辑（收集 layer、排序、算 swap_interval、释放 buffer），只有最后 `Composite` 一次跨进程。

`buffer_queue_producer.cpp`（943 行）等状态机留在后端，避免把每秒数百次 guest 侧同步调用变成跨进程。

---

## 3. 阶段划分

每个阶段都必须能独立编译 + 独立验收，不允许「先拆完再一起调」。

### P0 · 基线固化（调度方执行，不派 dsh）

- 把当前未提交改动提交到新分支 `pc-ioctl-split-base`（含 AES 修复、启动守卫、NCA error 处理）
- 打 tag `baseline-pc-20261201`
- 记录基线指标：

```
ninja -j 16 suyu → EXIT=0
bin/suyu.exe <本体 nsp> 跑 45s
日志行数 ≈ 488，<Critical>/<Error> 计数 = 0
日志含：keys_present=true → LoadROM succeeded → emulation thread started
```

后续每个阶段都拿这组指标对比，任何阶段导致启动退化都算失败。

---

### P1 · 抽 GPU 后端接口（进程内，不跨界）

**目的**：把「GPU 归属」变成一个可替换的对象，但不改变任何行为。

**改动**：

1. 新增 `src/video_core/gpu_backend.h`：

```cpp
namespace VideoCore {

class GpuBackend {
public:
    virtual ~GpuBackend() = default;
    virtual void RequestComposite(std::vector<Tegra::FramebufferConfig>&&,
                                  std::vector<Service::Nvidia::NvFence>&&) = 0;
    virtual std::vector<u8> GetAppletCaptureBuffer() = 0;
    virtual u64 GetTicks() const = 0;
    virtual void NotifyShutdown() = 0;
    virtual void ShutdownThread() = 0;
    virtual Host1x::Host1x& GetHost1x() = 0;
    // 其余公开面按 gpu.h 现有 public 方法逐一列出
};

} // namespace VideoCore
```

2. `Tegra::GPU` 加 `class GPU final : public VideoCore::GpuBackend`，不改实现
3. `Core::System` 持有 `std::unique_ptr<VideoCore::GpuBackend> gpu_core`，`GPU()` 返回引用
4. `VideoCore::CreateGPU` 改为返回 `std::unique_ptr<GpuBackend>`，新增 `CreateRemoteGPU` 空壳（返回 nullptr + 明确日志）

**约束**：本阶段**不得**出现任何 IPC 代码、不得改 `nvdrv` 一行。

**验收**：

- `ninja -j 16 suyu` EXIT=0
- 跑本体 45s，日志行数 488±5%，`<Critical>`/`<Error>` = 0
- `git diff --stat` 里 `src/core/hle/service/nvdrv/` 无改动

---

### P2 · 抽窄平台接口（前端不再依赖 Core::System）

**目的**：让 `video_core` 与 `nvdrv` 能在一个没有完整 `Core::System` 的进程里编译通过。

**改动**：

1. 新增 `src/video_core/gfx_platform.h`：

```cpp
namespace VideoCore {

class IGfxPlatform {
public:
    virtual ~IGfxPlatform() = default;
    virtual bool IsPoweredOn() const = 0;
    virtual Core::DeviceMemory& DeviceMemory() = 0;
    virtual Kernel::KernelCore& Kernel() = 0;          // nvdrv 侧需要
    virtual u64 GetGPUTicks() const = 0;               // CoreTiming().GetGPUTicks()
    virtual void EndGameFrame() = 0;                   // GetPerfStats().EndGameFrame()
    virtual void GatherGPUDirtyMemory(std::function<void(std::span<const u8>)>) = 0;
    virtual void RegisterHostThread() = 0;
    virtual bool IsMulticore() const = 0;
    virtual void SetNVDECActive(bool) = 0;
    virtual void StallApplication() = 0;
    virtual void UnstallApplication() = 0;
};

} // namespace VideoCore
```

2. 新增 `SystemGfxPlatform`（包装 `Core::System&`，行为完全等价）
3. 把 §1.1 列出的 17 处 `system.` 调用改为 `platform->`
4. `Host1x` 构造改为接受 `IGfxPlatform&`

**验收**：

- `grep -rn "system\." src/video_core/ --include=*.cpp --include=*.h` 结果为空（`System&` 仅作为构造参数传递的除外，需逐个注释说明）
- `grep -rn "system\." src/core/hle/service/nvdrv/` 剩余调用点全部有明确归属说明（哪些必须留在后端）
- P0 基线指标不退步

---

### P3 · 共享内存与传输通道（不接真 GPU）

**目的**：两进程能映射同一块物理内存并互发帧。用假数据测试。

**改动**：

1. `HostMemory` 增加导出能力：

```cpp
// host_memory.h
struct BackingDescriptor {
    void* native_handle;   // Windows: HANDLE；Android: fd
    size_t size;
};
BackingDescriptor ExportBacking() const;
static std::unique_ptr<HostMemory> ImportBacking(const BackingDescriptor&, size_t virtual_size);
```

Windows 实现：`DuplicateHandle` 到目标进程；父进程创建时用命名 section（给 `CreateFileMapping2` 的 `lpName` 传名，当前是 `nullptr`）。

2. 新增 `src/gfx_ipc/`：

```
frame.h        // 帧头：{ s32 method; u32 size; } 与 android_protocol.h 对齐
channel.h/cpp  // Windows 命名管道 + DuplicateHandle 传句柄；Android socketpair + SCM_RIGHTS
serialize.h    // 定长 POD 的读写（FramebufferConfig / NvFence / ioctl 结构体）
```

3. 新增两个测试用可执行：`gfx_ipc_echo_server` / `gfx_ipc_echo_client`

**验收**：

- 客户端发 10000 帧、含 1MB 数据块，服务端原样回送，字节一致
- 两侧 `MapViewOfFile3` 到同一 section 后，一端写入 `0xDEADBEEF`，另一端读到相同值
- 进程退出无句柄泄漏（`GetProcessHandleCount` 前后一致）

---

### P4 · 切出 gfx 进程（headless，最小闭环）

**目的**：真正两进程，前端 headless 渲染，后端提供 guest 内存与命令流。

**改动**：

1. 新增 CMake target `suyu_gfx`（`src/suyu_gfx/main.cpp`），链接 `video_core` / `shader_recompiler` / `nvdrv` / `common`，**不链接** `core` 的 kernel/HLE 部分
2. `suyu_gfx` 启动流程：

```
1. 从命令行/环境读：共享内存句柄值、通道管道句柄、guest 内存基址与大小
2. ImportBacking 映射 guest 物理内存
3. 构造 FrontendGfxPlatform（实现 IGfxPlatform）：
   - DeviceMemory 走共享映射
   - GetGPUTicks 从共享状态块读（后端每帧写）
   - RegisterHostThread / PerfStats 变 no-op 或本地实现
4. CreateGPU(gpu_core, nullptr /*无 EmuWindow*/, platform) → headless
5. 循环收帧 → 分发 → 回送
```

3. 后端 `SetupForApplicationProcess` 分叉：

```cpp
if (Settings::values.gfx_process_mode) {
    LaunchGfxProcess(...);                              // CreateProcess suyu_gfx.exe
    gpu_core = VideoCore::CreateRemoteGPU(channel, sha);
} else {
    host1x_core.emplace(system);
    VideoCore::CreateGPU(gpu_core, emu_window, system);
}
```

4. 本阶段**只接两条命令**：`Composite` 与 `GetAppletCaptureBuffer`。ioctl 仍走本地。

**验收**：

- 两个进程同时存在（`tasklist`）
- 后端跑游戏 45s，前端每 vsync 收到一次 Composite，日志次数 ≈ 帧数
- 前端 `GetAppletCaptureBuffer` 返回的 PNG 尺寸正确、非全黑
- 后端日志无 `<Critical>`

> 注：此时画面不显示（headless），靠 capture buffer 验证。这是有意的，避免 P4/P5 被窗口问题拖住。

---

### P5 · 接 ioctl（核心阶段）

> 实施状态见 `docs/p5-ioctl-bridge-status.md`：B1 已完成；B2/B3/B4 因前端缺少 guest 页表
> 翻译（`Core::Memory` / `KProcess`）而阻塞，未硬写。

**目的**：把 `Module` 的门面变成转发桩，GPU 请求真正跨进程。

**改动**：

1. `src/core/hle/service/nvdrv/nvdrv.h` 的 `Module` 增加 `IRemoteModule` 分支：

```cpp
NvResult Module::Ioctl1(DeviceFD fd, Ioctl command, span<const u8> input, span<u8> output) {
    if (m_remote) return m_remote->Ioctl1(fd, command, input, output);
    ... 原逻辑
}
```

2. **按 ioctl 分组分批开放**，每批独立验收：

| 批次 | 内容 | 条数 | 备注 |
|---|---|---|---|
| B1 | 常量/stub 类（GetCharacteristic、GetConfig、Zcull bind 等） | ~33 | 无状态，先跑通通道 |
| B2 | nvmap 分配与映射（IocCreate/IocAlloc/IocFree） | ~3 | 需要句柄表归属决策 |
| B3 | 通道与地址空间（Zcull、AllocGPFIFO、MapBufferEx） | ~5 | 需要 GMMU 在前端 |
| B4 | 提交与同步（SubmitGPFIFO、IocCtrlEventWait/Register） | ~4 | 需要 KEvent 桥 |

3. **句柄策略**：后端保留 `DeviceFD` 分配器与翻译表 `map<remote_fd, local_fd>`，前端使用自己的 `DeviceFD` 空间，两侧编号不必一致。

4. **KEvent 桥**（B4 必需）：

```
- 前端执行 IocCtrlEventWait 时立即返回 WouldBlock，不在前端阻塞
- 后端把 guest 线程挂到本地 KEvent 上正常睡
- 前端 GPU 完成 → 写 eventfd/SetEvent → 后端 EventThread 收到 → signal 本地 KEvent 唤醒 guest
```

**验收**：

- 每批完成后跑一次完整启动，日志无新增 Error
- B4 完成后：guest 能连续提交 command buffer，前端渲染帧数与后端 SubmitGPFIFO 次数匹配（误差 < 1%）
- 与 P0 基线对比：能进游戏、能出画面（capture buffer 内容与单进程基线截图相似度肉眼可比）

---

### P6 · 窗口与性能

> **实施状态**：见 `docs/p6-window-and-performance.md`。`--window`（Win32）、
> `CreateGPU(nullptr, ...)`、后端三处 `Renderer()/ShaderNotify()` 收口、
> `tools/bench_process_split.sh` 已落地；`video_core` 的 `PUBLIC core` 收窄停在
> API 层（static 库的 PRIVATE 依赖仍会进入链接行，真正解耦需要拆 core target）。
> 核心侧剩余的 `Host1x()` 调用点与 method 0 双向握手列在该文档 §6。

- 前端进程建真实窗口（`CreateProcess` 时传 `--window`，前端自己 `SDL_CreateWindow` 或 Win32）
- 后端 Qt UI 变成控制器（不再持有渲染窗口），或改为前端窗口的子窗口
- 测性能：单进程 vs 双进程同场景帧时间对比

**验收**：双进程帧时间劣化 < 5%；无画面撕裂；退出时子进程被正确回收。

---

## 4. 风险与对策

| 风险 | 影响 | 对策 |
|---|---|---|
| R1 Windows 无 `fork` | 后端无法复制自身 | `CreateProcess` + `DuplicateHandle` 传 section/管道句柄；子进程用 `--inherited-handles` 启动 |
| R2 `nvdevice` 基类持有 `Core::System&` | 前端编译不过 | P2 的 `IGfxPlatform` 覆盖；`nvdevice` 构造参数改为 `IGfxPlatform&` |
| R3 KEvent 跨进程唤醒延迟进帧时间 | 卡顿 | 阻塞留在后端（B4 方案），前端只负责设 event；延迟可测 |
| R4 两侧 base 不同 | DAddr 换算错 | 已验证 `base + (PA - 0x80000000)` 各自计算即可，不要求同址 |
| R5 现有未提交改动丢失 | 基线不可复现 | P0 先提交 + 打 tag |
| R6 `RegisterHostThread` 在前端无意义 | 线程名/调度统计缺失 | 前端本地实现为空操作，不阻塞功能 |
| R7 前端没有 `EmuWindow` | `CreateGPU` 签名要求 | P4 走 headless（`is_headless=true`），`CreateGPU` 增加可空 window 重载 |

---

## 5. 第一批派发（P1）

**范围**：仅 P1。不碰 IPC、不碰 nvdrv。

**写入范围**：`src/video_core/`、`src/core/core.cpp`、`src/core/core.h`

**必须产出**：
1. `src/video_core/gpu_backend.h`（纯虚接口）
2. `Tegra::GPU` 继承它
3. `Core::System::gpu_core` 改为 `std::unique_ptr<VideoCore::GpuBackend>`
4. `CreateGPU` 返回类型调整 + `CreateRemoteGPU` 空壳
5. 一份 `docs/gpu-backend-split.md` 说明改动点与后续接口预留

**禁止**：改动 `nvdrv`、`android`、`suyu_ipc.proto`；引入新依赖；改渲染逻辑。

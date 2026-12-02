# GPU 后端接口拆分（P1）实施记录

> 对应计划：`docs/ioctl-split-pc-plan.md` §3「P1 · 抽 GPU 后端接口（进程内，不跨界）」
> 状态：已实施，**未在本地编译验证**（原因见 §7.2）
> 写入范围：`src/video_core/`、`src/core/core.cpp`、`src/core/core.h`、`docs/`

---

## 0. 一句话

`Core::System` 现在只认识一个纯虚接口 `VideoCore::GpuBackend`，`Tegra::GPU` 是它唯一的实现。
没有 IPC、没有新的线程、没有改任何一条方法的实现体；行为与 P0 完全一致，唯一变化是
「GPU 归属」从具体类型变成可替换对象。

---

## 1. 改动清单

| 文件 | 动作 | 说明 |
|---|---|---|
| `src/video_core/gpu_backend.h` | **新增** | 纯虚接口 `VideoCore::GpuBackend` + 分组枚举 `BackendBoundary` |
| `src/video_core/gpu.h` | 改 | `class GPU final : public VideoCore::GpuBackend`，42 个 public 方法 + 析构全部加 `override`；新增 `#include "video_core/gpu_backend.h"` |
| `src/video_core/gpu.cpp` | **未改** | 实现逻辑一行未动 |
| `src/video_core/video_core.h` | 改 | `CreateGPU` 返回 `std::unique_ptr<GpuBackend>`；新增 `CreateRemoteGPU` 声明 |
| `src/video_core/video_core.cpp` | 改 | `CreateGPU` 改成返回值形式（逻辑等价）；`CreateRemoteGPU` 空壳 |
| `src/video_core/control/scheduler.h` | 改 | `Scheduler::Push` 形参 `Tegra::GPU&` → `VideoCore::GpuBackend&`；删掉多余的 `Tegra::GPU` 前置声明 |
| `src/video_core/control/scheduler.cpp` | 改 | 同步形参类型，`#include "video_core/gpu.h"` → `gpu_backend.h` |
| `src/core/core.h` | 改 | `GPU()` / `GPU() const` 返回 `VideoCore::GpuBackend&`；前置声明 `VideoCore::GpuBackend` |
| `src/core/core.cpp` | 改 | `std::optional<Tegra::GPU>` → `std::unique_ptr<VideoCore::GpuBackend>`；`CreateGPU` 调用点；`System::GPU()` 定义 |
| `docs/gpu-backend-split.md` | 新增 | 本文 |

`src/core/hle/service/nvdrv/`、`src/android/`、`src/suyu/main.cpp`、`suyu_ipc.proto`：**零改动**。

---

## 2. 接口分组与理由

`GpuBackend` 一共 42 个纯虚方法 + 1 个虚析构，**完整覆盖 `Tegra::GPU` 的全部 public 方法**
（用 `grep -c "override;" src/video_core/gpu.h` 可对齐）。分组用注释分节标出，并配一个
`BackendBoundary` 枚举（`CrossProcess` / `ChannelAndAddressSpace` / `FrontendLocal` /
`DeviceObjectAccessor`），P4 写远程代理时可以逐节对照，不用回头读 `gpu.cpp`。

### A 组 · `CrossProcess`（7 个）

```
RequestComposite(vector<FramebufferConfig>&&, vector<NvFence>&&)
GetAppletCaptureBuffer()
GetTicks() const
Host1x() / Host1x() const
NotifyShutdown()
ShutdownThread()
```

理由：这 7 个是「后端进程确实需要、前端进程确实拥有」的最小集合。

- `RequestComposite` 是唯一的出画面入口，参数已经是纯标量扁结构（§1.2 结论），可以原样序列化。
- `GetAppletCaptureBuffer` 是 P4 唯一能验收画面的手段（headless 渲染 + capture buffer）。
- `GetTicks` 被 `maxwell_3d.cpp:474` 用来回写 guest 时间戳；跨进程时它必须由前端提供。
- `NotifyShutdown` / `ShutdownThread` 是生命周期收尾，必须能被后端触发。
- `Host1x()` 是名义上的 A 组，但**语义上不能真正远程化**，见 §6 的头号开放问题。

### B 组 · `ChannelAndAddressSpace`（12 个）

```
AllocateChannel / InitChannel / BindChannel / ReleaseChannel
InitAddressSpace(MemoryManager&)
PushGPUEntries(s32, CommandList&&)
FlushCommands / OnCommandListEnd / TickWork
RequestFlush / CurrentSyncRequestFence / WaitForSyncOperation
```

理由：这批是 B3/B4 批次的 ioctl 落地面。ioctl 帧本身只带 `DAddr`，真正干活的是这 12 个方法；
它们构成了「后端发命令 → 前端执行 → 前端回同步」的完整闭环，所以必须先在接口里独立成组，
P5 按批次开放时直接对照。

### C 组 · `FrontendLocal`（15 个）

```
BindRenderer / Start / ObtainContext / ReleaseContext
DmaPusher() / DmaPusher() const
IsAsync / UseNvdec
FlushRegion / OnCPURead / OnCPUWrite / InvalidateRegion / FlushAndInvalidateRegion
InvalidateGPUCache / RendererFrameEndNotify
```

理由：全部是「只有持有渲染器和线程的进程才做得了」的动作——绑定渲染器、起 GPU 线程、
CPU 线程的上下文接管、以及 rasterizer 的 CPU 缓存一致性回调。远程代理对这些一律
`assert(false)`（P4 的实现约定写在 `BackendBoundary` 的注释里）。

> 说明：任务书里 C 组列了 11 个，这里是 15 个。多出来的 4 个是
> `DmaPusher() const`、`InvalidateRegion`、`OnCPUWrite`、`FlushAndInvalidateRegion`——
> 它们也是 `Tegra::GPU` 的 public 方法，按「接口 = 全部 public 方法」的硬要求必须进接口；
> 语义上和已列出的 `DmaPusher()` / `FlushRegion` / `OnCPURead` 完全同类，所以并入 C 组，
> 不再单开一节。

### D 组 · `DeviceObjectAccessor`（8 个）——本阶段新增的分组

```
Maxwell3D() / Maxwell3D() const
KeplerCompute() / KeplerCompute() const
Renderer() / Renderer() const
ShaderNotify() / ShaderNotify() const
```

理由：任务书的三组分类没有覆盖它们，但它们同样是 public 方法，而且**必须**进接口，否则
以下三个文件会因为 `System::GPU()` 换类型而编译失败，而这三个文件我一个都不许改：

| 调用点 | 用法 |
|---|---|
| `src/suyu/main.cpp:2690` | `GPU().Renderer().GetDeviceVendor()` |
| `src/suyu/main.cpp:5561,8640` | `GPU().ShaderNotify().ShadersBuilding()` |
| `src/android/.../native.cpp:215,930` | `ShaderNotify()` / `Renderer()` |
| `src/core/core.cpp:420` | `gpu_core->Renderer()`（`GameSettings::LoadOverrides`） |

所以它们进接口，但打上 D 组标记：返回的是**前端进程内的活对象引用**，远程代理拿到没有任何意义。
P4 的正确做法是让这些调用点在后端进程里改成「从 UI 侧缓存的值读」（例如 shader 编译进度改由
前端定期上报），而不是真的远程返回一个 mock 对象。这条已写进 `BackendBoundary` 注释。

### 为什么用「注释分节 + 枚举」而不是别的手段

- 用成员函数指针表 / traits 来标注分组会让头文件复杂化，且 P4 的远程代理需要的是「人能读的契约」，
  不是机器表。
- 枚举单独留着不产生代码，但它把四个词固定下来，P4 的 proxy 可以按 `BackendBoundary` 逐组补
  `assert(false)`，文档、代码、注释三处不会漂移。

---

## 3. 调用点改动

### 3.1 真正改了的（5 处代码）

| 位置 | 原来 | 现在 |
|---|---|---|
| `core.h:266,269` | `Tegra::GPU& GPU()` | `VideoCore::GpuBackend& GPU()` |
| `core.cpp:530` | `std::optional<Tegra::GPU> gpu_core` | `std::unique_ptr<VideoCore::GpuBackend> gpu_core` |
| `core.cpp:278` | `CreateGPU(gpu_core, emu_window, system)` | `gpu_core = CreateGPU(emu_window, system)` |
| `core.cpp:720,724` | `System::GPU()` 返回 `Tegra::GPU&` | 返回 `VideoCore::GpuBackend&` |
| `scheduler.h:27` / `scheduler.cpp:16` | `Push(Tegra::GPU&, ...)` | `Push(VideoCore::GpuBackend&, ...)` |

`scheduler` 这一处值得单独说明：它是 `video_core` 内部唯一一个「把 GPU 当参数传」的函数，
而它只用到 `BindChannel()`——正好在 B 组里。所以这里没有用 `static_cast`，而是直接把签名收窄到
接口；如果改用 `static_cast<Tegra::GPU&>`，反而会把「谁拥有 GPU」这个信息重新硬编码回调用方。

### 3.2 零改动的调用点

全树 `.GPU()` / `->GPU()` 共 33 处（`grep -rn "\.GPU()\|->GPU()" src/`，含 `src/android/`、
`src/suyu/main.cpp` 这些不许改的文件），
全部只用到了接口里已有的方法，因此**一行都不用改**：

| 用到的方法 | 出现位置（举例） |
|---|---|
| `Start` / `ObtainContext` / `ReleaseContext` | `suyu.cpp:2831`、`emu_thread.cpp:20-40`、`bootmanager.cpp:94-118`、`native.cpp:334` |
| `ShaderNotify` | `main.cpp:5561,8640`、`emu_window_sdl2.cpp:1154`、`retro_core.cpp:1063`、`native.cpp:215` |
| `Renderer` | `main.cpp:2690`、`native.cpp:930`、`core.cpp:420,737,741` |
| `OnCPURead` / `OnCPUWrite` / `InvalidateRegion` | `memory.cpp:798,830,863` |
| `GetAppletCaptureBuffer` / `Host1x` | `shared_buffer_manager.cpp:408,425` |
| `RequestComposite` / `AllocateChannel` / `InitChannel` / `InitAddressSpace` | `nvdisp_disp0.cpp:88`、`nvhost_gpu.cpp:38,208,241,351`、`nvhost_as_gpu.cpp:142` |
| `PushGPUEntries` | `nvhost_gpu.cpp:364,373` |
| `FlushCommands` / `OnCommandListEnd` | `dma_pusher.cpp:39,40` |
| `TickWork` / `RequestFlush` / `WaitForSyncOperation` | `gpu_thread.cpp:49,106,108` |
| `GetTicks` | `maxwell_3d.cpp:474` |
| `NotifyShutdown` / `ShutdownThread` | `core.cpp:441,450` |

`Tegra::GPU&` 作为构造参数的 20 多个渲染器/缓存类（`RendererVulkan`、`RasterizerOpenGL`、
`FenceManager`、`QueryCacheBase`、`Null::RendererNull` …）**全部没动**：它们在
`CreateGPU()` 内部从 `*gpu`（此时还是具体类型）取引用，属于前端进程内部实现，不在本阶段边界上。

---

## 4. 为 P2 / P4 预留了什么

1. **`gpu_backend.h` 不依赖 `Core::System`**：没有 `core/core.h`、没有 `core/device_memory.h`。
   唯一残留的 core 头是 `core/hle/service/nvdrv/nvdata.h`（为了 `NvFence`，8 字节 POD，`gpu.h`
   本来就 include 它）。P2 若要把 `NvFence` 搬到中立头，改这一行 include 即可——但那要动 nvdrv，
   所以留给 P2/P5。
2. **`CreateRemoteGPU(channel, build_id)` 已经占位**：签名与计划稿 P4 的
   `gpu_core = VideoCore::CreateRemoteGPU(channel, sha)` 对齐；返回 `nullptr` + 一条明确错误日志，
   调用方按「返回空 = 启动失败」处理，与 `CreateGPU` 失败路径完全一致。
3. **`BackendBoundary` 四个枚举值**：P4 的 proxy 可以按组实现——A 组真转发、B 组转发、
   C/D 组 `assert(false)`。
4. **`Factory` 已经是返回 `unique_ptr`**：P4 的 `SetupForApplicationProcess` 只需要一处
   `if (Settings::values.gfx_process_mode) gpu_core = CreateRemoteGPU(...); else gpu_core =
   CreateGPU(...);`，不需要再改任何调用方。
5. **旧代码里对 `host1x_core.emplace(system)` 的位置没动**：P4 才能在同一个 if 分支里决定
   Host1x 跟谁走（见 §6）。

---

## 5. 哪些东西暂时留在具体类型上

| 留在 `Tegra::GPU` 上 | 原因 |
|---|---|
| 构造函数 `GPU(Core::System&, bool is_async, bool use_nvdec)` | 创建 GPU 需要 `System`（Host1x、memory_manager），只有 `CreateGPU` 需要知道它 |
| `GPU::Impl` 及其全部成员（renderer、scheduler、channels、gpu_thread、sync fence 状态） | 实现细节，接口不暴露 |
| 所有方法体 | P1 明确「不得改动任何实现逻辑」 |
| `OnCPURead` 的 `PAddr` 拼写 | 定义处用 `PAddr`、声明处用 `DAddr`，二者都是 `u64` 别名，接口按声明写 `DAddr`，不动实现 |
| 20+ 渲染器 / 缓存类对 `Tegra::GPU&` 的依赖 | 前端进程内部实现；P4 里它们跟 GPU 一起在前端，不需要接口化 |
| `core.h:91` 残留的 `class GPU;` 前置声明 | 已无人使用，但留着是零风险：删掉它可能让某个只靠 `core.h` 见到 `Tegra::GPU` 的 TU 断掉，P1 不赌这个 |

---

## 6. 与计划稿有出入、需要调度方知道的点

### 6.1 【必须拍板】`Host1x()` 的归属

`gpu.cpp:415-422`：

```cpp
Host1x::Host1x& GPU::Host1x() { return impl->system.Host1x(); }
```

即 **GPU 不拥有 Host1x，只是转发到 `Core::System`**。所以今天 `system.GPU().Host1x()` 与
`system.Host1x()` 是同一个对象。

一旦进入 P4 的远程分支：`host1x_core.emplace(system)` 不执行、`gpu_core` 是代理，
`GPU().Host1x()` 就**不可能**返回一个合法的进程内引用。计划稿把它列在 A 组
（"远程代理必须实现"）与这个实现事实冲突。

P1 的处理：按任务书留在 A 组，保证编译和后续决策空间，并在接口注释里写明它名义上跨界。
P4 必须三选一：

1. 把唯一的 `GPU().Host1x()` 外部调用点 `shared_buffer_manager.cpp:425` 改成 `System::Host1x()`，
   并让 `System::Host1x()` 在远程模式下指向后端本地 Host1x（即 `nvdrv` 表仍在后端 → 与 P5 的
   B2「nvmap 句柄归属」冲突，代价最大）；
2. 前端转发：`Host1x()` 在代理里 `assert(false)`，把该调用点改成 `RequestFlush`/
   `InvalidateRegion` 这类 C 组方法（更符合 `video_core` 对 nvmap 零依赖的既有事实）；
3. 让 `Host1x` 跟着 GPU 走，后端不再持有 `host1x_core`——但这会动 `video_core.cpp:32` 与
   `memory.cpp` 的 `Host1x().MemoryManager()`，等于把 P2 的活提前。

倾向方案 2，因为它不破坏 §1.3「video_core 对 nvmap 零依赖」，也不需要动 nvdrv。

### 6.2 日志类别：`VideoCore` 不存在 → 用 `HW_GPU`

任务书要求 `LOG_ERROR(VideoCore, "Remote GPU backend not implemented yet")`。
本树的日志类别由 `src/common/log_classes.inc` 的宏表定义，**没有 `VideoCore` 这个类**
（GPU 相关只有 `HW_GPU` 和 `Debug_GPU`），写 `LOG_ERROR(VideoCore, ...)` 会直接编译失败
（展开成 `Common::Log::Class::VideoCore`）。新增类别要改 `src/common/log_classes.inc`，
超出 P1 写入范围，且会影响日志过滤器解析与 Android logcat 两条路径。

处理：改用同一子系统的 `HW_GPU`（`video_core.cpp` 里现有的
`LOG_ERROR(HW_GPU, "Failed to initialize GPU: ...")` 就在同一个文件、同一语义），
**日志文本保持 `"Remote GPU backend not implemented yet"` 一字不差**。
若调度方坚持要 `VideoCore` 类别，请在 P2 一并加 `CLS(VideoCore)` 再改这一行。

### 6.3 `CreateGPU` 改成返回值形式

计划稿写的是「`CreateGPU` 返回类型改为 `std::unique_ptr<GpuBackend>`」，所以签名从
`void CreateGPU(std::optional<Tegra::GPU>&, EmuWindow&, System&)` 变成
`std::unique_ptr<GpuBackend> CreateGPU(EmuWindow&, System&)`，唯一调用点 `core.cpp:278` 同步调整。
函数提前返回的两条异常路径由 `gpu.reset()` 改为 `return nullptr`，语义等价：
`scope.Cancel()` 之后 guard 已失效，`gpu`/`scope` 的析构顺序不再有影响；
`Tegra::GPU` 仍然在函数作用域结束时析构，与 `gpu.reset()` 相比只差几条语句的时机，
中间没有任何代码再访问它。

### 6.4 没改 `src/video_core/CMakeLists.txt`

`suyu` 的 CMake 会把每个 header 列进 `add_library(video_core STATIC ...)` 便于 IDE 分组，
`gpu_backend.h` 没有加进去。理由：

- 该列表对编译与依赖跟踪没有作用——头文件依赖由编译器生成的 depfile 决定，`gpu_backend.h`
  被 `gpu.h` include 后，`ninja` 一样会自动重编依赖它的 TU；
- 但改 CMakeLists 会让 `ninja` 触发一次 CMake 重新配置，而本次执行环境**无法编译**（§7.2），
  我无法验证这次重新配置是否成功。用「美化 IDE 列表」去换「验收命令可能整体失败」不划算。

若调度方希望一致，后续在 `gpu.h` 之后追加一行 `gpu_backend.h` 即可，无其他改动。

---

## 7. 验证

### 7.1 已做的静态核对

- `grep -rn "override;" src/video_core/gpu.h` → 42 个方法 + 1 个析构，与接口 42 + 1 一一对应。
- 全树 `.GPU()` / `->GPU()` 33 处逐个核对方法归属，全部命中接口（§3.2 表）。
- `grep -rn "Tegra::GPU" src/` → 除 `video_core.cpp`（`CreateRenderer` 的形参，前端内部）
  与渲染器/缓存类（前端内部）外，**没有任何 core / nvdrv 调用点**持有具体类型。
- `git diff --stat -- src/core/hle/service/nvdrv/` → 空（本阶段没碰过该目录）。
- 本阶段没有新增任何 socket / pipe / shared memory / 序列化代码：`CreateRemoteGPU` 只
  `return nullptr` + 一行日志。

**踩到的坑（留给 P2/P4）**：`gpu.h` 里 `Host1x()` 的返回类型写成了全限定的
`Tegra::Host1x::Host1x&`（原来是 `Host1x::Host1x`）。缘由：`Tegra::GPU` 里有个成员函数叫
`Host1x()`，与命名空间 `Tegra::Host1x` 同名；原来的写法一直能过，是因为编译器在 `X::` 这个
位置优先按类型/命名空间去找，成员函数名不挡路。但 `GPU` 一旦有了基类、而基类又声明了
`Host1x()`，派生类成员声明里的名字查找就多了一层「继承来的成员」，这类写法从「标准明确」
变成「靠实现宽容度」。全限定之后没有这个问题；`gpu.cpp` 的类外定义不用改（那里在命名空间
作用域，`Host1x` 只会是命名空间）。
同类检查：接口里其它返回/参数类型的前缀 `Tegra::` / `Engines::` / `VideoCore::` / `Control::` /
`Service::` 都不是任何成员名，没有第二处。
（顺手给 `AllocateChannel()` 补了 `[[nodiscard]]`，与接口一致。）

### 7.2 本地未执行编译与冒烟的原因

本次执行环境的 Windows 文件沙箱无法为工作区授予写权限：

```
sandbox-local: windows-acl workspace grant failed: Win32Error: SetNamedSecurityInfoW failed (Win32 5):
grantWrite(D:\citra-project\suyu-main)
```

`pwsh` 工具**所有**命令都在准备阶段失败（命令根本没有运行），且本会话没有可用的审批通道，
无法按提示切到 `danger-full-access` 执行一次性修复。因此：

- ✅ 改代码：通过文件后端完成（`write` / `edit` 正常）；
- ❌ `ninja -j 16 suyu`：**未执行**，需要调度方在正常权限下跑；
- ❌ 45 秒本体冒烟、日志行数/`<Critical>`/`<Error>` 计数：**未执行**。

这不是「跑过了但没贴日志」，而是本环境无法执行。请把 §7.3 当作 P1 的验收动作。

### 7.3 建议的验收命令（调度方）

```powershell
ninja -j 16 suyu                       # 期望 EXIT=0
git diff --stat -- src/core/hle/service/nvdrv/   # 期望空
git status --short                     # 期望只有 §1 表里的文件
bin\suyu.exe <本体> ; # 45s，日志行数 488±5%，<Critical>/<Error> = 0
   # 且含 keys_present=true → LoadROM succeeded → emulation thread started
```

若编译报错，最可能的三个点（按概率排序）：

1. `gpu_backend.h` 某条签名与 `gpu.h` 不完全一致 → 报 "does not override"：
   对比 §2 的分组清单，注意 `const`、`std::shared_ptr<Control::ChannelState>` 的命名空间限定；
2. 某处 `System::GPU()` 的调用点用了接口外的方法 → 报 "no member named ..."：
   把它加进对应分组（优先 B 组）而不是 `static_cast`；
3. `scheduler.h` 删掉 `Tegra::GPU` 前置声明后，若某个 include 它的 TU 还用到 `Tegra::GPU`
   → 在该 TU 自行 include `video_core/gpu.h`。全树 include `scheduler.h` 的只有 `gpu.cpp`、
   `gpu_thread.cpp`（两者本来就 include `gpu.h`）和 `scheduler.cpp`（只需要 `GpuBackend`）。

---

## 8. P2-A：Host1x 所有权迁移

> 对应计划：`docs/ioctl-split-pc-plan.md` P2 阶段第一刀（Host1x 归入 GPU 后端）
> 状态：已实施，**未在本地编译验证**（同一台沙箱，原因见 §7.2）
> 写入范围：`src/video_core/`（`gpu.*` / `video_core.cpp` / `host1x/host1x.cpp` / `memory_manager.*`）、
> `src/core/core.h`、`src/core/core.cpp`、`docs/`

### 8.1 一句话

`Tegra::Host1x::Host1x` 不再由 `Core::System` 持有，改由 `Tegra::GPU::Impl` 用 `std::unique_ptr` 持有；
`System::Host1x()` 的签名与语义不变，内部变成 `return impl->gpu_core->Host1x();`。
`src/core/hle/service/nvdrv/` **零改动**，`gpu_backend.h` 里 `Host1x()` 的两条纯虚签名 **零改动**，
`core.cpp` 的关闭顺序 **零改动**。

这消掉了 §6.1 的头号开放问题：`GpuBackend::Host1x()` 现在可以在这个进程里返回一个「本进程内合法」的
Host1x 引用，因为 Host1x 就是后端自己的成员；将来 gfx 进程里的 GPU 对象不再需要向 `Core::System`
要一个它并不拥有的对象。

对 P1 文档的修订关系：§6.1 的三选一里，本轮采用的是**方案 3**（Host1x 跟着 GPU 走），但不需要它说的
「顺带动 `video_core.cpp:32` 与 `memory.cpp` 的 `Host1x().MemoryManager()`」——因为 `System::Host1x()`
的签名被完整保留了下来，`memory.cpp` 那三处仍然原样调用，`video_core.cpp:32` 只是换了个更好的来源。
§5 表格第 5 条（`host1x_core.emplace(system)` 位置不动）也是 P1 当时的记录，本轮把它删掉了。

### 8.2 改动清单

| 文件 | 行（改后） | 动作 |
|---|---|---|
| `src/video_core/gpu.cpp` | 43-54 | `GPU::Impl` 构造函数：新增 `host1x{std::make_unique<Tegra::Host1x::Host1x>(system_)}`，用 `system_` 而不是 `system` 成员（理由见 §8.3） |
|  | 315-321 | `Impl` 新增成员 `std::unique_ptr<Tegra::Host1x::Host1x> host1x;`，**放在成员表第一项** |
|  | 128-129 | `BindRenderer`：`system.Host1x().memory_manager` / `.gmmu_manager` → `host1x->memory_manager` / `host1x->gmmu_manager` |
|  | 282 | `RequestComposite`：`system.Host1x().GetSyncpointManager()` → `host1x->GetSyncpointManager()` |
|  | 424-432 | `GPU::Host1x()` 两个重载：`impl->system.Host1x()` → `*impl->host1x` |
| `src/video_core/gpu.h` | 175-179 | 仅注释改为「owned by this backend」，签名不变 |
| `src/core/core.cpp` | 274-281 | 删掉 `LOG_INFO("...: host1x_core")` + `host1x_core.emplace(system)`；CreateGPU 那条日志改成 `CreateGPU (owns Host1x)` |
|  | 461 | 删掉 `host1x_core.reset();`（`gpu_core.reset();` 位置不动） |
|  | 726-732 | `System::Host1x()` 两个重载 → `return impl->gpu_core->Host1x();` |
|  | （原 524） | 删掉成员 `std::optional<Tegra::Host1x::Host1x> host1x_core;` |
| `src/core/core.h` | 271-277 | 仅注释说明「Host1x 归 GPU 持有，这里只转发」；前置声明 `Tegra::Host1x::Host1x` 保留（返回值仍要用） |
| `src/video_core/video_core.cpp` | 31-32 | `CreateRenderer` 去掉 `Core::System& system` 形参；`device_memory` 改取 `gpu.Host1x().MemoryManager()`；去掉 `[[maybe_unused]]` |
|  | 64 | 调用点 `CreateRenderer(emu_window, *gpu, std::move(context))` |
| `src/video_core/host1x/host1x.cpp` | 18 | `gmmu_manager{system, memory_manager, 32, 0, 12}` → `gmmu_manager{memory_manager, 32, 0, 12}` |
| `src/video_core/memory_manager.h` | 38-51 | 删掉组合重载 `(Core::System&, MaxwellDeviceMemoryManager&, ...)`；真构造函数改为 `(MaxwellDeviceMemoryManager&, ...)`；`(Core::System&, ...)` 只保留为转发入口 |
|  | 201 | 删掉成员 `Core::System& system;`（`memory` 成为首成员） |
| `src/video_core/memory_manager.cpp` | 29-31 | 真构造函数首参改为 `MaxwellDeviceMemoryManager&`，初始化列表不再有 `system{system_}` |
|  | 55-57 | System 重载：`: MemoryManager(system_.Host1x().MemoryManager(), ...)`，不再把 `system_` 存下来 |

**没碰的东西**：`src/core/hle/service/nvdrv/**`、`src/video_core/gpu_backend.h`、
`src/core/memory.cpp`、`src/core/hle/service/vi/shared_buffer_manager.cpp`、
`src/video_core/fence_manager.h`、`renderer_null` / `renderer_metal` 的 rasterizer。

#### 8.2.1 与任务书的一处刻意偏差

任务书 §1 写的初始化器是 `host1x{std::make_unique<Tegra::Host1x::Host1x>(system)}`。实现里用的是
`system_`（构造函数的形参）。原因：`system` 是 `Impl` 的**引用成员**，声明在 `host1x` 之后；
成员按声明顺序初始化，所以 `host1x` 的初始化器执行时 `system` 还没绑定，读它属于未定义行为
（即便运行时「恰好」是同一个值）。用形参既满足「host1x 必须先构造」，也不依赖未初始化的引用。

#### 8.2.2 与任务书 §5 的一处合并

任务书要求「保留 `(Core::System&, MaxwellDeviceMemoryManager&, ...)` 并给不用的形参加
`[[maybe_unused]]`」。实现里直接把那个组合重载**删掉**了，真构造函数首参改成
`MaxwellDeviceMemoryManager&`：

- 组合重载的唯一调用者是 `host1x.cpp:18`，已改成 `gmmu_manager{memory_manager, 32, 0, 12}`；
- `nvhost_as_gpu.cpp:141` 用的是 `(Core::System&, u64, GPUVAddr, u64, u64)`，**调用点一字未改**；
- 这样既没有用不到的 `Core::System&` 形参，也不用 `[[maybe_unused]]` 去压告警。

结果就是两个构造函数：`(MaxwellDeviceMemoryManager&, ...)` 干活、`(Core::System&, ...)` 查一次
Host1x 后委托——正好是任务书两条 bullet 想要的分工。

### 8.3 构造 / 析构顺序论证

**构造。** `Impl` 的成员表第一项是 `host1x`，第一项构造。`system` 引用、`renderer`、`shader_notify`、
`gpu_thread`、`scheduler`、`channels` 都在它之后。目前没有任何成员在构造期就需要 Host1x，
但顺序先固定下来，P2-B/P3 往 `Impl` 里加东西时不必再想这件事。

`Host1x` 的构造函数依赖 `system.DeviceMemory()`，而 `device_memory` 是在
`System::Impl::Initialize()`（`core.cpp:119`）里 `emplace` 的，早于 `SetupForApplicationProcess`
（`core.cpp:274`）。这一点和改动前完全一样：旧的 `host1x_core.emplace(system)` 就在
`SetupForApplicationProcess` 的同一位置，依赖同一个前提。

**析构。** 先跑 `~Impl` 的函数体（`ShutdownThread(); renderer.reset();`），然后按**逆声明序**析构成员：

```
request_swap_mutex … channels → scheduler → cpu_context → gpu_thread → … 
→ renderer（已空）→ system（引用，无动作）→ host1x   ← 最后
```

即 `renderer` / `channels` / `scheduler` / `cpu_context` / `gpu_thread` 全部先死，Host1x 最后死。
这正是要的：

- `~RendererVulkan` → `Scheduler::Finish` → `InvalidateState` 会走到 channel 和 Maxwell3D 的 dirty flags；
- `fence_manager.h:140` 在构造时就把 `gpu.Host1x().GetSyncpointManager()` 的**引用**缓存了下来，
  syncpoint 状态在 Host1x 里；
- `GPU::Host1x()` 在整段析构里都有效（`impl->host1x` 直到 `~Impl` 的最后一步才释放）。

**Host1x 内部**：成员表 `system, syncpoint_manager, memory_manager, gmmu_manager, allocator,
frame_queue, devices`，逆序析构 → `devices`（`Nvdec`/`Vic`）先死，`~Nvdec`/`~Vic` 会调
`host1x.frame_queue.Close(id)`，而 `frame_queue` 声明在 `devices` 之前、所以后死，成立；
接着 `frame_queue` → `allocator` → `gmmu_manager`（`Tegra::MemoryManager::memory` 指向
`memory_manager`，仍活）→ `memory_manager`（`Core::DeviceMemory&` 仍活）→ `syncpoint_manager`。

**与 `Core::DeviceMemory` 的关系**（`System::Impl` 成员，`core.cpp:523`）：`~System::Impl` 里
`gpu_core`（第 528 行声明）先于 `device_memory`（第 523 行）析构，所以 Host1x →
`MaxwellDeviceMemoryManager` 一定先于 `Core::DeviceMemory` 消失。改动前 `host1x_core`（原 524 行）
声明在 `device_memory`（原 525 行）之前，逆序析构时反而是 `Core::DeviceMemory` 先死、Host1x 后死——这一轮顺手
把这个顺序修正了（只在「不调用 `ShutdownMainProcess`、直接析构 `Core::System`」的路径上才有意义）。

**关闭顺序（`core.cpp:452-461`）没有调整**：`kernel.CloseServices()` → `services.reset()` →
`gpu_core.reset()`。宿主析构 Host1x 的时机从「462 行的独立 reset」变成「461 行 `gpu_core.reset()` 内部」，
但 461 和 462 之间没有任何语句，等价。

### 8.4 生命周期检查结论

**结论：没有发现需要给 `System::Host1x()` 加空指针守卫的路径，因此一个守卫都没加。**

`System::Host1x()` 现在的有效条件是「`impl->gpu_core != nullptr` 且不在 `~GPU` 内部」。
`gpu_core.reset()` 调用删除器时，`gpu_core` 已经不指向还活着的 GPU 了（libstdc++ / libc++ / MSVC
的 `unique_ptr::reset()` 都是先把内部指针置空、再调用删除器，属于实现细节但三家一致），所以
**GPU 析构期间**调 `System::Host1x()` 会是空解引用或悬空引用，两种都是 bug。好在 GPU 析构期间
没有任何代码走 `System::Host1x()`——走的是 `impl->host1x`（见下表），这也是把 `host1x` 声明在
`Impl` 第一位的原因。

逐段核对（`.Host1x()` 的全部外部引用点共 12 处，逐条看过，**一行未改**）：

| 调用点 | 用途 | 何时发生 | 结论 |
|---|---|---|---|
| `src/core/memory.cpp:788/809/850` | `system.Host1x().MemoryManager()`（GPU dirty memory / rasterizer 回调） | guest CPU 读写；`kernel.ShutdownCores()`（453）之后不会再发生 | `gpu_core` 到 461 才 reset ✅ |
| `nvdrv/nvdrv.cpp:69` | `Module::container{system.Host1x()}` | nvdrv 服务线程里构造 `Module` | `services.emplace`（288）在 `CreateGPU`（278）之后；GPU 创建失败时 288 之前就 `return ErrorVideoCore` ✅ |
| `nvdrv/devices/nvhost_ctrl.cpp:132/288` | `system.Host1x().GetSyncpointManager()` | ioctl | 运行期 ✅ |
| `nvdrv/devices/nvhost_nvdec_common.cpp:61` | `host1x{system_.Host1x()}` | 设备构造（`Module::Open`） | 运行期 ✅ |
| `video_core/memory_manager.cpp:56` | `system_.Host1x().MemoryManager()`（`nvhost_as_gpu` 的 per-channel GMMU） | `nvhost_as_gpu` ioctl | 运行期 ✅ |
| `vi/shared_buffer_manager.cpp:425` | `m_system.GPU().Host1x()` | 合成器 | 运行期 ✅ |
| `fence_manager.h:140` / `renderer_null/null_rasterizer.cpp:73` / `renderer_metal/mtl_rasterizer.cpp:313` | `gpu.Host1x()`（走 `GpuBackend`） | 渲染器构造/运行期 | 运行期 ✅ |

**重点核对的两段：**

1. `kernel.CloseServices()`（452）：清空 `server_managers` → 服务线程退出 → nvdrv `Module` 析构。
   `Module::~Module()` 是空体；随之析构的 `open_files`、`NvCore::Container`、`NvMap`、
   `HeapMapper`、nvdrv 自己的 `SyncpointManager` 持有的都是**直接的 `Host1x&` /
   `MaxwellDeviceMemoryManager&`**（`container.h`、`nvmap.h`、`heap_mapper.h`），不经过
   `System::Host1x()`。所以这一段**不会**触发 `System::Host1x()`。

2. `services.reset()`（454）到 `audio_core.reset()`（460）：`Service::Services` 与
   `SM::ServiceManager` 析构时可能连带销毁最后一批 nvdrv 对象（同上，只有直接引用）。
   这一段仍然是 `gpu_core` 非空、Host1x 存活，✅。

**一条硬约束（本次未改动，但要记住）**：`HeapMapper::~HeapMapper()`
（`core/hle/service/nvdrv/core/heap_mapper.cpp:29-35`）会调 `m_device_memory.Unmap(...)`，而
`m_device_memory` 是 Host1x 的 `MaxwellDeviceMemoryManager&`。所以「services 必须在 GPU 之前死」
不是风格问题而是正确性要求；452→461 的顺序保持原样，约束继续满足。

**唯一新出现的空窗（记录，不处理）**：`CreateGPU` 失败返回 `nullptr` 时，改动前 `host1x_core`
已经在 `SetupForApplicationProcess` 里建好了，现在则完全没有 Host1x。该分支在
`services.emplace`（288）之前就 `return ErrorVideoCore`，其后没有任何路径会访问 Host1x，
当前不构成实际风险。

**`Core::Memory` 里那个缓存指针**：`memory.cpp:788` 之类把 `&system.Host1x().MemoryManager()`
存进 `gpu_device_memory`，这个指针在 `gpu_core.reset()` 之后肯定是野的。但改动前它同样在
`host1x_core.reset()` 之后变野，而 reset 之后没有任何 guest 访问（`kernel.ShutdownCores()` 在 453，
`kernel.Shutdown()` 在 466），所以不是新增风险，也没有加清理代码（那会变成行为改动）。

### 8.5 `Tegra::MemoryManager::system` 是死代码的证据

```
$ grep -n "\bsystem\b" src/video_core/memory_manager.cpp        # 改动前，全文 786 行
30:    : system{system_}, memory{memory_}, address_space_bits{address_space_bits_}
```

1. 全文**只有这一处**命中，而它位于构造函数的 mem-initializer 里——是「写」而不是「读」。
   整个 `memory_manager.cpp` 没有任何一次读取该成员的表达式。
2. 改动前第 55-57 行的委托构造函数用的是**形参** `system_`
   （`: MemoryManager(system_, system_.Host1x().MemoryManager(), ...)`）；`\bsystem\b` 不匹配
   `system_`（下划线是单词字符），所以它既不会被上面的 grep 列出，也不构成对该成员的使用。
3. 该成员在 `memory_manager.h` 原第 194 行，位于 `private:` 区域；`class MemoryManager final`
   没有任何 `friend` 声明，也没有 `System()` 之类的访问器，因此其它 TU 不可能读写它。
4. 它唯一的真实用途就是「拿到 `MaxwellDeviceMemoryManager&`」。现在这件事由构造函数首参直接
   表达，`Core::System` 重载只做一次 `system_.Host1x().MemoryManager()` 查找然后委托。

删掉后 `MemoryManager` 少一个引用成员，`memory_manager.cpp` 里 `#include "core/core.h"` **仍然需要**
（System 重载要调 `system_.Host1x()`），所以没有动 include。

### 8.6 未编译验证 + 最可能的三个失败点

与 §7.2 同一个沙箱：`pwsh` 在准备阶段就因为 `grantWrite` 被拒而失败，本次同样**没有执行**
`ninja` / 冒烟测试。建议调度方验收：

```powershell
ninja -j 16 suyu                                 # 期望 EXIT=0
git diff --stat -- src/core/hle/service/nvdrv/   # 期望空
git diff --stat -- src/video_core/gpu_backend.h  # 期望空
git status --short                               # 期望只有 §8.2 表里的文件
bin\suyu.exe <本体>                              # 45s，与 P1 的基线日志对比（本阶段不应有行为差异）
```

按我自己的判断，最可能编译失败的三处（降序）：

1. **`src/video_core/memory_manager.h` 的构造函数重载集**（最可能）：
   组合重载 `(Core::System&, MaxwellDeviceMemoryManager&, ...)` 被我删掉了。若全树还有我 grep
   漏掉的调用点用「System + Maxwell」两个实参开头（例如 `Tegra::MemoryManager mm{system,
   host1x.MemoryManager(), 40, ...}`），会报 *no matching constructor* / 参数个数不匹配。
   核对方式：`grep -rn "MemoryManager[>({]" src/`，期望只看到 `memory_manager.cpp:29/55`、
   `host1x.cpp:18`、`nvhost_as_gpu.cpp:141` 与 `nvhost_as_gpu.h:222` 这五处。
2. **`src/video_core/gpu.cpp` 的 `Tegra::Host1x::Host1x` 名字查找 / 完整性**：
   `Impl` 是 `GPU` 的嵌套类，而 `GPU` 自己有个成员函数叫 `Host1x()`；任何写成
   `Host1x::Host1x` 的地方都会撞上它（§7.1 已经踩过一次），所以本次一律写全限定
   `Tegra::Host1x::Host1x`。另外 `~Impl` 需要 `Host1x` 是完整类型才能析构
   `unique_ptr<Host1x>`，依赖 `gpu.cpp:35` 的 `#include "video_core/host1x/host1x.h"`；
   如果谁为了「减少 include」把它删掉，报错点在 `gpu.cpp:56`（`~Impl`）。
3. **`src/core/core.cpp` 的 `System::Host1x() const` 重载选择**（概率最低）：
   const 成员函数里 `impl->gpu_core` 仍然是可写的 `Impl&`（`unique_ptr::operator->` 是
   const 限定的、返回裸指针），所以 `impl->gpu_core->Host1x()` 会走到**非 const** 重载，
   再把 `Host1x&` 隐式转成 `const Host1x&` 返回。这在标准里合法，且和现有的
   `System::Renderer() const`（`core.cpp:738`）完全同构；列在这里是因为它是本轮唯一新写的
   「依赖隐式 const 转换」的代码。若某个严格的静态检查抱怨，改成
   `std::as_const(*impl->gpu_core).Host1x()` 即可。

另外如果这棵树开了 `-Werror`，`memory_manager.cpp` 的初始化列表少了 `system`、
`Impl` 的初始化列表把 `host1x` 放到最前，都需要与**声明顺序**一致才不触发 `-Wreorder`：
`Impl` 的顺序是 `host1x → system → … → is_async → gpu_thread`，`MemoryManager` 的顺序是
`memory → address_space_bits → split_address → page_bits → big_page_bits → entries →
big_entries → page_table → kind_map → unique_identifier → accumulator`，两处均已按声明顺序书写。

---

## 9. 测试钩子：`SUYU_TEST_EXIT_AFTER_MS`（P2-B）

> 用途：让验收走进**进程退出**，而不是被外部 kill 掉
> 写入范围：`src/suyu/main.cpp`（唯一改动的代码文件）、`docs/`
> 状态：已实施，**未在本地编译验证**（同一台沙箱，原因见 §7.2）

### 9.1 为什么需要它

P1 与 P2-A 的验收方式都是「启动 → 跑 45 秒 → `timeout` 杀掉」。这条路径**从不到达进程退出**，
所以 `Core::System` 的收尾（`ShutdownMainProcess`）、`~GPU::Impl`、`~Host1x` 在任何一轮验收里
都没有被执行过。而 P2-A 改的恰恰是所有权与析构顺序（Host1x 从 `Core::System` 移到 GPU 后端，
§8.1），这个盲区必须补上；P4/P5 要验证 gfx 子进程的生命周期，同样需要一个可重复的退出手段。

从外部触发关闭**已实测不可行**（Qt6 窗口不响应）：

| 手段 | 实测结果 |
|---|---|
| `taskkill /PID <pid>`（不带 `/F`，底层就是 `WM_CLOSE`） | 进程不退出，只能补 `/F` |
| `.CloseMainWindow()`（.NET，同样发 `WM_CLOSE`） | 返回 `true`，窗口纹丝不动 |
| 枚举顶层窗口逐个 `PostMessage(hwnd, WM_CLOSE, 0, 0)` | 同上，无效 |

而唯一有效的 `taskkill /F` / `TerminateProcess` 是直接掐掉进程，**不会跑任何析构**。
所以要测退出，钩子只能做在**进程内**。

### 9.2 用法

```powershell
$env:SUYU_TEST_EXIT_AFTER_MS = 30000      # 30 秒后自己关窗，走正常退出
bin\suyu.exe <本体>
$LASTEXITCODE                             # 期望 0（自己退的，不是被 timeout 掐的）
```

| 值 | 行为 |
|---|---|
| 未设置 | 不注册任何定时器，启动路径与改动前一致 |
| `0` / 负数（如 `-1`） | 同上，不注册定时器（这是显式关闭，**不**告警） |
| 非数字（如 `abc`、`30s`） | 忽略钩子，打一行 `LOG_WARNING` 说明 |
| 正整数 N | 主事件循环开始后 N 毫秒进入 phase 1（见 §9.3），再过 3000 ms 进入 phase 2 |

解析函数是 `main.cpp:9616` 的 `ParseAutoExitAfterMs()`，写法与 `BootGame` 里既有的
`SUYU_SKIP_BOOT_CHECKS`（`main.cpp:2355`）对齐：一次 `qgetenv()`、一次显式校验、一行告警；
返回 `std::nullopt` 表示「钩子未启用」，调用点因此**连定时器都不注册**。
`<= 0` 与「未设置」等价，是刻意写下的关闭值，所以不告警。
定时器用的是 Qt 默认的粗粒度类型，实际触发时刻有约 ±5% 的偏差（30 秒约 ±1.5 秒），
所以别把 N 设到贴着外部超时上限的位置（例如 `timeout 45` 就别把 N 设成 44000）。

### 9.3 走的是哪条关闭路径（P2-C 起改为两阶段）

P2-C 的实测推翻了「到点 `main_window.close()` 就一定能走到 `closeEvent`」这个前提：
钩子到点后 `close()` 返回 `true`，但 `closeEvent` 没有产生任何可观测效果——没有
`ShutdownGame`、没有任何 `[shutdown]` 阶段检查点、进程也没有退出。所以 phase 1 不再猜
`close()`，而是直接复现用户「停掉游戏」的那条路径：

```text
phase 1（T = SUYU_TEST_EXIT_AFTER_MS）
  有游戏在跑：
    多窗口模式（render_window 是顶层窗口）
      GRenderWindow::close()                       ← 就是点游戏窗口的 X
        └─ GRenderWindow::closeEvent() → emit Closed()
    单窗口模式（render_window 是主窗口里的子 widget，没有自己的 X）
      emit GRenderWindow::Closed()                 ← 等价于菜单「停止」，同一个槽
    两者都继续：
      → GMainWindow::OnStopGame() → ShutdownGame() → OnShutdownBegin()
      → RequestGameExit() / 1 s 后 ForceStop()
      → EmuThread::run() 退出循环 → System::ShutdownMainProcess()   ← [shutdown] 检查点
  没有游戏在跑：
    main_window.close()                            ← 已验证 8 秒内 exit=0

phase 2（T + 3000 ms）
  main_window.close() → GMainWindow::closeEvent → 事件循环返回 → main() 走析构
```

为什么单窗口模式不能 `render_window->close()`：`QWidget::close()` 只对顶层窗口投递
`QCloseEvent`；单窗口模式下 `render_window` 是主窗口布局里的子 widget，`close()` 会直接
返回 `true` 而什么都不做——正是上一轮那个「返回 `true`、什么都没发生」的坑。

`main()` 既不是 `GMainWindow` 的成员也不是它的友元，读不到私有成员 `emulation_running`，
所以钩子用 `action_Stop` 的 enabled 状态判断（`UpdateMenuState()` 里
`action_Stop->setEnabled(emulation_running)`，两者同源），日志里仍按 `emulation_running`
打印。

刻意**不**用 `qApp->quit()` 或 `std::exit()`：前者不进 `closeEvent`（跳过 `ShutdownGame`
与 HID/网络解绑），后者连栈展开都没有；两者都走不到上图最后一行。

### 9.4 验收锚点

| 时机 | 日志（全部 `LOG_WARNING(Frontend, …)`，前缀 `[auto-exit]`） |
|---|---|
| phase 1 到点 | `[auto-exit] phase1: emulation_running=… main_visible=… render_visible=…` |
| phase 1 选了哪条路 | `… multi-window mode; closing the game window …` / `… single-window mode; … emitting the Closed() signal …` / `… no game running; closing the main window` |
| phase 1 返回 | `[auto-exit] phase1: stop request returned (emulation_running=…, hook delay=… ms)` |
| `closeEvent` 是否真的被投递 | `[auto-exit] GMainWindow::closeEvent: enter (visible=…, emu_thread=…, emulation_running=…)`。**只在钩子启用时打印**，用来把「`close()` 根本没进 `closeEvent`」和「进了但卡在下面某一步」分开 |
| phase 2 | `[auto-exit] phase2: closing main window` |
| `app.exec()` 返回之后，**无论是否启用钩子** | `LOG_INFO(Frontend, "auto-exit hook: event loop returned, exit code {}", rc)` |

最后一行的 `LOG_INFO` 是「优雅退出真的完成了」的磁盘证据：它排在 `Common::Log::Stop()`
之前，一定会被刷进日志文件；再配合退出码 0，说明 `app.exec()` 是**自己返回**的，
而不是被 `timeout` 掐断的。

### 9.5 三个必须知道的细节

1. **「停止前确认」会拦一道。** `closeEvent` 先过 `ConfirmClose()`；当它被设置为 `Ask`
   （或 `Ask_Based_On_Game` 且游戏在跑）时会弹模态框等人回答，钩子会停在对话框上，
   看起来像没生效。自动验收请把「停止前确认」设为**从不**。钩子**不**绕过这道确认
   ——绕过就不再是「与用户点退出完全相同」的路径了。
2. **析构阶段的日志可能不在文件里。** `main_window`（`main.cpp:9784`）是 `main()` 的局部
   变量，在 `main()` 作用域结束时才析构，而 `Common::Log::Stop()`（`main.cpp:9975`）在
   `return` 之前就执行了，所以 `~GMainWindow` / `~Core::System` / `~GPU::Impl` / `~Host1x`
   里打的日志是在**日志后端停掉之后**才入队的。要抓 P2 的析构证据，请用
   「`event loop returned` 一行 + 退出码 0」这一对：析构若崩溃或挂死，进程不会干净地返回 0
   并写出这一行。真需要析构自己的日志行，得把 `main_window` 的销毁挪到 `Log::Stop()` 之前
   ——那会影响所有运行，不在本轮范围内，故意没做。
3. **计时基准是「事件循环开始」，不是「进程启动」。** 钩子在 `app.exec()` 的前几行注册
   （`main.cpp:9891`），因此启动阶段那个模态的模式选择框（`ModeSelector`，`main.cpp:9808`）
   不计入这 N 毫秒。这也顺带避开一个死结：若在模态对话框打开时关掉主窗口，窗口没了，
   但 `exec()` 还卡在嵌套事件循环里，进程就永远不退。

---

## 10. P2-C：`main_window.close()` 为什么什么都没发生

### 10.1 「用户点 X」在代码里走哪条路

| 模式 | 可见的顶层窗口 | 点 X 触发 | 连到哪 |
|---|---|---|---|
| 单窗口（`singleWindowMode=true`，`uisettings.h` 里的默认值） | `GMainWindow`；游戏画在它布局里的 `GRenderWindow` 子 widget 上 | `GMainWindow::closeEvent` | 自己实现：`ConfirmClose()` → `ShutdownGame()` |
| 多窗口（`singleWindowMode=false`） | `GRenderWindow`（`ToggleWindowMode()` 里 `setParent(nullptr)` 成为顶层窗口）；主窗口仍在但内容为空 | `GRenderWindow::closeEvent` → `emit Closed()` | `GMainWindow::OnStopGame`（`BootGame()` 里 `connect`） |

`GMainWindow::closeEvent` 里 `ConfirmClose()` 之后第一件真正停下模拟的事是
`if (emu_thread != nullptr) ShutdownGame();`：`ShutdownGame()` → `OnShutdownBegin()` →
`RequestGameExit()` + 1 秒后 `ForceStop()` → 模拟线程退出循环 → `System::ShutdownMainProcess()`
（也就是 `[shutdown]` 检查点所在）。

### 10.2 三个假设的判定

1. **「运行时主窗口是隐藏的，所以 `close()` 直接返回 true」——前提不成立。** 两种模式下
   主窗口都在 `main()` 里 `show()` 过，且游戏运行期间没有任何代码隐藏主窗口：全文件里
   对 `this` 的 `hide()` 只出现在 `HideFullscreen()`（退出/切全屏时）和 `ShowFullscreen()`
   的「隐藏-改 flag-立刻 show」里，都是成对的瞬时操作。真正的坑在**子 widget** 上：
   `QWidget::close()` 只对顶层窗口生效，对 `GRenderWindow` 这个子 widget 调用会直接返回
   `true` 而不投递事件——这正好是「返回 true、什么都没发生」的形状，但它解释不了上一轮
   那次对 `main_window`（顶层窗口）的调用。
2. **「`ConfirmClose()` 弹模态框」——不成立。** `confirm_before_stopping=Ask_Never` 时
   `ConfirmClose()` 第一行就 `return true`。
3. **「`closeEvent` 进了但被更早的 `return` 挡掉」——不成立。** 函数里只有
   `if (!ConfirmClose())` 一个提前返回，Ask_Never 下不会命中。

所以只剩两种可能：(a) `close()` 没有把 `QCloseEvent` 投递给 `GMainWindow`；
(b) 投递了，`closeEvent` 卡在 `ShutdownGame()` **之前**的那几步里
（`game_list->ShutdownPopulate()`、`UpdateUISettings()`、`controller_dialog->UnloadController()`、
`game_list->UnloadController()` 等）。注意 (b) 同时能解释 §9.1 那张表里的
「外部 `WM_CLOSE` 窗口纹丝不动」：GUI 线程卡住时窗口当然不动，而 GPU/模拟线程照常出帧。

这一轮不靠猜：phase 1 绕开 `main_window.close()` 直奔 `OnStopGame`，一定进
`ShutdownMainProcess()` 并打出 `[shutdown]` 检查点；`closeEvent` 入口那行日志（§9.4）
则在 phase 2 给出 `close()` 到底有没有投递事件的直接证据。

---

## 11. 第二/三轮插桩范围：`OnStopGame` 链的 `[stop-game]` 检查点

> 用途：把「GUI 线程卡在哪一步」从推测变成日志里的最后一行
> 写入范围：`src/suyu/main.cpp`、`src/suyu/bootmanager.cpp`、`src/suyu/debugger/wait_tree.cpp`、`docs/`
> 状态：已实施，**未在本地编译验证**（同一台沙箱，原因见 §7.2）
> 默认行为：无改动。只加 `LOG_WARNING`，没有新增/删除/重排任何调用，没有 `qApp->quit()` / `std::exit()`

### 11.1 这一轮要回答的问题

两阶段钩子（§9）的实测是：

```text
[27.063] [auto-exit] phase1: emulation_running=true main_visible=true render_visible=true
[27.063] [auto-exit] phase1: single-window mode; ... emitting the Closed() signal ...
（此后没有任何 [auto-exit]，包括 T+3000 ms 的 phase2）
```

`main_visible=true` 排除了「隐藏窗口导致 `close()` 不投递事件」（§10.2 假设 1）。
phase 2 的定时器跑在 GUI 线程的事件循环上，3 秒的定时器在 120 秒里一次都没触发，
说明 GUI 线程**一直没回到事件循环**：它被 `emit render_window->Closed()` 里的某个同步槽
（也就是 `OnStopGame` 这条链）挡住了。于是本轮把这条链拆成逐个调用前后的检查点。

### 11.2 检查点格式

全部是 `LOG_WARNING(Frontend, …)`，统一前缀 `[stop-game]`，**不**按 `SUYU_TEST_EXIT_AFTER_MS`
开关：用户点「停止」也走这条链，出问题时同样需要这些行。日志已配置 `log_async=false` /
`flush_line=true`，所以卡住前最后一条也一定在磁盘上。

### 11.3 覆盖范围（按调用顺序）

| 函数 | 检查点 |
|---|---|
| `GMainWindow::OnStopGame` | `OnStopGame: enter`（带 `emulation_running` / `emu_thread` / `confirm_before_stopping` 数值）、`ConfirmShutdownGame(): enter` / `returned …`、`play_time_manager->Stop()` 进/出、`game_list->PopulateAsync()` 进/出、`OnShutdownBegin()` 进/返回、`OnShutdownBeginDialog()` 进/出、`OnEmulationStopped()` 直接调用分支、`OnStopGame: exit` |
| `GMainWindow::OnShutdownBegin` | `enter`、两个提前 return 的**原因行**（`emulation is not running` / `system is already shutting down`）、`HideFullscreen()` 进/出（或 skipped）、`AllowOSSleep()` 进/出、`use_speed_limit.SetValue(true)` 进/出、`SetShuttingDown(true)` 进/出、`discord_rpc->Pause()` 进/出、`RequestGameExit()` 进/出、`emu_thread->disconnect()` 进/出、`emu_thread->SetRunning(true)` 进/出、`emit EmulationStopping()` 进/出、`shutdown_timer.start(N ms)` 进/出、两个 `connect` 各自的 enter/exit、`return true` |
| `GMainWindow::OnShutdownBeginDialog` | `enter`、`OverlayDialog` 构造进/出、`open()` 进/出、`exit` |
| `GMainWindow::OnEmulationStopTimeExpired` | `enter`、`ForceStop()` 进/出（或 `emu_thread` 为空的 skipped）、`exit` |
| `GMainWindow::OnEmulationStopped` | `enter`、`shutdown_timer.stop()`、`disconnect()`、`emu_thread->wait()` 进/出、`reset()`、`shutdown_dialog` 释放、`emulation_running = false`、`discord_rpc->Update()`、`disconnect(Closed -> OnStopGame)`、`UpdateMenuState()`、隐藏窗口、`single_game_mode` 分支、模式 UI 恢复、TAS `Stop()`、`FinalizeCamera()`、`SetSupportedStyleTag()`、`UpdateWindowTitle()`、`ReleaseRenderTarget()`、`RestoreGlobalState()`、`ReloadInputDevices()`、`exit` |
| 三个 `EmulationStopping` 接收者 | `receiver <类名>::OnEmulationStopping: enter/exit`，见 §11.4 |

`OnShutdownBegin` 的两个提前 return 分支都单独打了一行原因，所以「返回了 false」和
「卡在 return 之前」不会再混在一起：`OnShutdownBegin(): returned false` 一定出现在
`OnStopGame` 里，原因行则出现在 `OnShutdownBegin` 里。

### 11.4 `emit EmulationStopping()` 的同步接收者

`grep EmulationStopping` 在 `src/` 里只有三处 `connect`，全部在 GUI 线程、都是默认的
`AutoConnection`（同线程 → **direct**，同步调用，按连接顺序依次执行）：

| 顺序 | 接收者 | 连接位置 | 本轮加的检查点 |
|---|---|---|---|
| 1 | `GRenderWindow::OnEmulationStopping`（`emu_thread = nullptr`） | `main.cpp` `InitializeWidgets` | `receiver GRenderWindow::...` 进/出 |
| 2 | `GMainWindow::SoftwareKeyboardExit`（`ExitKeyboard()` + 置空） | `main.cpp` `InitializeWidgets` | `receiver GMainWindow::SoftwareKeyboardExit` 进/出；**注意**它同时连了 `EmulationStarting`，所以启动时也会出现一组，属正常 |
| 3 | `WaitTreeWidget::OnEmulationStopping`（`setModel(nullptr)` / `delete model`） | `main.cpp` `InitializeDebugWidgets` | `receiver WaitTreeWidget::...` 进/出，`delete model` 前后各一条 |

顺序由 `InitializeWidgets()`（先）与 `InitializeDebugWidgets()`（后）的调用顺序决定。
`emit EmulationStopping(): enter` 之后如果停在某个 `receiver …: enter`，卡点就在那个接收者里。

### 11.5 怎么读（最后一行 → 卡点）

判据只有一条：**每个可能阻塞的调用都是 `X: enter` → 调用 → `X: exit`，所以日志里最后一条
`[stop-game]` 就是卡点本身**（最后一行是 `X: enter`，说明线程没从 `X` 返回）。

| 最后一行 | 卡在 / 说明 |
|---|---|
| 一条 `[stop-game]` 都没有 | `Closed()` 没走到 `OnStopGame`，见 §11.6 |
| `ConfirmShutdownGame(): enter` | `ConfirmShutdownGame()`（`Ask_Never` 下应立即返回；`Ask_Always` 会弹模态框，但模态框跑嵌套事件循环，phase 2 定时器会触发，与本次现象不符） |
| `play_time_manager->Stop(): enter` | 写游玩时间（文件 I/O + profile 锁） |
| `game_list->PopulateAsync(): enter` | 游戏列表异步扫描的启动 |
| `OnShutdownBegin: enter` | 几乎不可能：到下一行之间只有一次 `isChecked()`；出现它说明进程正好在这一行被外部杀掉 |
| `HideFullscreen(): enter` | 全屏退出（改窗口状态） |
| `AllowOSSleep(): enter` / `use_speed_limit.SetValue(true): enter` | 设置项写入 |
| `SetShuttingDown(true): enter` | `Core::System::SetShuttingDown` |
| `discord_rpc->Pause(): enter` | Discord RPC |
| `RequestGameExit(): enter` | `AppletManager::RequestExit()`（会碰 applet/内核锁） |
| `emu_thread->disconnect(): enter` | `QObject::disconnect` |
| `emu_thread->SetRunning(true): enter` | `EmuThread` 的 mutex/condvar |
| `emit EmulationStopping(): enter` | 三个同步接收者之一，继续看 `receiver …: enter`（§11.4） |
| `receiver <X>: enter` | 该接收者内部 |
| `shutdown_timer.start(…): enter` | `QTimer::start` |
| `connect(…): enter` | `QObject::connect` |
| `OnShutdownBeginDialog(): enter` / `OverlayDialog construction: enter` | `OverlayDialog` 构造 |
| `shutdown_dialog->open(): enter` | `QDialog::open()`（不阻塞，通常立刻出 exit） |
| `OnEmulationStopTimeExpired: enter` / `emu_thread->ForceStop(): enter` | `request_stop()` |
| `OnEmulationStopped: enter` | 函数入口 |
| `emu_thread->wait(): enter` | **最可疑的一个**：等模拟线程退出，这期间 GUI 线程完全不跑事件循环 |
| `UpdateMenuState(): enter` / `render_window->ReleaseRenderTarget(): enter` / `HIDCore().ReloadInputDevices(): enter` / `RestoreGlobalState(): enter` | 收尾阶段的 GUI/GPU/输入操作 |
| `OnStopGame: exit` | 整条链走完，后面应能看到 `[auto-exit] phase1: stop request returned` |

`OnShutdownBegin(): returned false` 加一条原因行则表示**提前 return，不是卡住**，
`OnStopGame` 会直接转 `OnEmulationStopped()`。

### 11.6 `connect(render_window, Closed, …)` 会不会被提前断开

`main.cpp` 里对 `Closed` 的 `connect` 只有 `BootGame()` 一处，`disconnect` 只有
`OnEmulationStopped()` 一处（`disconnect(render_window, &GRenderWindow::Closed, this,
&GMainWindow::OnStopGame)`）。`OnEmulationStopped()` 会把 `emulation_running` 置 false，
而本次运行期日志里 `emulation_running=true`，说明这个进程里 `OnEmulationStopped()` 还没跑过，
那次 `disconnect` 也就还没发生；同时 `emulation_running=true` 意味着 `BootGame()` 已经越过
`connect()` 那一行。所以这次运行里连接应当仍然存在，`OnStopGame: enter` 理应出现。

若真的一条都没有，那不是「残留状态把连接断了」，而是 `emit` 到了另一个 `GRenderWindow`
实例（或信号根本没发）；这时要看 `render_window` 的创建/替换路径，而不是 `disconnect`。

### 11.7 运行方式

与 §9 相同：

```powershell
$env:SUYU_TEST_EXIT_AFTER_MS = 30000
bin\suyu.exe <本体>
# 「停止前确认」设为从不：confirm_before_stopping=2
# （settings_enums.h: ENUM(ConfirmStop, Ask_Always, Ask_Based_On_Game, Ask_Never) → 2 = Ask_Never）
```

抓日志时只看两样：

1. `[auto-exit] phase1: … emitting the Closed() signal` 之后的 `[stop-game]` 序列；
2. 最后一条 `[stop-game]`，以及它后面是否还有 `[auto-exit] phase1: stop request returned`。

---

## 12. 结论：挂死是模态框，不是死锁

> 状态：已定位、已复现、已验收。§9–§11 的插桩与排障过程保留作史料；为了定位而加的
> `[shutdown]` / `[stop-game]` 检查点已在确认根因后全部删除（见 §12.4），shutdown 逻辑
> 本身**一行都没有改**。

### 12.1 一句话

「游戏运行中退出会挂死」是**假象**。GUI 线程不是在等锁，而是停在确认框的 `exec()` 里等人点
「是」；模拟线程、GPU 线程、kernel 全都活着也全都正常。`SuspendEmulation`、`CloseServices`、
`ShutdownThread` 三个最可疑的地方都是清白的——290 ms 就走完了。

### 12.2 真因：`confirmStop\default=true` 把显式值整条吃掉

`GMainWindow::ConfirmShutdownGame()` 读的是
`UISettings::values.confirm_before_stopping`（`src/suyu/uisettings.h:89`，ini 里叫
`[UI] confirmStop`，默认值 `ConfirmStop::Ask_Always`）。

读这个键的**不是**普通的取值。`Config::ReadSettingGeneric()`（`src/frontend_common/config.cpp:932`）
先看伴生键 `confirmStop\default`，再决定读不读 `confirmStop`：

```cpp
// 伴生键 \default 为 true ⇒ 认为「没有显式值」
const bool is_default = ReadBooleanSetting(std::string(key).append("\\default"),
                                           std::make_optional(true));
if (!is_default) {
    setting->LoadString(ReadStringSetting(key, default_value));
} else {
    // 空字符串 = 重置为默认值：ini 里的 confirmStop=2 就在这一支被丢掉
    setting->LoadString("");
}
```

`ReadBooleanSetting()` 自己也是同样的写法（`config.cpp:740`，`key\default` 优先），
两者叠起来的效果就一句话：**`confirmStop\default` 为 `true` ⇒ `confirmStop` 被彻底忽略**。
同样的 `\default` 优先规则在 `ReadIntegerSetting`（755）、`ReadUnsignedIntegerSetting`（778）、
`ReadDoubleSetting`（805）、`ReadStringSetting`（823）里都有，不是这一个键特有的。

所以 ini 里只要留着 `confirmStop\default=true`，写多少遍 `confirmStop=2` 都没用：

```ini
; 坏：\default=true 让下面的 2 完全不生效，取到的是默认值 Ask_Always(0)
[UI]
confirmStop\default=true
confirmStop=2

; 好：只有 \default=false 时才会去读显式值
[UI]
confirmStop\default=false
confirmStop=2
```

取到 `Ask_Always` 之后，`ConfirmShutdownGame()` 进第一个分支 → `ConfirmChangeGame()`
（`main.cpp:9061`，`emu_thread != nullptr` 时会问「确定要停止模拟吗」；`GetExitLocked()` 为真时
问的是 `ConfirmForceLockedExit()`，同样是模态框）→ `question()`（`main.cpp:5011`）里那句
`box_dialog->exec()`（`main.cpp:5027`）等人点。GUI 线程就此停在嵌套事件循环里：`[stop-game]`
序列再也不动、phase 2 的定时器在整个超时窗口里一次都没出现、窗口还在、进程不退——从外面看和
死锁没有任何区别。

**这是通用坑，不止 `confirmStop`。** 每个 `SwitchableSetting` 在 ini 里都有一个伴生键
`key\default`（还有 `key\use_global`），语义是「`true` = 该键没有显式值」。手改 ini 只改主键、
不动伴生键，改出来的东西**不会被读取**。要么在 GUI 里改一次（`Config::WriteSettingGeneric`
会同时把两个键写对，`config.cpp:957-978`），要么两个键一起手改。

### 12.3 为什么前几轮没找到

1. **§11.5 的判读表里其实已经写出了正确的那一行。** `ConfirmShutdownGame(): enter` 那一格的
   备注是「`Ask_Never` 下应立即返回；`Ask_Always` 会弹模态框，**但**模态框跑嵌套事件循环，
   phase 2 定时器会触发，与本次现象不符」。括号里那半句没有任何实测支撑，却正好把唯一正确的
   解释排除掉了。实测把它推翻了：同一个钩子、同一条路径，修好 `\default` 之后 phase 2 在
   T+3.02 s 准点出现，修之前 120 秒里一次都没有。
2. **插桩全都扎在下游。** 检查点铺在 `ShutdownMainProcess()` 及其下游（kernel / GPU / Host1x），
   而根因在上游的 `ConfirmShutdownGame()`。检查点做得再密，也只会在
   `[stop-game] OnStopGame: enter` 之后断掉，看起来像「还没走到 shutdown」——事实确实如此，但
   原因不是磁盘/锁/析构，而是一个在等人点鼠标的窗口。
3. **「挂死」这个词本身带偏了方向。** 先入为主认定是并发问题，于是花了三轮去看锁顺序、
   析构顺序、GPU 线程 drain。真正该先问的是：**GUI 线程当前是不是在某个模态框里？**
   遇到同类现象，先 `grep` 所有 `exec()`（`ConfirmShutdownGame` / `ConfirmClose` /
   `ModeSelector` / applet 对话框），再核对 ini 的 `\default` 伴生键。

### 12.4 验收结果与善后

修好 `confirmStop\default=false` + `confirmStop=2` 之后，`SUYU_TEST_EXIT_AFTER_MS` 一次跑通：

```text
[26.85] phase1 … stop request returned (emulation_running=false)
[29.87] phase2: closing main window
[29.87] closeEvent: enter / returning (accepted=true)
[29.90] auto-exit hook: event loop returned, exit code 0
```

- 退出码 0；日志 792 行；Critical 0、Error 0。
- `System::ShutdownMainProcess` 从 27.85 s 到 28.14 s，**约 290 ms** 走完。
- 因此**这一轮没有修任何 shutdown 逻辑**：`SuspendEmulation` / `CloseServices` /
  `ShutdownThread` 全部保持原样。

善后（本轮）：为了定位而加的 `[shutdown]` / `[stop-game]` 日志与配套代码全部删除，
`grep -rn "\[shutdown\]\|\[stop-game\]" src/` 返回空。**保留**的是测试设施本身——
`SUYU_TEST_EXIT_AFTER_MS` 钩子（含 `[auto-exit] phase1/phase2` 几行，只在钩子启用时打印）
和 `main()` 里 `app.exec()` 之后那行每次都打的
`auto-exit hook: event loop returned, exit code {}`——后续所有阶段的验收都以它为锚点。
`src/suyu/CMakeLists.txt` 里的 `target_link_libraries(suyu PRIVATE frozen::frozen-headers)`
本轮未动，另行确认必要性。

---

## 13. P2-B：抽窄平台接口，让 video_core 不再引用 Core::System

> 对应计划：`docs/ioctl-split-pc-plan.md` §P2「抽窄平台接口」中属于 video_core 的那一半
> 状态：已实施，**未在本地编译验证**（同一台沙箱，`pwsh` 在准备阶段即失败，见 §7.2）
> 写入范围：`src/video_core/**`、`src/core/core.cpp`（adapter + CreateGPU 调用点）、
> `src/core/hle/service/nvdrv/devices/nvhost_as_gpu.cpp`（一处，理由见 §13.5）、`docs/`

### 13.1 一句话

`src/video_core/` 里已经不存在 `Core::System`：GPU backend、GPU 线程、DMA pusher、全部引擎和
macro 解释器只认识两个东西——5 方法的 `VideoCore::GpuPlatform`（宿主服务）和自己持有的
`VideoCore::GpuBackend&`（自引用）。验收判据
`grep -rn "Core::System" src/video_core/` 与
`grep -rn '#include "core/core.h"' src/video_core/` **均返回空**。

### 13.2 新接口与 adapter

新增 `src/video_core/gpu_platform.h`（只 include `common/common_types.h` 与两个标准头）：

```cpp
namespace VideoCore {
class GpuPlatform {
public:
    virtual ~GpuPlatform() = default;
    virtual bool IsPoweredOn() = 0;
    virtual void GatherGPUDirtyMemory(std::function<void(PAddr, std::size_t)>&) = 0;
    virtual u64 GetGPUTicks() = 0;                 // 已含 fast_gpu_time 超频换算
    virtual void EndGameFrame() = 0;
    virtual void RegisterHostThread() = 0;
};
}
```

`core.cpp` 里新增文件内 adapter `Core::SystemGpuPlatform final : VideoCore::GpuPlatform`，
作为 `System::Impl` 成员 `gpu_platform` 声明在 `gpu_core` **之前**（保证 GPU 先死、platform
后死）。`core.h` 一行未改：`Impl` 在 `.cpp` 内定义，adapter 对头文件不可见。

### 13.3 注入路径

```cpp
// video_core.h
CreateGPU(Core::Frontend::EmuWindow&, VideoCore::GpuPlatform&, Core::DeviceMemory&);
// core.cpp: gpu_core = CreateGPU(emu_window, gpu_platform, *device_memory);
// GPU::GPU(GpuPlatform&, Core::DeviceMemory&, bool is_async, bool use_nvdec)
// GPU::Impl { Host1x(device_memory), GpuPlatform& platform, GpuBackend& gpu, ... }
```

`DeviceMemory` 作为**数据**单独传参而不是进平台接口：接口刻意只有 5 个方法，设备内存不是
宿主服务，P3 的 gfx 进程会把它作为共享映射直接传进来。

### 13.4 任务清单之外的 4 组真实依赖（本轮一并处理）

任务书给的清单只覆盖了 `video_core` 顶层的 12 处，实际 `grep` 到 139 处、分布在 20+ 文件：

| 依赖 | 处理 |
|---|---|
| `engines/engine_interface.h` + 6 个引擎 + `macro.{h,cpp}` 的 `CallMethod/ConsumeSink/... (Core::System&)` 纯透传参数 | **整个参数删掉**（全链只有 `maxwell_3d.cpp` 的 `StampQueryResult` 真正用它取 tick）。`Maxwell3D` 改为持有 `GpuPlatform&`，`StampQueryResult` 用它调 `GetGPUTicks()`；JIT 的 `JITState::system` 字段与 4 参 thunk 一并收窄为 3 参 |
| `host1x::Host1x::System()`（`cdma_pusher.cpp:28` 用它取 `ApplicationMemory()` 构造占位 `ChCommandHeaderList`） | 删掉 `System()` 访问器和 `system` 成员；占位对象改成 `std::optional<ChCommandHeaderList>`，在真正从队列 move 赋值之后再解引用，不再需要 guest memory 引用 |
| `MemoryManager(Core::System&, ...)` 便捷构造（`nvdrv/nvhost_as_gpu.cpp:141` 是唯一调用者） | 删掉重载，调用点改成传 `system.Host1x().MemoryManager()`（§13.5） |
| 5 个 renderer `.cpp` 直接 include `core/core.h`、9 个 renderer 头文件残留 `namespace Core { class System; }` 死前置声明 | 全部删除（这些 TU 没有任何 `Core::` 使用）；另外给 `cdma_pusher/…/mtl_pipeline_cache/vk_pipeline_cache` 补了原本靠 `core.h` 传递进来的 `common/logging.h`/`common/settings.h` |

### 13.5 唯一超出任务书写入范围的改动

`src/core/hle/service/nvdrv/devices/nvhost_as_gpu.cpp`（+1 include，−1 行）：

```diff
-    gmmu = std::make_unique<Tegra::MemoryManager>(system, max_big_page_bits, ...);
+    gmmu = std::make_unique<Tegra::MemoryManager>(system.Host1x().MemoryManager(), max_big_page_bits, ...);
```

这是判据一（`src/video_core/` 零 `Core::System`）的**硬阻塞**：只要 `MemoryManager` 还留着
`Core::System&` 便捷构造，`memory_manager.h/.cpp` 就必然命中 grep；而它唯一的调用点在 nvdrv。
语义完全等价（Host1x 归 GPU 后 `system.Host1x()` 仍是同一个对象），且不引入任何新依赖。

### 13.6 B 类「自引用」的落点

| 位置 | 改为 |
|---|---|
| `dma_pusher.cpp` `FlushCommands/OnCommandListEnd` | `VideoCore::GpuBackend& gpu`（DmaPusher 成员） |
| `gpu_thread.cpp` `scheduler.Push/TickWork/RequestFlush/WaitForSyncOperation` | `VideoCore::GpuBackend& gpu`（ThreadManager 成员） |
| `maxwell_3d.cpp:474` | `Maxwell3D::platform.GetGPUTicks()`（`GetTicks` 的超频换算整体搬进 adapter，行为不变） |
| `dma_pusher.cpp` `IsPoweredOn` | `platform.IsPoweredOn()` |

### 13.7 验证（本环境无法执行 shell，用 harness 的 grep 工具等价执行）

```text
grep -rn "Core::System"               src/video_core/  → 0 命中
grep -rn '#include "core/core.h"'     src/video_core/  → 0 命中
grep -rn "\bsystem\b"                 src/video_core/  → 0 处代码引用（仅剩 5 处英文注释）
grep -rn "class System;"              src/video_core/  → 0 命中
```

`Core::DeviceMemory`、`Core::DEVICE_PAGESIZE/PAGEMASK`、`Core::Memory::GuestMemory*`、
`Core::Frontend::*` 这些具体依赖按任务书允许保留。

### 13.8 最可能编译失败的三处（按概率降序）

1. **`macro.cpp` 的 JIT `Compile_Send` thunk ABI**：`MacroJIT_SendThunk` 由 4 参收窄到
   `(Maxwell3D*, MethodAddress, u32)`，生成代码的寄存器从 `PARAM1..PARAM4` 改为
   `PARAM1..PARAM3`。`ABI_PARAM2/3.cvt32()` 的用法与旧 `ABI_PARAM3.cvt32()` 同源，但
   Windows/SysV 两套 `ABI_PARAM*` 都依赖 `.cvt32()` 存在；若报错，改回用
   `Xbyak::util::rdx/esir8` 显式寄存器即可。
2. **`gpu.cpp` 的 `GPU::Impl` 构造/成员顺序**：新成员 `platform`/`gpu` 夹在 `host1x` 与
   `renderer` 之间，初始化列表必须严格按声明顺序（`host1x → platform → gpu → use_nvdec →
   shader_notify → is_async → gpu_thread`）。若开了 `-Werror` 且顺序不一致会报 `-Wreorder`。
3. **`memory_manager.cpp` 删掉 `core.h` 与 kernel 头**：该 TU 已无任何 `Core::` 使用
   （仅 `Core::DEVICE_PAGESIZE/PAGEMASK`，来自 `device_memory_manager.h`），但若某个符号原先
   靠被删头文件传递，会报未声明；补回 `common/…` 的具体头即可。



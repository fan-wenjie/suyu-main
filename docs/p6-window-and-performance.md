# P6 · 真实窗口 + 性能对比（实施记录）

> 对应计划：`docs/ioctl-split-pc-plan.md` §P6
> 工作区：`D:/citra-project/suyu-main`
> 构建：`E:/suyu-build`
> 本轮**未编译、未运行**（按任务书由调度方执行），未提交 git。

---

## 1. 一句话结论

P6 做了四件事：

1. `suyu_gfx.exe --window` 用 **Win32** 建真实呈现窗口（不是 SDL：这棵树实际依赖的是 SDL3，
   而且后端启动子进程的 `CreateProcess` 命令行在 `src/core`、不在本轮写入范围，所以同时支持
   `SUYU_GFX_WINDOW=1` 作为过渡开关）。
2. `Core::System::TryCreateRemoteGpu()` 不再被"没有 EmuWindow 就创建不了 GPU"卡住：
   `CreateGPU(nullptr, ...)` 在 video_core 内部装一个进程生命周期的 headless 适配器，
   `src/suyu_gfx/headless_window.h` 不再参与编译。
3. 后端 Qt 侧三处 `GPU().Renderer()/ShaderNotify()` 在双进程模式下改读本地状态；
   `EmuThread` 的 `ObtainContext/ReleaseContext/Start/磁盘着色器缓存`也全部按远程模式跳过，
   并用 500 ms 的 `suyu_gfx.exe` 子进程看门狗把"前端窗口被关掉"变成后端干净停模拟。
4. `tools/bench_process_split.sh`：单/双进程各跑 45 s，输出每帧呈现间隔的中位数 / p95 与劣化，
   判据是两者都 < 5%，并检查子进程残留、`<Critical>` 行数。

依赖收窄只做到"API 层"（adopt 构造 + nullable CreateGPU）。`video_core` 的 link interface
**没有**从 `PUBLIC core` 改成 `PRIVATE core`——原因见 §4，这是本轮明确停在第一步的地方。

---

## 2. 前端窗口：实现方式与 `--window` 约定

### 2.1 命令行

```
suyu_gfx.exe --gfx-channel <name> --gfx-backing <h> --gfx-backing-size <n>
             --gfx-virtual-size <n> [--window]
```

- **不带 `--window`**：行为与 P4 完全一致，`CreateGPU(nullptr, ...)` + Headless 渲染，
  `verify_gfx_process.sh` 的 `SUYU_GFX GPU READY backend=null`、`SUYU_GFX SHUTDOWN`、
  `SUYU_GFX EXIT code=0` 标记都不变。
- **带 `--window`**：`src/suyu_gfx/window.h` 的 `SuyuGfx::GfxWindow`（Win32）创建
  1280×720 顶层窗口，`WindowSystemInfo` 填 `WindowSystemType::Windows` +
  `render_surface = HWND`，然后 `CreateGPU(*window, ...)`。Vulkan 的 Win32 WSI 只需要 HWND。
- 非 Windows：`--window` 打一条 warning 后继续 headless（split 路径本身目前只在 Windows 实现）。
- OpenGL 渲染器：`GfxWindow` 只提供基类 `GraphicsContext`，没有 GL 驱动上下文，所以
  `--window` + OpenGL 会 warning 并回退 headless；Vulkan / Null 正常。
- 退出码新增 `5 = 窗口创建失败`。

### 2.2 为什么是 Win32 而不是 SDL

任务书写"项目已有 SDL2 依赖，优先 SDL"，但这棵树里：

- 根 `CMakeLists.txt` 只有 `ENABLE_SDL3`（默认 ON），`ENABLE_SDL2` 没有定义；
  `src/suyu` 里 `if (ENABLE_SDL2)` 的 SDL2 链接实际上是死代码。
- SDL3 是共享库，给 `suyu_gfx` 加链接就要同时解决 SDL3.dll 的复制/部署，并且把一整套
  video/event 子系统塞进一个不接收输入的 GPU 子进程。
- Vulkan WSI 要的只是 HWND。

因此 `--window` 用纯 Win32，不新增任何库依赖。`window.h` 的文件头里写了同样的理由。

### 2.3 窗口关闭 → 两个进程一起退出

这是本轮唯一需要"跨进程看门狗"的地方，原因很实在：

- P4/P5 的 method 0 语义是 **backend → frontend**（后端让前端关）。前端反向发 method 0，
  当前 `RemoteGpuBackend::EventPumpMain()` 会把它当作 out-of-band 帧、
  打一条 warning 后丢弃。
- `RemoteGpuBackend` 的修改不在本轮写入范围，所以前端关闭窗口时：
  1. `frontend_shutdown = true`；
  2. 通过线程安全的 `NvdrvServer::SendFrame(0)` 发一个"前端要走了"的 method 0；
  3. 设 1.5 s 优雅期。后端仍在按 vsync 发 Composite，reader 线程在下一帧后看到
     `frontend_shutdown` 就退出，主线程 `join()` 后走正常 GPU/通道 teardown；
  4. 如果后端完全空闲、1.5 s 内没有任何帧，主线程停 GPU 后直接退出（不 join 被阻塞的
     reader），并打印 `SUYU_GFX EXIT code=0 reason=window-closed-unjoined`。
- 后端 `src/suyu/main.cpp` 新增 `GMainWindow::StartGfxProcessWatchdog()`：双进程游戏运行期间
  每 500 ms 用 Toolhelp32 查"父进程是本进程的 `suyu_gfx.exe`"是否还在。不在就
  `OnShutdownBegin()` 停模拟。于是：

```
用户点 suyu_gfx 窗口的 X
  → 前端发 method 0、退出
  → 后端看门狗 ≤500 ms 发现子进程没了
  → 后端停模拟、gpu_core 析构（method 0 发给已经不在的前端，失败仅 warning）
  → GfxChildProcess 回收句柄
```

**注意**：真正的"method 0 双向握手"仍然缺一块——在 `RemoteGpuBackend::EventPumpMain()`
里识别 inbound method 0 并回调 `System::Exit()`。这段代码在 `src/video_core/gpu_backend_remote.cpp`，
不在 P6 写入范围；看门狗是当前范围内能给出的最干净替代。P7 若允许改 proxy，可以把看门狗
降级为兜底，主路径改成 method 0 双向。

### 2.4 窗口创建/消息泵的位置

- 窗口在 **主线程** 创建（`main.cpp` 第 3 步，通道连上之后、device memory 之前），
  所以 `CreateGPU()` 读到的 `window_info` / `GetFramebufferLayout()` 已经是最终值。
- 不带窗口时保持 P4 的 `condition_variable::wait()` 阻塞等待，**没有定时器、没有消息泵**。
- 带窗口时主线程每 15 ms `wait_for` 一次并 `PeekMessageW`；GPU 线程照常在后台呈现。
  `WM_SIZE` 更新 framebuffer layout；`WM_CLOSE` → `DestroyWindow` → `WM_DESTROY` →
  `PostQuitMessage`，`PumpMessages()` 返回 false。

---

## 3. 后端 Qt 降为控制器：三处调用与 EmuThread

### 3.1 三处 `GPU().Renderer()/ShaderNotify()`

| 位置 | 原代码 | 双进程改法 | 单进程 |
|---|---|---|---|
| `main.cpp` BootGame 标题栏 | `system->GPU().Renderer().GetDeviceVendor()` | `IsRemoteGpu(system.get())` 时用本地占位串 `"suyu_gfx (external GPU process)"` | 原样 |
| `main.cpp` MCP `shaders_building` | `system->GPU().ShaderNotify().ShadersBuilding()` | 远程模式直接 0 | 原样 |
| `main.cpp` `UpdateStatusBar` | 同上 | 远程模式不取 `shader_notify`，`shaders_building = 0` | 原样 |

`IsRemoteGpu()` 的实现是 `VideoCore::RemoteGpuBackend::From(system->GPU()) != nullptr`，
不是只看 `SUYU_GFX_PROCESS`：这样 split 启动失败、`Core::System` 回退到 in-process GPU 时，
三处仍然走原来的真实 renderer 路径（回退不会因为 UI 读不到 renderer 再炸一次）。

### 3.2 `EmuThread::run()`（`src/suyu/bootmanager.cpp`）

远程模式下跳过：

```cpp
gpu.ObtainContext();          // 没有本进程的 GL/Vulkan context
m_system.Renderer()...        // 磁盘着色器缓存：renderer 在 suyu_gfx
gpu.ReleaseContext();
gpu.Start();                  // GPU 线程在 suyu_gfx 里已经 Start 过
```

`m_system.GetCpuManager().OnGpuReady()` **保留**：`gpu_barrier` 的参与者是
`N 个 CPU 线程 + OnGpuReady 调用线程`，不需要本地 GPU 线程，远程模式下仍然能放行。

### 3.3 后端不再创建渲染窗口

`BootGame()` 在 `SUYU_GFX_PROCESS=1` **且 `suyu_gfx.exe` 就在 `suyu.exe` 旁边**时调用新增的
`GRenderWindow::PrepareSplitGpuDisplay()`，而不是 `InitRenderTarget()`：

- `ReleaseRenderTarget()` 清掉上一局的 child widget / context；
- `window_info` 设成 `Headless`、`render_surface = nullptr`；
- 只保留 `GRenderWindow` 这个 QWidget 用于输入、焦点、状态栏；
- 不再创建 `VulkanRenderWidget` / `OpenGLRenderWidget`，也不建 GL context。

`BootGame()` 在 `emu_thread->start()` 之后：

- `IsRemoteGpu()` 为真 → `GRenderWindow::NotifySplitGpuStarted()`（split 模式下
  `OnFrameDisplayed()` 永远不会到后端，loading screen 否则一直等）+
  `StartGfxProcessWatchdog()`；
- `SUYU_GFX_PROCESS=1` 但 GPU 是 in-process（回退）→ 打 warning：本局 renderer 是 headless 的
  （Vulkan headless 仍能出 capture buffer；OpenGL 回退会失败，但 split 本来就不支持 OpenGL）。

`GRenderWindow::CreateSharedContext()` 也加了 `main_context != nullptr && child_widget != nullptr`
保护，回退路径不会解引用空 context。

### 3.4 其他双进程保护

- `GRenderWindow::CaptureScreenshot()`：远程模式直接 warning + return，不再碰
  `system.Renderer()`。
- `m_system.ApplySettings()` 原本已有 `using_remote_gpu` 保护（P5）。
- `Memory::HandleRasterizer*` / `shared_buffer_manager.cpp` 的 `GPU().Host1x()` 仍未保护，
  见 §6。

---

## 4. 构建依赖收窄：做到哪一步，卡在哪里

### 4.1 已完成

1. **`Core::DeviceMemory` adopt 构造**（`src/core/device_memory.h`）：

   ```cpp
   explicit DeviceMemory(Common::HostMemory&& adopted) noexcept
       : buffer{std::move(adopted)} {}
   ```

   `suyu_gfx` 的 `AdoptDeviceMemory()` 从"先默认构造一个 4 GiB 私有 arena、再把 public
   `buffer` 换掉"改成 `std::make_unique<Core::DeviceMemory>(std::move(*backing))`。
   启动时不再瞬时分配再释放一个多 GiB 的 backing。

2. **`CreateGPU` 的 nullable 重载**（`video_core.h/.cpp`）：

   ```cpp
   CreateGPU(std::nullptr_t, GpuPlatform&, Core::DeviceMemory&);
   ```

   内部用一个函数局部 `static NullEmuWindow`（Headless、1280×720、基类 no-op
   GraphicsContext），生命周期覆盖整个进程。`src/suyu_gfx/headless_window.h` 已从
   `suyu_gfx` 的源列表移除，文件头标记为 DEPRECATED（保留文件是为了不删历史交付物）。

3. `src/suyu_gfx/CMakeLists.txt` 更新为 `window.h`，没有新增 link 依赖（Win32 是系统库）。

### 4.2 没做：`PUBLIC core` → `PRIVATE core`

结论是**改了也达不到目的**，所以停在第一步：

- `video_core` 是 `STATIC` 库。CMake 对 static library 的 `PRIVATE` 链接依赖会以
  `$<LINK_ONLY:core>` 的形式进入 `INTERFACE_LINK_LIBRARIES`，**仍然出现在 suyu_gfx 的链接行上**。
  `PRIVATE` 只停止 `INTERFACE_INCLUDE_DIRECTORIES/COMPILE_DEFINITIONS` 的传播，
  不会把 `core` 从链接图里去掉。
- `video_core` 真正依赖 core 的东西不只是 `EmuWindow`：
  - `core/frontend/emu_window.h`、`graphics_context.h`、`framebuffer_layout.h`
  - `core/memory.h`（`cdma_pusher.h`、ffmpeg）
  - `core/core_timing.h`（`renderer_vulkan.cpp`、`renderer_opengl.cpp`）
  - `core/device_memory.h` / `device_memory_manager.inc`（Host1x / GPU device memory）
  - `core/hle/service/nvdrv/nvdata.h`、`nvnflinger/*`（`gpu_backend.h`、`framebuffer_config.h`）
- 要做到"`suyu_gfx` 不链接 kernel/HLE"，需要把 `core` 拆成
  `core_frontend`（EmuWindow / GraphicsContext / DeviceMemory / framebuffer layout）
  + `core_runtime`（Kernel / HLE / System），并改 `src/core/CMakeLists.txt` 和所有
  `target_link_libraries(... core)` 的调用方。这已经超出"P6 顺手收窄"的量级，而且无法在本轮
  （不编译）验证，风险大于收益。
- 另外，`Core::DeviceMemory` 的析构函数和默认构造仍在 `device_memory.cpp`；即使只使用
  adopt 构造，链接器也会因为析构符号把 `device_memory.obj` 拉进来，而该 obj 里的默认构造
  引用了 `KSystemControl::Init::GetIntendedMemorySize()`。真正解耦需要把默认构造/析构拆 TU。
  这同样属于 `core` 内部重构。

因此：**API 层的临时分配已消除；链接图层面本轮不动，等 core 拆分。**

---

## 5. 性能脚本 `tools/bench_process_split.sh`

### 5.1 用法

```bash
bash tools/bench_process_split.sh "D:/games/game.nsp"
BUILD_DIR=E:/suyu-build BENCH_SECONDS=60 bash tools/bench_process_split.sh "D:/games/game.nsp"
```

- 单进程：不设 `SUYU_GFX_PROCESS`。
- 双进程：`SUYU_GFX_PROCESS=1` + `SUYU_GFX_WINDOW=1` + `--window` 语义。
- 两种模式都设 `SUYU_TEST_EXIT_AFTER_MS=<seconds*1000>`，到点走正常关窗/停模拟路径。
- 默认 45 s，预热丢前 120 个样本（约 2 s@60fps）。

### 5.2 采样点与采样文件

两端都取 **`EmuWindow::OnFrameDisplayed()`**，即 renderer 真正 present 完一帧之后：

- 单进程：`GRenderWindow::OnFrameDisplayed()` → `<output>/frames_qt.txt`
- 双进程：`SuyuGfx::GfxWindow::OnFrameDisplayed()` → `<output>/frames_gfx.txt`

每行一个毫秒值（固定 3 位小数），每行 flush。`SUYU_BENCH_FRAME_LOG` 指向输出目录；普通运行
不设置它，**不写文件、不写日志行**，基线完全不受影响。

**为什么不用 LOG_DEBUG / LOG_INFO**：任务书建议用 `LOG_DEBUG`，但默认 `log_filter` 是
`*:Info`，DEBUG 会被直接过滤；改用 `LOG_INFO` 又会撞上 `Common::Log` 的节流——
`AdmitLogMessage()` 每个调用点 5 秒只放行 32 条，逐帧日志大部分会被丢掉，p95 会被采样窗口
带偏。因此 benchmark 埋点写**独立的每帧 CSV**：不污染普通日志，也不受节流和 log filter 影响。 


### 5.3 输出格式

```
=== P6 process-split benchmark ===
build:      E:/suyu-build
binary:     E:/suyu-build/bin/suyu.exe
gfx binary: E:/suyu-build/bin/suyu_gfx.exe
game:       D:/games/game.nsp
window:     45s per mode, warm-up 120 samples
output:     E:/suyu-build/bench_process_split_1234

mode     samples  median_ms  p95_ms   wall_s
single   2612     16.672000  17.910000 47
dual     2604     16.740000  18.020000 48
degradation (dual vs single): median 0.408%  p95 0.614%

[PASS] single-mode emulator exited cleanly
...
[PASS] median degradation 0.408% < 5%
[PASS] p95 degradation 0.614% < 5%
[PASS] no suyu_gfx.exe left behind (0 -> 0)
[PASS] no <Critical> lines in the run logs
[MANUAL] tearing: watch the dual-mode window; the script cannot check it

RESULT: PASS
```

（数字是格式示例，不是实测值。）

### 5.4 判据

| 检查 | 判据 |
|---|---|
| 帧时间劣化 | **median 和 p95 都 < 5%**（`MAX_DEGRADATION` 可改） |
| 样本量 | 每种模式 >= 120 |
| 干净退出 | 两种模式 emulator exit status = 0 |
| 子进程回收 | 跑完后 `suyu_gfx.exe` 数量不大于跑前（按父进程/计数比较） |
| 日志 | 本次运行日志里 `<Critical>` = 0 |
| 画面撕裂 | **人工看**双进程窗口；脚本只打印提醒 |

帧 CSV 直接写在 `output/` 下（`frames_qt.txt` / `frames_gfx.txt`），每个模式开跑前清空。
日志目录只用于 `<Critical>` 计数：脚本会优先用 `<bin>/user/log`（便携模式），否则用
`%APPDATA%/suyu/log`；每个模式开跑前把 `suyu_log.txt` / `suyu_log.txt.old.txt` 移到
`output/pre_<mode>/`，这样计数只属于当前模式（两个进程都会触发 FileBackend 的日志轮转，
后端行最终可能落在 `.old.txt`，所以两个文件都统计）。

---

## 6. 已知阻塞点 / 最可能失败的三处

### 6.1 最可能编译/运行失败的三点

1. **`CreateGPU(nullptr, ...)` 的局部 `static NullEmuWindow` 生命周期**
   - 编译层面：`video_core.cpp` 的匿名 namespace 类 + `std::nullptr_t` 重载，风险低。
   - 运行层面：如果 `CreateGPU(nullptr)` 之后还有第二个 GPU 同时存活（当前没有），
     两个 renderer 会共享同一个 EmuWindow。单进程路径完全不走这个重载；`suyu_gfx`
     一次只建一个 GPU，所以应是安全的。
2. **Win32 窗口 + Vulkan WSI 的线程/消息泵**
   - 窗口在主线程创建，swapchain 在 GPU 线程使用；Win32 下这是允许的。
   - 真正可能出问题的是 `WM_SIZE` 里直接 `UpdateCurrentFramebufferLayout()` 与 renderer
     重建 swapchain 的竞态。首次 1280×720 不会触发 resize；如果用户拖拽窗口，Vulkan
     可能报 out-of-date 并重建（`vk_present_manager` 已有重建逻辑）。基准测试不要拖窗口。
3. **后端 `EmuThread` 跳过后仍可能踩到的 core 侧 `Host1x()` / `Renderer()`**
   - 已确认的下一批候选（都不在 P6 写入范围）：
     - `src/core/memory.cpp:788/809/850` 的 `system.Host1x().MemoryManager()`：
       只有当 guest 页被标成 `RasterizerCachedMemory` 时才会走到。split 模式下后端没有本地
       rasterizer，正常不会标；一旦有代码路径标记，就会命中 UNREACHABLE。
     - `src/core/hle/service/vi/shared_buffer_manager.cpp:425` 的
       `GPU().Host1x().MemoryManager()`：applet capture 写回路径（截图/Home 菜单）会命中。
     - `src/core/cpu_manager.cpp:199` 的 `GPU().ObtainContext()`：只在
       `!is_async_gpu && !is_multicore` 时执行；默认 `use_multi_core=true` 所以 P6 不触发，
       但用户关掉多核就会命中。
   - 这三处是 P7 的第一优先级，见 §6.2。

### 6.2 P6 之后仍未解决（需要扩大写入范围）

| 位置 | 问题 | 建议 |
|---|---|---|
| `core/memory.cpp` `Host1x()` | split 模式没有本地 `MaxwellDeviceMemoryManager` | 给 `Memory` 加一个可空的 GPU device memory 提供者，远程模式直接跳过 dirty 跟踪 |
| `shared_buffer_manager.cpp` `Host1x()` | applet capture 写回依赖本地 rasterizer | 远程模式改为 `GPU().InvalidateRegion(...)`（proxy 已 no-op）或整段跳过 |
| `cpu_manager.cpp` `ObtainContext()` | 单核 + 同步 GPU 时调用 | 远程模式跳过（用 `RemoteGpuBackend::From` 判断） |
| `RemoteGpuBackend::EventPumpMain()` | 不识别 inbound method 0 | 识别后回调 `System::Exit()`，窗口关闭走真正双向握手，看门狗降级为兜底 |
| `TryCreateRemoteGpu()` 命令行 | 没有 `--window` | 在 `CreateProcessW` 的 command line 里加 `--window`，去掉 `SUYU_GFX_WINDOW` 过渡开关 |
| `core.cpp` `CREATE_NO_WINDOW` | 子进程无控制台 | 真实窗口模式可以去掉；控制台 printf 只在 headless 冒烟测试中有用 |

### 6.3 其它行为差异

- **磁盘着色器缓存**：split 模式后端跳过加载；`suyu_gfx` 的 `CreateGPU` 也没有加载。
  首次运行会重新编译着色器，基准测试的预热样本要够（默认 120 帧，首帧编译重时可能不够，
  可把 `WARMUP_SAMPLES` 加大）。
- **输入**：`suyu_gfx` 的窗口不转发键鼠，Qt 侧的 `GRenderWindow` 仍可能持有焦点。
  P6 只解决"有画面"，可玩性属于后续阶段。
- **截图**：后端截图在 split 模式禁用（`CaptureScreenshot` warning）；前端 capture buffer
  仍可通过 `GetAppletCaptureBuffer` 工作。
- **TAS**：`Tas::UpdateThread` 由 `GRenderWindow::OnFrameDisplayed()` 驱动，split 模式
  该回调不到后端，TAS 帧计数不会推进。

# D13：多进程 GPU 切分的跨平台移植（Android / POSIX）

状态：设计已定稿并已实现；Windows 已在真机环境验收（全量编译 + 45 s 双进程 + 15 s 单进程），
Android 以 `assembleMainlineDebug` 编译验证为准（本机无可用真机/模拟器），Linux / macOS 标记为
「待 CI 验证」。验证明细见 §10。

本文档是 `SUYU_GFX_PROCESS=1`（后端 `suyu` / Android `libsuyu` + 独立 GPU 进程）跨平台化的设计依据。
读代码时请配合以下入口：

| 关注点 | 文件 |
| --- | --- |
| 拉起 / 监控 / 收尾 | `src/core/core.cpp`（`GfxChildProcess`、`TryCreateRemoteGpu`） |
| GPU 进程主体 | `src/suyu_gfx/main.cpp`（`SuyuGfx::Run`）、`src/suyu_gfx/entry.h` |
| GPU 进程窗口 | `src/suyu_gfx/window.h`（Win32 / Android 两套实现） |
| 传输 | `src/gfx_ipc/channel.cpp`（`Win32Channel` / `PosixChannel`） |
| 共享内存 | `src/common/host_memory.cpp`（`ExportBacking` / `ImportBacking`） |
| Android 进程入口 | `src/android/app/src/main/jni/main.cpp` |

---

## 1. 目标与不变量

1. `SUYU_GFX_PROCESS=1` 时，GPU 栈（nvdrv 桥、Vulkan、合成）运行在独立进程，宿主进程只保留
   `RemoteGpuBackend` 代理；未设置该变量时所有平台仍是单进程，行为与 D12 完全一致。
2. **Windows 双进程语义不回归**：`suyu.exe` + `suyu_gfx.exe` 的 45 s 验收（见 §10）继续通过。
3. **不修改 gfx_ipc 线协议**：`FrameHeader`、方法号（0/1001/1002/2000-2002/3000）与
   `HandlePayload` 布局一律不变。D13 只新增了 GPU 进程的**命令行参数**（`--gfx-surface-*`），
   属于启动契约，不是线协议。因此 `protocol.h` 里的 `static_assert` 无需改动。
4. `suyu_gfx` 仍然不链接 Qt：桌面端是独立可执行文件，Android 端被链接进 `libsuyu`（该目标本身
   不含 Qt，Android 前端在 Kotlin 层）。
5. 无论哪个平台，拉起失败都必须回退到进程内 GPU，不能把原本可用的单进程启动变成失败。

---

## 2. 平台支持矩阵

| 平台 | 拉起方式 | 共享内存 | 句柄/描述符传递 | 呈现归属 | 状态 |
| --- | --- | --- | --- | --- | --- |
| Windows | `CreateProcessW`，`bInheritHandles=TRUE`，`CREATE_NO_WINDOW` | `CreateFileMapping2` 段对象 | 命令行十进制 `HANDLE`，仅在 `CreateProcessW` 期间可继承 | `suyu_gfx` 内的 Win32 窗口（P6） | **已验证**（45 s 双进程） |
| Linux | `fork` + `execve`（等价 `posix_spawn`，见 §3.2） | `memfd_create`（`HostMemory::Init`） | 命令行十进制 fd，exec 前清 `FD_CLOEXEC` | 无（headless，P6 窗口仅 Win32） | 代码就绪，**待 CI** |
| macOS | `fork` + `execve` | `mkstemp` + `unlink` 匿名临时文件 | 同上 | 无（headless） | 代码就绪，**待 CI** |
| Android | `fork` + `execve`，**重执行 app 自己的 `libsuyu.so`**（`SUYU_GFX_CHILD=1` 切换角色） | `ASharedMemory_create`（`<android/sharedmem.h>`） | 命令行十进制 fd（把父进程的 fd 表继承过去）；`PosixChannel` 的 `SCM_RIGHTS` 作为运行时后备 | `suyu_gfx` 内的 `AImageReader`，每帧把 `AHardwareBuffer` 经**既有** `hardwareBufferFd` 送给 UI 进程 | `assembleMainlineDebug` 编译通过，**待真机** |

补充说明（Android）：
- `HostMemory` 的 Android 分配路径是**真实实现**（`ASharedMemory_create` + `memset` 清零），
  不是注释占位；`ImportBacking` 走 `mmap(MAP_SHARED)`，两端映射同一份 pages。
- `gfx_ipc` 与 `suyu_gfx` 之前被 `if (ANDROID) return()` 挡在构建之外，D13 已移除；Android 上
  `gfx_ipc` 编译为静态库，`suyu_gfx` 编译为静态库 `suyu_gfx_core` 并链接进 `libsuyu`。

---

## 3. 各平台进程模型

### 3.1 Windows（保持）

`GfxProcess` 的三段式（拉起 / 监控 / 收尾）原样保留，只把实现收进 `GfxChildProcess` 的统一接口：

- 拉起：导出 guest arena 的段句柄 → 临时置 `HANDLE_FLAG_INHERIT` → `CreateProcessW`
  → 立即恢复标志。stdout/stderr 用可继承的文件句柄归档（`CREATE_ALWAYS`），stdin 用 `NUL`。
- 监控：`WaitForSingleObject(handle, 0)`。
- 收尾：先等 3 s（代理已发 method 0），超时 `TerminateProcess`，随后 `CloseHandle`。

### 3.2 Linux / macOS

与 Windows 对等，但用 POSIX 原语：

- 可执行文件：`Common::FS::GetExeDirectory() / "suyu_gfx"`（部署时与 `suyu` 同目录）。
- 拉起：`fork()` + `execve()`。`fork` 之后子进程只调用 async-signal-safe 的函数
  （`dup2` / `fcntl` / `close` / `prctl` / `execve` / `_exit`），argv/envp 在 fork 前构造完毕。
  这里选择 `fork+exec` 而不是 `posix_spawn` 只有一个原因：需要在 exec 前设置
  `PR_SET_PDEATHSIG`，而 `posix_spawn` 没有对应属性（glibc 也没有 `POSIX_SPAWN_PDEATHSIG`）。
  语义上二者等价。
- 日志归档：`open(O_WRONLY|O_CREAT|O_TRUNC)` → 子进程 `dup2` 到 1/2；stdin 用 `/dev/null`。
- 收尾：`waitpid(WNOHANG)` 轮询 3 s，超时 `SIGKILL` 后阻塞回收。

### 3.3 Android：选型与理由

Android 上没有「桌面式」的进程创建权限，必须先把候选方案摆清楚。

#### 候选 a）Kotlin `Service` + `android:process=":gfx"`，suyu_gfx 逻辑作为 JNI 库

- 优点：进程由 zygote/AMS 管理，生命周期、`Surface`/Binder 传递天然可用。
- 缺点（在本代码库中决定性）：
  1. 本项目的**模拟器核心本身已经是第二个进程**：UI 进程在 `JNI_OnLoad` 里 `fork`，子进程
     `fexecve` 打包在 `jniLibs` 里的 `libsuyu.so`（`src/android/.../android_jni.cpp::createBackend`）。
     `Core::System` 运行在这个 native 进程里，它没有 Java 环境，无法直接 `startService`；必须由
     UI 进程代起 Service，再把 channel 名、`ASharedMemory` fd、`Surface` 通过 Binder 转交给核心进程。
  2. `Service` 的生命周期与「一局游戏一个 GPU 进程」不匹配：Service 是应用级的，需要额外的
     启动/绑定/解绑状态机，还要处理配置变更、后台限制、`onDestroy` 与模拟器关机的竞态。
  3. `Surface` 仍然不能直接跨进程给 Vulkan 用：真正的原语是 `AHardwareBuffer`，而这套传递
     本项目**已经存在**（见下），Service 方案并不减少工作量。
  4. 该路径在本机无法运行验证，新增的 Kotlin/Binder/manifest 面越多，未验证代码越多。

#### 候选 b）从 APK 解出独立可执行文件，`Runtime.exec` / `posix_spawn`

- 优点：进程模型与桌面一致，GPU 进程就是一个普通可执行文件。
- 缺点：
  1. Android 10+ 对 app 数据目录可执行文件有 W^X 限制，解压到 `code_cache` 再 exec 不可靠；
     需要 `app_process` 壳或把可执行文件伪装成 `lib*.so` 放进 `nativeLibraryDir`。
  2. 若真的再打包一个 `libsuyu_gfx.so`，APK 里会出现**第二份** video_core/GPU 栈（本仓库的
     `libsuyu` 已经有 100+ MB 级 native 代码），体积与构建时间都翻倍。
  3. 现有后端进程的启动路径（`fexecve` + `libpreload.so` + `SUYU_BACKEND_ID`）已经解决过同类
     问题，另起一套没有收益。

#### 决策：b′）重执行**同一个** `libsuyu.so`，用环境变量切换角色

即：GPU 进程仍然是「打包在 `nativeLibraryDir` 里的可执行镜像 + `fork/execve`」，但可执行镜像
复用已经存在、已经论证过可执行的 `libsuyu.so`，通过 `SUYU_GFX_CHILD=1` 在 `main()` 里分流到
`SuyuGfx::Run()`。

> **与既有 `docs/Android-IPC.md` 的关系**：本方案复用的是那套架构的**进程侧**机制——
> `libsuyu.so` 作为 jniLib 可执行镜像（`CMAKE_EXECUTABLE_SUFFIX ".so"` +
> `useLegacyPackaging`）、`fork`+`execve` 拉起、`PR_SET_PDEATHSIG` 死亡链、`libpreload` 固定
> 映射、以及 `hardwareBufferFd` / `vibratorFd` 这类 `SCM_RIGHTS` 专用 fd 通道。
> 但**没有**复用它的协议侧（`suyu_ipc.proto` + ProtoGen RPC）：核心↔GPU 必须使用与 Windows
> 相同的 `gfx_ipc` 线协议（§1 不变量 3），否则桌面与 Android 会分叉。因此 Android 上并存两套
> IPC：UI↔核心是 protobuf RPC，核心↔GPU 是 `gfx_ipc`；D13 不新增 protobuf 方法、不改
> ProtoGen、不扩 JNI 面。fd 引导方式也与 Android-IPC.md §2.2 不同：GPU 进程的 arena/surface fd
> 走 **exec 继承 + 命令行十进制**，因为 `suyu_gfx` 在连接 channel 之前就要用 arena 构造
> `DeviceMemory`（见 §4 补充）。

理由：

1. **零新增产物**：不增加第二个 GPU 栈副本，APK 体积不变；`suyu_gfx_core` 是静态库，被
   `libsuyu` 链接一次。
2. **不复用受限路径**：镜像位于 `nativeLibraryDir`（`jniLibs.useLegacyPackaging = true` 已保证
   解压到文件系统），这正是当前后端进程能够被 exec 的同一类路径；不触碰 app 数据目录的 W^X。
3. **不需要新的 Android 组件**：没有 `Service`、没有新的 `AndroidManifest.xml` 条目、没有
   Binder 接口，UI 侧的 Kotlin 只多了一句 `SUYU_NATIVE_LIB_DIR` 环境变量导出。
4. **生命周期天然正确**：GPU 进程是核心进程的子进程，`PR_SET_PDEATHSIG` 一条链路即可保证
   「UI 被杀 → 核心进程被杀 → GPU 进程被杀」，不会留下孤儿进程（见 §6.3）。
5. **调试/取证路径不变**：`libpreload.so`（`LD_PRELOAD`）、`LD_LIBRARY_PATH`、adrenotools 的
   环境变量都由 `execve` 的 envp 继承，GPU 进程与核心进程看到相同的运行时环境。

#### 呈现（Surface / ANativeWindow）归属决策

结论：**`SurfaceView` 永远留在 UI 进程，GPU 进程不接触 `Surface`；跨进程只传 `AHardwareBuffer`。**

原因与做法：

1. 公开 NDK 没有把 `ANativeWindow` 序列化到另一进程的 API；`Surface` 只能通过 Binder 传给
   同进程（或 Java 层）。因此「把 Surface 交给 GPU 进程」在 native 层没有干净实现。
2. 本项目现有的 Android 呈现链路本来就是跨进程的：
   UI 进程持有 `SurfaceHolder` → 核心进程创建 `AImageReader`（`BackendWindow`）→ Vulkan 渲染到
   它的 `ANativeWindow` → `AHardwareBuffer_sendHandleToUnixSocket(buffer, hardwareBufferFd)` →
   UI 进程 `Bitmap.wrapHardwareBuffer` + `lockHardwareCanvas` 显示。
   D13 把链路的前半段整体搬进 GPU 进程，**后半段（fd → UI）完全复用**：
   - 核心进程在 `jni/main.cpp` 里创建的 `hardwareBufferFd` 是一个 `socketpair` 的写端，UI 进程
     已经在该 fd 上等待 `AHardwareBuffer` 句柄；
   - 该 fd 本来就没有 `FD_CLOEXEC`，GPU 进程通过 exec 继承它，命令行只传 fd 号；
   - GPU 进程用同样的 `AImageReader` 配置（`AIMAGE_FORMAT_RGBA_8888` +
     `GPU_SAMPLED_IMAGE|GPU_FRAMEBUFFER`）渲染，每帧把 `AHardwareBuffer` 直接写给 UI。
   于是 **Kotlin/UI 侧一行不用改**，也不需要给 gfx_ipc 增加「呈现」方法。
3. 尺寸：核心进程把 `emu_window.GetFramebufferLayout()` 的宽高通过 `--gfx-surface-width/height`
   传给 GPU 进程，GPU 进程的 `AImageReader` 与后端 surface 同尺寸，避免缩放失真。

副作用与限制（已记录在 §11）：
- GPU 进程使用系统 Vulkan loader（`dlopen("libvulkan.so")`）。adrenotools 自定义驱动需要
  核心进程的驱动配置（Kotlin → 核心进程的 protobuf 通道），D13 未转发，因此**自定义驱动在
  分进程模式下暂不生效**，使用系统驱动。
- GPU 进程的 `Settings::values` 是默认值（与 Windows 现状一致），分辨率倍数等 P5 设置传输仍未实现。

---

## 4. 共享内存与描述符传递对照表

| 项目 | Windows | Linux | macOS | Android |
| --- | --- | --- | --- | --- |
| guest arena 分配 | `CreateFileMapping2`（`SEC_COMMIT`） | `memfd_create("HostMemory", 0)` | `mkstemp` + `unlink` | `ASharedMemory_create("HostMemory", size)` + `memset(0)` |
| 导出句柄的表示 | `HANDLE` → `void*` | fd → `void*`（值转指针） | 同 Linux | 同 Linux |
| 传递方式 | `HANDLE_FLAG_INHERIT` + `bInheritHandles` | exec 继承（清 `FD_CLOEXEC`） | 同 Linux | exec 继承（清 `FD_CLOEXEC`） |
| 命令行编码 | 十进制 `HANDLE`（u64） | 十进制 fd | 十进制 fd | 十进制 fd |
| 接收方导入 | `MapViewOfFile3`（`InitAdopted`） | `mmap(MAP_SHARED)` | 同 Linux | `mmap(MAP_SHARED)` |
| 所有权 | 成功即接管，析构 `CloseHandle` | 成功即接管，析构 `close` | 同 Linux | 同 Linux |
| 失败语义 | 不关闭，仍归 channel/调用方 | 同左 | 同左 | 同左 |
| 运行时后备 | 命名管道 + `DuplicateHandle`（`Channel::SendHandle`） | `SCM_RIGHTS`（`PosixChannel`） | `SCM_RIGHTS` | `SCM_RIGHTS` |

补充：
- v1 采用 **exec 继承**而不是 `SendHandle`，因为 `suyu_gfx` 在连接 channel **之前**就需要
  guest arena 来构造 `DeviceMemory`（见 `main.cpp` 步骤 1-2）。`SendHandle` 路径已经实现并有
  回环测试（`gfx_ipc_echo_*`），留给「运行中换 arena / 传 surface fd」这类后续需求。
- `FD_CLOEXEC` 的处理只发生在**子进程内、exec 之前**（`fcntl(fd, F_SETFD, 0)`），父进程的标志
  不受影响；这样不存在「清标志 → fork 之间被别的线程继承」的窗口。
- Android 的 `ASharedMemory_create` 返回的 fd 在 AOSP 上带 `CLOEXEC`，所以上表中的「清标志」
  是必需的，不是防御性代码。

---

## 5. 进程角色与命令行契约

`SUYU_GFX_PROCESS=1` 时：

```
suyu_gfx --gfx-channel <name> --gfx-backing <decimal> --gfx-backing-size <bytes>
         --gfx-virtual-size <bytes> --gfx-log-file <path>
         [--gfx-surface-fd <fd> --gfx-surface-width <w> --gfx-surface-height <h>]   # Android
         [--window]                                                                 # Windows P6
```

- `--gfx-channel`：`[A-Za-z0-9_.-]{1,64}`，Windows 是命名管道名，POSIX 是抽象/文件系统
  `AF_UNIX` 路径（Linux/Android 抽象 namespace，macOS `/tmp/`）。
- `--gfx-backing`：Windows 是 HANDLE、POSIX 是 fd 的十进制值；`0` 保留为「无 backing，自建
  arena」的冒烟路径。
- `--gfx-surface-fd/-width/-height`：仅 Android 使用；其他平台解析后忽略并告警。
- `--gfx-log-file`：GPU 进程自己的日志文件（绝不复用后端的 `suyu_log.txt`，否则 FileBackend 的
  `*.old.txt` 轮转会破坏后端日志）。

Android 侧额外：`SUYU_GFX_CHILD=1`（环境变量，由 `execve` 的 envp 注入）把 `libsuyu.so` 的
`main()` 分流到 `SuyuGfx::Run()`。

运行时开关：

- 桌面/Android：`SUYU_GFX_PROCESS=1`（只接受精确的 `"1"`）。
- Android 额外支持 `debug.suyu.gfx_process=1`（系统属性），因为 app 进程没有 shell 环境；
  可用 `adb shell setprop debug.suyu.gfx_process 1` 后重启应用。

---

## 6. 生命周期

### 6.1 拉起时序

1. 后端导出 guest arena（`ExportBacking`），校验可共享。
2. 解析 gfx 可执行文件路径（Windows/POSIX 同目录；Android `$SUYU_NATIVE_LIB_DIR/libsuyu.so`）。
3. 生成唯一 channel 名（`suyu_gfx_<pid>_<序号>`）。
4. 准备日志路径与 stdout 归档。
5. spawn，记录子进程 pid/handle。
6. `VideoCore::CreateRemoteGPU()` 作为客户端重试连接约 10 s。
7. 成功 → 代理接管 GPU；失败 → 先回收子进程，再回退进程内 GPU（`CreateGpuBackend`）。

### 6.2 监控

Qt 侧 `GMainWindow::StartGfxProcessWatchdog()` 每 500 ms 调
`Core::System::IsGfxChildProcessAlive()`：

- Windows：`WaitForSingleObject(handle, 0) == WAIT_TIMEOUT`
- POSIX：`waitpid(pid, WNOHANG) == 0`
- 已回收/未启用 → `false`

这取代了原先的 Toolhelp32 快照 + `szExeFile == L"suyu_gfx.exe"` 判定，因此监控本身是平台中性的，
也顺带修掉了「同机另一个 suyu 实例的 gfx 子进程被误认」的问题。只有远程 GPU 真正生效时才会启动
看门狗（`IsRemoteGpu()`），所以单进程模式不受影响。

### 6.3 收尾与「同死」

- 正常关机：`ShutdownMainProcess()` 先销毁代理（发送 method 0、关闭 channel），再调
  `GfxChildProcess::Shutdown()`：等待 3 s，超时强杀（Windows `TerminateProcess` / POSIX `SIGKILL`）。
- 后端崩溃/被杀：
  - Linux/Android：子进程在 exec 前 `prctl(PR_SET_PDEATHSIG, SIGTERM)`（Android 的
    `jni/main.cpp::main` 还会再设一次 `SIGKILL` 版本），父进程消失即被内核杀死；
  - macOS 没有 PDEATHSIG，但子进程会在 `Receive()` 收到 EOF（父进程所有 fd 关闭）后自行退出；
    另有一条 3 s 的父进程侧兜底只在正常关机时可用，因此 macOS 崩溃场景依赖 EOF。
- UI 进程被杀（Android）：UI 是核心进程的父进程，核心进程在 `main()` 首行设置了
  `PR_SET_PDEATHSIG(SIGKILL)`；GPU 进程又是核心进程的子进程，同一条链传递下去。

### 6.4 fork 安全性

`fork()` 之后、`execve()` 之前只允许 async-signal-safe 调用。实现里 argv/envp/路径字符串全部在
父进程构造，子进程只做 `dup2` / `fcntl` / `prctl` / `execve` / `_exit`。Vulkan 线程、日志线程
在父进程里仍然存在，但它们不会被子进程复制（fork 只复制调用线程），exec 会立刻替换地址空间。

---

## 7. 日志与崩溃取证

| 项目 | Windows | POSIX（Linux/macOS） | Android |
| --- | --- | --- | --- |
| GPU 进程日志 | `<log dir>/suyu_gfx_log.txt`（`--gfx-log-file`） | 同左 | 同左 |
| stdout/stderr 归档 | `CREATE_ALWAYS` 可继承句柄 → `STARTF_USESTDHANDLES` | `O_TRUNC` + `dup2(1/2)` | 同 POSIX |
| stdin | `NUL` | `/dev/null` | 同 POSIX |
| 崩溃处理器 | SEH + VEH + terminate + SIGABRT（D6，保留） | 未安装（依赖系统 core dump / 退出码） | 未安装（依赖 tombstoned） |
| 进程关联 | 日志中打印 pid | 同左 | 同左（pid 可与 `adb shell dumpsys activity` / tombstone 对齐） |
| 退出码 | `0` 正常、`2` 用法、`3` 传输、`4` backing、`5` 窗口 | 同左 | 同左 |

GPU 进程的日志文件是独立的：`Common::Log` 的 `FileBackend` 会把已存在的日志轮转为 `*.old.txt`
再截断，如果两个进程写同一个文件，后启动的会破坏先启动者的日志。`--gfx-log-file` 用绝对路径，
避免两端解析出不同的 user 目录。

Android 的 native crash 由平台 tombstoned 记录（`/data/tombstones`，需 root 或 `adb bugreport`），
D13 不重复造轮子；`suyu_gfx_log.txt` 与 stdout 归档提供崩溃前的最后上下文，pid 提供与 tombstone
的对应关系。Windows 的 D6 崩溃取证（`dbghelp`）保持原样，只在 `suyu_gfx` 目标链接，不进
`video_core`。

---

## 8. 构建接入

| 目标 | Windows | Linux/macOS | Android |
| --- | --- | --- | --- |
| `gfx_ipc` | 静态库 | 静态库 | 静态库 |
| `gfx_ipc_echo_server/client` | 构建 | 构建 | **不构建**（桌面回环验证工具） |
| `suyu_gfx_core` | 静态库 | 静态库 | 静态库 |
| `suyu_gfx`（可执行） | 构建 | 构建 | **不构建**（`libsuyu` 以 gfx 角色重执行） |
| `suyu_gfx` 额外链接 | `iphlpapi`、`dbghelp` | — | `android`、`log`、`mediandk` |

- `src/gfx_ipc/CMakeLists.txt` 与 `src/suyu_gfx/CMakeLists.txt` 的 `if (ANDROID) return()` 已移除；
  只有 echo 工具与桌面可执行文件还按平台裁剪。
- `src/android/app/src/main/jni/CMakeLists.txt` 把 `suyu_gfx_core` 链进 `libsuyu`；GPU 角色由
  `main()` 内的环境变量分流，不新增 CMake 可执行目标，也不新增 Gradle 任务。
- Android 既有的 protobuf IPC（`suyu_ipc.proto` / ProtoGen / `Backend.kt`）**零改动**：D13 没有
  新增 `BackendMethod`/`FrontendMethod`，也没有改 `android_protocol.h` 的帧格式。GPU 进程复用
  `hardwareBufferFd` 这一既有专用通道，所以 UI 侧不需要为新进程增加任何 fd 监听。
- Qt 约束：`suyu_gfx` / `suyu_gfx_core` 从不链接 Qt 或 `frontend_common` 的 Qt 部分；Android 的
  `libsuyu` 也不含 Qt（UI 在 Kotlin），因此该约束在 Android 上自然成立。

### 8.1 首次 Android 构建暴露的两处既有问题（D13 一并修复）

把 `gfx_ipc` / `suyu_gfx` 放进 Android 构建后，有两个此前从未以 clang 编译过的文件直接报错。
两处都与线协议/行为无关，但不在 Android 上修掉就过不了编译门禁：

1. `src/gfx_ipc/channel.cpp`：`if constexpr (sizeof(std::size_t) < sizeof(u64))` 内部对
   `u64 > SIZE_MAX` 的比较在 64 位 clang 下恒假，`-Werror=type-limits` 报
   `-Wtautological-type-limit-compare`。改为模板辅助函数 `FitsSizeType<SizeType>()`：条件依赖
   模板参数，64 位时该分支不被实例化，32 位时仍执行检查。线协议与行为不变。
2. `src/core/hle/service/nvdrv/nvdrv.cpp`：`EnsureRemoteEvent()` 是 `[[nodiscard]]`，
   `CtrlEventRegister` 只取它的副作用（创建 KEvent、补发已锁存的信号），clang 的
   `-Werror=unused-result` 把忽略返回值当错误。改为 `void(EnsureRemoteEvent(...))` 显式丢弃，
   与文件里其它「只为副作用调用」的写法一致。

这两处都是「文件在 Android 目标下第一次编译」时暴露的，属于 D13 的平台构建门禁收益，不影响
Windows/Linux 的行为。


---

## 9. 运行时开关语义（不变）

- `SUYU_GFX_PROCESS` 未设置 / 空 / `0`：单进程，行为与 D12 完全一致（Qt/SDL 窗口照常）。
- `=1`：尝试分进程；任一步失败都回退进程内 GPU，并在日志中说明原因。
- 其他值：忽略并告警，不启用。
- `SUYU_GFX_WINDOW=1`：Windows 下等价 `--window`（历史桥接，保留）；其他平台忽略。
- `SUYU_GFX_RENDERER=null|vulkan`：GPU 进程的渲染器覆盖，所有平台一致。

---

## 10. 验证

### 10.1 Windows（必须，已执行）

```
cmd /c C:\Users\fanwenjie\WorkBuddy\2026-12-01-08-57-54\_build_suyu.bat
cd /e/suyu-build/bin && SUYU_GFX_PROCESS=1 SUYU_GFX_WINDOW=1 timeout 45 \
  ./suyu.exe "E:/suyu-data/0100ACB0187C0000 RichMan11 (US) 1.0.0(v0) (1).nsp"
```

判据：跑满 45 s、`Critical=0`、`PC=0=0`、无未实现命中；单进程 15 s 冒烟无回归。
结果见 §10.4。

### 10.2 Android（必须：编译通过）

```
cd src/android
./gradlew :app:assembleMainlineDebug --console=plain
```

`assembleMainlineDebug` 是 arm64-v8a 的 debug 变体（本工程 `abiFilters` 只声明了 arm64-v8a；
x86_64 的 chromeOS flavor 没有随工程维护的预编译依赖，不在验收范围）。要求：`gfx_ipc` /
`suyu_gfx_core` 在 NDK 目标下编译通过，`libsuyu.so` 链接通过，且 GPU 角色入口与 surface-fd
访问器都在产物里（本次已用 `llvm-nm` 核对 `SuyuGfx::Run` 与 `suyu_android_gfx_surface_fd`）。
本机无模拟器/真机（`adb devices` 为空），运行时验证列为待办。

### 10.3 Linux / macOS（本机无法运行，待 CI）

要求代码只走 POSIX 标准路径，条件编译边界清晰：

- `#ifdef _WIN32`：Win32 专属（窗口、SEH、命名管道、可继承句柄）。
- `#elif defined(__ANDROID__)`：Android 专属（`ASharedMemory`、`AImageReader`、角色切换、系统属性）。
- `#else`：Linux/macOS 共享的 POSIX 路径。

CI 需覆盖：Linux 构建 + `suyu_gfx` 双进程冒烟（`SUYU_GFX_PROCESS=1` + 取消 45 s 的 `--window`）；
macOS 构建 + 同样的冒烟（无 PDEATHSIG，重点验证父进程退出后子进程经 EOF 退出）。

### 10.4 结果记录

| 项目 | 结果 |
| --- | --- |
| Windows 全量编译（`suyu` + `suyu_gfx`） | **通过**（`_build_suyu.bat`，0 error） |
| Windows 双进程 45 s | **通过**：跑满 45 s（`timeout` 退出码 124）；`suyu_log.txt` 与 `suyu_gfx_log.txt` 均 `Critical=0`、`PC=0` 命中 0、`UNIMPLEMENTED` 命中 0；`suyu_gfx_stdout.log` 出现 `SUYU_GFX STARTUP` → `WINDOW mode=win32` → `BACKING mode=imported` → `GPU READY backend=vulkan`；退出后无残留 `suyu_gfx.exe`。唯一一条 `HW.GPU <Error> ... the gfx process stopped answering ioctl` 出现在 44 s 左右，是 D12 §6.2 记录的收尾边界（`timeout` 终止后端时子进程随之退出），不属于运行期错误。 |
| Windows 单进程 15 s 冒烟 | **通过**：跑满 15 s（退出码 124）、`Critical=0`/`Error=0`/`PC=0`=0、`suyu_gfx_log.txt` 未被触碰（确认没有拉起子进程） |
| Android `assembleMainlineDebug` | **通过**：`BUILD SUCCESSFUL`；`suyu_gfx_core` 的 `main.cpp` / `nvdrv_server.cpp` 在 arm64-v8a 下编译并链接进 `libsuyu.so`，`llvm-nm` 核对 `SuyuGfx::Run(int, char**)` 与 `suyu_android_gfx_surface_fd` 均在产物中 |
| Android 真机运行 | **未验证**（`adb devices` 为空，无模拟器/真机） |
| Linux / macOS 构建与运行 | **未验证**（本机无 POSIX 工具链；WSL VHD 缺失），待 CI |


---

## 11. 遗留项与待验证清单

1. **Android 真机验证**（优先）：
   - `adb shell setprop debug.suyu.gfx_process 1`，启动游戏，确认 `suyu_gfx_log.txt` 出现
     `SUYU_GFX WINDOW mode=ahardwarebuffer` 与 `SUYU_GFX GPU READY`；
   - `adb shell ps -A | grep suyu` 应看到两个进程（核心 + gfx）；
   - 退出应用后确认 gfx 进程随核心进程消失（PDEATHSIG）；
   - 检查 GPU 进程的 `--gfx-backing` fd 在 `ASharedMemory` 上是 `MAP_SHARED` 映射（日志
     `SUYU_GFX BACKING mode=imported`）。
2. **自定义 Vulkan 驱动**（adrenotools）未转发到 GPU 进程：需要把核心进程的驱动路径
   （hook dir / driver dir / driver name）作为命令行参数或设置传输带过去。当前使用系统驱动。
3. **设置传输（P5）**：GPU 进程仍用 `Settings::values` 默认值；分辨率倍数、精度、vsync 等
   尚未从后端同步。Windows 现状相同，属于既有遗留。
4. **X11 / Wayland 呈现**：`--window` 仍只实现 Win32；Linux/macOS 的 GPU 进程是 headless。
   若需要桌面窗口，建议在 `src/suyu_gfx/window.h` 增加 SDL3 或 X11 实现，而不是把窗口留在
   后端进程（后端没有 renderer）。
5. **macOS 崩溃场景**：没有 PDEATHSIG，依赖 channel EOF；建议 CI 加一条「SIGKILL 父进程 →
   1 s 内子进程消失」的用例。
6. **Android 的 `fork` 时机**：GPU 进程在游戏启动时拉起，此时后端已有 Vulkan/输入/日志线程；
   fork 前后只调用 async-signal-safe 函数（见 §6.4）。若未来在子进程里增加 `dlopen`/`malloc`，
   必须改成 `posix_spawn` + 外部 PDEATHSIG 方案。
7. **多实例**：channel 名包含 `pid` 与自增序号，同一设备上的两个 suyu 实例互不冲突。
8. **Android 旋转 / 尺寸变化**：GPU 进程的 `AImageReader` 尺寸在启动时由
   `--gfx-surface-width/height` 固定；后端 `EmuWindow_Android::OnSurfaceChanged` 之后没有把新尺寸
   转发给 GPU 进程（需要一条新的控制方法或共享状态字段）。v1 在旋转后需要重启游戏。这是
   Android 呈现链路唯一的已知功能缺口，优先级高于桌面端遗留项。
9. **`suyu_gfx` 崩溃取证与 Windows 对齐**：POSIX 侧目前只依赖系统 core/tombstone；如果需要
   与 D6 等价的栈回溯，需要引入 `backtrace()`/`libunwind`（Android 需 `unwindstack`），D13 未做。

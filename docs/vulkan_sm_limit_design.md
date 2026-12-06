# Vulkan 算力限流设计

> **状态**：B0 调研（§1～§4）、B1 测量（§5）、B2 选方案（§6）、B3 实现（§7）、B4 真机矩阵（§8）。低限额（≤ 30）不准，原因与可选做法见 §8.7，等决策。
> **前提**：Vulkan 显存限额（`how_to_develop_vulkan_implicit_layer.md`，下称“显存设计”）已实现；该文 §1.3 把算力限流列为非目标，本文接着做这一块。
> **目标**：Vulkan 进程的 GPU 占用和 CUDA 走**同一个令牌桶、同一套控制器**（delta v16.1，`sm_delta_validation.md` §12），
> 硬限、软限两种模式都能用，不另写一套控制逻辑。同容器 Blender + CUDA 时（显存设计里的 Q-23 现象），CUDA 不再替 Vulkan 承担占用。

## 1. 现有 CUDA 限流链路（代码事实）

| 环节 | 位置 | 与 CUDA 的关系 |
|---|---|---|
| 启动 | `cuInit`、`cuGetProcAddress` 等入口调 `pthread_once(&g_init_set, initialization)` | **依赖 CUDA**：只有 CUDA 入口会触发 |
| 设备规模 | `init_device_cuda_cores()`：`cuDeviceGetCount`、`cuDeviceGet`、`cuDeviceGetAttribute`（SM 数、每 SM 最大线程数），`g_total_cuda_cores[host] = max_threads_per_sm × sm_count × FACTOR`；同时用 `_nvmlDeviceGetHandleByIndex` 填 `nvml_devices[host]` | **依赖 CUDA**（取规模、按 CUDA 序号遍历） |
| 控制器参数 | `sm_controller_init()`：读环境变量（`CUDA_SM_SHARED_BUCKET` 等）到 `g_dynamic_config` | 不依赖 CUDA |
| 共享区 | `map_sm_node_region()`（loader.c）、`open_sm_node_lock()`；布局 v5 已不存 `total_cuda_cores`，与设备规模无关 | 不依赖 CUDA |
| watcher | `balance_batches()` → `active_utilization_notifier()` → `utilization_watcher(batch_t *)`，batch 按 **CUDA 设备序号**区间划分 | 循环体内没有 CUDA 调用；只用 CUDA 序号换 host 序号（`get_host_device_index_by_cuda_device`）和打日志 |
| 采样 | `get_used_gpu_utilization(arg, cuda_index, host_index, nvml_dev)` → 外部 watcher 或本地 NVML 进程利用率，按 cgroup 归属求和 | 本地路径里 `get_gpu_process_from_local_nvml_driver` 再用一次 `cuda_index` 换 host 序号，其余只用 NVML |
| 控制器 | `delta()` → `sm_delta_est_control_avg()`（纯函数，`include/sm_delta.h`），补桶 `change_token()`，软限/独占/bypass 判定都在 watcher 内 | 不依赖 CUDA |
| 消费 | `rate_limiter(tokens, host_index)`：读 `get_device_flag(host, core_limit)`，CAS 扣桶；桶 < 0 时置 throttled 标志、`nanosleep(TIME_TICK)` 后重试；扣减本身允许把桶扣成负数 | 不依赖 CUDA |
| GAP 节流 | `gap_begin()` / `gap_end()`：空闲 > 200 ms 后的第一次 launch 用 cuEvent 计时并补睡 | **依赖 CUDA**（cuEvent） |
| fork | `child_after_fork()`：重置 `g_init_set`、关采样锁 fd、清采样所有权；共享桶映射跨 fork 保留 | 子进程下一次 CUDA 入口重新起 watcher |

Vulkan 层这边（T8 096b39c）：

- `layer_CreateInstance` 先调 `load_necessary_data()`（读配置、加载 NVML 库），实例建成后调 `init_devices_mapping()`（NVML 初始化与“NVML 序号 ↔ 配置槽”映射）。这条路径已经过第四轮 P0 验证：没有 libcuda 也能走通。
- 物理设备按 UUID 映射到配置槽：`vgpu_vk_physdev_host_index()`（physdev.c，内部用 `get_host_device_index_by_uuid`）。
- 设备级函数由 `layer_GetDeviceProcAddr` 的 `device_route()` 决定拦不拦；当前只拦显存相关的 5 个函数，`vkQueueSubmit` 直接交给下一层。
- 关闭开关：`VGPU_VULKAN_DISABLE=1` 时层只转发，不做任何限额。

## 2. B0 的四个问题

### 2.1 纯 Vulkan 进程能否挂上 sm_node、起 watcher、补桶

**现在不能。** watcher、补桶、共享区映射都只在 `initialization()` 里，而它的第一步就是 `cuInit`，第二步按 CUDA 设备序号取规模。纯 Vulkan 进程不调任何 CUDA 入口，桶永远不会被补；没有 libcuda 的纯图形容器（第四轮 P0）连 `cuInit` 都没有。这和 P0 是同一类问题：**限流前提不能建立在 CUDA 之上**。

**最小改动**：把 `initialization()` 拆成两层。

1. **CUDA 层**（原样保留）：`cuInit` + `init_device_cuda_cores()`，得到 CUDA 设备对应的 host 序号、NVML 句柄和 `g_total_cuda_cores`。
2. **按 host 序号挂接**（新增，CUDA 与 Vulkan 共用）：`sm_attach_host(host_index, total_cores, nvml_dev)`。
   - 进程内只做一次：`sm_controller_init()`、共享区映射、采样锁（用一把互斥锁加“已尝试”标志，保证无论 CUDA 还是 Vulkan 先到，`g_sm_node` 在任何 watcher 启动前就已定下，且一个进程只映射一次）。
   - 每个 host 序号只起一个 watcher：用 `g_sm_watched[host]` 的 CAS 认领。同一进程里 CUDA 和 Vulkan 都用到同一张卡时，不会出现两个控制器同时补同一个桶。
   - watcher 的 batch 从“CUDA 序号区间”改成“host 序号列表”。`get_used_gpu_utilization` 改为直接传 host 序号，不再用 CUDA 序号反查。CUDA 路径算出的列表和原来逐项相同，行为不变。
3. **Vulkan 侧的规模来源**：`VK_NV_shader_sm_builtins` 的 `shaderSMCount × shaderWarpsPerSM × 32`。在 Turing 上应等于 CUDA 的 68 × 1024，B1 实测核对。扩展不存在时，这张卡不限流并打一条 WARNING，不猜。NVML 的 `nvmlDeviceGetNumGpuCores` 数的是 CUDA core（68 × 64），口径不同，不用它。
   - 为什么要和 CUDA 一致：桶和控制器状态在共享区里，同容器的 CUDA 进程和 Vulkan 进程补同一个桶。`g_total_cuda_cores` 决定种子、爬升步长、紧急下限等以“池”为基准的常量，两边不一致时，同一个桶会被两套常量轮流补。
4. **挂接时机**：`vkCreateDevice` 成功、并且这台设备的物理卡受管（host 序号 ≥ 0）、该卡配置了 `core_limit` 时挂接，不等第一次提交。
5. **fork**：`child_after_fork()` 清 `g_sm_watched` 和“已尝试映射”标志（采样锁 fd 已经在那里关了）。子进程下一次提交（或 CUDA 入口）时重新挂接；共享桶映射跨 fork 保留，与 CUDA 现状相同。

这些改动在 `cuda_hook.c` 内部。CUDA 单独运行时只多一次 CAS 认领，watcher 遍历的设备集合、补桶、控制器都不变，B3 用仿真战役和棘轮测试与 main 逐格对照。

### 2.2 挂钩点与并发

- **挂钩**：`vkQueueSubmit`、`vkQueueSubmit2`、`vkQueueSubmit2KHR`。
  - `vkQueueBindSparse` 只做内存绑定，没有着色器工作，不挂。
  - `vkQueuePresentKHR` 的合成或拷贝由驱动或窗口系统完成，工作量小且不归应用的命令缓冲区，先不挂；B1 记录 present 与 submit 的比例，确认它可以忽略。
- **从队列找设备**：VkQueue 和它所属的 VkDevice 共用加载器的分发表，第一个字（`vgpu_vk_dispatch_key`）相同。设备登记项加一个 `key` 字段，提交时按 key 找设备，再取它的 host 序号。登记表查找是“加锁、拷出、解锁”，**等令牌时不持有层的任何锁**。
- **多队列、多线程**：`rate_limiter` 对桶只做 CAS，本来就是多线程、多进程安全的。Vulkan 规定同一个队列的提交由应用自己串行，我们在提交前睡眠只挡住这一个线程的这个队列，不影响其他队列和其他线程。
- **顺序**：先等令牌、扣费，再调下一层的 `vkQueueSubmit`。与 CUDA 的“先 `rate_limiter` 再发 launch”一致。
- **限流开启时才拦**：`device_route()` 只在设备挂接成功时返回我们的提交函数，否则返回下一层的函数（见 2.4）。

### 2.3 一次提交 = 一个“超长 kernel”：透支补扣能否直接复用

**能，前提是扣费数额本身合理。** 依据（`sm_delta_validation.md` §12.1、§12.2、§12.13）：

- `rate_limiter` 只在桶已经为负时才等，扣减可以把桶扣成负数。一次几十毫秒的提交照样放行，代价记在桶上。
- v16.1 的补给下限是 `-max(100 拍 share, 上限)`，透支会结转，不再像 v15 那样在补给时清零。所以单次扣费超过一拍 share 的提交，不会每拍都放一次（v15 的“长 kernel 约 17% 下限”就是这么来的）。
- §12.13 的防卡死规则（没有有效样本但有提交被挡时，照常跑控制器、读数按 0、走冷启动爬升）在 watcher 侧，对 Vulkan 同样生效：被挡的提交不上 GPU、不出样本这种情况已经覆盖。

**复用不了的部分**：CUDA 的扣费在 launch 时就能算出来（网格 × 线程块），Vulkan 的提交里有多少 GPU 工作，提交时不知道。“扣多少”是 B2 要用数据回答的问题。另外，GAP 节流依赖 cuEvent，不能用于 Vulkan，B3 不移植。空闲后的第一次提交照常走令牌桶，由透支补扣兜底。

### 2.4 关闭方式与零开销

- **Vulkan 门控关闭**（`VGPU_VULKAN_DISABLE=1`，或层没有加载）：层只转发。`device_route()` 不返回提交钩子，不挂接、不起 watcher。
- **没有核心限额**：挂接条件里有 `core_limit`，不满足时 `device_route()` 返回下一层的 `vkQueueSubmit*`。应用直接调驱动，每次提交零额外开销，与 CUDA 的“`rate_limiter` 先查 `core_limit`”同一口径，而且更省，连这一次判断都没有。
- **环境开关与 CUDA 一致**：不新增算力相关的环境变量。核心限额、软硬模式、`CUDA_SM_SHARED_BUCKET`、控制器调参都沿用 CUDA 的配置来源（`vgpu.config` 与 `sm_controller_init()` 读的环境变量）。
- `core_limit` 在运行中由 Go 侧改写（`ModifyDevice`，目前没有调用方）时，已建的设备保持建设备时的选择，新建的设备按新值。这是已知限制，现在没有调用方，不处理。

## 3. 复用与新增

**直接复用（不改语义）**

- 消费：`rate_limiter()`、`sm_bucket_of()`、`sm_throttled_of()`、`sm_waiting_for_tokens()`。
- 控制器：`delta()`、`sm_delta_est_control_avg()` 及 `include/sm_delta.h` 全部纯函数、`change_token()`、`drain_backlog()`、`delta_mark_refill()`。
- watcher 循环体：采样所有权（`sm_sampling_claim`、`sm_publish_sample`、`sm_load_published_sample`）、独占判定、软限 burst 与硬限 bypass、§12.13 防卡死。
- 采样：`get_used_gpu_utilization()` 及外部 watcher、本地 NVML 两条路径（cgroup 归属已经覆盖 Vulkan 进程，Q-23 实测）。
- 共享区与参数：`map_sm_node_region()`、`open_sm_node_lock()`、`sm_controller_init()`、`shared_regions_check_identity()`。
- Vulkan 层：`vgpu_vk_physdev_host_index()`、设备登记表、`load_necessary_data()` / `init_devices_mapping()` 的初始化顺序。

**需要改（CUDA 路径行为不变）**

- `initialization()`：拆出共用的 `sm_attach_host()`；CUDA 设备逐个经它挂接。
- `utilization_watcher()` / `balance_batches()` / `batch_t`：按 host 序号列表遍历。
- `get_used_gpu_utilization()` / `get_gpu_process_from_local_nvml_driver()`：参数从 CUDA 序号改为 host 序号。
- `child_after_fork()`：多清两个标志。

**Vulkan 侧新增**

- `vgpu_vk_sm_attach(VkPhysicalDevice)`：取 `VK_NV_shader_sm_builtins` 规模，调 `sm_attach_host()`。
- `vgpu_vk_QueueSubmit` / `vgpu_vk_QueueSubmit2`：按 key 找设备 → 算扣费 → `rate_limiter` 的对外包装 → 下一层。
- 设备登记项加 `key`、`host_index`、`sm_limited`、`next_queue_submit*`；`device_route()` 按 `sm_limited` 决定是否返回提交钩子。
- 扣费估计（B2 定方案）。

`rate_limiter` 等函数是 `cuda_hook.c` 里的 static 函数。对 Vulkan 侧只导出一个隐藏可见性的包装 `vgpu_sm_charge(host_index, tokens)` 和 `sm_attach_host()`，不导出公开符号，`check-exports` 不变。

## 4. 对 P0（无 libcuda）的约束

- 挂接链路上不出现任何 `cu*` 调用，也不依赖 `cuda_library_entry` 已加载：规模来自 Vulkan，NVML 句柄来自 `init_devices_mapping()` 已建立的“host 序号 → NVML 序号”映射（`get_nvml_device_index_by_host_index` + `_nvmlDeviceGetHandleByIndex`）。
- 共享区路径走 `session_path()`（远程会话也一样），`check-session-paths` 照常校验。
- B3 的红测试里有一条：在没有 libcuda 的命名空间里（复用 `p0ns.sh` 的做法），纯 Vulkan 负载在限额 20 下能被限住。

## 5. B1 真机测量（2026-12-06）

**环境**：RTX 2080 Ti（Turing，68 SM），驱动 595.84（开源内核模块），loader 1.3.275，Vulkan 1.4.329，第一张卡，宿主机。
**工具**（`library/test/vulkan/probes/`，都不进 CMake）：

| 工具 | 作用 |
|---|---|
| `vk_sm_probe.c` | 计算着色器负载，每个调用做 ITERS 次相互依赖的 FMA；每次提交前后打时间戳查询，逐秒输出提交次数和每次提交的 GPU 时间 |
| `nvml_util_sampler.c` | 每 10 ms 查一次 `nvmlDeviceGetProcessUtilization`（回看 1.5 s，按进程去重），打印每个新样本的数值、样本时间、看到时的延迟，另外每秒打一次整卡利用率 |
| `vk_count_layer.c` | 只计数的显式层：每秒的 `vkQueueSubmit*` 次数、批次数、命令缓冲区数、present 次数。给不能改代码的第三方应用（Blender、vkcube）用 |
| `cuda_spin_load.cu` | 混合场景的 CUDA 侧：连续发约 5 ms 的空转 kernel，报每秒完成数 |
| `run_b1.sh` | 驱动全部测量，原始数据在日志目录的 `20261206-r5/b1/` |

### 5.1 设备规模

`VK_NV_shader_sm_builtins`：`shaderSMCount = 68`、`shaderWarpsPerSM = 32`，68 × 32 × 32 = 69632，与 CUDA 的 68 SM × 1024 线程**完全一致**。

### 5.2 NVML 对 Vulkan 进程的采样

- 单进程满载（每次提交 3.7 ms）连续 15 s：进程样本每 **1004～1009 ms** 刷新一次。样本在时间戳之后 **3～10 ms** 就能查到（偶尔一次约 400 ms）。读数 99，时间戳测得的忙碌比例 99.5%。
- 第一个样本只覆盖进程启动后的部分周期，读数偏低（22～70），控制器本来就按样本时间戳配对，不受影响。

### 5.3 每次提交的 GPU 时间与 NVML 读数（探针，每格 12 s，3 次）

| 每次提交 | 节奏 | 提交/s | 时间戳忙碌 % | NVML 读数 | 读数 − 忙碌 | 读数/每秒提交 |
|---|---|---|---|---|---|---|
| 0.38 ms | 满载（2 个在途） | 2505～2511 | 94.8～95.0 | 97.6～97.7 | +2.7～+2.8 | 0.0389～0.0390 |
| 0.37 ms | 约半载（DEPTH=1，提交间隔一个提交的时长） | 1140～1142 | 41.8～41.9 | 42.8 | +0.9～+1.0 | 0.0375～0.0376 |
| 3.78 ms | 满载 | 263 | 99.4～99.5 | 99.0 | −0.4～−0.5 | 0.376～0.377 |
| 3.63 ms | 约半载 | 131 | 47.5～47.7 | 47.1～47.4 | −0.3～−0.4 | 0.360～0.361 |
| 37.9 ms | 满载 | 26.3～26.4 | 99.9 | 99.0 | −0.9 | 3.750～3.764 |
| 36.8 ms | 约半载 | 13.6～13.7 | 50.2～50.4 | 49.5～50.0 | −0.4～−0.7 | 3.61～3.68 |

- 从 0.04 ms 到 37 ms，**Vulkan 进程的 NVML 读数与时间戳测得的忙碌比例相差 −0.9～+2.8 点**，可以直接当“这个进程用了多少”。
- 逐秒的“忙碌/提交次数”变异系数 ≤ 0.003（负载固定时）。
- **切换**（前 10 s 每次提交 0.38 ms，后 10 s 37 ms，及反向，各 3 次）：每秒提交次数在切换那一秒从约 2500 跳到 27（或反向）。NVML 读数始终 97～99，只有切换后的第一个样本混了两段。所以“每次提交折合多少利用率”在切换后的**下一个样本（约 1 s）**就能更新到新值。

### 5.4 第三方应用（计数层 + 采样器，3 次）

| 应用 | 提交/s | 每次提交的命令缓冲区 | present/s | NVML 读数 | 读数/提交（单样本） | 3 个样本窗口 | 5 个样本窗口 |
|---|---|---|---|---|---|---|---|
| vkcube，Xvfb，IMMEDIATE | 1832～1930 | 1.0 | 与提交相同 | 38.5～40.9 | 0.021～0.022，cv 0.008～0.04 | cv 0.003～0.008 | cv 0.002～0.004 |
| vkcube，Xvfb，FIFO | 1811～1929 | 1.0 | 与提交相同 | 38.8～40.8 | 0.021～0.022，cv 0.006～0.024 | | |
| Blender 4.5 EEVEE，`--gpu-backend vulkan`，后台渲染默认场景 | 161～170 | 1.0 | 0 | 25.9～26.4 | 0.158～0.164，cv 0.18～0.23 | cv 0.05～0.07 | cv 0.04～0.05 |

- vkcube 在 Xvfb 上没有垂直同步，FIFO 和 IMMEDIATE 一样快。15 s 里读数从 46 慢慢降到 36，提交次数同比例下降，比值不变。
- Blender 40 s 渲完 87～90 帧，约每帧 55 次提交。单样本的比值抖动大，主要是“计数的那一秒”和“NVML 样本的那一秒”对不齐，加上帧内提交成串；按 3 个样本（约 3 s）的总和算，cv 降到 0.05～0.07。
- present 在 vkcube 里与提交一一对应。它只是交换链操作，不带应用的命令缓冲区，不单独计费，对应的 GPU 工作已包含在提交里。

### 5.5 Q-23 场景的基线（同会话 Blender + CUDA，宿主机模式，第一张卡）

`cuda_spin_load` 单独跑 20 s，再与正在渲染的 Blender 同时跑 20 s。日志目录 `20261206-r5/b1/`（第一组，3 次）和 `b1q/`（修正采样器后，2 次）。

| 限额 | CUDA 单独（kernel/s） | 与 Blender 同时：CUDA | Blender 帧数（40 s 内） | 读数：Blender / CUDA / 两者之和 / 整卡 |
|---|---|---|---|---|
| 不限 | 235～237 | 207～212 | 49～50 | 62～64 / 86～90 / 约 150 / 93 |
| 50 | 118～119 | **50～75** | 58～61 | 35～45 / 45～47 / 80～92 / 43～50 |

- 限额 50 时，CUDA 从单独受限的 118～119 降到 50～75。原因与第四轮相同：控制器把 Blender 的读数算进容器总和，Vulkan 自己不受限，只能压 CUDA。这台机器比第四轮那台（124.8 → 24.7）轻一些，但现象相同。
- **读数之和大于整卡读数**：不限时两进程之和约 150，整卡只有 93。对照实验 CUDA + CUDA（两个 `cuda_spin_load` 同时跑，不加载库）：各 89 / 70～72，整卡 100，两进程合计 304 kernel/s，比单独的 233 还多。两边的 kernel 确实在同时执行，NVML 的进程利用率记的是“这个进程有工作在 GPU 上的时间”，同时执行时互相重叠。这是 main 现有的口径（控制器限的是容器内各进程读数之和），多进程容器本来就这样，不是 Vulkan 带来的，已登记 Q-31 只记录。B4 第 3 组同时报“读数之和”（控制器限的量）和整卡读数。
- 第一组 Q 数据的逐进程读数作废：当时采样器把查询游标推到最新样本，同一周期里样本时间稍早的另一个进程被滤掉了。修正后重测了 Q（`b1q/`）；单进程的 5.2～5.4 不受影响。

## 6. B2 方案选择

**结论：采用 (a) 按进程用 NVML 标定。** 不改 `sm_node` 布局、不改控制器算法、不改 CUDA 路径的行为，按启动提示词直接进入 B3。

### 6.1 方案

Vulkan 进程每次提交扣的令牌：

```
tokens = c × k
c = 本进程在最近约 3 个 NVML 样本里的读数之和 × 样本周期 ÷ 同期的提交次数     （每次提交折合多少“利用率点 × 毫秒”）
k = share ÷ 目标 ÷ 补给周期（100 ms）                                         （容器当前每“利用率点 × 毫秒”值多少令牌）
```

- **c**：由本进程自己算。watcher 线程每次补给周期检查一次，有新样本才更新（这张卡约 1 s 一次）。本进程的样本用现有的 `device_pid_is_self()` 从 `nvmlDeviceGetProcessUtilization` 的结果里认出来（内存记账已经在用它），提交次数是进程内的原子计数。不需要别的进程帮忙，所以不动共享区。
- **k**：`share` 和 `up_limit` 已经发布在共享区（`sm_ctl_publish`），任何进程都能读；不共享桶时读本进程自己的。目标在硬限时是 `hard_core`，软限时是 `up_limit`，与控制器每个周期用的同一个值。
- **为什么这样能收敛**：
  - 纯 Vulkan 容器里，控制器看到的消耗 C = Σ扣费 = 读数 × k，于是估计 share' = C·u/m = k·u = share：k 本身不动，桶按 share 补。每次提交按 c × k 扣，能放行的提交数 = share ÷ (c × k)，正好让读数落在目标上。与 k 的绝对值无关。
  - 和 CUDA 混合时，Vulkan 的令牌按容器当前的“每点多少令牌”折算，两边在控制器眼里是同一种货币，估计收敛到 CUDA 的 k。控制器原样把“容器读数之和”限到目标。
- **复用**：扣费走 `rate_limiter()`，透支结转、桶为负时等待、throttled 标志、§12.13 防卡死都原样生效。
- **启动**：第一个自身样本到来之前 c = 0，提交只在桶为负时等（CUDA 的透支同样挡它），最多约 1～2 s 不受 Vulkan 自身扣费约束。B4 测它的影响。

### 6.2 被否定的方案

| 方案 | 否定理由 |
|---|---|
| (b) 往提交里插时间戳查询，测实际 GPU 时间 | 要改应用的命令流（追加命令缓冲区或批次，涉及队列族能力、查询池生命周期、与应用自己的同步交织），侵入大。B1 证明 NVML 进程读数与时间戳只差 1～3 点，(a) 的精度已经够用 |
| 每次提交扣固定少量令牌 | 上游实测无效（显存设计 §1.3）。B1 也说明原因：每次提交的 GPU 时间在 0.04～37 ms 之间（相差 1000 倍），vkcube 0.2 ms、Blender 1.6 ms |
| 解析命令缓冲区估算成本 | 上游已否定；dispatch/draw 的成本取决于着色器，层看不到 |
| 上游 #461：按实测利用率在 `vkQueueSubmit` 前加延迟 | 是 Vulkan 进程自己的一套独立控制回路，不进令牌桶，与目标“和 CUDA 同一个桶、同一套控制器”不符：同容器 CUDA 与 Vulkan 各自按自己的回路限，合计会超过限额（Q-23 的反面），软限、独占判断也要再写一遍 |
| 不按进程、按容器整体读数折算 | 容器读数里混着 CUDA 进程的占用，Vulkan 进程分不出哪部分是自己的；而且容器读数本来就是控制器的输入，再用它反推扣费会形成循环 |

### 6.3 已知局限（B4 实测）

- c 的更新滞后一个 NVML 样本周期（这张卡约 1 s）。每次提交的成本突变（5.3 的切换）时，约 1～2 s 内扣费偏小或偏大。
- 多进程同时在 GPU 上时，每个进程的读数都偏高（5.5，Q-31），Vulkan 的 c 也随之偏高。这与控制器对 CUDA 进程的口径一致，不另做处理。
- fork 出来的子进程：Vulkan 对象不能跨 fork 使用。子进程的 watcher 状态清零，下一次 CUDA 入口或新建设备时重新挂接。

## 7. B3 实现

两步，各自先红后绿（`feat/vulkan-sm-limit`）。

**第一步：纯 Vulkan 进程挂上限流器**

- `initialization()` 里进程级的部分（控制器参数、共享桶、采样锁）拆成 `sm_shared_setup()`。CUDA 与 Vulkan 谁先到谁做，只做一次；fork 后的子进程重新做一次。
- 新增 `vgpu_sm_attach_host(host, sm_count, threads_per_sm)`：
  - 设好 NVML 句柄与规模（与 `init_device_cuda_cores()` 同样的值）；
  - 起一个只看这一张卡的 watcher，线程名 `watch_bt_vk<host>`。
- watcher 动一张卡的状态前先用 CAS 认领。同一进程里 CUDA 与 Vulkan 都用到这张卡时，只有一个控制器。采样函数改为直接接收 host 序号。
- 层的 `vkCreateDevice` 对设备用到的、配置了核心限额的卡调用它，规模取自 `VK_NV_shader_sm_builtins`。没有核心限额时连扩展都不查。
- 验证：
  - `test_vk_sm`：调用条件与规模；
  - `run_sm_attach.sh`：真机上有 watcher、有 sm_node、控制器跑过；不限或关层时都没有；没有 libcuda 时同样成立。红 6 处 → 绿 0。

**第二步：提交计费**

- 层在受限设备上挂 `vkQueueSubmit`、`vkQueueSubmit2`、`vkQueueSubmit2KHR`：
  - 用队列与设备共用的分发键找到设备，登记项拷贝出来再用，等待时不持锁；
  - 经 `vgpu_sm_vk_submit()`（即 `rate_limiter()`）扣费后再提交。
- 别的设备，应用拿到的是下一层自己的函数，零开销。
- 扣费的纯函数在 `include/sm_vk_charge.h`：
  - `sm_vk_cost_sample()`：每个样本的读数 × 样本周期 ÷ 期间提交次数，最近 3 个样本合计。第一个样本、间隔超过 2.5 s 的样本、计数倒退的样本都只重定基线。
  - `sm_vk_tokens()`：成本 × share ÷（目标 × 100 ms）。没有 share 时按“整个池一个周期买 100 点”定价，原因见下。
  - `sm_vk_query_since()`：自身样本从上一个已计入的样本起查。
- watcher 每个周期为本进程刷新一次价格（不管是不是补给的赢家），约每半个样本周期查一次自身样本，用现有的 `device_pid_is_self()` 认出自己。
- 实现中真机发现、各自补了红测试的两个问题：
  1. **零 share 不动点**：纯 Vulkan 进程在拿到自身样本前扣费为 0，控制器的第一个估计于是为 0，按 share 定价就永远免费（硬 30 读数 99）。改为没有 share 时按池定价，控制器随即有了消耗可估。
  2. **查询窗口混样本**：固定回看 1.5 s 时，NVML 把新样本和上一个已计入的样本平均，同一个样本先读 59 后读 99。改为从上一个样本起查。

**与 main 对照**

- `sm_delta.h`、`delta_sim.h` 与所有 `test_delta_*` 和 main 逐字相同，两边编出的战役二进制逐字节相同。
- 9 个仿真战役 / 棘轮测试的输出数值全部相同，唯一差别是“并列最差格”报的卡名，同一个二进制重跑也会变。
- 真机第 2 组见 §8.2。

## 8. B4 真机矩阵（RTX 2080 Ti × 2，驱动 595.84，2026-12-06）

方法：

- 纯 Vulkan 负载是 `vk_sm_probe`（每次提交 3.7 ms，两个在途，不限时 266 次/s、读数 99），CUDA 负载是 `cuda_spin_load`（5 ms 空转 kernel，不限时 237 个/s）。
- 读数取进程自己的 NVML 样本，从第一个样本起 8 s 之后开始平均；吞吐份额 = 受限时每秒完成数 ÷ 不限时。
- 每格 3 次。驱动脚本 `run_b4.sh`，原始数据在日志目录的 `20261206-r5/b4/`。

### 8.1 第 1 组：Vulkan 单独

| 限额 | 硬限读数 | 硬限吞吐份额 | 软限读数（硬 = L/2，软 = L，独占） | 软限吞吐份额 |
|---|---|---|---|---|
| 20 | **31.3～34.5** | 9～13 | **29.8～32.2** | 10～13 |
| 50 | 49.6～51.0 | 51.6～52.2 | 49.8～50.6 | 51.5～52.3 |
| 80 | 79.8～80.6 | 80.4～80.6 | 80.1～80.9 | 80.9～81.5 |

- 50、80：误差 0.3～0.5 点，与 CUDA 单独（§8.2，0.1～0.4 点）相当，好于 v16.1 真机记录的约 2 点。
- 20：读数偏高 10～15 点，见 §8.7。
- Blender（EEVEE 默认场景）不限时只用到 27%，限额 50 下帧数（30 s 内 65～66 帧）与读数都不变：没到限额就不受限，正确。

### 8.2 第 2 组：CUDA 单独，与 main 对照

| 格 | 读数 main | 读数本分支 | 读数误差 main / 本分支 | 吞吐份额 main | 吞吐份额本分支 |
|---|---|---|---|---|---|
| 硬 20 | 20.1～20.2 | 19.9～20.2 | 0.11 / 0.09 | 15.5～15.6 | 15.5 |
| 硬 50 | 50.1～50.2 | 49.9～50.1 | 0.16 / 0.09 | 52.3～52.4 | 52.1～52.4 |
| 硬 80 | 80.2～80.4 | 80.3～80.6 | 0.28 / 0.44 | 81.8～81.9 | 82.0～82.1 |
| 软 20 | 20.0～20.2 | 20.0～20.2 | 0.14 / 0.10 | 15.5 | 15.3～15.5 |
| 软 50 | 50.1～50.4 | 50.1～50.3 | 0.28 / 0.20 | 52.4～52.5 | 52.4～52.6 |
| 软 80 | 80.2～80.3 | 80.1～80.3 | 0.25 / 0.22 | 81.8～82.1 | 81.9～82.2 |

所有格子的差别都在 0.2 点以内（硬 80 读数误差差 0.16），**没有一格变差**。

### 8.3 第 3 组：同容器 Blender + CUDA，限额 50（Q-23 场景）

| 模式 | CUDA（kernel/s） | 读数：Blender / CUDA / 之和 / 整卡 |
|---|---|---|
| B 之前（§5.5） | 50～75 | 35～45 / 45～47 / 80～92 / 43～50 |
| 硬 50 | **106～107** | 22～28 / 42～46 / 68～73 / **48.4～49.1** |
| 软 25 / 50 | **99～107** | 29～37 / 30～45 / 68～80 / **45～48** |

- **Q-23 原样复测**（B1 的 `run_b1.sh` Q 部分，Blender 也预加载库，与第四轮和 §5.5 同一个脚本；最终代码 8c86f7f，3 次）：
  - 限额 50 时，CUDA 从单独的 118～121 变为同时跑时的 **89～108** kernel/s（B 之前同一台机器 50～75，第四轮 24.7）；
  - 整卡读数 42～50；
  - Blender 在 40 s 窗口内渲 33～35 帧（B 之前 58～61 帧：那时 Blender 不受限，压的是 CUDA）。
  - 另做对照，2 次：Blender 预加载库与只作为层加载，CUDA 分别为 103 / 103 与 99 / 101 kernel/s，没有差别。
- CUDA 单独受限时是 124 kernel/s。B 之后同时跑时 CUDA 保住了 80～86%，B 之前只有 42～63%：CUDA 不再替 Vulkan 承担占用。
- 整卡读数落在限额上。两进程读数之和大于整卡（Q-31，同时执行时进程读数重叠）。
- Blender 的读数（22～37）与它单独时（27）相当，没有被饿死。

### 8.4 第 4 组：同卡两个容器（会话模式，各自一个 sm_node 和进程列表）

| 组合 | 读数 |
|---|---|
| Vulkan 20 + Vulkan 50 | 34～43 / 41～51 |
| Vulkan 30 + CUDA 50 | 44～50 / 53～64（CUDA 113～147 kernel/s） |

- 限额 50 的 Vulkan 容器各自受限。20、30 的 Vulkan 容器偏高，原因同 §8.7。
- CUDA 50 的容器在 Vulkan 邻居旁也偏高。对照：邻居换成不加载库、自己限速到约 35% 的 Vulkan 进程，CUDA 50 的容器用 main 的库读数是 72～79，用本分支是 75～84（Q-33）。这是 main 既有的跨容器行为，不是 B 引入的。

### 8.5 第 5 组：两张卡，一个容器，卡 0 限 20、卡 1 限 60

卡 1：58.8～59.8；卡 0：25～32（§8.7）。两张卡的桶和控制器互不影响。

### 8.6 第 6 组：稳定性（30 分钟 × 3）

同一个容器，硬限 50：Blender 循环渲染默认场景，同时 vkcube 在 Xvfb 上以 IMMEDIATE 模式跑，各 30 分钟。代码是审查修复之前的 7209f56；审查修复对宿主机模式下的这两个负载没有影响。

| 次 | Blender 帧数 | 帧时间 p50 / p95 / p99 / 最大（s） | Blender 每秒提交 p1 / p50 | vkcube 每秒提交 p1 / p50 / 最小 | 整卡读数 |
|---|---|---|---|---|---|
| 1 | 2215 | 0.35 / 1.63 / 2.36 / 2.75 | 19 / 86 | 101 / 628 / 64 | 35.3 |
| 2 | 1683 | 0.70 / 1.64 / 2.04 / 2.61 | 24 / 63 | 120 / 349 / 93 | 31.2 |
| 3 | 1670 | 0.61 / 1.81 / 2.63 / 3.17 | 19 / 62 | 93 / 326 / 43 | 31.8 |

- 3 次都正常结束：Blender 退出码 0，vkcube 被 timeout 结束（124）。
- 两个应用都没有出现某一秒提交数为 0 的情况，没有卡死。
- 日志里没有 `VK_ERROR_DEVICE_LOST`、段错误、中止或看门狗超时。唯一的 ERROR 是用环境变量给配置时 main 既有的两条“memory oversold/ratio failed”。
- 整卡读数 31～35，低于 50：两个进程读数之和约 49～55，控制器限的是之和，而同时执行时进程读数相互重叠（Q-31）。

### 8.7 低限额偏高（Q-32，等决策）

| | 硬 20 读数 | 自身样本（17 s 内） | 每次提交 GPU 时间 | 性能状态 |
|---|---|---|---|---|
| CUDA 硬 20 | 20.0 | 每秒 1 个 | 不变（5 ms） | P2，1350 MHz |
| Vulkan 不加载库，自己限速到约 20% 占空比 | （约 35% 忙碌） | 2～8 s 一个 | 3.7 → 8.6 ms | P5，705 MHz |
| Vulkan 不加载库，约 33% 占空比 | 38 | 每秒 1 个 | 4.9 ms | P0，1365 MHz |
| Vulkan 硬 20（修游标前） | 31～35 | 4～11 个 | 3.7 → 13 ms | P8/P5，450～780 MHz |
| Vulkan 硬 20（修游标后） | 28～30 | 4～9 个 | | |

原因（不加载库也能复现前两条，数据在 `20261206-r5/diag20`、`low`）：

1. 图形上下文在低占空比下被驱动降到 P5/P8，同样的工作耗时翻倍到三倍。CUDA 上下文保持 P2。
2. 降频状态下 NVML 的进程样本时有时无，2～13 s 才一个。
3. 控制器 §12.13 的规则“有提交被挡且 2 s 无新样本 → 估计清零、读数按 0、冷启动爬升”把这种间断当成空闲，share 每秒涨约 2.6 倍。这条规则对 CUDA 是对的，对降频中的图形上下文不对。
4. 间断期间自身成本估计更新不了，真实成本在降频中翻倍。

只改 Vulkan 路径能做的（查询游标）已经做了，硬 20 从 31～35 降到 28～30。剩下的要改控制器（3），或者加没有依据的启发式（4），登记 Q-32 等决策：

- (a) 控制器在容器里有 Vulkan 提交方时不把样本间断当空闲。需要在 sm_node 加标志，布局 + 1；
- (b) 只在 Vulkan 侧，自身样本间断期间上调成本；
- (c) 接受，写进用户文档：GeForce 上 Vulkan 核心限额低于约 40% 时读数偏高、吞吐只有限额的一半左右，建议 Vulkan 负载的限额不低于 50。


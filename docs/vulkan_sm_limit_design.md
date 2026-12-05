# Vulkan 算力限流设计

> **状态**：B0 设计短文（代码调研结论）。B1 真机测量、B2 方案选择的结果按进度补进本文对应章节。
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

## 5. B1 测量计划

| 负载 | 来源 | 记录 |
|---|---|---|
| 计算型：一次提交 N 个 dispatch、每个 dispatch 做 K 次循环，N、K 可调 | 新探针 `vk_sm_probe.c`（着色器用测试机上的 glslangValidator 编译成 SPIR-V 并嵌进源码） | 每秒提交次数；用时间戳查询测每次提交的 GPU 时间；NVML 进程利用率 |
| 图形：无窗口 vkcube | 测试机已装 vulkan-tools | 每秒提交次数（经层计数）、NVML 进程利用率 |
| Blender EEVEE 渲染 | `/root/r5/blender` | 同上，外加场景切换前后的比值 |
| Q-23 基线 | Blender + CUDA 同容器，不限与限额 50 | 各自吞吐（显存设计已有一组：CUDA 不限 212.9，限 50 时 124.8 → 24.7 kernel/s） |

此外测：
- 这张卡上 Vulkan 进程的 NVML 进程利用率采样周期与延迟。
- `VK_NV_shader_sm_builtins` 的数值是否等于 CUDA 的规模。
- “利用率 / 提交次数”在帧内、帧间、场景切换时是否稳定。

提交次数从层里数：测量版本只计数、不限流，不提交进分支。

## 6. B2 候选方案（待 B1 数据）

- **(a) 按进程用 NVML 标定**：每个 Vulkan 进程记自己的提交次数，按自己的 NVML 利用率和容器当前“每 1 点利用率多少令牌”（控制器估计）换算出每次提交扣多少令牌，平滑更新。
- **(b) 时间戳查询测实际 GPU 时间**：准，但要往应用的提交里插命令，侵入大。
- **(c) 其他有数据支撑的方案。**

已被上游实测否定，不重复：每次提交扣固定的少量令牌；解析命令缓冲区估算成本。

**需要拍板的情况**：要改 `sm_node` 布局（版本号按 main 当前 + 1）、改控制器算法、或改 CUDA 路径的行为。本文 2.1 的拆分只是重构，CUDA 路径的设备集合、调用顺序和数值都不变，不算改行为；B3 用对照实验证明。

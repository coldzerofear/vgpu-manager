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
- **从队列找设备**：VkQueue 和它所属的 VkDevice 共用加载器的分发表，第一个字（`vgpu_vk_dispatch_key`）相同。提交按 key 取登记项，其中保留组成员顺序到已附着 host 序号的映射。登记表查找是“加锁、拷出、解锁”，**等令牌时不持有层的任何锁**。
- **多成员组**：仅对执行 command buffer 的已附着成员收费，同一队列调用中每张卡扣一次。`vkQueueSubmit` 用 `VkDeviceGroupSubmitInfo` 的 mask，未提供时使用成员 0；`vkQueueSubmit2` 及 KHR 别名用 `VkCommandBufferSubmitInfo::deviceMask`，0 表示全部成员。信号量操作不计为 GPU 命令缓冲区工作。单成员组沿用原来的调用粒度。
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
- **开关与 CUDA 一致，走 `vgpu.config`**：核心限额、软硬模式、`CUDA_SM_SHARED_BUCKET`、控制器调参都沿用 CUDA 的配置来源（`vgpu.config` 与 `sm_controller_init()` 读的环境变量）。Vulkan 层本身要不要限显存、限算力，见第 11 节（原先“层加载即限显存、有核心限额即限算力”的做法已改为两个开关，B 合入准备阶段）。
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
- 设备登记项保存 `key`、`sm_member_mask`、`sm_hosts` 和下层 submit 函数；`device_route()` 在至少一个成员已附着时返回提交钩子。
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

> **Q-36 提示**：这一节的 CUDA 钩子来自测试机上 `/etc/vgpu-manager/driver/libvgpu-control.so` 指向的 A 部分 final4 构建，不是 `LD_PRELOAD` 指定的 main（见 §9.5）。CUDA launch 路径上 final4 与 main 没有差别（B 之前的 Vulkan 不受限），所以作为“B 之前”的参照仍有参考价值，但不是严格的 main 数据。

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
- **Q-36（§9.5）：第一次跑的 B4（`b4/`、`final_b2/`、`q23cmp/`）里，所有经 CUDA runtime 的负载用的是测试机上另一个构建（A 部分 final4）的 CUDA 钩子，不是被测构建的。** 下面标“无效（Q-36）”的表保留作记录，不作为证据；用正确的链接在最终头（35392b6）上重跑的数据放在它们前面，目录 `20261206-r5/qfinal/`（第 1～3 组 `g123`，第 4、5 组 `g45`，Q-23 复测 `q23`，混合进程 `mixed`，第 6 组帧时间 `g6b`）。纯 Vulkan 的格（第 1、6 组）不受影响，重跑值与旧值一致。

### 8.1 第 1 组：Vulkan 单独

最终头（35392b6）、链接正确的重跑，3 次（`qfinal/g123`）：

| 限额 | 硬限读数 | 硬限吞吐份额 | 软限读数 | 软限吞吐份额 |
|---|---|---|---|---|
| 20 | **32.2**（30.2～34.4） | 10.9 | **29.4**（29.0～29.8） | 10.2 |
| 50 | 50.8（50.6～50.9） | 53.0 | 50.3（49.3～51.0） | 52.3 |
| 80 | 80.6（80.1～81.2） | 81.6 | 80.7（79.9～81.9） | 81.5 |

Blender 限额 50（30 s）：不限与硬 50 都是 65.3 帧、读数 26.7。以下是第一次的数据，与重跑一致：

| 限额 | 硬限读数 | 硬限吞吐份额 | 软限读数（硬 = L/2，软 = L，独占） | 软限吞吐份额 |
|---|---|---|---|---|
| 20 | **31.3～34.5** | 9～13 | **29.8～32.2** | 10～13 |
| 50 | 49.6～51.0 | 51.6～52.2 | 49.8～50.6 | 51.5～52.3 |
| 80 | 79.8～80.6 | 80.4～80.6 | 80.1～80.9 | 80.9～81.5 |

- 50、80：误差 0.3～0.5 点，与 CUDA 单独（§8.2，0.1～0.4 点）相当，好于 v16.1 真机记录的约 2 点。
- 20：读数偏高 10～15 点，见 §8.7。
- Blender（EEVEE 默认场景）不限时只用到 27%，限额 50 下帧数（30 s 内 65～66 帧）与读数都不变：没到限额就不受限，正确。

### 8.2 第 2 组：CUDA 单独，与 main 对照

**最终头（35392b6）、每个构建运行前把 `/etc/vgpu-manager/driver/libvgpu-control.so` 指向它自己，3 次**（`qfinal/g123`，不限时 237.2 kernel/s）：

| 格 | 读数 main | 读数本分支 | 读数误差 main / 本分支 | 吞吐份额 main | 吞吐份额本分支 |
|---|---|---|---|---|---|
| 硬 20 | 20.2 | 20.1 | 0.17 / 0.14 | 15.7 | 15.4 |
| 硬 50 | 50.2 | 50.2 | 0.18 / 0.16 | 52.3 | 52.1 |
| 硬 80 | 80.1 | 80.4 | 0.17 / 0.36 | 81.6 | 81.9 |
| 软 20 | 20.2 | 20.1 | 0.20 / 0.14 | 15.5 | 15.5 |
| 软 50 | 50.2 | 50.2 | 0.19 / 0.22 | 52.3 | 52.3 |
| 软 80 | 80.4 | 80.3 | 0.36 / 0.29 | 81.8 | 82.1 |

没有一格比 main 差超过 1 点（读数误差之差最大 0.19，吞吐份额误差之差最大 0.24）。

**无效（Q-36）——第一次的表：两列用的是同一套 CUDA 钩子，“逐格相同”不构成对照。**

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

**最终头、链接正确的重跑**（`qfinal/g123` 第 3 组，3 次；Q-23 原样复测 `qfinal/q23`，3 次，CUDA 单独 122～125 kernel/s）：

| 测法 | CUDA（kernel/s） | Blender | 读数：Blender / CUDA / 之和 / 整卡 |
|---|---|---|---|
| 第 3 组 硬 50 | 105.7（103.8～106.9） | 46 帧 | 30.8 / 45.1 / 75.9 / 48.3 |
| 第 3 组 软 25 / 50 | 104.3（103.1～105.7） | 44 帧 | 32.9 / 41.0 / 73.9 / 47.9 |
| Q-23 原样（`run_b1.sh` Q，限 50） | **79～90**（89.6、79.1、85.6） | 31～34 帧（40 s） | 28～42 / 17～43 / — / 38～43 |

- Q-23 原样复测的 CUDA 是 79～90 kernel/s，约为单独受限（122～125）的 64～73%。B 之前（§5.5）是 50～75，第四轮是 24.7。**比第一次报的 89～108 低；比 B 之前好，但幅度没有第一次报的那么大。** 第 3 组（105）与 Q-23 原样（79～90）两种写法的 CUDA 数值不同，原因没有查；两种写法的结论都是 CUDA 不再被压到 B 之前的水平，但都低于单独受限的 122～125。
- 整卡读数 38～48，没有超过限额；Blender 没有被饿死。

**无效（Q-36）——第一次的数据，CUDA 钩子来自另一个构建：**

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

**最终头、链接正确的重跑，3 次**（`qfinal/g45r3`；单次的 `qfinal/g45` 与之同向）：

| 组合 | 容器 1 读数（限额） | 容器 2 读数（限额） | 整卡 |
|---|---|---|---|
| Vulkan 20 + Vulkan 50 | 31.6、27.0、**52.3**（20） | 47.4、51.7、46.6（50） | 52.7～55.7 |
| Vulkan 30 + CUDA 50 | 51.6、31.2、54.7（30） | 51.5、56.2、55.9（50；CUDA 131、115、104 kernel/s） | 61.5～66.2 |

- 限额 50 的容器（Vulkan 或 CUDA）在 47～56 之间。
- **低限额的 Vulkan 容器分散很大，有一次 20 的容器读到 52.3、30 的读到 51.6 和 54.7**：与 §8.7 同一类（降频、样本间断、控制器把间断当空闲），邻居同时在 GPU 上时读数还相互重叠（Q-31）。第 4 组当时只记读数；吞吐在 §8.7 的补测里记了：读数 52～68 的几次吞吐没有超过限额，是“读数偏高、吞吐不高”。
- CUDA 50 的容器在整卡 62～66 的情况下读数 51～56，高于限额 2～6 点；对照（邻居是不加载库的 Vulkan 进程）见下面第一次的数据与 Q-33，这是 main 既有的跨容器行为。

**无效（Q-36）——第一次的数据（含 CUDA 的一行的 CUDA 钩子来自另一个构建；Vulkan + Vulkan 一行不受影响）：**

| 组合 | 读数 |
|---|---|
| Vulkan 20 + Vulkan 50 | 34～43 / 41～51 |
| Vulkan 30 + CUDA 50 | 44～50 / 53～64（CUDA 113～147 kernel/s） |

- 限额 50 的 Vulkan 容器各自受限。20、30 的 Vulkan 容器偏高，原因同 §8.7。
- CUDA 50 的容器在 Vulkan 邻居旁也偏高。对照：邻居换成不加载库、自己限速到约 35% 的 Vulkan 进程，CUDA 50 的容器用 main 的库读数是 72～79，用本分支是 75～84（Q-33）。这是 main 既有的跨容器行为，不是 B 引入的。

### 8.5 第 5 组：两张卡，一个容器，卡 0 限 20、卡 1 限 60

最终头、链接正确，3 次（`qfinal/g45r3`）：卡 1：58.7、59.1、59.3；卡 0：33.5、31.4、27.1（§8.7）。两张卡的桶和控制器互不影响。第一次的数据：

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

### 8.6.1 帧时间补测（Blender + vkcube，同容器，不限与硬 50，各 3 次 × 5 分钟）

**第 6 组表里的“帧时间 p50 / p95 / p99 / 最大”是 Blender 的**：取 Blender 自己日志里每帧最后一行 `Fra:N … | Time:MM:SS.ss | Rendering 64 / 64 samples` 的单帧渲染时间。vkcube 没有逐帧时间，第 6 组表里只有它每秒的提交数。

这次给计数层加了 present 间隔（`vk_count_layer.c` 的 `DT` 行，相邻两次 `vkQueuePresentKHR` 的间隔，在 vgpu 层之后，等待算在内），驱动脚本 `run_g6b.sh`，分析 `20261206-r5/q34/analyze_g6b.py`，数据 `20261206-r5/qfinal/g6b`。最终头 35392b6，RTX 2080 Ti，每次 300 s。vkcube 没有垂直同步（IMMEDIATE），不限时约 1200 帧/s，是个“能跑多快跑多快”的负载，不是 60 Hz 的交互应用；表里它的 p99 看的是限额造成的抖动。

| 负载 | 指标 | 不限（3 次合并） | 硬 50（3 次合并） |
|---|---|---|---|
| Blender | 帧数 / 5 分钟 | 640、655、648 | 418、418、383 |
| Blender | 单帧渲染时间 p50 / p95 / p99 / 最大（s） | 0.19 / 0.21 / 0.22 / 0.81 | 0.38 / 0.86 / 1.03 / 1.24 |
| vkcube | 帧间隔 p50 / p99 / p99.9 / 最大（ms） | 0.68 / 2.07 / 4.61 / 17.3 | 0.71 / **32.9** / **72.3** / **904** |
| vkcube | 平均帧率（帧/s） | 1226 | 663 |

- 三次硬 50 的 vkcube p99 分别为 31.1、31.2、51.2 ms，p99.9 为 72 ms；最大值 904 ms 只出现在第一次（153 ms、164 ms 在另两次）。
- 限额让 vkcube 的帧率约减半，中位帧间隔不变（0.71 ms），p99 比不限时大约 16 倍：桶空时提交要等到下一次补给，这是限流的代价；没有卡死：两个应用在所有硬 50 的运行里都没有提交数为 0 的秒，日志里只有 main 既有的两条 memory oversold / ratio 提示。对 60 Hz 的交互应用，31～51 ms 的 p99 会表现为偶发的掉帧；要平滑需要控制器按帧节奏发放，不在这一轮范围内。
- 第 6 组表里 Blender p99 2.0～2.6 s 是 30 分钟里另一个构建（7209f56）上的数据，这次 5 分钟的 p99 是 1.0～1.1 s；不限时 0.22 s。两者没有逐项对齐，不当作同一个测量。

### 8.7 低限额偏高（Q-32，决定：接受并记录，控制器不动）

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

只改 Vulkan 路径能做的（查询游标）已经做了，硬 20 从 31～35 降到 28～30。剩下的偏差来自上面的 1、3，要改控制器才能处理。

**决定（审计与用户拍板，2026-12-06）：接受，控制器不动。**

- **数据写法**：GeForce 上纯图形负载、核心限额低于约 40 时，读数偏高 8～15 点，实际吞吐低于限额。这是实测数据，不是硬性的“最低 50”：限额 20 时吞吐只有不限时的 9～13%。
- **偏差方向是保守的**：偏高的是读数（降频后同样的工作忙碌时间被拉长），容器拿到的算力低于限额，同卡邻居不吃亏。
- **不改控制器的理由**：方案 (a) 要在 sm_node 加标志，布局 v5 → v6，v16 的仿真战役和真机回归要全部重做；收益面只有 GeForce、纯图形、限额 ≤ 30。CUDA 在同一个限额下不受影响（P2 不降频）。
- **方案 (b) 否定**：只在 Vulkan 侧、样本间断期间上调成本，没有依据，调参空间大。
- **后续项（登记在 PROGRESS）**：方案 (a) 的触发条件是集群上的数据中心卡（A10、L40 等）也出现降频导致的样本断档，或者有用户反馈。
- **面向用户的文档**：在 T7（已冻结）里，这一轮不改；B 合入时同步，写成上面的实测数据，不写硬性下限。

### 8.7.1 低限额容器在同卡有邻居时：读数 52～68 是不是多拿了算力（补测，2026-12-06）

第 4 组里限额 20、30 的 Vulkan 容器读到 52～55，补测同时记两个容器各自的读数和吞吐，并与每个容器单独受限时对照。最终头 35392b6、链接正确，每种 3 次，每次 25 s，会话模式两个容器；驱动 `probes/run_g4x.sh`，分析 `20261206-r5/q34/analyze_g4x.py`，数据 `20261206-r5/g4x`。吞吐 = 每秒提交数 ÷ 不限时的 265 次/s（Vulkan，约 98% 忙）或每秒 kernel 数 ÷ 不限时的 237（CUDA）。

| 组合 | Vulkan 容器：读数 / 吞吐占不限时 | CUDA 容器：读数 / 吞吐占不限时 |
|---|---|---|
| Vulkan 20 单独 | 30.5、32.4、29.3 / 12.8、11.0、7.8% | — |
| Vulkan 30 单独 | 34.9、34.3、32.9 / 17.6、18.5、18.4% | — |
| CUDA 50 单独 | — | 50.0、50.2、50.2 / 52.5、52.5、52.4% |
| Vulkan 20 + CUDA 50 | 47.2、**68.0**、26.0 / 12.1、12.1、9.7% | 50.9、52.4、50.6 / 48.0、50.9、47.0% |
| Vulkan 30 + CUDA 50 | **62.6、62.8**、53.6 / 30.9、24.0、17.4% | 56.3、59.1、54.1 / 47.8、43.9、41.8% |

- **Vulkan 20 的容器没有多拿**：有邻居时吞吐 9.7～12.1%，与单独时（7.8～12.8%）相同，远低于限额 20；读数 68.0 那一次的吞吐也只是 12.1%。读数偏高、吞吐不高，与 Q-32 同一类，并且邻居同时在 GPU 上时进程读数相互重叠（Q-31），读数被放大得更多。
- **Vulkan 30 的容器吞吐 17～31%**：单独时 18%（Q-32 的低限额），有邻居时第一次到 30.9%，没有超过限额 30（超出 0.9 点，在重复间的噪声之内）；读数 54～63 同样是被放大的读数。
- **邻居没有被挤占**：CUDA 50 的容器在 Vulkan 20 旁 47～51%（单独 52.5%），在 Vulkan 30 旁 42～48%，约为单独时的 80～96%；整卡两者之和 57～79%，低于限额之和（70、80）。邻居少拿的那几点是控制器按两个容器的读数之和在两者间分配，而不是 Vulkan 容器超过了自己的限额。
- **结论**：是后者，“读数偏高、吞吐不高”，与 Q-32 合并说明，不另登记。含义：低限额的 Vulkan 容器在同卡有邻居时读数会更偏高（可到 50～70），读数不能用来判断它有没有超限，吞吐才可以。


## 9. 同进程 CUDA + Vulkan（Q-34，2026-12-06）

### 9.1 问题与复现（红）

同一个进程既跑 CUDA kernel、又在同一张卡上提交 Vulkan（Isaac Sim、CUDA–Vulkan 互操作渲染）时，Vulkan 的成本 c = 本进程读数 × 周期 ÷ Vulkan 提交数。读数包含这个进程的全部 GPU 工作，CUDA 的占用也被摊到 Vulkan 提交上，而 CUDA 的占用已经由 launch 扣过费：重复计费。

探针 `probes/vk_mixed_probe.c` + `mixed_cuda.cu`：一个线程循环跑约 5 ms 的 CUDA 自旋 kernel（CUDA runtime），另一个线程按节奏提交 Vulkan（每次约 3.9 ms 的计算，DEPTH=1，隔 GAP_US 提交一次；每秒约 2 次和约 40 次两档），记录每次 `vkQueueSubmit` 调用的耗时。限额 50，硬、软各一档，每格 25 s，3 次，RTX 2080 Ti。驱动脚本 `probes/run_q34.sh`，分析 `20261206-r5/q34/analyze_q34.py`，数据 `20261206-r5/q34/red`（ae4df34 的构建）。

| 格 | 提交调用 p50 / p99 / 最大（ms） | CUDA kernel/s | 进程读数 | 整卡读数 |
|---|---|---|---|---|
| 不限，每秒约 2 次 | 0.03 / 0.06 / 0.1 | 248 | 99.0 | 99.9 |
| 不限，每秒约 40 次 | 0.03 / 0.07 / 8.8 | 210 | 99.0 | 99.8 |
| 硬 50，每秒约 2 次 | 0.04 / **1003** / **2471** | 95 | **39.7** | 38.3 |
| 硬 50，每秒约 40 次 | 0.04 / 71 / 142 | 96 | 47.1 | 47.4 |
| 软 50，每秒约 2 次 | 0.04 / 389 / 486 | 98 | **39.7** | 40.0 |
| 软 50，每秒约 40 次 | 0.04 / 74 / 132 | 93 | 46.5 | 46.8 |

低频提交（每秒约 2 次）：提交线程最长被卡 2.5 s（p99 约 1 s），进程读数比限额低 10 点；高频提交时单次等待 70～140 ms，读数低 3 点。方向是保守的（被多扣了），但卡住提交线程比 B 之前更差。

对照：只有 CUDA（同一个探针，每 10 s 一次 Vulkan 提交）硬 50 读数 50.3、软 50.2，CUDA 152 kernel/s；只有 Vulkan（每秒约 30 次）读数 37～38（该节奏下 GPU 占用本来就只有约 38）。

### 9.2 方案：(a′) 动态判定

规则：本进程在某张卡上最近一段时间内有 CUDA launch 扣过费时，同一张卡上的 Vulkan 提交不扣费；否则照常扣。

- **判定函数**：`sm_vk_charge.h` 的 `sm_vk_cuda_covers(state, launched, now_ns)`，纯函数，no-GPU 测试 12 条（红 93e2ceb，绿 55e0d43）。
- **CUDA 侧**：`cuda_rate_limiter()` 包住 `rate_limiter()`，用在所有 CUDA launch 钩子（cuLaunchKernel、Ex、cuLaunch、Grid、协作、graph launch 各变体）上；不放在 `rate_limiter()` 里，因为 Vulkan 提交也调它。launch 返回后（扣过费、睡完之后）对本进程该卡的标志做一次 relaxed 加载，标志是 0 才做一次 relaxed 存储；标志在自己独占的缓存行上，没有锁，不读时钟。Vulkan 提交用 exchange 取走标志。
  - 先设标志再扣费是错的（审查发现）：被空桶挡住、还没付费的 launch 也会放过 Vulkan 一个窗口，Vulkan 为主、只有一个轻量 CUDA 线程的进程会成窗口地逃出限额。35392b6 改为扣费返回之后再设。
- **窗口 2 s**：NVML 样本周期（这张卡约 1 s）的两倍，也小于成本估计的间隔上限（`SM_VK_COST_MAX_GAP_US` 2.5 s）。窗口太短，CUDA 偶发空档会让 Vulkan 提交被按含 CUDA 的读数重复扣；太长，CUDA 停了以后 Vulkan 还免费。窗口从“看到标志的那次提交”算起，不是从 launch 算起（热路径不读时钟）：一次早先的 launch 之后很久才来的提交，最多多免费一个窗口。
- **否定 (a) 静态判定**（进程调用过 cuInit 或加载了 libcuda 就不扣 Vulkan）：只是加载了 CUDA 的渲染进程（import torch）会让 Vulkan 不受限，打击面太宽。
- **否定 (c) 保持现状**：9.1 的数据，提交线程被卡到秒级。
- **后续项 (b) 按残差计费**：Vulkan 成本 = 读数 − 本进程 CUDA 已扣令牌折算的点数。触发条件：集群上 Isaac Sim 的数据显示渲染部分超出限额，或进程内 CUDA 被饿（见 9.4 的基线）。
- 不改 sm_node 布局、控制器算法和 CUDA 的扣费。

### 9.3 CUDA launch 开销（热路径改动）

`probes/cuda_launch_bench.cu`：空 kernel 连续 launch，每个构建 5 轮 × 20 万次，1 线程和 4 线程（各自一个 stream）；`run_launch_bench.sh` 轮换构建顺序，15 次；同一台机器、同样的构建参数（Release，RTX 2080 Ti）。三个构建：main（origin/main）、pre（ae4df34，没有这次改动）、post（55e0d43，有 `cuda_rate_limiter`；之后只调换了设标志与扣费的先后，开销相同）。分析 `20261206-r5/q34/analyze_bench.py`，数据 `20261206-r5/q34/launch_bench2`。

| 线程 | 构建 | 中位数 ns/次 | 最小 – 最大 | 与 main 逐次之差（均值 ± 标准差） |
|---|---|---|---|---|
| 1 | main | 2750 | 2664 – 2816 | — |
| 1 | pre | 2752 | 2679 – 2833 | +5 ± 48 |
| 1 | post | 2735 | 2669 – 2812 | −3 ± 51 |
| 4 | main | 1767 | 1449 – 1875 | — |
| 4 | pre | 1727 | 1321 – 1880 | −53 ± 206 |
| 4 | post | 1778 | 1562 – 1901 | +25 ± 169 |

没有可测的变差：post 与 main 之差在 15 次的噪声之内（1 线程标准差约 50 ns，约 2%）。比较前一次 5 次的试跑（`launch_bench1`）为 +42 ± 44 ns，被这次的 15 次轮换覆盖。这个循环主要是驱动与 GPU 队列的时间（约 2.7 µs），新增的一次加载在其中看不出来。

### 9.4 绿：同样的探针与档位（Q-34 验收）

最终头（35392b6）、链接正确，3 次（`qfinal/mixed`）；对照列是 ae4df34 的红（9.1）。

| 格 | 提交调用 p99 / 最大（ms），红 → 绿 | 进程读数，红 → 绿 | CUDA kernel/s，红 → 绿 |
|---|---|---|---|
| 硬 50，每秒约 2 次 | 1003 / 2471 → **0.06 / 0.1** | 39.7 → **50.3** | 95 → **125** |
| 硬 50，每秒约 40 次 | 71 / 142 → **0.07 / 1.9** | 47.1 → **50.2** | 96 → 95 |
| 软 50，每秒约 2 次 | 389 / 486 → **0.07 / 0.1** | 39.7 → **50.1** | 98 → **124** |
| 软 50，每秒约 40 次 | 74 / 132 → **0.07 / 2.7** | 46.5 → **50.2** | 93 → 92 |

- 验收：不再有秒级提交等待（最大 ≤ 3 ms，其中几毫秒是偶发的调度抖动，不限时的格里也有）；进程读数 50.1～50.3，没有超过限额 + 2。
- 不限时：读数 99.0，CUDA 248 / 210 kernel/s，提交调用 p99 0.06 ms，与红相同。
- CUDA 单独（同一个探针，每 10 s 一次 Vulkan 提交）硬 50 为 151.6 kernel/s、软 148.5，读数 50.1 / 50.4。
- **(b) 按残差计费的基线**：混合进程里 Vulkan 不扣费之后，CUDA 在硬 50 下是 125 kernel/s（Vulkan 每秒约 2 次）和 95（每秒约 40 次），比单独的 152 低 18% 和 37%。进程总读数落在 50，Vulkan 每秒 40 次时它自己占了约 15% 的 GPU，CUDA 拿走余下部分；Vulkan 的占用没有被计入令牌，所以限额由 CUDA 的节流来补足，这正是 (b) 要改进的地方。

### 9.5 测量方法的无效数据（Q-36）

库在启动时 dlopen 自己在 `/etc/vgpu-manager/driver/libvgpu-control.so` 的文件（`loader.c` 的 `init_real_dlsym`），`cuGetProcAddress` / dlsym 取钩子都走这份拷贝的句柄（`resolve_local_hook`）。生产里这个路径和预加载的是同一个文件（容器内 bind mount 的是同一份库，`ld.so.preload` 与 `LD_PRELOAD` 都写这个路径，T7 的层清单的 `library_path` 也要求与它逐字相同），所以只有一份库、一套状态。

测试机上这个路径是一个符号链接，A 部分的 `a3_final*.sh` 把它指向 A 的构建（最后一次 05:46，final4）。B 的所有测量只用 `LD_PRELOAD` 指定被测构建，于是进程里有**两份库**：`LD_PRELOAD` 的被测构建（有自己的 watcher、`g_cuda_launched` 等全局状态），和 final4（经 dlopen）。经 CUDA runtime 取 CUDA 钩子的程序，用的是 final4 的钩子和它那一套状态；`LD_PRELOAD` 的构建只提供被应用直接链接到的导出符号和 Vulkan 层。

影响（逐项见报告“收尾”一节）：B4 第 2、3、4（含 CUDA 的格）、5 组和 Q-23 复测的 CUDA 部分无效；纯 Vulkan 的格、仿真战役不受影响。修正：`probes/driver_link.sh` 的 `vgpu_use_lib` 在每次换构建前把链接指向被测构建，退出时恢复；上面 8.1～8.3、9.4 是用它重跑的数据。

发现过程：混合进程探针里 `cuda_rate_limiter` 的调试输出始终不出现，`dladdr` 显示 `cuLaunchKernel` 的地址在 `/etc/vgpu-manager/driver/` 的那份里。

## 10. 门控

提交前跑 `library/hack/gate.sh <library 目录> <日志>`（约 15～20 分钟，放后台）：`make check`、`check-exports`（Vulkan 层开、关各一遍）、`test-nogpu`、`test-vulkan`、`test-sanitize`，最后 `hack/check_build_warnings.sh` 扫自己的日志。判定：输出 `GATE OK`，PASS 行数 85（B 合入准备加了 test_vk_switch 与一个 mock_chain 用例），没有新增编译告警。

- 编译层：CMake 加了 `-Werror=return-type`（8c86f7f 漏的 `return 0` 就是这类），出现即编译失败。
- 日志层：`check_build_warnings.sh` 对日志里任何 `文件:行:列: warning:`（或 nvcc 的 `文件(行): warning:`）失败，只放行 `hook.h` 里未使用的 `_level_names`。
- 证明有效：临时 worktree 从加了这条检查的提交出发，撤掉 8c86f7f 的 `return 0`，门控 `FAILED`（`control reaches end of non-void function [-Werror=return-type]`，`make check` 之后的各步都因编译失败而失败）；worktree 随即删除，没有留在 B 分支上。
- 门控里的 `test_sm_node_shared [2]`（8 个进程抢选主 900 ms，期望赢得 9～11 次）对机器负载敏感：开发容器负载 25 左右时会出现 8 次而失败，单独跑与负载低时通过。与 B 无关（该文件没有改过），重跑即可。

## 11. 两个开关：Vulkan 显存限额与算力限流（B 合入准备，用户拍板）

### 11.1 做法

层本身是个转发器；它**限什么**由两个字段决定，与 CUDA 的各项开关一样走 `vgpu.config`：

| 字段（`resource_data_t`） | 来源 | 为 1 时 |
| --- | --- | --- |
| `vulkan_memory_limit`（@428） | `VulkanMemoryLimit` 门控 | 显存钩子生效：`vkAllocateMemory` 限额判定、堆大小与预算 |
| `vulkan_core_limit`（@432） | `VulkanCoreLimit` 门控 | `sm_attach_members` 挂接算力限流，submit 钩子生效（还要该卡 `core_limit`） |

- 两个字段为 0（或配置里没有它们）时，层只转发：显存钩子直接放行、不挂接、`device_route()` 返回下一层的 `vkQueueSubmit*`。
- **`VGPU_VULKAN_DISABLE=1` 优先级最高**：两个都不生效。它仍是唯一的按容器开关。
- 库对两个字段**独立判定**（`include/vk_switch.h` 的纯函数 `vgpu_vk_limits(cfg_memory, cfg_core, disable)`）。两个门控在插件里也互相独立，没有依赖，所以“只开算力、不开显存”是合法组合，库里不加“core 依赖 memory”的约束。
- 字段加在 `_meta_reserved[84]` 的开头（`vmem_node` 之后：偏移 428、432），保留区变 76 字节，`devices[]` 仍在 512，总大小和 `CONFIG_LAYOUT_VERSION` 不变（C 的 `_Static_assert` 和 Go 的布局测试都断言了偏移）。字段为 0 即关，不做三态。
- **环境变量回退**：没有挂载 `vgpu.config`（DRA 非 NRI 模式）时库自己构建配置，`VGPU_VULKAN_MEMORY_LIMIT`、`VGPU_VULKAN_CORE_LIMIT` 经 `value_enabled` 解析（`1`/`true`/`TRUE` 为开），写法与 `VMEMORY_NODE_ENABLED`→`vmem_node`、`EXTERNAL_SM_WATCHER_ENABLED`→`sm_watcher` 完全一致（`util.c` 的 `get_vulkan_*_enabled`，`loader.c` 在 `get_vmem_node_enabled` 旁边填 `vgpu_config_init`）。有配置文件时以文件为准。

### 11.2 插件的注入与 enable / disable 的分工

对每个 vGPU 容器（`DISABLE_VGPU_CONTROL` 的容器除外，与之前一样不注入；classic 的四种设备列表策略、DRA 的 CDI 与 NRI 都一样）：

1. 插件启动时**总是**写层清单（不再只在门控开启时写），并**总是**把它只读挂载进容器（路径与 T7 相同）。
2. `vgpu.config` 的两个字段 = 两个门控是否开启（classic；DRA 不挂配置）。
3. 回退环境变量 `VGPU_VULKAN_MEMORY_LIMIT`、`VGPU_VULKAN_CORE_LIMIT`，开 `1`、关 `0`，与 `VMEMORY_NODE_ENABLED` 同一处注入。
4. **任一门控开启**才注入 `VGPU_VULKAN_ENABLE=1`（清单的 `enable_environment`）和 `VK_LOADER_LAYERS_ENABLE`（按名字强制加载）。两个都关时都不注入，loader 不加载层，Vulkan 应用零开销。
5. **插件不注入 `VGPU_VULKAN_DISABLE`**。它是清单的 `disable_environment`，留给用户在 Pod 里自己设，用于按容器关闭。loader 的规则是 disable 优先于 enable，而两者是不同的变量，不存在“插件注入值与 Pod 里同名变量互相覆盖”的问题；如果插件替用户注入 DISABLE，用户反而没有办法在不改插件配置的情况下重新打开某个容器。

为什么清单总是挂载：清单只是“如果要加载，加载哪个库”，要不要加载由 `VGPU_VULKAN_ENABLE` 决定。这样门控状态只影响环境变量和 `vgpu.config`，不影响容器的挂载布局；用户手工在 Pod 里设 `VGPU_VULKAN_ENABLE=1` 时层能加载，但两个字段都为 0，层只转发。

### 11.3 门控

`VulkanMemoryLimit` 与 `VulkanCoreLimit`：Alpha、默认关闭，两个注册表（device-plugin、DRA kubelet-plugin）都有。**互相独立，没有依赖关系。** 两个都只在本地 vGPU 下生效：DRA 要求 `VGPUSupport`；`--plugin-mode=inject` 和 classic 的 `--remote-server` / `--remote-consumer` 里启动即拒绝，报错写法相同。远程路径不带这些变量、不挂清单。

### 11.4 对默认路径的影响（与 T7 的表述不同）

两个门控都关时，vGPU 容器与 main 相比多了：一个只读的清单挂载、`VGPU_VULKAN_MEMORY_LIMIT=0`、`VGPU_VULKAN_CORE_LIMIT=0`；层不会被加载。T7 里“门控关闭时容器规格不变”的说法因此作废。

### 11.5 兼容前提

`git tag --contains 015784d`（T7 头）为空：T7 还没进任何 release，所以不存在“旧插件开了 `VulkanMemoryLimit`、配置里新字段是 0”的存量部署。**本改动必须与 T7 进同一个 release。** 如果将来有只含 T7 的版本发出去，那个版本的插件写的配置里新字段是填充零，层读出来就是“关”，等于那个版本的 Vulkan 显存限额失效；要避免，就别把它们拆开发布。

### 11.6 验证

- no-GPU：`test_vk_switch`（纯函数的 5 种组合——都 0、只显存、只算力、都 1、都 1 + `VGPU_VULKAN_DISABLE=1`——配置来自文件与来自环境变量回退各测；布局偏移）、mock_chain（`test_vk_sm`：core 为 0 时不挂接、不查扩展、`vkGetDeviceProcAddr` 对 `vkQueueSubmit*` 返回下一层的函数；core 单开仍挂接。`test_vk_alloc`：memory 为 0 时不判限额、不裁堆，带对照）。桩服务默认两个字段为 1，原有 Vulkan 测试仍在测限额；e2e 与探针脚本显式设两个环境变量（`e2e/common.sh` 统一导出，`probes/run_*.sh` 逐处加），否则会因为字段为 0 而空转。
- Go：经真实的 `Allocate`（四种设备列表策略）、`newVNumberPlugin`、`newStartupVGPUManager` 的接线测试，四种门控组合分别断言清单挂载、两个字段、两个回退变量、`VGPU_VULKAN_ENABLE`（任一开才有）、不出现 `VGPU_VULKAN_DISABLE`；远程路径不带这些；启动校验的拒绝用例。
- **没有做真机复测**：测试机已回收。改成两个开关之后的 Vulkan 显存与算力行为、DRA 非 NRI 的环境变量回退路径，都放进集群验证清单（`how_to_use_vulkan_workload.md` 第 9 节）。本文第 8～9 节的真机数据是在“层加载即限、核心限额存在即限算力”的版本上测的；两个开关为 1 时的库路径与那个版本相同。

### 11.7 独立审查的结论（合入准备）

不带上下文的审查（Go 与库）没有发现功能缺陷，处理如下：

- 过期的注释（“依赖 VulkanMemoryLimit”“门控开启才写清单”）和 `how_to_develop_vulkan_implicit_layer.md` 里 T7 时期的一条状态：已改。
- `vgpu_vk_limits` 原先把任何非 0 当开，与“为 1 才开”不一致：已改为 `== 1`，加了测试。
- 已知、不改：（a）fork 后 `config_source_moved()` 把 `g_vgpu_config` 置空到重映射完成之间，Vulkan 开关读成 0，这一瞬间层放行（所有读 `g_vgpu_config` 的路径都是这样，需要同时有会话路径变化和并发的 Vulkan 线程）；（b）旧插件写的配置里两个字段是 0，会压过注入的环境变量 `=1`，层只转发——这是“有配置文件以文件为准”的直接结果，也是两个字段必须和 T7 同版本发布的原因（11.5）；（c）环境变量回退只在第一次构建配置时填一次，之后读的是它自己写下的文件，与 `vmem_node` 一致。

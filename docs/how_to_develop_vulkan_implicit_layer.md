# Vulkan 显存限额（Implicit Layer）开发设计

> **状态**：设计定稿待评审，未开发。旧分支 `feat/vulkan` 已废弃，只作参考资料（见附录 A）。
> **范围**：第一期只做 **Vulkan 显存正确限额**。SM 算力限流不在本期范围（见 §1.3、§11）。
> **读者**：负责逐阶段实施的开发者，以及每阶段结束后核对工作汇报的审计者。
> **用法**：按 §8 的阶段顺序实施，每个阶段一个分支、测试先行；每个阶段的汇报要逐条回应该阶段的「验收」和「审计要点」，并把测试数据写回 §9.4。

---

## 目录

1. 背景、目标与非目标
2. 现状盘点
3. 总体设计
4. 硬约束（不变量）
5. 远程 GPU（lupine）模式：边界与"等同增强"的含义
6. 详细设计
7. 前置门槛 G0 与后备方案
8. 分阶段实施
9. 测试矩阵与数据记录
10. 踩坑与边界经验
11. 风险与待决策事项
12. 已知既有问题（只登记，不在本期修）
13. 参考资料
- 附录 A：旧分支 `feat/vulkan` 资产评估
- 附录 B：审计者每阶段核对清单模板

---

## 1. 背景、目标与非目标

### 1.1 背景

vgpu-manager 通过 `LD_PRELOAD` 拦截 CUDA Driver API 和 NVML 来实现显存/算力限额。Vulkan 应用（Isaac Sim、Omniverse Kit、Blender EEVEE、各类 Vulkan compute 后端、云渲染）通过 `vkAllocateMemory` 申请显存，这条路径完全不经过 CUDA：

```
应用 ──[CUDA Driver API]──► libcuda.so            ← 已拦截
应用 ──[Vulkan API]───────► libvulkan.so(loader) ──► NVIDIA Vulkan ICD ──► /dev/nvidia*   ← 未拦截
```

后果：一个 4 GiB 限额的 Pod 跑 Vulkan 工作负载可以占满整张卡，挤爆同卡的其他 Pod。这是隔离性缺陷，不是功能缺失。

Vulkan 在不改应用的前提下唯一的通用拦截点是 **Vulkan implicit layer**：loader 按清单文件（manifest）自动把我们的库插进每个 `VkInstance` / `VkDevice` 的调用链，作用相当于 CUDA 侧的 `LD_PRELOAD`。

### 1.2 目标

| 编号 | 目标 |
|---|---|
| G-1 | Vulkan 在显存堆（device-local heap）上的分配受 Pod 限额约束，和 CUDA **共用同一个用量视图**（一个 Pod 里 CUDA 用了 3 GiB，Vulkan 只能再用 limit−3 GiB，反之亦然） |
| G-2 | 应用通过 `vkGetPhysicalDeviceMemoryProperties[2]` 和 `VK_EXT_memory_budget` 看到的容量与 Pod 限额一致，让引擎自己的显存规划落在限额内 |
| G-3 | 超限时返回 `VK_ERROR_OUT_OF_DEVICE_MEMORY`（Vulkan 规范内的错误），让应用走自己的降级路径（如改用主机内存），而不是崩溃 |
| G-4 | 不影响纯 CUDA 工作负载：未启用 Vulkan 的 Pod 行为零变化；启用了但不用 Vulkan 的进程零开销 |
| G-5 | 不破坏 lupine 集成（远程 GPU 模式）：库作为 lupine-server 的预加载库和 checkpoint provider 的所有行为保持不变（§4.1、§5） |
| G-6 | 本地两条部署路径（device-plugin、DRA，含 NRI 模式）都能自动启用，开关可控 |

### 1.3 非目标

- **SM 算力限流**：每次 `vkQueueSubmit` 扣固定令牌的做法在外部实测中无效（50%/25% 限额下进程 SM 占用仍为 98–99%），原因是一次 submit 内的 GPU 工作量无法用一个令牌约束。需要在当前 SM 限流器上单独设计并真机验证，本期不做。
- **远程 GPU 模式下的 Vulkan 限额**：lupine 不转发 Vulkan，远程 Pod 里没有 NVIDIA 驱动，Vulkan 应用根本用不到 GPU（§5）。
- **超卖对 Vulkan 的“转统一内存”**：Vulkan 没有 UVA/managed memory 等价物，分配永远是物理的。开超卖时 Vulkan 按 CUDA 不能转 UVA 的接口（`cuMemCreate`、`cuArray*`、graph 内存节点）同一口径处理（Q-27，用户拍板）：只查总额 `total_memory`，不查物理份额 `real_memory`；物理显存真不够时由驱动在卡真正用满时返回 OOM，层原样透传。这是超卖的已知缺陷（最后申请的容器 OOM），与 CUDA 那一类接口一致。
- swapchain / 显示链路的预检：`vkCreateSwapchainKHR` 由驱动内部分配，不走 `vkAllocateMemory`，不做预检；其占用会被 NVML 用量自动计入，影响后续分配（§3.2）。
- OpenGL / EGL / DirectX / OpenCL 拦截。
- Windows / Android / Fuchsia 平台。

---

## 2. 现状盘点

### 2.1 main 上已有、可直接复用的设施

| 设施 | 位置 | Vulkan 用法 |
|---|---|---|
| 容器内进程显存聚合 `get_used_gpu_memory_by_device(arg, nvmlDevice_t)` | `library/src/cuda_hook.c` | **记账核心**：同时枚举 compute 和 graphics 进程列表，按 PID 去重（同时持有 CUDA 和 Vulkan 上下文的进程只算一次），再按兼容模式（cgroup / client / SESSION）筛出本容器/本会话的进程求和。建了设备的 Vulkan 进程同时出现在 compute 和 graphics 两个列表、数值相同（V0 实测），按 PID 去重后只算一次，天然被计入 |
| 按 UUID 找配置槽位 `get_host_device_index_by_uuid(char *uuid, int *host_index)` | `library/src/loader.c` | Vulkan deviceUUID（16 字节）格式化成 `GPU-xxxxxxxx-...` 后调用 |
| 槽位 → NVML 索引 `get_nvml_device_index_by_host_index(int)` | `library/src/loader.c` | 内部会调 `init_devices_mapping()`（真正的 `nvmlInit`，失败是 FATAL） |
| CUDA 序号 → 槽位 `get_host_device_index_by_cuda_device` | `library/src/loader.c` | Vulkan 不用 |
| 每卡文件锁 `lock_gpu_device(host_index)` / `unlock_gpu_device(fd)` | `library/src/lock.c` | OFD 锁，同时互斥同容器的其他进程和本进程的其他线程；锁文件目录经 `session_path(SESSION_LOCK_DIR)` 派生 |
| 配置快照 `get_device_snapshot(host_index)` → `device_t` | `library/include/hook.h` | 字段：`total_memory`、`real_memory`、`memory_limit`、`memory_oversold`、`activate`、`uuid`。必须经快照读，不能裸读字段 |
| 惰性初始化 `load_necessary_data()` | `library/src/loader.c` | 每个入口都可调，`pthread_once` 保证幂等；加载配置（`g_vgpu_config`）、dlopen 驱动库，不调 `nvmlInit` |
| OOM 指标 `metrics_record_oom(host_index, METRICS_OOM_TOTAL_LIMIT)` | `library/src/metrics.c` | Vulkan 超限同样记 |
| 导出版本脚本 | `library/deploy/libvgpu-control.exports.ld` | **已经**列出 `vkNegotiateLoaderLayerInterfaceVersion`，并写明它是唯一的 Vulkan 导出 |
| 导出检查 / 无构造函数检查 / session 路径检查 | `library/hack/check_exported_symbols.sh`、`check_no_constructors.sh`、`check_session_paths.sh`、`check_no_public_dlsym.sh` | 全部继续生效；`check_exported_symbols.sh` 的白名单已含 `vkNegotiate…` |
| 打包安装链路 | `Dockerfile` / `Dockerfile.dra` 的 `/installed`，`scripts/install_files.sh` | `/installed` 下任何新文件都会原样同步到宿主机 `${HOST_MANAGER_DIR:-/etc/vgpu-manager}`，脚本无需改动 |

> 注意：`library/CMakeLists.txt` 和 `exports.ld` 的注释里引用了 `src/vulkan/layer.c`，这个文件在 main 上并不存在（旧分支残留）。V1 阶段落地后这些注释才变成真的；在此之前审计时不要被它误导。

### 2.2 为什么不复用旧分支

`feat/vulkan`（2026-04 ~ 05）在结构上与本设计大体一致，但：

1. 落后 main 近千个提交，依赖的 `rate_limiter` / 预算接口在 main 上已被重写，无法 rebase。
2. 从未在真卡上跑过（集成测试一直推迟），Go 侧注入没做。
3. 有几个确认的设计缺陷（主机内存类型被当显存检查、多卡零 UUID 时放行不限制、对非 NVIDIA 设备直接调 Properties2 等，见附录 A）。
4. 包含本期明确不做的 submit 限流。

结论：**在当前 main 上按本文档重新实现**，旧分支只作为代码片段、测试思路和踩坑记录的来源（附录 A 列出具体可取的部分）。

---

## 3. 总体设计

### 3.1 结构

```
                    ┌──────────────────────────────────────────────┐
容器启动             │ /etc/vulkan/implicit_layer.d/                │
  │                 │   vgpu_manager_implicit_layer.json (单文件挂载) │
  ▼                 │   library_path = <容器内 libvgpu-control.so>   │
libvulkan.so ───────┤   enable_environment  VGPU_VULKAN_ENABLE=1    │
(loader)            │   disable_environment VGPU_VULKAN_DISABLE=1   │
  │                 └──────────────────────────────────────────────┘
  │ dlopen(同一路径) → 与 LD_PRELOAD 的是同一个 link_map，全局状态只有一份
  ▼
vkNegotiateLoaderLayerInterfaceVersion (唯一导出)
  │
  ▼  调用链: 应用 → [我们的层] → (其他层) → NVIDIA ICD
vkCreateInstance  : load_necessary_data(); 1.0 实例补开扩展; 登记实例
vkCreateDevice    : 解析物理卡 → host_index; 计算显存类型掩码; 登记设备
vkGetPhysicalDeviceMemoryProperties[2][KHR] : 堆大小压到物理限额; 预算报告按 Pod 剩余量调整
vkAllocateMemory  : 非显存类型/导入 → 直通
                    显存类型 → lock → NVML 容器用量 + 本次 ≤ 物理限额 ? 转发 : OOM → unlock
vkFreeMemory      : 直通（不维护任何账本）
```

### 3.2 记账模型：沿用 NVML 进程聚合，不自建计数器

用量 = NVML 报告的、本容器（或本会话）所有进程在该卡上的实际显存占用之和。检查发生在分配**之前**并持锁跨过驱动调用，所以 `用量 + 本次申请 ≤ 上限` 足以保证不超（前提见 G0-2）。

| 方面 | NVML 聚合（本设计） | 自维护计数器（外部同类实现的做法） |
|---|---|---|
| 驱动内部开销（上下文、描述符堆、管线缓存、swapchain） | 记在进程名下的部分自动计入；V0 实测仍有一部分只体现在设备总量（每个 Vulkan 设备约 22.7 MiB，每次分配约 `allocationSize/512`），限额要为此预留 | 不计（外部实测：2048m 限额下 Blender 实际峰值 2185 MiB） |
| 释放 / 进程退出 | 驱动释放后下次查询自动反映 | 必须每条释放路径配对扣减；进程异常退出要靠回收 |
| 导出/导入（opaque fd、dma-buf）生命周期 | 无需跟踪：导入不新占显存，直接放行 | 需要引用计数、fd 存活检测（kcmp / epoll / `/proc/self/fd` 扫描），并有 dup2 竞态、跨进程回收等多个至今未完全解决的问题 |
| CUDA ↔ Vulkan 互操作 | 不会重复计 | CUDA 导出、Vulkan 导入会被重复计费，误报 OOM |
| 代价 | 每次显存分配一次 NVML 进程枚举（与 CUDA 路径相同）；依赖 NVML 对 Vulkan 进程的报告及时准确 → **G0 门槛** | 无 NVML 开销 |

结论：沿用 NVML 模型。它的成立依赖若干驱动行为，必须先用真机门槛测试 G0 证实（§7）；G0 不通过时启用 §7.3 的后备方案。

### 3.3 单 .so、双角色

Vulkan 层编进现有 `libvgpu-control.so`，不拆新库：

- 容器里只挂一个文件，清单的 `library_path` 写成与 `/etc/ld.so.preload`（或 DRA 的 `LD_PRELOAD`）**完全相同的路径字符串**。glibc 按路径判重，loader 的 `dlopen` 拿到的就是预加载的那一份，CUDA 侧和 Vulkan 侧共享全部全局状态（配置映射、设备映射、锁目录、PID 归属）。
- 代价：Vulkan 代码出现在每个预加载了这个库的进程里（包括 lupine-server）。所以必须满足 §4 的硬约束：只导出一个符号、无构造函数、无新的 `DT_NEEDED`、Vulkan 代码只能从 loader 调来的入口进入。

---

## 4. 硬约束（不变量）

每个阶段的提交都必须满足以下全部条目，审计逐条核对。

### 4.1 lupine 集成约束

| 编号 | 约束 | 验证方式 |
|---|---|---|
| L-1 | `.dynsym` 只新增 `vkNegotiateLoaderLayerInterfaceVersion`（脚本里已有）；`lupinecr_get_lupine_provider_v1`、`lupinecr_cuda_symbol_v1`、`dlsym`、`cu*`、`nvml*` 全部保持 | `make -C library check-exports`；构建产物 `nm -D` 前后对比，差集只能是这一个符号 |
| L-2 | 不加任何 `__attribute__((constructor/destructor))`；Vulkan 模块的初始化全部惰性（第一次被 loader 调用时） | `check_no_constructors.sh` |
| L-3 | 不新增 `DT_NEEDED`（尤其不能链接 `libvulkan`、`libcuda`、`libnvidia-ml`）。层通过调用链拿下一层函数，不需要 libvulkan | `readelf -d libvgpu-control.so` 的 NEEDED 列表与 main 一致（新增断言脚本，见 V1） |
| L-4 | lupine-server 子进程在 `restore()` 之前不能有任何库侧初始化（`CUDA_VISIBLE_DEVICES` 掩码必须先于 `cuInit`）。Vulkan 代码不得挂到 `dlsym` 拦截路径、`load_necessary_data()` 或任何 CUDA/NVML 钩子里 | 代码审查：`loader.c` 的 `dlsym` 拦截、`resolve_local_hook` 不得出现 `vk` 名字分支 |
| L-5 | `dlsym` 拦截器不得把 `vk*` 名字解析到我们的层函数（应用 `dlsym(RTLD_DEFAULT, "vkGetInstanceProcAddr")` 必须拿到 loader 的） | 单测：经拦截器 `dlsym` 若干 `vk*` 名字，结果不在本库地址范围内 |
| L-6 | 任何新增的共享状态文件都必须通过 `session_path()` 派生（本期主方案不新增文件；后备方案 §7.3 的账本必须新增 `SESSION_*` 路径编号） | `make -C library check-session-paths` |
| L-7 | fork 安全：每个连接一个 fork 是 lupine-server 的常态。层的互斥量必须在子进程里重置（惰性注册 `pthread_atfork`，不用构造函数） | 单测：持锁时 fork，子进程能再次进入层入口 |
| L-8 | 远程客户端注入路径（`pkg/deviceplugin/remote/`、`pkg/kubeletplugin/remote/`）不挂清单、不注入任何 Vulkan 环境变量（客户端没有我们的库，清单会指向不存在的文件） | Go 单测断言远程路径产出的 env/mount 不含 Vulkan 项 |
| L-9 | 每个触碰 `library/` 的阶段都要跑 SESSION 模式回归（§9.3）；V6 跑一次 lupine 远程冒烟 | 汇报里贴出结果 |

> L-5 注（第四轮）：直接打开 NVIDIA 驱动、不经 loader 的程序不受本层约束（实测 2 GiB 限额下分到 4 GiB，§9.4）。对应修补（`dlsym` 对非 loader 调用方返回把层接在驱动上的包装入口）做在分支 `fix/vulkan-direct-icd`，已审计但**挂起、不并入**（Q-21 方向一，用户拍板）：Vulkan 限额定位为防应用无意超用，租户设一个环境变量就能关掉层，单堵这一个入口收益小、要改动敏感的 `dlsym` 分派路径。所以 L-5 原文不变。

### 4.2 库通用约束

| 编号 | 约束 |
|---|---|
| C-1 | 代码、注释、日志、提交信息一律英文；只有 `docs/` 用中文 |
| C-2 | 除 `vkNegotiate…` 外所有 Vulkan 函数都是 `static` 或在版本脚本 `local: *` 下隐藏；不导出 v1 回退名（`vkGetInstanceProcAddr` / `vkGetDeviceProcAddr`）——否则任何预加载了本库又碰巧用 Vulkan 的进程会被动态链接器把这两个名字解析到我们这里，绕开 loader |
| C-3 | 不使用 `-fvisibility=hidden`（会把 `cu*` / `nvml*` 钩子也藏掉，破坏预加载；见 `CMakeLists.txt` 的说明） |
| C-4 | 配置只经 `get_device_snapshot()` 读；`vgpu.config` 只读，层不写任何配置 |
| C-5 | 失败策略：限额相关的不确定状态一律**拒绝分配**（fail-closed），不放行；纯报告类路径（属性查询）失败时原样返回驱动结果。取设备锁失败（锁文件打不开或 10 s 超时）属于基础设施故障，按 CUDA 路径的既有做法处理（记 ERROR、照常判定），不归入“不确定一律拒绝”（Q-2 裁决）。孤儿登记表的基础设施故障（登记表不可用、锁超时、槽位满）同样例外：导出放行并记 ERROR，只有 fd 本身注册失败才拒绝（第五轮 Q-28；限额的定位是防应用无意超用，不值得为此让训练任务卡死）。对照数据：两个进程同时分配、不共用锁时合计 2068 MiB，超出 2 GiB 限额一块；共用锁时 2004 MiB（V4 一节） |
| C-6 | 层的**限额策略**（映射、额度判定）不能让未受管的设备（非 NVIDIA、未分配给本 Pod、未设显存限额）的调用失败。层的**基础设施**失败（拿不到 loader 链信息、登记表内存分配失败）意味着无法转发，`vkCreateInstance` / `vkCreateDevice` 返回规范错误是唯一正确做法，不区分设备是否受管（V1 审计确认） |

---

## 5. 远程 GPU（lupine）模式：边界与"等同增强"的含义

### 5.1 远程模式的实际结构（已核实）

- **消费端 Pod**：注入 `NVIDIA_VISIBLE_DEVICES=void`、`LUPINE_SERVER`、`LUPINE_SESSION` / `LUPINE_WORKLOAD_ID`；`/etc/ld.so.preload` 被替换为只列 lupine 客户端 shim（替代 `libcuda.so.1`、`libnvidia-ml.so.1` 等）的文件。**Pod 里没有 NVIDIA 设备节点、没有驱动库，也没有 `libvgpu-control.so`。**
- **GPU 节点**：lupine-server 以 `LD_PRELOAD=libvgpu-control.so` 启动，同一个 .so 同时作为 checkpoint provider。每个客户端连接 fork 一个子进程，`restore(workload_id)` 设置 `VGPU_CONFIG_SESSION_PATH` 和 `VGPU_REMOTE_MODE=1`，把子进程 PID 写入会话的 `pids.config`。限额在服务端按会话执行（SESSION 兼容模式，同样走 `get_used_gpu_memory_by_device`）。
- **lupine 不支持 Vulkan**：源码中没有任何 Vulkan 转发、ICD 或 `vk*` 导出。

### 5.2 结论

1. 远程 Pod 里的 Vulkan 应用找不到 NVIDIA ICD，最多落到软件渲染器（如镜像自带 llvmpipe），**不会占用任何 GPU 显存**，所以没有需要限额的对象；Vulkan 层在远程模式下无事可做。
2. **"同等增强"在远程模式下的可实现含义**（本设计按这几条交付）：
   - **(R-1) 记账改动共享**：本设计对共用记账代码的任何改动（如果有）都按会话感知实现，并在 SESSION 模式下回归，远程模式自动获得。主方案原则上不改共用记账函数，只新增按 `host_index` 取 NVML 句柄的薄封装。
   - **(R-2) 不破坏**：§4.1 的 L-1 ~ L-9 保证 Vulkan 层在 lupine-server 中完全不活动（服务端进程不是 Vulkan 应用，loader 不会加载层），provider 导出、`dlsym` 拦截、`restore()` 前不初始化的约束全部保持。
   - **(R-3) 为将来留好接口**：层的实现不得假设"运行在容器里"或"本地兼容模式"。所有路径都经 `session_path()`，所有用量都经 `get_used_gpu_memory_by_device`。这样如果将来 lupine 支持远程转发 Vulkan（服务端子进程变成 Vulkan 应用），只需在 GPU 服务端部署里挂清单、设开关，层就能按会话执行限额，无需改库。
   - **(R-4) 远程注入不变**：消费端注入路径不加任何 Vulkan 项（L-8）。
3. 用户文档（V5）要写明：远程 GPU 模式不支持 Vulkan 工作负载，这是 lupine 的能力边界。

---

## 6. 详细设计

### 6.1 构建与头文件

**D-1（推荐，默认按此实施）：随仓库附带固定版本的 Khronos Vulkan-Headers 子集，Vulkan 模块默认编译。**

- 放在 `library/third_party/vulkan-headers/`：`vulkan/vulkan_core.h`、`vulkan/vk_platform.h`、`vulkan/vulkan.h`（只含 core）、`vulkan/vk_layer.h`，外加 LICENSE 和版本说明文件。版本选当前最新的 1.4.x 正式 tag，写进说明文件。
- 理由：与仓库已有的 `cuda-subset.h` / `nvml-subset.h` 思路一致，构建镜像（Rocky 8 + CUDA devel）和无 GPU 的 CI 都不需要额外包，也避免构建时联网拉取；`check_abi_signatures`、布局检查同样不依赖外部 SDK。
- 编译时定义 `VK_NO_PROTOTYPES`，杜绝意外引用 libvulkan 的符号（L-3 的第二道保险）。
- CMake：`option(BUILD_VULKAN_LAYER "..." ON)`，Vulkan 源文件以 OBJECT 库并入 `vgpu-control`，**必须设置 `POSITION_INDEPENDENT_CODE ON`**（否则引用 `stderr` 等 GOT 符号时链接失败）。OFF 时不编 Vulkan 源、产物不含 `vkNegotiate…`（`check_exported_symbols.sh` 需要能按开关调整期望值）。
- `build.sh`、`Dockerfile.base`、`library/Dockerfile`：不需要新装包。

### 6.2 层骨架（`library/src/vulkan/`）

文件划分（头文件放 `library/include/vulkan/`，与仓库 `include/` + `src/` 惯例一致）：

| 文件 | 职责 |
|---|---|
| `layer.c` | `vkNegotiateLoaderLayerInterfaceVersion`、GIPA/GDPA 路由、Create/Destroy Instance/Device、四个 `Enumerate*Properties` |
| `dispatch.c` | 实例/设备的下一层函数表登记、查询、删除（链表 + 互斥量） |
| `physdev.c` | 物理卡 → `host_index` 解析与缓存 |
| `hooks_memory.c` | 显存属性与预算报告 |
| `hooks_alloc.c` | `vkAllocateMemory` / `vkFreeMemory` |
| `vk_budget.h`（纯 C、无 Vulkan 依赖） | 可在 nogpu 下单测的纯逻辑：显存类型掩码计算、导入结构分类、限额判定、预算报告算术 |

关键规则（多数来自旧分支和外部实现的实测踩坑，见 §10）：

1. **协商**：接受 loader 接口版本 ≥ 2，回填 `pfnGetInstanceProcAddr` / `pfnGetDeviceProcAddr`，`pfnGetPhysicalDeviceProcAddr = NULL`。函数定义上显式加 `__attribute__((visibility("default")))`（新版 Vulkan-Headers 去掉了 `VK_LAYER_EXPORT`）。
2. **调用链**：`vkCreateInstance` / `vkCreateDevice` 从 `pNext` 找 `VK_LAYER_LINK_INFO`，取下一层 GIPA/GDPA 后**先推进 `pLayerInfo` 再转发**。
3. **未登记句柄的兜底**：GIPA/GDPA 收到未登记的句柄（驱动在 `vkCreateInstance` 内部回调、上层包装过的句柄）时**不能返回 NULL**（调用方会段错误）：
   - 本线程正在执行的 `vkCreateInstance` 用**线程局部**的 pending GIPA 转发（多实例时不串到别的实例的链）；
   - 否则用第一次成功创建时缓存的下一层 GIPA/GDPA（原子 CAS 写一次）；
   - 两者都没有才返回 NULL。
4. **四个 Enumerate**：GIPA 在 `instance == VK_NULL_HANDLE` 时也必须能返回这四个函数：
   - `vkEnumerateInstanceExtensionProperties`：`pLayerName` 是本层名时返回 0 个；`NULL` 或其他名字返回 `VK_ERROR_LAYER_NOT_PRESENT`（返回 SUCCESS+0 会把 ICD 的实例扩展藏掉）；
   - `vkEnumerateInstanceLayerProperties`：只报本层一条，容量为 0 时返回 `VK_INCOMPLETE`；
   - `vkEnumerateDeviceExtensionProperties`：本层名返回 0 个；其他情况**必须转发**给物理卡所属实例的下一层（否则驱动校验扩展时 `vkCreateDevice` 失败）；
   - `vkEnumerateDeviceLayerProperties`：转发，查不到则 0 个。
5. **按物理卡找所属实例**：物理卡和其实例共享 loader 分发表指针（句柄首字），用它在实例登记表里查；查到后**在锁内复制一份分发表**再用，避免并发销毁另一个实例时悬空。
6. **GIPA 路由表**：`vkCreateInstance`、`vkDestroyInstance`、`vkCreateDevice`、`vkDestroyDevice`、`vkGetInstanceProcAddr`、`vkGetDeviceProcAddr`、四个 Enumerate、`vkGetPhysicalDeviceMemoryProperties`、`vkGetPhysicalDeviceMemoryProperties2`、`vkGetPhysicalDeviceMemoryProperties2KHR`（同一函数），以及 `vkAllocateMemory`、`vkFreeMemory`（应用也可能经 GIPA 取设备函数）。GDPA 路由：`vkDestroyDevice`、`vkGetDeviceProcAddr`、`vkAllocateMemory`、`vkFreeMemory`。其余一律转发。
7. **销毁顺序**：先转发销毁，再删登记项。

### 6.3 物理卡 → `host_index` 解析（`physdev.c`）

流程（在 `vkCreateInstance` 成功后对该实例的所有物理卡**预先解析**并缓存，钩子里只读缓存；缓存未命中时现场解析）：

1. `vkCreateInstance` 入口先调 `load_necessary_data()`（纯 Vulkan 进程不会经过任何 CUDA/NVML 钩子，不调就会解引用空的 `g_vgpu_config`）。
2. **1.0 实例补开扩展**：应用 `apiVersion < 1.1` 时，在转发前的扩展列表里追加（应用没开才追加）：
   - `VK_KHR_get_physical_device_properties2`（loader 对所有驱动都实现）；
   - `VK_KHR_external_memory_capabilities`，前提是确实被支持：用应用所用 loader 的 `vkEnumerateInstanceExtensionProperties` 查：先 `dlsym(RTLD_DEFAULT, ...)`；拿不到时（应用以 `RTLD_LOCAL` 打开 libvulkan，volk 等常见加载器就是这样）再用真实的 `dlopen("libvulkan.so.1", RTLD_NOW | RTLD_NOLOAD)` 取已加载 loader 的句柄，经真实 `dlsym` 查（`RTLD_NOLOAD` 不会新加载库，不违反 L-3）。在 `vkCreateInstance` 里调下一层 GIPA(NULL) 可能拿不到全局函数。都查不到就不开（开了不支持的扩展会让实例创建失败）。

   缺扩展时驱动**根本不写** `deviceUUID`（V0 实测：预填什么就读到什么），所以调用前必须把结构体清零、调用后全零即判 UNRESOLVED。V0 在 595.84 上测得只开 `properties2` 就能拿到有效 UUID；按规范 `VkPhysicalDeviceIDProperties` 属于 `external_memory_capabilities`，所以两个都开（后者仅在受支持时开）。补开的扩展对应用**可观察**（V2 实测：什么都不开的 1.0 实例，经层后 `vkGetPhysicalDeviceProperties2KHR` 可解析并写入 UUID），但不影响应用自己启用的扩展列表和行为，属可接受的副作用。
3. **先查 vendor**：用 1.0 的 `vkGetPhysicalDeviceProperties` 读 `vendorID`，不是 `0x10DE`（NVIDIA）就判定为"不受管"并缓存，不再调 Properties2（某些软件渲染器在实例没开扩展时调 Properties2 会崩）。
4. NVIDIA 卡：`vkGetPhysicalDeviceProperties2`（或 KHR 名）+ `VkPhysicalDeviceIDProperties` 读 deviceUUID，格式化为 `GPU-%02x...` 后调 `get_host_device_index_by_uuid`。
5. 结果三态：

   | 结果 | 含义 | 是否缓存 | 分配时行为 |
   |---|---|---|---|
   | `host_index ≥ 0` | 受管卡 | 缓存 | 按该槽位限额检查 |
   | `UNMANAGED` | 非 NVIDIA，或 UUID 有效但不在本 Pod 配置里 | 缓存 | 直通 |
   | `UNRESOLVED` | NVIDIA 卡但 UUID 全零/读取失败 | 不缓存，下次重试 | **D-3：拒绝显存类型分配**（返回 OOM，首次打 ERROR 日志） |

   **D-3（推荐）**：不做"单卡回退"之类的猜测。补开扩展后 UUID 应当可靠；仍解析不出来说明环境异常，按 C-5 拒绝分配，而不是静默放行。若真机发现某驱动在扩展齐全时仍返回零 UUID，再评估"Pod 只分配了一张卡时回退到该卡"（必须同时满足：配置里恰好一个 `activate` 槽位，且 NVML 可见卡数为 1）。
6. NVML 侧：`get_nvml_device_index_by_host_index()` 第一次调用会触发 `init_devices_mapping()`（`nvmlInit`，失败 FATAL）。**只在 `vkCreateInstance` 下层成功之后才调**；下层失败说明驱动没起来，此时进 FATAL 不合适。这与项目"外部依赖失败就启动失败"的原则一致：Pod 声明了 GPU 却拿不到 NVML，就是部署事故。
7. 缓存键用 `VkPhysicalDevice` 句柄 + 所属实例；实例销毁时先删其物理卡缓存，再删实例登记（防止句柄值复用后命中陈旧映射）。

### 6.4 显存属性与预算报告（`hooks_memory.c`）

先转发拿到驱动的原始结果，再修改：

1. **堆大小**：对每个 `VK_MEMORY_HEAP_DEVICE_LOCAL_BIT` 堆，`size = min(size, cap)`，其中 `cap = 快照.total_memory`（Q-27：开超卖时也取总额，与 CUDA 不能转 UVA 的接口同口径；驱动报告的堆大小本身就是整卡物理容量，所以实际效果是 `min(驱动值, total_memory)`；不开超卖时 `total_memory == real_memory`，与原来逐字相同）。非显存堆不动；`host_index < 0` 或 `memory_limit == 0` 时整个不动。
2. **`VK_EXT_memory_budget`**（只在 `_2` / `_2KHR` 且 `pNext` 里带了该结构时）：
   - 按扩展规范的定义：`heapUsage` 是本进程在该堆上的用量，`heapBudget` 是本进程能用的量。
   - **D-4（第四轮改判，按规范）：只压低 `heapBudget`，`heapUsage` 保持驱动原值**：
     `heapBudget' = max(floor, min(heapBudget, heap.size, cap − others))`，`others = max(0, pod_used − self_used)`，
     `floor = min(1 MiB, heap.size)`。三条细则照上游 #465 / 8cfe450：
     1. 不超过该堆报告的大小（`heap.size` 是压低后的值）；
     2. 不为 0（规范要求非零）：其他进程已占满上限时报 1 MiB 下限，分配由 §6.5 的判定拒绝；
     3. `pod_used` 与 `self_used` 来自**同一次** NVML 进程枚举：容器总用量，以及其中本进程那一项。不拿驱动的 `heapUsage` 去减，
        两个来源的口径、时刻都不同。本进程那一项的认法：NVML 列出的 PID 就在本命名空间时（host、SESSION 模式、open-kernel
        本地匹配）直接比 `getpid()`；否则 PID 是宿主机的，读 `.host_proc/<pid>/status` 的 `NSpid` 末项与 `getpid()` 比
        （`status_nspid_innermost`）。认不出时（内核低于 4.1 没有 `NSpid`、或没挂宿主机 `/proc`）`self_used = 0`，本进程用量被当成
        别人的，报出的预算偏小，方向安全。
     引擎算出的可用量 `heapBudget' − heapUsage` 约等于 `min(驱动可用量, cap − pod_used)`；驱动值本身反映整卡物理余量。
   - 改判理由：原 D-4（保持 `heapBudget`、调高 `heapUsage`）唯一的依据是"压低 `heapBudget` 会让 Isaac Sim 的 PhysX 插件死锁"，
     这条证据来自上游一个从未合入 main 的提交，未经核实；Blender 实测完全不查预算（§9.4）。上游 HAMi-core 合入的 Vulkan 层用的也是
     压低 `heapBudget` 的做法。所以不再为它偏离规范。Isaac Sim/PhysX 的 A/B 作为回归项留在待集群清单（§9.4），不阻塞。
   - 满足规范的 `0 < heapBudget ≤ size`。
   - 计算要防 `uint64` 溢出；非显存堆不动。
   - 报告路径**不持锁**（锁是给"检查+分配"串行化用的），NVML 查询失败时原样返回驱动值（C-5，报告不阻断）。
3. 性能注意：某些分配器每帧或每 N 次分配就查一次预算。V3 要测这个钩子的单次耗时（NVML 进程枚举），写进 §9.4。**不加缓存**（显存查询缓存此前已被否决），若耗时不可接受，拿数据回来重新决策。V0 基准（G0-7）：耗时随卡上 GPU 进程数线性增长，约 85 µs/进程，32 个进程时单次 3～6 ms；V3 要据此和真实应用的查询频率给出结论。

### 6.5 分配执行（`hooks_alloc.c`）

#### 6.5.1 `vkCreateDevice` 时的准备

- 记录 `physicalDevice`；若 `pNext` 含 `VkDeviceGroupDeviceCreateInfo` 且列表包含创建者本身，记录全部成员（上限 `VK_MAX_DEVICE_GROUP_SIZE` = 32）。
- 用下一层原始的 `vkGetPhysicalDeviceMemoryProperties` 计算**显存类型掩码**：第 i 位为 1 表示 `memoryTypes[i].heapIndex` 指向带 `DEVICE_LOCAL` 位的堆（ReBAR 下 `DEVICE_LOCAL|HOST_VISIBLE` 类型也算显存）。设备交给应用之前掩码就已设好，不存在竞态。
- 设备登记表里存：下一层的 `vkAllocateMemory`、`vkFreeMemory`、`vkDestroyDevice`，以及物理卡/成员、显存类型掩码。

#### 6.5.2 `vkAllocateMemory` 判定顺序

```
1. 查设备登记；查不到 → VK_ERROR_INITIALIZATION_FAILED（无法转发）
2. pAllocateInfo == NULL 或 pMemory == NULL → 原样转发（让下层报规范错误）
3. 运行时退出开关 VGPU_VULKAN_DISABLE=1（§6.6）→ 直通
4. memoryTypeIndex 不在显存类型掩码里（主机内存）→ 直通
5. pNext 含"导入已有外部内存"的结构 → 直通（导入不新占显存，见 6.5.3）
6. 对设备组的每个成员解析 host_index：
     任一 UNRESOLVED → 拒绝（OOM）
     全部 UNMANAGED 或 memory_limit==0 → 直通
7. 受管成员按 host_index 升序逐个 lock_gpu_device（固定顺序防死锁）
8. 对每个受管成员：pod_used = NVML 容器用量，vmem_used = 容器虚拟显存用量（第四轮 Q-10，与 CUDA 路径相同）；
     pod_used + vmem_used + allocationSize > total_memory
       → vmem_used > 0 且 pod_used + allocationSize ≤ total_memory 时先清理已退出进程的 vmem 记录、重读一次（同 CUDA）
       → 仍超出：释放所有锁，metrics_record_oom(TOTAL_LIMIT)，返回 VK_ERROR_OUT_OF_DEVICE_MEMORY
9. 持锁转发给下一层 vkAllocateMemory
10. 释放所有锁，返回下一层结果
```

- 不再有物理份额检查（Q-27）：开超卖时 `real_memory < pod_used + allocationSize ≤ total_memory` 的分配照常转发，卡真正用满时由驱动返回 OOM，层原样透传；OOM 原因只有 TOTAL_LIMIT 一种（Q-13 随之关闭）。
- **D-5（第四轮改判，Q-10：对齐 CUDA）**：先核对了 CUDA 物理分配路径（`cuda_hook.c` 的 `prepare_allocation`）实际检查的量：
  所有分配都检查 `used + vmem_used + req ≤ total_memory`，超出时如果 `vmem_used` 是唯一障碍，先 `check_cleanup_vmem_nodes_by_device`
  清理已退出进程的记录再重读；`real_memory` 不用来拒绝，只在允许 UVA 的路径（`cuMemAlloc` 一类）上把 `used + req > real_memory`
  的分配转到统一内存（`cuMemCreate` 不允许 UVA，开超卖时最多可占到 `total_memory`）。Vulkan 照做同样的虚拟总额检查（含清理重读），
  不多不少。第四轮曾另保留物理份额检查 `used + req ≤ real_memory`（理由是 Vulkan 没有统一内存可退）；**第五轮 Q-27 取代了这一部分**：`cuMemCreate` 同样没有 UVA、同样是钉住的物理显存，却只查总额，这是有意的取舍（早期严查物理份额的版本，进程刚超物理份额就 OOM、远没到总额，容器起不来），Vulkan 改为同一口径，与 `allow_uva=0` 的分支完全一致。旧分支 `feat/vulkan` 的 `PHYSICAL` 模式只查物理份额、不查总额，正是 Q-10 发现的漏洞，不作依据。
  原 D-5（不计 `vmem_used`）的问题：开超卖时 Vulkan 分配能把容器用量推过虚拟总额，之后的 CUDA 分配被判 OOM。
  **注意（Q-16(1)，main 既有问题）**：`get_used_gpu_virt_memory` 不检查记录所属进程是否存活，清理只在上面的条件下发生；
  清理不掉的残留（例如进程号被复用）会让 Vulkan 分配和 CUDA 分配一样被多拒。审计另开工作线处理，本系列不改。
- 显存不足时不去裁剪 CUDA graph 空闲池（该函数按 `CUdevice` 工作，纯 Vulkan 进程没有 CUDA 上下文）。列为后续可选项。
- 第 8 步取 NVML 句柄：`host_index → get_nvml_device_index_by_host_index → nvmlDeviceGetHandleByIndex`，再调 `get_used_gpu_memory_by_device`。新增一个按 `host_index` 的薄封装（放 `cuda_hook.c` 旁边或 `loader.c`），不改原函数。
- 申请大小直接用 `allocationSize`（导入以外的分配，驱动实际占用 ≥ 它；对齐带来的差额由下次 NVML 查询吸收）。

#### 6.5.3 导入结构分类（纯函数，放 `vk_budget.h` 可单测）

| `pNext` 结构 | 分类 |
|---|---|
| `VkImportMemoryFdInfoKHR`，`fd ≥ 0` 且 `handleType != 0` | 导入，直通 |
| `VkImportMemoryHostPointerInfoEXT`，`pHostPointer != NULL` 且 `handleType != 0` | 导入，直通（主机内存） |
| Win32 / Android / Fuchsia 导入结构 | 导入，直通（Linux 上不会出现，仅防御） |
| `VkExportMemoryAllocateInfo` | **不是**导入，是新分配，照常检查 |
| `fd = -1` 或 `handleType = 0` 的伪导入 | 照常检查（防止变成探测预算的手段） |

安全性：合法的导入句柄只能来自此前已经真实分配过的内存，且驱动会校验句柄类型、大小、权限；伪造导入会被驱动拒绝而不占显存。单看导入这一步不新占显存，但 V0 发现：分配 → 导出 fd → 释放内存对象、只留 fd 时，显存仍被占用却**不记在任何进程名下**，之后再导入，进程用量可以超过限额；当前 main 的 CUDA 路径同样可以这样绕过。应用刻意构造或漏关导出 fd 都会触发，处理方式见决策 D-8（单独专项）。

#### 6.5.4 `vkFreeMemory` / `vkDestroyDevice`

直接转发，不维护任何账本。

### 6.6 开关

两层开关，作用不同：

| 层次 | 机制 | 作用 |
|---|---|---|
| 平台级 | 两个注册表各加一个 feature gate `VulkanMemoryLimit` | 控制 device-plugin / kubelet-plugin 是否挂清单、注入环境变量 |
| 容器级 | 清单 `enable_environment: VGPU_VULKAN_ENABLE=1`，`disable_environment: VGPU_VULKAN_DISABLE=1` | loader 加载闸门 |
| 容器级（运行时） | 层在 `vkCreateInstance` 时读 `VGPU_VULKAN_DISABLE`，为 1 时整个层退化为纯转发 | 兜底：`VK_LOADER_LAYERS_ENABLE` 会强制启用层，可能绕过 `disable_environment`，所以层自己再判断一次 |

- **D-2（推荐）**：gate 初始为 Alpha、默认 `false`；V6 真机验证通过后提为 Beta、默认 `true`（Vulkan 绕过限额是隔离缺陷，验证后应默认开）。用户想对单个容器关闭时，在容器 env 里设 `VGPU_VULKAN_DISABLE=1`。
- 注入的环境变量：`VGPU_VULKAN_ENABLE=1` 和 `VK_LOADER_LAYERS_ENABLE=VK_LAYER_VGPU_MANAGER_vgpu`。后者是必须的：已知 Blender 启动时会设 `VK_LOADER_LAYERS_DISABLE=~implicit~` 关掉所有隐式层，而 `VK_LOADER_LAYERS_ENABLE` 可以把它强制开回来（需要 loader ≥ 1.3.234）。
- 边界：如果用户自己在 Pod 里设了 `VK_LOADER_LAYERS_ENABLE`，我们注入的值可能被覆盖或覆盖用户的值（取决于运行时合并顺序，V5 要实测）。用户文档要说明：自己设置时必须把本层名一并列入（逗号分隔）。

### 6.7 fork 与线程安全

- 登记表用 `pthread_mutex_t`；第一次进入层时用 `pthread_once` 注册 `pthread_atfork(NULL, NULL, child_reset)`，在子进程里重新初始化互斥量（L-7）。
- 缓存的回退 GIPA/GDPA 用原子 CAS 写一次、原子 acquire 读。
- 调试开关读环境变量的缓存值用原子读写（多线程首调不能有数据竞争）。

### 6.8 日志与指标

- 用库已有的 `LOGGER`。级别：每次分配的判定用 `DETAIL`；拒绝用 `VERBOSE`；UNRESOLVED、`nvmlInit` 相关用 `ERROR`/`FATAL`；退化提示只打一次。
- 不新增独立的环境变量追踪开关（旧分支的 `VGPU_VK_TRACE`），统一走库的日志级别。
- 超限复用 `metrics_record_oom(host_index, METRICS_OOM_TOTAL_LIMIT)`。是否增加 API 维度（CUDA/Vulkan）标签留到 V6 视需要决定，不在本期强制。

### 6.9 部署注入（Go 侧）

#### 6.9.1 清单文件

```json
{
  "file_format_version": "1.2.0",
  "layer": {
    "name": "VK_LAYER_VGPU_MANAGER_vgpu",
    "type": "INSTANCE",
    "library_path": "<容器内库路径>",
    "api_version": "1.4.<与附带头文件一致>",
    "implementation_version": "1",
    "description": "vgpu-manager Vulkan layer: per-pod GPU memory limit",
    "enable_environment":  { "VGPU_VULKAN_ENABLE":  "1" },
    "disable_environment": { "VGPU_VULKAN_DISABLE": "1" }
  }
}
```

- `api_version` 不能低于应用请求的版本，否则 loader 会告警。取附带头文件的版本（1.4.x）。
- **清单由 Go 生成，不随镜像静态分发**：DRA 的容器内管理目录可以用 `--container-manager-dir` 改，静态清单里写死的 `library_path` 会失配。由 device-plugin / kubelet-plugin 在启动时（gate 开启时）按 `<容器内管理目录>/driver/libvgpu-control.so` 写到 `<宿主机管理目录>/vulkan/implicit_layer.d/vgpu_manager_implicit_layer.json`（原子写：临时文件 + rename，内容相同则不写）。`library_path` 必须与该路径下预加载用的路径字符串**逐字相同**（§3.3）。

#### 6.9.2 挂载与环境变量

| 路径 | 位置 | 挂载 | 环境变量 |
|---|---|---|---|
| 经典 device-plugin | `pkg/deviceplugin/vgpu/vnum_plugin.go` 的 `Allocate`，紧挨 `libvgpu-control.so` 的挂载 | 宿主机清单 → `/etc/vulkan/implicit_layer.d/vgpu_manager_implicit_layer.json`，**单文件**只读挂载（保留镜像自带的其他清单） | `response.Envs` 加两项；与 `DISABLE_VGPU_CONTROL` 同样受容器级关闭约束（关闭 vGPU 控制的容器不注入） |
| DRA（含 NRI 模式） | `pkg/kubeletplugin/vgpu.go` 的 `GetClaimCommonContainerEdits` | 同上，加入 CDI mounts | 同上，加入 CDI envs。NRI 模式的 .so 和预加载本来就来自这里，无需额外处理 |
| 远程消费端 | `pkg/deviceplugin/remote/`、`pkg/kubeletplugin/remote/` | **不挂** | **不注入**（L-8） |
| 远程 GPU 服务端部署 | `deploy/*remote*/…gpu-server.yaml` | 不改 | 不改 |

- 清单生成失败、gate 开着时：组件启动失败（外部依赖失败让 k8s 退避重试，不静默降级）。
- Helm：两个 chart 的 featureGates 示例里加上 `VulkanMemoryLimit`（注释说明），并更新 `docs/feature_gates.md`。

#### 6.9.3 驱动能力（graphics）

- Vulkan 需要 NVIDIA Vulkan ICD（`nvidia_icd.json`、`libGLX_nvidia.so.*` 等）。
- CDI 模式（全部 DRA、经典的 `cdi-*` 策略）通常会注入这些文件；经典的 `envvar` / `volume-mounts` 策略由容器的 `NVIDIA_DRIVER_CAPABILITIES` 决定，常见的 CUDA 镜像默认是 `compute,utility`，**不含 graphics**。
- **D-7（推荐）**：本项目不改写 `NVIDIA_DRIVER_CAPABILITIES`（那是用户镜像/Pod 的选择）。用户文档写明 Vulkan 工作负载需要 `graphics` 或 `all`，并要求镜像自带 Vulkan loader（`libvulkan.so.1`）。V5 要确认 CDI 模式下 ICD 文件确实被注入（nvidia-container-toolkit 版本以 `go.mod` 为准）。

### 6.10 用户文档

新增 `docs/how_to_use_vulkan_workload.md`（V5 交付），内容：

- 启用方法（gate、Helm）；
- 容器要求（Vulkan loader、`graphics` 能力）；
- 单容器关闭方法（`VGPU_VULKAN_DISABLE=1`）；
- `VK_LOADER_LAYERS_ENABLE` 的注意事项；
- 开超卖时 Vulkan 与 CUDA 不能转 UVA 的接口同口径：报总额，物理显存不够时由驱动拒绝（Q-27）；
- 远程 GPU 模式不支持 Vulkan；
- 超限时应用会收到 `VK_ERROR_OUT_OF_DEVICE_MEMORY`；
- 排查方法（`VK_LOADER_DEBUG=layer`、库日志级别）。

---

## 7. 前置门槛 G0 与后备方案

NVML 模型成立依赖以下驱动行为。在写任何层代码之前，用独立探针程序在真卡上验证（V0 阶段）。

### 7.1 G0 必验项

| 编号 | 问题 | 通过标准 | 不通过的后果 |
|---|---|---|---|
| G0-1 | 纯 Vulkan 进程（只创建实例/设备并分配，无 CUDA）是否出现在 `nvmlDeviceGetGraphicsRunningProcesses` 里，`usedGpuMemory` 是有效值（不是 `NVML_VALUE_NOT_AVAILABLE`）？在宿主机上测（NVML 报告的是宿主机层面的进程与用量，容器内结果相同；容器内 PID 归属复用 CUDA 路径已验证的逻辑，放到 V6 端到端时一并确认） | 出现且有效 | 主方案不成立 → §7.3 |
| G0-2 | **是否立即提交**：`vkAllocateMemory` 返回后、未绑定、未访问时，NVML 用量是否已增加 ≥ `allocationSize`？在 0 / 1 / 10 / 100 ms 各采一次；块大小 64 MiB / 256 MiB / 1 GiB 各测 | 返回即可见 | 连续分配会全部通过检查而超限 → §7.3 |
| G0-3 | `vkFreeMemory` 后多久从 NVML 消失 | 记录时延 | 仅影响释放后马上再分配时的误拒，记录即可 |
| G0-4 | 同进程同时有 CUDA 和 Vulkan 上下文时，两个列表的 `usedGpuMemory` 是否同值（现有去重逻辑的前提） | 同值 | 需要调整去重逻辑 |
| G0-5 | 导入：Vulkan 导出 opaque fd，另一进程导入后，NVML 把这块内存算在谁头上？导出方释放后呢？CUDA 导出、Vulkan 导入（同进程/跨进程）同理 | 记录归属 | 影响 §6.5.3 的结论和用户文档；会多计但不会少计的结果可接受 |
| G0-6 | `vkCreateDevice` 的基线开销（未分配时进程的 `usedGpuMemory`） | 记录 | 写进用户文档（限额要预留） |
| G0-7 | 单次 `get_used_gpu_memory_by_device` 耗时（P50/P99，进程数 1/8/32） | 记录 | 影响 §6.4 第 3 点的决策 |
| G0-8 | 1.0 实例在补开两个扩展前后的 deviceUUID 是否从全零变为有效 | 补开后有效 | 修订 D-3 |

探针放 `library/test/vulkan/probes/`，用 C 写，运行时 dlopen `libvulkan.so.1`（不链接），无窗口（headless）。测试机需要 NVIDIA 驱动 + Vulkan loader + ICD。**每项都要记录：驱动版本、GPU 型号、loader 版本、内核、是否容器内、原始输出**，写入 §9.4，否定结果同样要写。

### 7.2 判定

- G0-1 和 G0-2 都通过：按主方案进入 V1。
- 任一不通过：停下，把数据带回来决策，默认切到 §7.3。

### 7.3 后备方案：混合账本（仅在 G0-1/G0-2 不通过时启用）

- 新增会话感知的共享账本（经 `session_path()` 新增 `SESSION_VK_LEDGER_*` 路径编号，格式参照 `vmem_node` 的头部 + seqlock 规范），按 `(pid, host_index)` 记录 **Vulkan 显式分配的未释放字节数**。
- 检查公式改为：`max(NVML 容器用量, Σ账本) + 本次 ≤ cap_phys`，或者 `NVML 中非 Vulkan 部分 + Σ账本`（取哪一个由 G0 数据决定）。
- `vkFreeMemory` 需要记录 `(device, handle) → size, host_index` 才能扣减（这时才需要内存记录表）；进程退出按 PID 存活清理（参照 `vmem_node` 的回收逻辑）。
- 导入**仍然直通、不入账**（账本只计本进程自己新分配的块），这样就绕开了导出/导入生命周期跟踪这类复杂问题。
- 这是比主方案大得多的改动，需要单独评审后再实施。

---

## 8. 分阶段实施

规则：

- 每阶段一个分支（命名见表）、只做一件事；测试先行，**红测试单独提交，在绿实现之前**。
- 提交前必跑：`make -C library check`、`make -C library test-nogpu`、`make -C library check-exports`、`make -C library test-sanitize`（涉及 Go 时再加 `make lint` 和相关 `go test`）。`make -C library check` 里的 `cppcheck` 必须实际跑到；`check-struct-layout` 在比 `cuda-subset.h` 旧的 CUDA 工具链上失败属预期（构建时用 `-DVGPU_RUN_HOOK_CHECKS=OFF`），但要在汇报里写明工具链版本和失败条目，不能整条略过。
- 汇报格式见附录 B。

### V0 门槛探针 —— 分支 `spike/vulkan-nvml-g0`

- **范围**：只写 §7.1 的探针和运行脚本，不碰库代码。
- **产出**：G0-1 ~ G0-8 的数据写入 §9.4，给出是否进入 V1 的结论。
- **验收**：每项都有原始输出；G0-2 至少覆盖 3 种块大小 × 4 个时间点；只在宿主机上测，不需要容器运行时或 k8s（容器内确认放到 V6）。环境只需：NVIDIA 驱动、Vulkan loader（libvulkan.so.1）、能编译探针的 Vulkan 头文件、NVIDIA Vulkan ICD 可用、CUDA（仅 G0-4/G0-5）。
- **审计要点**：
  - 探针是否真的没有 CUDA 上下文：**不能**用"compute 列表里没有该 PID"判断（V0 实测纯 Vulkan 进程建设备后也在 compute 列表）；改用不加载 NVML/CUDA 的进程，由另一进程外部观察，并检查进程映射里没有 libcuda；
  - 时间点采样是否在 `vkAllocateMemory` 返回后立即开始；
  - 是否附了对照组（不分配时的基线）。

### V1 构建与透传层骨架 —— 分支 `feat/vulkan-layer-skeleton`

- **范围**：
  - 附带头文件、CMake 选项、OBJECT 库（PIC）；
  - `layer.c` + `dispatch.c` 的透传骨架：协商、调用链、四个 Enumerate、未登记句柄兜底、atfork；
  - nogpu 单测（模拟 loader 调用链）；
  - 新增 NEEDED 断言（L-3）；
  - 修正 `CMakeLists.txt` / `exports.ld` 里现已名实相符的注释。
- **红测试**（先提交）：
  - 协商（版本 < 2 拒绝、≥ 2 回填）；
  - GIPA(NULL, 四个 Enumerate 名) 非空；
  - 未登记句柄走 pending/缓存回退；
  - 创建/销毁登记；
  - 持锁 fork 后子进程可重入；
  - 经拦截器 `dlsym` 的 `vk*` 名不解析到本库（L-5）。
- **验收**：
  - `nm -D` 差集只有 `vkNegotiate…`；
  - `readelf -d` NEEDED 与 main 相同；
  - `BUILD_VULKAN_LAYER=OFF` 时产物无 `vkNegotiate…` 且全部检查仍过；
  - SESSION 回归（§9.3）通过；
  - 有条件时用真机 `vulkaninfo --summary` 对比有层/无层输出一致（设 `VK_LOADER_DEBUG=layer` 确认层被插入）。
- **审计要点**：
  - 测试里不能把有副作用的调用写进 `assert()`（Release 下 `-DNDEBUG` 会把它删掉，导致测试空转）；
  - 测试二进制 dlopen 本库时要用 `RTLD_LAZY`（`_dl_sym` 等 `GLIBC_PRIVATE` 引用只有预加载路径能解析）；
  - 新测试文件放 `test/nogpu/` 或独立的 `test/vulkan/`，**不能放 `test/` 根目录**（那里按 glob 编译、需要 CUDA）。

### V2 物理卡映射 —— 分支 `feat/vulkan-physdev-map`

- **范围**：§6.3 全部（`load_necessary_data`、1.0 实例补开扩展、vendor 先行、UUID 解析、三态缓存、实例销毁顺序、成功后才触发 `init_devices_mapping`）。
- **红测试**：
  - 1.0 实例两个扩展按需追加（应用已开不重复；不支持时不开）；
  - 非 NVIDIA 设备不调 Properties2；
  - 零 UUID → UNRESOLVED 且不缓存；
  - 有效 UUID 不在配置 → UNMANAGED；
  - 命中 → 正确 `host_index`；
  - 实例销毁后缓存清除。
- **验收**：单测全过；真机上 `CUDA_VISIBLE_DEVICES` / 设备分配不同组合下映射正确（单卡、双卡、顺序颠倒）；记录 G0-8 复核结果。
- **审计要点**：
  - UNRESOLVED 是否真的没被缓存；
  - `init_devices_mapping` 是否只在下层 `vkCreateInstance` 成功后才被调用；
  - 槽位判定是否用 `activate` 字段（不要用"UUID 非空"）。

### V3 显存属性与预算报告 —— 分支 `feat/vulkan-memprops`

- **范围**：§6.4。
- **红测试**：
  - 显存堆被压、非显存堆不动；
  - 未受管或无限额时不动；
  - oversold 开启时压到 `real_memory`；（第五轮 Q-27 取代：改为 `total_memory`）
  - 预算结构按公式压低 `heapBudget`、不动 `heapUsage`（第四轮改判，原为调高 `heapUsage`）；
  - 溢出保护；
  - 无预算结构时不碰 `pNext`；
  - KHR 别名走同一函数。
- **验收**：单测全过；真机 `vulkaninfo` 显示堆大小 = 限额；同 Pod 另一进程占用 X 后，预算显示的可用量相应减少 X；记录钩子耗时（G0-7 复核）。
- **审计要点**：
  - 报告路径是否没有持锁；
  - NVML 失败时是否原样返回；
  - `heapUsage` 是否保持驱动原值（D-4，第四轮改判）。

### V4 分配执行 —— 分支 `feat/vulkan-alloc-limit`

- **范围**：§6.5、§6.6 的运行时退出开关、§6.8 的指标；新增按 `host_index` 取用量的薄封装。
- **红测试**（纯逻辑放 `vk_budget.h`，在 nogpu 下测；钩子用模拟调用链和桩函数测）：
  - 显存类型掩码计算（含 ReBAR 类型）；
  - 主机内存类型直通；
  - 导入分类全表（含伪导入）；
  - 超限返回 OOM 且锁全部释放；
  - 未超限持锁转发；
  - UNRESOLVED 拒绝；
  - 未受管直通；
  - 设备组按 `host_index` 升序加锁且全部检查；
  - `VGPU_VULKAN_DISABLE=1` 直通；
  - OOM 指标被记录。
- **验收（真机）**：
  1. 2 GiB 限额：循环分配 256 MiB，在限额边界被拒（记录被拒前的总量和 NVML 峰值）；
  2. 同 Pod 先用 CUDA 占 1 GiB，Vulkan 只能再分到约 1 GiB，反过来也一样；
  3. 主机内存类型在显存满时仍能分配成功；
  4. Vulkan 导出 + 同进程导入不误报 OOM；
  5. 多线程并发分配不超限；
  6. 两个进程并发分配不超限。
- **审计要点**：
  - 锁是否在驱动调用期间一直持有；
  - 每条返回路径是否都释放了锁（含 NVML 失败路径）；
  - 虚拟总额检查是否与 CUDA 路径一致（含清理重读），物理份额检查是否保留（D-5，第四轮改判；第五轮 Q-27 取消了物理份额检查）；
  - 是否没有维护任何每次分配的状态（主方案不需要）。

### V5 部署注入 —— 分支 `feat/vulkan-deploy-inject`

- **范围**：
  - 两个注册表的 gate；
  - 清单由 Go 生成并原子写入；
  - 经典 device-plugin 与 DRA 的挂载和环境变量；
  - Helm values 与 `docs/feature_gates.md`；
  - 用户文档 `docs/how_to_use_vulkan_workload.md`。
- **红测试**（Go）：
  - gate 关闭时不产生任何 Vulkan 挂载和环境变量；
  - gate 开启时清单路径、挂载目标、两个环境变量正确；
  - `library_path` 与预加载路径逐字相同（含自定义 `--container-manager-dir`）；
  - `DISABLE_VGPU_CONTROL` 的容器不注入；
  - **远程路径断言不含任何 Vulkan 项（L-8）**；
  - 清单写入的原子性与幂等。
- **验收**：`make lint`、相关 `go test` 通过；在测试集群上 gate 开启的 Pod 内能看到清单和环境变量，`VK_LOADER_DEBUG=layer vulkaninfo` 显示层被加载；确认 CDI 模式下 ICD 文件存在；确认用户自设 `VK_LOADER_LAYERS_ENABLE` 时的合并行为并写进用户文档。
- **审计要点**：
  - 挂载是否单文件（不能把整个 `/etc/vulkan/implicit_layer.d` 目录盖掉）；
  - gate 开启但清单生成失败时组件是否启动失败；
  - 远程路径的 diff 是否为零。

### V6 端到端与回归 —— 分支 `test/vulkan-e2e`（只加测试脚本和文档数据）

- **范围**：真机/集群端到端，以及全量回归。
- **必做**：
  - 补做 G0-1 的容器内确认：Pod 里的纯 Vulkan 进程能被现有 PID 归属逻辑算进本容器用量（V0 只测了宿主机）；
  - V4 的六项真机验收在集群里各跑一遍（device-plugin 一组、DRA 一组）；
  - 至少一个真实应用（Blender EEVEE 无头渲染或同类 Vulkan 计算负载）：无限额峰值 vs 有限额峰值、被拒次数、应用是否完成；
  - 被 `VK_LOADER_LAYERS_DISABLE=~implicit~` 关层的应用确认能被 `VK_LOADER_LAYERS_ENABLE` 开回；
  - 有条件时跑 Isaac Sim，作为 D-4 改判后的回归项（压低 `heapBudget` 时 PhysX 不死锁）；
  - CUDA 全量回归（`library/test` GPU 套件 + probes），确认纯 CUDA 行为不变；
  - **lupine 远程冒烟**：用新 .so 部署远程 GPU 服务端，跑一次远程 CUDA 样例，确认会话限额照常生效、provider 正常 `restore`。
- **产出**：全部数据写入 §9.4；给出 gate 提升 Beta 的建议。
- **审计要点**：
  - 每项是否有对照组；
  - 失败或否定结果是否也记录了；
  - 远程冒烟是否真的经过了 lupine（客户端 Pod 内不应能加载真实的 `libcuda`）。

---

## 9. 测试矩阵与数据记录

### 9.1 无 GPU 单测（CI 必跑）

- 位置：纯逻辑放 `library/test/nogpu/`（复用现有 `test-nogpu` 目标：退出码 0=PASS、77=SKIP，其他=FAIL）。依赖 Vulkan 头文件和模拟调用链的测试放 `library/test/vulkan/`，加独立 make 目标，并接入 CI 的同一阶段。
- 模拟方式：桩函数提供下一层 GIPA/GDPA、`get_device_snapshot`、按 `host_index` 取用量、`lock_gpu_device` 计数等。

### 9.2 真机测试

- 探针与端到端脚本放 `library/test/vulkan/probes/`、`library/test/vulkan/e2e/`。
- 每次运行记录：驱动版本、GPU 型号、loader 版本、内核、容器/宿主机、gate 与环境变量、原始输出。

### 9.3 SESSION（远程）模式回归

每个触碰 `library/` 的阶段都跑：

- `make -C library check-session-paths`；
- nogpu 下的 `test_session_paths`、`test_session_pids_concurrency`；
- `check_exported_symbols.sh`：确认两个 `lupinecr_*` 符号仍在。

V6 再加一次 lupine 远程冒烟（见 V6）。

### 9.4 测试数据记录区

> 实施者每阶段把数据追加到这里（不删旧数据，否定结果也写）。格式：日期、阶段、环境、方法、原始数据/摘要、结论。

#### 2026-12-04　V0　G0 门槛（宿主机）

**结论**：**G0-1、G0-2 通过，按 §7.2 进入 V1。** 但 G0-5 测出一个“不记在任何进程名下”的显存状态（下文发现 A），
它推翻 §6.5.3 的安全结论，需要在 V4 之前决策。

**环境**

| 项 | 值 |
|---|---|
| GPU | NVIDIA GeForce RTX 3080，10240 MiB |
| 驱动 | 595.84，开源内核模块（NVIDIA UNIX Open Kernel Module）；NVML 13.595.84 |
| Vulkan | loader 1.3.275（`libvulkan1` 1.3.275.0-1build1），设备 apiVersion 1.4.329，ICD 清单 `/etc/vulkan/icd.d/nvidia_icd.json` |
| 系统 | Ubuntu 24.04.3，内核 7.0.0-28-generic，QEMU 虚拟机（GPU 直通），**非容器** |
| 工具链 | gcc 13.3.0，`libvulkan-dev` 1.3.275；CUDA 13.0 头文件（驱动 API 13.2），只用于 G0-4、G0-5 |
| 背景负载 | 只有 Xorg 一个图形进程（NVML 4677632 字节） |

**方法**：探针在 `library/test/vulkan/probes/`，`./run_g0.sh <输出目录> [libvgpu-control.so]` 编译并跑完整矩阵。
探针 `dlopen` `libvulkan.so.1` 和 `libnvidia-ml.so.1`（`DT_NEEDED` 只有 libc），headless。NVML 用库优先使用的
`nvmlDeviceGet{Compute,Graphics}RunningProcesses_v3`。下面的字节数都是原始值。

**首项：ICD 自检**

```
RESULT ICD manifest_found=1 vkCreateInstance=ok vkCreateDevice=ok icd_library=libEGL_nvidia.so.595.84
```

**G0-1　纯 Vulkan 进程是否可见：通过**

进程内观察（`vk_probe commit 256`；第一行是创建实例前的基线）：

```
LIST before_instance graphics ret=0 n=1 [pid=1431 used=4677632]
LIST before_instance compute ret=0 n=0
LIST after_instance graphics ret=0 n=2 [pid=1431 used=4677632] [pid=10826 used=3735552]
LIST after_instance compute ret=0 n=0
LIST after_device graphics ret=0 n=2 [pid=1431 used=4677632] [pid=10826 used=10584064]
LIST after_device compute ret=0 n=1 [pid=10826 used=10584064]
```

`usedGpuMemory` 从未出现 `NVML_VALUE_NOT_AVAILABLE`（全部采样 `na_hits=0`）。

**纯 Vulkan 进程在 `vkCreateDevice` 之后同时出现在 compute 和 graphics 两个列表，数值相同**（只建实例时只在
graphics 列表）。只申请 compute-only 队列族的设备结果一样。为排除探针自身的影响，用一个**既不加载 NVML 也不加载
CUDA** 的进程（`vk_probe vkonly`，`libcuda_mapped=0`），由另一个进程观察（`external_observe.sh`）：

```
=== observer view at stage=allocated (vulkan pid=10898)
LIST watch graphics ret=0 n=2 [pid=1431 used=4677632] [pid=10898 used=279019520]
LIST watch compute ret=0 n=1 [pid=10898 used=279019520]
```

因此 V0 审计要点里“NVML compute 列表里不应出现该 PID”在这个驱动上**不能**作为“没有 CUDA 上下文”的判据，改用上面的
外部观察和进程映射。另外：进程内查 NVML 的探针会映射 `libcuda.so`，`LD_DEBUG` 显示它是被 `libnvidia-ml.so.1`
`dlopen` 的（只查了 `cuGetExportTable` 一个符号），与 Vulkan 无关。

**G0-2　是否立即提交：通过**

每种块大小 30 轮。每轮先做对照（同样的采样时刻、什么都不分配），再分配（不绑定、不访问），在 `vkAllocateMemory`
返回后的 0 / 1 / 10 / 100 ms 采样。通过 = 本进程 graphics 项增量 ≥ `allocationSize`。

| 块大小 | 0 ms | 1 ms | 10 ms | 100 ms | 增量 min = max（字节） | 对照样本有变化 | `vkAllocateMemory` 最长耗时 |
|---|---|---|---|---|---|---|---|
| 64 MiB | 30/30 | 30/30 | 30/30 | 30/30 | 67108864 | 0/120 | 8.4 ms |
| 256 MiB | 30/30 | 30/30 | 30/30 | 30/30 | 268435456 | 0/120 | 10.2 ms |
| 1 GiB | 30/30 | 30/30 | 30/30 | 30/30 | 1073741824 | 0/120 | 41.5 ms |

“0 ms”样本在返回后 ≤0.8 µs 开始、184～477 µs 结束（一次两列表加设备查询的时间）；1 ms / 10 ms / 100 ms 样本的实际
开始时刻最晚分别为 1.03 / 10.11 / 100.13 ms。

```
SAMPLE phase=control iter=0 target=0ms start_us=0.2 end_us=139.1 in_gfx=1 gfx=10584064 gfx_delta=0 ...
RESULT G0-2 size=67108864 target=0ms pass=30/30 min_delta=67108864 max_delta=67108864
```

连续分配（强制执行场景：分配之间不停顿，每次返回后立刻查一次；`short_samples` = 查到的增量小于已分配总量的次数）：

```
RESULT BURST size=67108864 allocated_blocks=100 allocated_bytes=6710886400 last_result=0 nvml_delta=6710886400 short_samples=0 min_excess=0
RESULT BURST size=1048576 allocated_blocks=500 allocated_bytes=524288000 last_result=0 nvml_delta=524288000 short_samples=0 min_excess=0
RESULT FILL size=268435456 allocated_blocks=38 allocated_bytes=10200547328 last_result=-2 nvml_delta=10200547328 short_samples=0 min_excess=0
```

最后一行是一直分配到被拒：第 39 块返回 `VK_ERROR_OUT_OF_DEVICE_MEMORY`，没有静默退到主机内存。

按内存类型（64 MiB 各分配一次）：

| 类型 | flags | 堆（DEVICE_LOCAL） | 本进程增量 | 设备总量增量 |
|---|---|---|---|---|
| 0 | 0x0 | 1（否） | 0 | 0 |
| 1、2 | 0x1 | 0（是，10 GiB） | 67108864 | 67239936 |
| 3、4 | 0x6、0xe | 1（否） | 0 | 131072 |
| 5 | 0x7 | 2（是，246 MiB，BAR） | 67108864 | 67239936 |

与 §6.5.1 的显存类型掩码一致：DEVICE_LOCAL 堆（含 BAR 类型）记账，主机内存类型不记账。

**G0-3　释放时延**

`vkFreeMemory` 返回后背靠背轮询，每一轮都在**第一次查询**时已消失（所以下面的数就是一次查询的耗时，时延的上界）：

| 块大小 | min / avg / max（ms） | 3 s 内未消失 |
|---|---|---|
| 64 MiB | 0.165 / 0.186 / 0.236 | 0/30 |
| 256 MiB | 0.177 / 0.205 / 0.269 | 0/30 |
| 1 GiB | 0.190 / 0.239 / 0.328 | 0/30 |

**G0-4　CUDA 与 Vulkan 同进程：通过（两列表同值）**

进程用量（字节）。两种创建顺序下，只要进程出现在两个列表里，`gfx == comp` 每一步都成立：

| 步骤（vk 先） | graphics | compute | 步骤（CUDA 先） | graphics | compute |
|---|---|---|---|---|---|
| vk 设备 | 10584064 | 10584064 | CUDA 上下文 | 不在列表 | 226492416 |
| vk 分配 256 MiB | 279019520 | 279019520 | CUDA 分配 512 MiB | 不在列表 | 763363328 |
| CUDA 上下文 | 505511936 | 505511936 | vk 设备 | 773947392 | 773947392 |
| CUDA 分配 512 MiB | 1042382848 | 1042382848 | vk 分配 256 MiB | 1042382848 | 1042382848 |
| CUDA 释放 | 505511936 | 505511936 | CUDA 释放 | 505511936 | 505511936 |
| vk 释放 | 237076480 | 237076480 | vk 释放 | 237076480 | 237076480 |

对照（只有 CUDA）：进程始终不在 graphics 列表。数值是进程级总量，现有按 PID 去重的前提成立；由 G0-1 可知，
**任何**建了设备的 Vulkan 进程都靠这个去重避免算两遍。

**G0-5　导入内存记在谁头上**

观察进程只用 NVML，不持有任何 GPU 资源；块大小 256 MiB；“A/B 增量”相对双方就绪时的基线。

| 场景 | 导出方分配后 | 导入后 | 导出方释放、导入方仍持有 | 导入释放后 |
|---|---|---|---|---|
| Vulkan→Vulkan 同进程 | +256 | +256（不重复计） | +256 | 0 |
| Vulkan→Vulkan 跨进程 | A +256，B 0 | A +256，B 0 | A 0，**B +256**（A 销毁设备、退出后不变） | B 0 |
| CUDA→Vulkan（opaque fd，`VkResult=0`）同进程 | +256 | +256 | +256 | 0 |
| CUDA→Vulkan 跨进程 | CUDA +256，Vulkan 0 | 不变 | CUDA 0，**Vulkan +256** | 0 |
| Vulkan→CUDA（`CUresult=0`）同进程 | +256 | +256 | +256 | 0 |
| Vulkan→CUDA 跨进程 | Vulkan +256，CUDA 0 | 不变 | Vulkan 0，**CUDA +256** | 0 |

只要还有一个进程持有内存对象（`VkDeviceMemory` 或 CUDA 映射），这块显存在 NVML 里**恰好记一次**：原分配方持有时记
在它名下，它释放后转到导入方。导入本身不增加设备总用量。跨进程时若导出方不在本容器（会话）内，它持有期间这块内存
不计入导入方。

CUDA 经 dma-buf 导出（`cuMemGetHandleForAddressRange`）返回 801（`CUDA_ERROR_NOT_SUPPORTED`），该路径在这张卡上
没有测到。

**发现 A：只剩导出 fd 时，显存仍被占用但不记在任何进程名下**

分配可导出内存 → 导出 fd → 释放内存对象、保留 fd，重复 4 次：

```
OBS step=round1_alloc_export_free_keep_fd self[... gfx=10584064 comp=10584064 d_gfx=0 d_comp=0] dev=697303040 d_dev=263192576
OBS step=round4_alloc_export_free_keep_fd self[... gfx=10584064 comp=10584064 d_gfx=0 d_comp=0] dev=1502609408 d_dev=1068498944
OBS step=all_orphan_fds_imported self[... gfx=1084325888 comp=1084325888 d_gfx=1073741824 d_comp=1073741824] dev=1503133696 d_dev=1069023232
OBS step=orphan_fds_closed self[... d_gfx=0 d_comp=0] dev=428867584 d_dev=-5242880
```

（最后一行来自第二半段：重新制造 4 个只剩 fd 的分配后，直接关 fd。）设备总用量涨了 1 GiB，进程用量一直是基线；
导入后才重新记到进程名下，关闭 fd 才真正释放。CUDA 的 `cuMemCreate` → `cuMemExportToShareableHandle` →
`cuMemRelease` 行为完全相同（`46_cuda_orphan.log`）。

后果：按进程用量做检查时，循环“分配、导出、释放”每次都能通过，最后再导入（按 §6.5.3 直通），实际占用可以超过限额。
§6.5.3 的“导入直通不会成为绕过限额的通道”因此不成立（单看导入这一步仍不新占显存）。

**这在当前的 CUDA 限额路径上就能复现**（本分支构建的 `libvgpu-control.so`，库代码与 main 相同；宿主机预加载，
`CUDA_MEM_LIMIT=1g`，兼容模式 0）：

```
# 对照：不释放句柄，第 4 个 256 MiB 被拒
RESULT CU-ORPHAN keep=1 refused_at_round=4 CUresult=2
# 导出后释放：8 个共 2 GiB 全部成功，库看到的进程用量一直是 226492416
OBS step=round8_create_export_release_keep_fd self[... comp=226492416 d_comp=0] dev=231170048 d_dev=0
```

（预加载下观察进程的 `dev` 是库归属后的用量；设备总量的实际上涨见上面不带库的一组。）本期只记录，不修。

**G0-6　设备基线开销**

| 阶段 | 本进程 `usedGpuMemory` | 设备总用量相对创建实例前 |
|---|---|---|
| `vkCreateInstance` 后 | 3735552（3.6 MiB） | +12910592（12.3 MiB） |
| `vkCreateDevice` 后（graphics 或 compute-only 队列） | 10584064（10.1 MiB） | +34406400（32.8 MiB） |
| 一次空 submit 后 | 10584064 | — |
| 对照：同进程只有 CUDA primary context | 226492416（216 MiB） | +234749952（223.9 MiB） |

**NVML 的进程用量不包含全部驱动开销**：每个 Vulkan 设备约有 22.7 MiB 只体现在设备总量里；每次分配还使设备总量比进程
用量多涨约 `allocationSize/512`（64 MiB → 128 KiB，256 MiB → 512 KiB，1 GiB → 2 MiB，各 30 轮中 29 轮如此，首轮为 0）。§3.2 表中“驱动内部开销自动计入”只对记在进程名下的部分成立。

**G0-7　查询耗时**

宿主机，持有进程是 N 个 `vk_probe hold 16`（各一个 Vulkan 设备 + 16 MiB），另有 Xorg；每组 2000 次、间隔 1 ms，
单位 µs，P50 / P99。“列表对”是不带库时 compute + graphics 两次枚举；“钩子”是预加载库、配 9 GiB 限额后的
`nvmlDeviceGetMemoryInfo`，即设备锁 + 原始查询（P50 11～16）+ `get_used_gpu_memory_by_device`。

| N | 列表对（裸） | 钩子，模式 0（host） | 钩子，模式 2（cgroup v2） | 钩子，模式 102（cgroup v2 + open kernel） |
|---|---|---|---|---|
| 0 | 54 / 164 | 124 / 207 | 177 / 321 | 251 / 375 |
| 1 | 124 / 341 | 205 / 312 | 274 / 371 | 418 / 507 |
| 8 | 625 / 920 | 722 / 865 | 874 / 1024 | 1468 / 2190 |
| 32 | 2854 / 4010 | 2931 / 3605 | 3372 / 4240 | 5565 / 8318 |

列表枚举约每进程 85 µs，是主要部分。cgroup 模式是在宿主机上模拟的（`/proc` bind 到
`/etc/vgpu-manager/.host_proc`，持有进程与观察进程在同一个 cgroup），容器内的数字留到 V6。每组都核对了
`total=9663676416`（限额确实生效），归属结果逐字节吻合，例如：

```
RESULT G0-7 mode=2 MEMINFO ret=0 total=9663676416 used=0            # N=0，Xorg 在别的 cgroup
RESULT G0-7 mode=2 MEMINFO ret=0 total=9663676416 used=875560960    # N=32 = 32 × 27361280
```

模式 102 多算了 Xorg 的 4677632：宿主机上没有 PID 命名空间隔离，open-kernel 回退判据会认它；这是在宿主机模拟的
局限，不代表容器内行为。第一次跑 G0-7 时脚本把限额变量名写错（应为 `CUDA_MEM_LIMIT`），钩子退化成直通，那组数据
已作废；`run_g0.sh` 现在在限额没生效时直接失败。

**G0-8　1.0 实例的 deviceUUID：补开后有效**

每种配置单独进程；“预填”指调用前把 `deviceUUID` 填成该字节。UUID 已脱敏，“有效”指与 NVML 的 GPU UUID 一致。

| 实例 | 开启的扩展 | `vkGetPhysicalDeviceProperties2`（GIPA） | `…Properties2KHR`（GIPA） |
|---|---|---|---|
| 1.0 | 无 | 非 NULL，**不写** `deviceUUID`（预填 0x00 读到全零，预填 0xAA 读到全 0xAA） | NULL |
| 1.0 | 只开 properties2 | **有效** | 有效 |
| 1.0 | 只开 external_memory_capabilities | 写成全零 | NULL |
| 1.0 | 两个都开 | **有效** | 有效 |
| 1.1（参照） | 无 | 有效 | NULL |

与 §6.3 第 2 点、P-6 的差异：在这个驱动和 loader 上只开 `VK_KHR_get_physical_device_properties2` 就够了；
什么都不开时结构体是“没被写”，层里必须先清零再判零。D-3 不需要改。这是应用侧测量，层里经下一层 GIPA 调用的结果
在 V2 复核。

**未覆盖**：容器内（按本阶段范围挪到 V6）；多卡；MIG；闭源内核模块和其他驱动版本；设备组。

#### 2026-12-04　V1　构建与透传层骨架

分支 `feat/vulkan-layer-skeleton`。对比基线是 `main` 的 `ca5a465`。

**环境**：单测在无 GPU 的开发容器（16 核，gcc，cppcheck 2.13.0）；真机与产物对比在 V0 的宿主机（RTX 3080，驱动
595.84，loader 1.3.275，CUDA 13.0 头文件）。附带头文件为 Vulkan-Headers `v1.4.370`。

**红测试（实现之前）**：6 项全部失败，库产物里没有任何 Vulkan 代码。`test_vk_dlsym` 的 33 个检查里只有“库导出
`vkNegotiate…`”这一条是红的，其余“`vk*` 名字不落到本库”是回归护栏，实现前后都应通过。

**实现之后**：`make test-vulkan` 6 PASS / 0 SKIP / 0 FAIL。

**变异对照**（测试机，逐个破坏实现再跑 `test-vulkan`；未改时与还原后均为 6 pass）：

| 破坏 | 变红的测试与失败信息 |
|---|---|
| 不注册 atfork 重置 | `test_vk_fork`：child could not re-enter the layer（`SIGALRM`，死锁） |
| 销毁后按句柄删除登记 | `test_vk_dispatch`：destroy removed the new instance with the old handle |
| 先删登记再转发销毁 | `test_vk_dispatch`：instance entry removed before forwarding |
| 不设线程局部 pending GIPA | `test_vk_fallback`：pending GIPA not used during create |
| 不推进 `pLayerInfo` | `test_vk_dispatch`：pLayerInfo not advanced before forwarding |
| 对别的层名返回 SUCCESS | `test_vk_enumerate`：NULL layer name = 0 |

**产物对比**（测试机，同样的编译参数）：

```
== nm -D defined: main=944 layer=945 off=944
main -> layer:
> T vkNegotiateLoaderLayerInterfaceVersion
main -> OFF:
(identical)
== undefined symbols main -> layer        （无差异）
三者 NEEDED 均为：libc.so.6 ld-linux-x86-64.so.2
lupinecr_cuda_symbol_v1、lupinecr_get_lupine_provider_v1、dlsym 仍在
.init_array / .fini_array 大小与 main 相同（8 字节）
```

`check_exported_symbols.sh` 的开关分支两个方向都验证过会失败：ON 产物按 OFF 检查、OFF 产物按 ON 检查都报 FAIL。

**真机加载**（`library/test/vulkan/e2e/run_layer_passthrough.sh`；清单写在临时目录，用 `VK_ADD_LAYER_PATH` +
`VK_INSTANCE_LAYERS` 显式加载，没有写系统目录）：

```
INFO | LAYER:      Insert instance layer "VK_LAYER_VGPU_MANAGER_vgpu" (.../libvgpu-control.so)
[vGPU VERBOSE(...|layer.c:133)]: vulkan layer: instance 0x5fbca77094d0 created
INFO | LAYER:      Inserted device layer "VK_LAYER_VGPU_MANAGER_vgpu" (.../libvgpu-control.so)
[vGPU VERBOSE(...|layer.c:201)]: vulkan layer: device 0x5fbca7f69410 created
```

四种配置：`baseline`（什么都不设）、`available`（能找到层但不启用）、`enabled`、`preloaded`（启用且同一个文件同时
在 `LD_PRELOAD` 里，会话目录临时指定、不设限额）。

| 比较 | `vulkaninfo --summary`（71 行） | `vulkaninfo` 全量（3108 行） | 探针 RESULT/MEM 行（59 行） |
|---|---|---|---|
| baseline → available | 只多层清单里的本层（及列宽） | 同左，另有下述 `usage` 一行 | 0 差异 |
| available → enabled | **0 差异** | 仅 1 处 `usage` 数值 | **0 差异** |
| available → preloaded | **0 差异** | 仅 1 处 `usage` 数值 | **0 差异** |

那处 `usage` 属于 llvmpipe（CPU 设备，15.61 GiB 堆即主机内存）；不加载任何层连跑 4 次，它同样每次不同。探针覆盖
`icd`、`info`、`uuid`、全部内存类型、64 MiB 提交 3 轮、连续分配 16 块。

预加载与 loader `dlopen` 同一路径时只有一份映射（§3.3 的前提）：

```
executable mappings=1 distinct inodes=1
```

**静态检查**

| 检查 | 结果 |
|---|---|
| `check-hook-consistency`、`check-session-paths`、`check-abi-signatures`（CUDA 13.0） | PASS |
| `cppcheck`（开发容器和测试机各一次，含 `src/vulkan/` 两个文件） | 通过，零发现 |
| `check-struct-layout`（CUDA 13.0 头文件，比 `cuda-subset.h` 旧，预期失败） | 4 项：`CUDA_EVENT_RECORD_NODE_PARAMS` 16/8、`CUDA_EXT_SEM_SIGNAL_NODE_PARAMS_v2` 32/24、`CUDA_EXT_SEM_WAIT_NODE_PARAMS_v2` 32/24、`CUDA_HOST_NODE_PARAMS_v2` 32/16 |
| `check-exports`（含新增的 `NEEDED` 断言） | PASS |

`check_session_paths.sh` 原来只扫 `src/*.c`，且预处理失败会静默通过；本阶段让它覆盖 `src/vulkan/` 并带上附带头
文件的包含路径。对照：在 `src/vulkan/` 里临时放一个编译期拼接的路径，检查报 FAIL。

**无 GPU 测试与 sanitizer**

在开发容器上跑。`test-nogpu`、`test-sanitize` 里有几项纯仿真的 delta 测试（只依赖头文件，本分支没改它们及其依赖）
本来就接近默认 120 s 的单项超时：空载单独运行 `test_delta_gen_campaign` 87 s、`test_delta_gen_hard` 88 s、
`test_delta_transients_heavy` 33 s，且会占满全部核心。机器上有其他负载时它们以 `rc=124` 超时。

| 命令 | 结果 |
|---|---|
| `test-nogpu`（默认超时，与另一套 ASan 构建并行） | 20 PASS / 2 FAIL（`gen_campaign`、`gen_hard` 超时） |
| `test-nogpu`（默认超时，串行重跑） | **22 PASS / 0 SKIP / 0 FAIL** |
| `test-sanitize`（默认超时） | 无 GPU 部分 20 PASS / 2 FAIL（同上两项超时），`make` 中断，Vulkan 部分未跑到 |
| `test-sanitize TEST_TIMEOUT=900` | **27 PASS / 1 SKIP / 0 FAIL**（22 + 6；SKIP 为 `test_vk_dlsym`：插桩库不导出 `dlsym`） |
| `check-exports` | PASS |
| `BUILD_VULKAN_LAYER=OFF`：`check`、`check-exports`、`test-nogpu`（`TEST_TIMEOUT=900`） | PASS；`test-nogpu` 22 PASS；`test-vulkan` 打印 SKIP |
| `BUILD_VULKAN_LAYER=OFF`：`test-sanitize TEST_TIMEOUT=900` | 22 PASS / 0 SKIP / 0 FAIL；`test-vulkan` 打印 SKIP |

`test-sanitize` 默认超时在这台容器上没有通过过一次完整运行，通过的是放宽单项超时的那次。

**补证 1：默认超时下的 `test-sanitize` 超时是既有问题。** 在 `main`（`ca5a465`）的独立 worktree 上、容器空载
（开始时 1 分钟负载 1.20，期间没有其他构建）用默认超时跑 `make test-sanitize`：**20 PASS / 0 SKIP / 2 FAIL**，
失败的同样是 `test_delta_gen_campaign`、`test_delta_gen_hard`（`rc=124`）。耗时约 9 分半。

**补证 2：`check_session_paths.sh` 确实扫描了 `src/vulkan/`。** 变异：在 `src/vulkan/layer.c` 末尾临时加
`static const char *const vgpu_vk_mutation = "/tmp" "/vgpu_vk_mutation";`（不提交）。

```
[FAIL] 1 compile-time path(s) bypass session_path():
         layer.c: "/tmp" "/vgpu_vk_mutation"
```

还原后 `PASS`。对照：同一处变异用 `main` 上的旧脚本检查报 `PASS`，说明抓到它的是本阶段扩展的扫描范围。

**SESSION 回归（§9.3）**：`check-session-paths` PASS；`test_session_paths`、`test_session_pids_concurrency` PASS；
两个 `lupinecr_*` 符号仍导出。

**对 V0 记录的更正**：上面 V0 的 G0-5 结论“只要还有一个进程持有内存对象就恰好记一次”“原持有方释放后转到导入方”
不成立。孤儿导出方案的 S0 spike（`library_orphan_export_accounting_design.md` §10 发现 A，分支
`spike/orphan-export-epoll`）测得：原分配方放掉之后，只要还有任何导出 fd 拷贝开着，显存就不记在任何进程名下，
即使已被导入；最后一个拷贝关闭后才记到持有者。V0 那组场景没有留下 fd 拷贝，所以看不出来。

**未覆盖**：容器内；把层做成隐式层并用 `enable_environment` 启用（V5）；多卡、设备组。

#### 2026-12-04　V2　物理卡映射

分支 `feat/vulkan-physdev-map`，从 V1 头拉出并并入 `21b30c6`。

**实现**：`src/vulkan/physdev.c`（+ `include/vulkan/physdev.h`）按 §6.3；`layer.c` 的 `vkCreateInstance` 入口调
`load_necessary_data()`，1.0 实例补开扩展（拷贝一份 create info，应用的结构不改），下层成功后登记实例、调
`init_devices_mapping()`、对全部物理卡预解析；销毁时先删物理卡缓存再删实例登记。

**红测试**（实现之前）：V1 的 6 项通过，新增 `test_vk_physdev` 70 个检查 23 个失败。**实现后** `test-vulkan`
7 PASS / 0 SKIP / 0 FAIL。

**真机映射**（`library/test/vulkan/e2e/run_physdev_map.sh`；RTX 3080，驱动 595.84，loader 1.3.275；单卡机器，
用占位 UUID 改变槽位；每个场景用独立临时会话，跑完 `/etc/vgpu-manager/config` 仍不存在）：

| `MANAGER_VISIBLE_DEVICES` | 层内结果 |
|---|---|
| `<gpu>` | host device 0 |
| `<fake>,<fake>,<gpu>` | host device 2 |
| `<other>,<gpu>` | host device 1 |
| `<gpu>,<other>` | host device 0 |
| `<other>` | is not this container's（UNMANAGED） |
| `<gpu>`，同时 `CUDA_VISIBLE_DEVICES=""` | host device 0（CUDA 的可见性不影响 Vulkan 映射） |

双卡场景在这台机器上无法覆盖。

**G0-8 层内复核**（下一层 GIPA 取到的函数、层内调用）：五种实例（1.0 不开任何扩展 / 只开 properties2 / 只开
external_memory_capabilities / 两个都开 / 1.1）层内都解析出 `host device 0`，没有一次 `no UUID`。补开日志：

| 场景 | loader 不在全局作用域 | loader 在全局作用域（`PROBE_VK_GLOBAL=1`） |
|---|---|---|
| 1.0 不开任何扩展 | 补 properties2 | 补 properties2 + capabilities |
| 1.0 只开 properties2 | 不补 | 补 capabilities |
| 1.0 只开 capabilities | 补 properties2 | 补 properties2 |

向应用的 loader 查询扩展（`dlsym(RTLD_DEFAULT, ...)` 后在 `vkCreateInstance` 内调用）在全局作用域场景实际执行过，
没有死锁。

**两点与设计表述不完全一致的实测**

- 用 `RTLD_LOCAL` `dlopen` `libvulkan`（很多引擎和本仓库探针都是这样）时，`dlsym(RTLD_DEFAULT, ...)` 找不到 loader，
  `external_memory_capabilities` 不会被补开；在 595.84 上只靠 properties2 仍拿到有效 UUID。按规范这个扩展是
  `VkPhysicalDeviceIDProperties` 的来源，别的驱动上可能落到 UNRESOLVED（拒绝分配）。
- §6.3 说“应用看到的扩展视图不变”：应用自己的扩展列表没有被改，但它**能观察到**补开的效果——经层后，什么都没开的
  1.0 实例上 `vkGetPhysicalDeviceProperties2KHR` 经 GIPA 非 NULL 且写入 UUID（V0 不带层时为 NULL / 不写）。

**直通回归**（`run_layer_passthrough.sh`，V2 的 .so）：`available` 对 `enabled` / `preloaded`，`vulkaninfo --summary`
0 差异、全量 1 处 llvmpipe 主机内存读数、探针结果 42 行 0 差异；预加载与层仍是一份映射。脚本改为给启用层的场景指定
临时会话目录（层现在会加载库配置），并从比较里去掉 `uuid` 子命令（1.0 实例的结果是本阶段有意改变的）。

**无 GPU 检查**

| 命令（开发容器，空载） | 结果 |
|---|---|
| `make check` | 通过；`cppcheck` 实际分析了 `src/vulkan/` 三个文件；两项依赖 `<cuda.h>` 的检查 SKIP |
| `test-nogpu`（默认超时） | 22 PASS / 0 SKIP / 0 FAIL |
| `test-vulkan` | 7 PASS / 0 SKIP / 0 FAIL（`test_vk_physdev` 72 个检查） |
| `check-exports`，开关 ON 与 OFF | PASS；`NEEDED` 不变 |
| `test-sanitize TEST_TIMEOUT=900` | 28 PASS / 1 SKIP / 0 FAIL（SKIP 为 `test_vk_dlsym`）；之后补强的缓存断言又单独以 `SANITIZE=ON` 跑过 `test-vulkan`：6 PASS / 1 SKIP |

默认超时下的 `test-sanitize` 本阶段没有再跑（V1 补证已确认两项 delta 仿真超时是 `main` 上的既有问题）。

**变异对照**（测试机；未改与还原后 `test-vulkan` 全过）

| 破坏 | 变红的检查 |
|---|---|
| ID 结构不清零 | the ID struct was not zeroed before the call |
| 缓存 UNRESOLVED | UNRESOLVED was cached |
| 不查 vendor | Properties2 called on a non-NVIDIA device |
| 不调 `load_necessary_data` | load_necessary_data not run before the driver |
| 下层创建前就 `init_devices_mapping` | init_devices_mapping after a failed create |
| 不问 loader 就补 capabilities | unsupported extcaps added |
| 不补 properties2 | 1.0 … props2=0 |
| 1.0 实例用 core 名 | 1.0 instance: core=1 khr=0 |
| 销毁实例不清缓存 | **起初没有变红**：缓存键含实例登记 id，旧条目永远匹配不上，只是泄漏。补了条目数断言后变红：the instance's devices outlived it |

**未覆盖**：双卡 / 多卡、设备组、容器内。

#### 2026-12-04　V2 修正　RTLD_LOCAL 打开的 loader

问题：应用以 `RTLD_LOCAL` 打开 libvulkan（volk、Python ctypes 都这样）时，`dlsym(RTLD_DEFAULT)` 找不到 loader 的
`vkEnumerateInstanceExtensionProperties`，1.0 实例不会补开 `VK_KHR_external_memory_capabilities`。按 §6.3 第 2 条改为：
全局找不到时用 `dlopen("libvulkan.so.1", RTLD_NOW | RTLD_NOLOAD)` 取已加载的 loader，经真实 `dlsym` 查，用完 `dlclose`。

**测试方法**

- 单测（`test_vk_physdev` 的 RTLD_LOCAL 场景）：假 loader `fake_vulkan` 带 soname `libvulkan.so.1` 并实现扩展枚举，
  测试以 `RTLD_LOCAL` 打开它，桩的 `get_real_dlsym` 切到真 `dlsym`。三项断言：没有 loader 时只补 properties2、且之后
  `RTLD_NOLOAD` 仍找不到 loader（层没有加载任何库）；`RTLD_LOCAL` 的 loader 被问到、capabilities 被补开；测试关闭自己的
  句柄后 `RTLD_NOLOAD` 找不到它（层没有留引用）。
- 真机（RTX 3080 / 595.84，单卡）：`run_physdev_map.sh` 的 G0-8 local 场景（探针默认以 `RTLD_LOCAL` 打开 libvulkan）
  新增"补开 capabilities"的期望；另用 Python ctypes（默认 `RTLD_LOCAL`）建 1.0 实例。

**结果**

| 项目 | 修正前 | 修正后 |
|---|---|---|
| 单测 `test_vk_physdev` | 85 项检查 2 项失败（extcaps=0、loader 未被询问） | 85 项全过 |
| 真机 G0-8 local 场景 | 只补 `properties2`，缺 capabilities | 三种 1.0 实例都补开所需扩展；五种实例都映射到 host 0 |
| 真机 Python ctypes 1.0 实例 | — | 补开 `properties2` 与 `capabilities`，映射到 host 0 |

修正后的真机 local 场景层内日志：

```
vulkan layer: 1.0 instance, also enabling VK_KHR_external_memory_capabilities
vulkan layer: 1.0 instance, also enabling VK_KHR_get_physical_device_properties2
vulkan layer: 1.0 instance, also enabling VK_KHR_get_physical_device_properties2 VK_KHR_external_memory_capabilities
vulkan physical device <gpu> => host device 0   (x5)
```

提交前检查（开发容器）：`check` 通过；`test-nogpu` 22 通过；`check-exports` 在开关 ON 与 OFF 下都通过，`NEEDED` 仍为
`libc.so.6 ld-linux-x86-64.so.2`；`test-sanitize TEST_TIMEOUT=900` 28 通过 / 1 跳过（插桩库不导出 `dlsym`，`test_vk_dlsym`
按设计跳过）。测试机上 `test-vulkan` 7 项全过。

**变异对照**

| 破坏 | 变红的检查 | 在哪里能测出 |
|---|---|---|
| 去掉 `dlclose` | the layer kept a reference to the loader | 开发容器 |
| 去掉 `RTLD_NOLOAD`（会真正加载 loader） | no loader loaded: extcaps=1 | 只有装了 libvulkan 的机器：开发容器里没有 `libvulkan.so.1`，`dlopen` 加载不到任何东西，测不出来 |

#### 2026-12-04　V3　显存属性与预算报告

分支 `feat/vulkan-memprops`（从 V2 修正后的头拉出）。实现 §6.4。

- `vk_budget.h`：两个纯函数，`vgpu_vk_clamp_heaps`（每个显存堆不超过上限）和 `vgpu_vk_budget_usage`（D-4 公式，无溢出）。
  第四轮按 Q-9 改判：后者换成 `vgpu_vk_budget`（压低 `heapBudget`，`heapUsage` 不动），见 §6.4 与本节末尾的第四轮记录。
- `hooks_memory.c`：`vkGetPhysicalDeviceMemoryProperties`、`_2`、`_2KHR` 三个入口；KHR 别名与 core 名路由到同一函数。转发时，
  1.0 实例走下一层的 KHR 名，1.1 及以上走 core 名，与 `Properties2` 用同一个选择函数。
- 上限取 `real_memory`（第五轮 Q-27 后改为 `total_memory`）；未受管、UNRESOLVED（报告不阻断，分配在 V4 拒绝）或 `memory_limit == 0` 时不改。
- 只有链里带预算结构时才查 NVML；查询经新增的 `get_used_gpu_memory_by_host_index()`，它与 `get_used_gpu_memory()`
  共用"取 NVML 句柄"那一段，最终仍是 `get_used_gpu_memory_by_device()`；不加锁；取不到 NVML 句柄时原样返回驱动的预算值
  （堆大小照样压）。

**单测**（`test_vk_memprops`，76 项检查）：纯函数（含 `uint64` 两端溢出、驱动可用量更小、超限归零）；1.0 入口与 `_2` 都压显存堆、
主机堆和小于上限的显存堆不动；无限额、未受管不动且不查用量；oversold 压到 `real_memory`（第五轮 Q-27 后为 `total_memory`）；预算公式、`heapBudget` 不变、
主机堆预算不变、只查一次用量、不加锁；NVML 失败时预算原样、堆照压；无预算结构时不碰 `pNext` 里的其他结构、不查用量；
KHR 别名同一函数且 1.0 实例转发到下一层 KHR。红测试提交时 11 项失败。

**真机**（RTX 3080 10 GiB / 595.84，宿主机，`MANAGER_COMPATIBILITY_MODE=0`：卡上所有进程都算本容器，用来模拟"同 Pod
另一进程"；`run_memprops.sh`）：

| 场景 | 堆 0（显存）size / budget / usage / 可用（MiB） | 堆 2（显存，246 MiB BAR） |
|---|---|---|
| 不加载层 | 10240 / 9849 / 0 / 9849 | 不变 |
| 层，无限额 | 10240 / 9849 / 0 / 9849（与不加载逐字相同） | 不变 |
| 层，`CUDA_MEM_LIMIT=2g` | **2048** / 9849 / 7809 / **2039** | 不变（驱动可用 240 < 上限余量） |
| 层，`4g` + `RATIO=2` + oversold | **2048**（`real_memory`）/ 9849 / 7809 / 2039 | 不变 |
| ↑ 该行第五轮 Q-27 后不再成立 | 改为压到 `total_memory`（4096），预算按总额算；新数据见 §9.4 第五轮一节 | |
| 层，`2g`，另一进程（不加载层）占 512 MiB | 2048 / … / 可用 **1517**（减少 522） | 不变 |

`vulkaninfo`（`2g`）显示 `memoryHeaps[0]: size = 2.00 GiB, budget = 9.62 GiB, usage = 7.63 GiB`；llvmpipe 的堆不受影响。

**预算查询耗时**（`vk_probe budget 2000`，每次一个带预算结构的 `vkGetPhysicalDeviceMemoryProperties2`）：

| 条件 | p50 | p99 | max |
|---|---|---|---|
| 不加载层 | 9.5 µs | 16.4 µs | 51.4 µs |
| 层 + 限额，卡上 1 个 GPU 进程 | 81.1 µs | 108.4 µs | 394.2 µs |
| 层 + 限额，卡上 9 个 GPU 进程 | 650.4 µs | 713.6 µs | 9932.7 µs |

增量约 70 µs/进程，与 G0-7 的 85 µs/进程一致（耗时来自 NVML 进程枚举）。

**调用频率**：`vulkaninfo` 整个运行只走了 1 次预算路径（每个显存堆一行 DETAIL 日志，共 2 行）。`vkcube` 只能在窗口系统下运行
（无无头 WSI），本阶段没测；按每帧查一次预算的分配器估算（常见做法是每帧刷新一次预算）：60 fps、卡上 9 个进程时约
39 ms/s（每帧 0.65 ms），32 个进程时按线性外推约每帧 2.3 ms。是否需要缓存属性能取舍，按 §6.4 不自行加缓存，列为待拍板事项；
真实应用（Blender）的调用频率在 V6 补测。

**回归**：在共用脚手架（`e2e/common.sh`）上重跑 V2 映射脚本（全部场景映射正确、G0-8 五种实例都解析出 host 0）和 V1 直通脚本
（`vulkaninfo --summary` 启用与否 0 差异；全量只差 llvmpipe 主机堆的 2 个读数；探针 42 行 0 差异；预加载与层仍是同一份映射）。

**提交前检查**（开发容器）：`check` 通过（cppcheck 分析了 `hooks_memory.c` 与 `cuda_hook.c`）；`test-nogpu` 22 通过；
`check-exports` 开关 ON/OFF 都通过，`NEEDED` 不变；`test-sanitize TEST_TIMEOUT=900` 29 通过 / 1 跳过（`test_vk_dlsym`，插桩库按设计跳过）。

**变异对照**（开发容器，`test_vk_memprops`）

| 破坏 | 变红的检查 |
|---|---|
| 同时压低 `heapBudget` | heapBudget changed (D-4) |
| 报告路径加设备锁 | a report took the device lock |
| NVML 失败仍改预算 | budget changed without usage |
| 上限用 `total_memory`（第四轮的变异；第五轮 Q-27 后这正是实现，此行不再是变异） | oversold: 4294967296, not real_memory |
| 压所有堆 | host heap changed |
| 无预算结构也查用量 | usage read without a budget structure |
| 去掉驱动可用量下限 | driver's lower bound lost |
| 1.0 入口不压 | 1.0 device-local heap 10737418240 |

**未覆盖**：多卡、设备组、容器内；`get_used_gpu_memory_by_device` 内部某个进程列表枚举失败时只少算该列表（既有行为），
报告路径无法区分，按部分用量计算。

#### 2026-12-04　V4　分配执行

分支 `feat/vulkan-alloc-limit`（从 V3 头拉出）。实现 §6.5、§6.6 的运行时退出开关、§6.8 的指标。

- `vk_budget.h` 新增三个纯函数：`vgpu_vk_vram_types`（显存类型掩码，含 ReBAR）、`vgpu_vk_is_import`（导入分类全表，含伪导入）、
  `vgpu_vk_over_limit`（不回绕的限额判定）。
- `vkCreateDevice` 时在设备登记里记下：下一层 `vkAllocateMemory`、成员（设备组且包含创建者时为全部成员，否则只有创建者）、
  显存类型掩码。掩码用下一层**原始**的 `vkGetPhysicalDeviceMemoryProperties` 计算，不受 V3 压堆影响；设备交给应用前就已设好。
- `hooks_alloc.c`：按 §6.5.2 的顺序判定；受管成员按 `host_index` 升序、去重后逐个 `lock_gpu_device`，持锁查
  `get_used_gpu_memory_by_host_index`（V3 新增的同一个封装）并判定，持锁转发，最后逆序解锁。
  - 超限：`metrics_record_oom(…, METRICS_OOM_TOTAL_LIMIT)`，返回 `VK_ERROR_OUT_OF_DEVICE_MEMORY`。
  - NVML 失败、UNRESOLVED：拒绝（C-5）。
  - 不计 `vmem_used`（D-5；第四轮按 Q-10 改为与 CUDA 一致地计入虚拟总额检查，见 §6.5 与第四轮记录）。
  - 不维护任何每次分配的状态。
- `VGPU_VULKAN_DISABLE=1`：每次 `vkCreateInstance` 读一次，原子保存；为 1 时分配与 V3 的属性报告都只转发（首次切换为 1 时记 WARNING）。
- 取锁失败沿用 CUDA 路径的既有做法：`lock_gpu_device` 自己记 ERROR，判定照常进行，只是没有串行化（见下"偏离"）。

**单测**（`test_vk_alloc`，153 项检查；红测试提交时 32 项失败）：纯函数（掩码 0x5 含 ReBAR、限额边界与两端回绕、导入全表含伪导入与链中靠后的导入、
导出不是导入）；未超限持锁转发（驱动调用时持 1 把锁）、超限拒绝且锁全部释放并记 OOM 指标、驱动自身失败时锁释放；主机类型与未知类型直通、
ReBAR 类型照查；导入直通、伪导入与可导出分配照查；NVML 失败拒绝且不调驱动；UNRESOLVED 拒绝（其主机内存不受影响）；未受管、无限额直通；
设备组两成员按 0、1 升序加锁并都检查、任一成员满即拒、不含创建者的组只查创建者；`VGPU_VULKAN_DISABLE=1` 分配与属性都直通、
去掉后再建实例恢复执行；`NULL` 参数转发、未知设备返回 `VK_ERROR_INITIALIZATION_FAILED`。

**真机验收**（RTX 3080 / 595.84，宿主机；`MANAGER_COMPATIBILITY_MODE=0`，卡上所有进程都算；"同 Pod"用**同一个会话目录**模拟：
同一份 `vgpu.config`、同一组设备锁文件；`run_alloc_limit.sh`）。进程自身的设备上下文约 10 MiB，宿主机另有一个 4.6 MiB 的图形进程，都计入用量。

| # | 验收项 | 结果 |
|---|---|---|
| 1 | 2 GiB 限额，循环分配 256 MiB | 7 块（1792 MiB）成功，第 8 块 `VK_ERROR_OUT_OF_DEVICE_MEMORY`；NVML 进程用量随之增长 1792 MiB，被拒前进程用量约 1807 MiB |
| 2a | 同 Pod 先用 CUDA（预加载库）占 1 GiB，再 Vulkan | Vulkan 只再分到 3 块（768 MiB）即被拒 |
| 2b | 同 Pod 先 Vulkan 占 1 GiB，再 CUDA（`cuMemCreate`，256 MiB 一块） | CUDA 第 4 块被拒（`CUDA_ERROR_OUT_OF_MEMORY`） |
| 3 | 显存分满后分配主机内存类型 | 三个主机类型（flags 0x0 / 0x6 / 0xe）各 256 MiB 全部成功 |
| 4 | Vulkan 导出 + 同进程导入（1 GiB 限额，600 MiB） | 导出分配与导入都成功（若导入也计费，600 + 600 > 1024 会被拒） |
| 5 | 8 线程同时以 64 MiB 分配直到被拒 | 共 31 块（1984 MiB），进程用量 1994 MiB ≤ 2048 |
| 6 | 两个进程同一信号同时开始以 128 MiB 分配，分到的都保留到两者结束 | 6 + 9 块共 1920 MiB，连同两进程自身用量 1940 MiB；两者都持有时 NVML compute 列表合计 1940 MiB |

**对照（第 6 项）**：同样的并发，两个进程用**不同**会话目录（不同的锁文件），用 64 MiB 块各跑三轮：

| 锁 | 两进程同时持有（NVML compute 列表合计） |
|---|---|
| 共用（同一会话） | 2004 MiB，三轮相同 |
| 不共用 | 2068 MiB，三轮相同（超限一块） |

说明判定正确依赖跨进程共享的设备锁；同一 Pod 的容器共享同一 vGPU 的锁目录，这一前提在 k8s 下成立（集群验收在 V6）。

**提交前检查**（开发容器）：`check` 通过（cppcheck 分析了 `hooks_alloc.c`、`layer.c`）；`test-nogpu` 22 通过；`check-exports` 开关 ON/OFF 都通过、
`NEEDED` 不变；`test-sanitize TEST_TIMEOUT=900` 30 通过 / 1 跳过（`test_vk_dlsym`，插桩库按设计跳过）。

**变异对照**（开发容器，`test_vk_alloc`，12 种全部变红）

| 破坏 | 变红的检查 |
|---|---|
| 先解锁再调驱动 | lock not held across the driver call (0) |
| 拒绝时不解锁 | a lock was left held |
| NVML 失败放行 | allocated without knowing the usage |
| 降序加锁 | lock order 1,0: not ascending host index |
| 导入不直通 | import checked |
| `fd = -1` 也算导入 | fd -1 is an import / fake import not checked |
| 所有类型都算显存 | host memory checked |
| UNRESOLVED 当未受管 | UNRESOLVED allowed |
| 设备组只查创建者 | group: … 1 locks held / members checked 1 |
| 忽略 `VGPU_VULKAN_DISABLE` | disabled layer checked / disabled layer cut a heap |
| 不记 OOM 指标 | oom metric 0 on 0 |
| 限额判定写成 `used + size > cap` | huge usage wrapped |

**审计要点自查**：锁在驱动调用期间一直持有（变异 1）；每条返回路径都解锁——判定失败、NVML 失败、驱动失败都走同一个逆序解锁循环
（变异 2、3 与驱动失败用例）；物理判定只用 `get_used_gpu_memory_by_host_index`，代码里没有 `get_used_gpu_virt_memory`（D-5）；
没有每次分配的状态，`vkFreeMemory` 不拦截。

**偏离与发现**：
- 取锁失败（锁文件打不开或 10 s 超时）时与 CUDA 路径一致：继续判定、不串行化。严格按 C-5 应拒绝；此处选择沿用既有做法，未改 CUDA 路径。
- 第 6 项第一版脚本两个进程实际没有重叠（实例创建约 1 s，分满只要几十毫秒，先完成的已释放），测出"合计 3840 MiB"是测试错误；改为同一信号开始、
  持有到两者结束后才是真并发。

**未覆盖**：多卡与真实设备组（单卡）、容器内。

#### 2026-12-05　V5　部署注入（Go，分支 `feat/vulkan-deploy-inject`，从 `main` 拉出）

提交：`8c7e199`（红测试）→ `2968a85`（清单生成）→ `ac20be1`（gate）→ `fdca123`（经典 device-plugin）→ `0abd6be`（DRA，含 NRI）
→ `2d88673`（Helm、`feature_gates.md`）→ `bc407b1`（用户文档 `how_to_use_vulkan_workload.md`）。

- 共享包 `pkg/util/vulkanlayer`：两个组件共用的清单内容（与 §6.9.1 逐项相同，`api_version` 1.4.370）、路径、环境变量和原子写入
  （同目录临时文件、0644、fsync 后 rename；内容和权限都相同时不写）。
- gate `VulkanMemoryLimit` 在两个注册表中都是 Alpha、默认关（D-2）。
- 经典：启动时（创建 vnumber 插件之前）写清单，失败则 `GetDevicePlugins` 返回错误、进程退出；`Allocate` 在 `ld.so.preload`
  挂载之后、以相同条件（gate 开、容器未设 `DISABLE_VGPU_CONTROL`）注入单文件只读挂载和两个环境变量；四种 device-list 策略
  （含两种 CDI）返回结果里都有。
- DRA：`NewDeviceState` 在 VGPUSupport 分支写清单，失败则启动失败；新增 `containerLibraryPath()`，`LD_PRELOAD` 与清单的
  `library_path` 都从它取值（自定义 `--container-manager-dir` 时也逐字相同）；`GetClaimCommonContainerEdits`（NRI 共用）追加挂载
  （`ro,nosuid,nodev,bind`）和环境变量。

**测试**：红测试提交时新加的 19 个顶层测试失败（L-8 守护测试本来就通过）。`go test` 覆盖 util、deviceplugin、kubeletplugin、
`cmd/device-plugin`、`cmd/kubelet-plugin` 全部包，全部 ok（顶层 292 通过 / 0 失败 / 0 跳过）。新测试包括：清单内容与 `library_path`
原样、非绝对路径拒绝、原子替换、幂等（inode 与 mtime 不变）、目标不可写返回错误；gate 开/关 × 四种策略；DRA gate 开/关 × CDI/NRI；
自定义目录下 `library_path` 与预加载路径一致；两个远程路径（经典 consumer、DRA inject 的 CDI 与 NRI）不含任何 Vulkan 项。

**lint**：`golangci-lint run --new-from-rev=main ./...` 0 问题（与 CI 的 only-new-issues 口径一致）。全量 `make lint` 因 main 上的存量
问题失败；本分支改过的文件里出现的 4 条全量问题与 main 上同文件完全相同（逐条对比）。

**L-8**：`git diff --stat main -- pkg/deviceplugin/remote pkg/kubeletplugin/remote` 只有两个新测试文件；`library/` 零改动。
变异对照：往远程注入代码里临时加 Vulkan 挂载和环境变量，两个 L-8 测试都失败；关掉"内容相同不写"，幂等测试失败。

**待集群**：Pod 内能看到清单与两个环境变量；`VK_LOADER_DEBUG=layer vulkaninfo` 显示层被加载；CDI 模式下 ICD 文件确实被注入；
用户自设 `VK_LOADER_LAYERS_ENABLE` 时的合并行为（用户文档已注明待测）；容器进程里只映射一份 `libvgpu-control.so`。

**发现（只报告）**：
- DRA 镜像里的 `ld.so.preload` 内容是写死的 `/etc/vgpu-manager/driver/libvgpu-control.so`，而 `LD_PRELOAD` 跟随
  `--container-manager-dir`；改过该目录时两者不一致（main 上既有问题）。清单与 `LD_PRELOAD` 逐字相同。
- DRA 没有按容器关闭 vGPU 控制的开关，`DISABLE_VGPU_CONTROL` 只在经典路径生效。
- （T7 时的状态，已过时）DRA 的 `VulkanMemoryLimit` 没有声明依赖 `VGPUSupport`；inject 模式下打开也不会被拒绝。现在两个 Vulkan 门控都要求 `VGPUSupport`，inject 模式下启动即拒绝，见 `feature_gates.md`。
- 单 MIG 策略节点、只有远程角色的节点不创建 vnumber 插件，因此不写清单、不注入；MIG 插件不注入 Vulkan 层。

#### 2026-12-05　V5 审计跟进（A1～A3，分支 `feat/vulkan-deploy-inject`）

**A1 门控依赖与远程角色**：DRA 的 `ValidateFeatureGates` 新增 `VulkanMemoryLimit` 依赖 `VGPUSupport`；`--plugin-mode=inject` 下打开
`VulkanMemoryLimit` 启动报错（与 `NVMLDeviceHealthCheck` 等同一写法）；classic 的 `Options.Validate` 在 `--remote-server` /
`--remote-consumer` 下打开该门控报错。先提交红测试（3 个错误用例组失败，对照用例通过），再提交实现；`feature_gates.md` 同步。
上一节"发现"里 DRA 门控依赖一条由此关闭。

**A2 用户文档**：`how_to_use_vulkan_workload.md` 第 5 节写明 `VK_LOADER_LAYERS_ENABLE` 的实际行为（源码推断，待集群验证）：
DRA 下 CDI 编辑按变量名替换（`container-device-interface` v1.1.2 `internal/ociedit/spec_editor.go` 的 `addEnv`），注入值覆盖 Pod 的值；
classic 下 kubelet 把设备插件返回的 env 放在 Pod spec env 之前，同名后者生效，Pod 的值覆盖注入值，容器里设
`VGPU_VULKAN_DISABLE=1` 能关掉本层，与 `DISABLE_VGPU_CONTROL` 同一信任模型（原写“`VGPU_VULKAN_ENABLE=0` 也能关”，第五轮实测更正：
注入的 `VK_LOADER_LAYERS_ENABLE` 按名字强制开启本层，单设 `VGPU_VULKAN_ENABLE=0` 关不掉，见第五轮一节）。AGENTS.md 文档索引补上该文档。

**A3 接线测试**：此前删掉 `Allocate` 里的 Vulkan 注入调用、或删掉 `factory.go` / `device_state.go` 里的启动时写清单，没有任何测试失败。
现在：

- `Allocate`：直接调用真实的 `vNumberDevicePlugin.Allocate`（假 apiserver 用 httptest 提供列 Pod 与 patch，因为插件持有的是具体类型
  `*kubernetes.Clientset`，fake clientset 用不上；设备管理器用 `NewFakeDeviceManager`；节点缓存用 controller-runtime 的
  `informertest.FakeInformers`）。唯一的阻碍是按容器目录建在常量 `/etc/vgpu-manager` 下（非 root 不可写，且发生在 Vulkan 注入之前），
  为此加了包级变量 `pluginManagerDirectoryPath`（默认值即原常量，只供测试改到临时目录）。`TestVulkanLayerWithEveryDeviceListStrategy`
  改为经 `Allocate`；新增 `TestAllocateInjectsVulkanLayer`（gate 开/关、`DISABLE_VGPU_CONTROL`，以 preload 挂载和
  `NVIDIA_VISIBLE_DEVICES` 作对照）。
- classic 启动写清单：`GetDevicePlugins` 在单元测试里构造不出来（`cdi.New` 要 NVML 设备库、要 `ctrm.Manager`、清单目录写死为
  `/etc/vgpu-manager`），把"写清单 + 创建 vnumber 插件"抽成 `newVNumberPlugin`（行为不变），测试
  `TestNewVNumberPluginWritesVulkanLayerManifest`。
- DRA 启动写清单：`NewDeviceState` 要真实 NVML（`newDeviceLib`、`enumerateAllPossibleDevices`），构造不出来；把"建 vGPU 管理器 +
  写清单"抽成 `newStartupVGPUManager`（行为不变），测试 `TestNewStartupVGPUManagerWritesVulkanLayerManifest`（同时核对写出的文件
  就是 claim 编辑挂载的那个文件）。
- 删除了实际是常量对常量的断言（`TestEnsureVulkanLayerManifest` 里用测试自己拼出的路径与 `ManifestPath` 比较，与被测代码无关），
  改为遍历实际写出的文件，核对它相对管理目录的位置与 `Allocate` 挂载源 `HostVulkanManifestPath` 相对宿主管理目录的位置一致。

变异对照（逐个删掉代码、跑测试、确认失败、恢复原文件并用 `cmp` 确认一致）：

| 变异 | 命令 | 失败的测试 |
| --- | --- | --- |
| 删 `vnum_plugin.go` 中 `updateResponseForVulkanLayer(...)` 调用 | `go test ./pkg/deviceplugin/vgpu/ -run 'TestAllocateInjectsVulkanLayer\|TestVulkanLayerWithEveryDeviceListStrategy'` | `TestVulkanLayerWithEveryDeviceListStrategy` 的 4 个子测试、`TestAllocateInjectsVulkanLayer/gate_on` |
| 删 `factory.go` `newVNumberPlugin` 中写清单 | `go test ./pkg/deviceplugin/ -run TestNewVNumberPluginWritesVulkanLayerManifest` | `gate_on_writes_the_manifest`、`gate_on,_unwritable_target_fails_the_startup` |
| 删 `device_state.go` `newStartupVGPUManager` 中写清单 | `go test ./pkg/kubeletplugin/ -run TestNewStartupVGPUManagerWritesVulkanLayerManifest` | `gate_on_writes_the_mounted_manifest`、`gate_on,_unwritable_target_fails_the_startup` |

剩余缺口：删掉 `GetDevicePlugins` 对 `newVNumberPlugin` 的调用、或 `NewDeviceState` 对 `newStartupVGPUManager` 的调用，仍没有单元测试能发现
（两个入口在单元测试里构造不出来，原因同上）；但那样 vnumber 插件 / vGPU 管理器本身也没了，不会表现为"静默不写清单"。

**更正记录**：红测试提交 `8c7e199` 的提交信息说远程路径的测试"已经通过"，但其中 DRA 的那个（`pkg/kubeletplugin/remote` 的
`TestPrepareClaimInjectsNoVulkanLayer`）在该提交上是失败的：当时 `VulkanMemoryLimit` 还没注册进 kubelet-plugin 门控表，测试在设置门控时
就 `t.Fatalf`；`ac20be1` 注册门控后才通过。历史提交不改写，在此记录。

#### 2026-12-05　V6　宿主机部分：未执行

测试机自 2026-12-04 晚起不可用（原地址连接超时；刷新后的新地址端口可达但密码认证失败），按负责人指示先不做实机测试，恢复后补跑。
本分支已提交的脚本：

- `e2e/run_v6_host.sh`：部署形态的隐式层（`enable_environment`）在不设 `VGPU_VULKAN_ENABLE`、`VK_LOADER_LAYERS_DISABLE=~implicit~`
  （对照）、再加 `VK_LOADER_LAYERS_ENABLE`、`VGPU_VULKAN_DISABLE=1` 四种情况下是否加载；给定 Blender 时以 Vulkan 后端无头渲染默认场景
  10 帧，无限额 / 2 GiB / 512 MiB 三组的 NVML 峰值、被拒次数、帧是否全部写出。
- 之前各阶段待补跑的真机项：`run_orphan_vulkan.sh`（O3）、`library/test/test_orphan_export.c`（O2，先在红提交上跑）。
- CUDA 全量回归：`make -C library test`、`test-gpu-sanitize`、`test-probes`（长任务，nohup 后台）、`check-abi-signatures`。

**待集群**（需要：带 NVIDIA GPU 的测试集群，classic 与 DRA（含 NRI 模式）两套部署，镜像含合入后的库、自带 `libvulkan.so.1` 与
`vulkaninfo`，`NVIDIA_DRIVER_CAPABILITIES` 含 `graphics`；lupine 远程冒烟另需远程 GPU 服务端部署）：

- 容器内 G0-1 确认（Pod 里的纯 Vulkan 进程被 PID 归属逻辑算进本容器）；
- V4 六项验收在 device-plugin、DRA 各跑一组；
- V5 的集群验收项；
- 有条件时 Isaac Sim 验证 D-4；
- lupine 远程冒烟（客户端 Pod 不能加载真实 `libcuda`）。
- （V5 审计跟进 A2）`VK_LOADER_LAYERS_ENABLE` 同名覆盖：DRA（CDI 与 NRI 模式）下 Pod 自设的值应被注入值覆盖；classic 下 Pod 的值应覆盖注入值。
- （A2）classic 下容器设 `VGPU_VULKAN_DISABLE=1` 能关掉本层（第五轮宿主机实测：注入强制开启时单设 `VGPU_VULKAN_ENABLE=0` 关不掉）；DRA 下设 `VGPU_VULKAN_ENABLE=0` 应被注入的 `1`
  覆盖，只有 `VGPU_VULKAN_DISABLE=1` 有效。验证方法：Pod 里分别设置上述变量，在容器内看 `env` 的最终值，再用
  `VK_LOADER_DEBUG=layer vulkaninfo` 看本层是否加载。
- （V6 补充）Blender 这类自己设置 `VK_LOADER_LAYERS_DISABLE` 的应用：在容器里确认注入的 `VK_LOADER_LAYERS_ENABLE` 能让本层加载。
- （V6 补充）直接打开驱动的应用：在容器里（库由 `ld.so.preload` 预加载）跑 `run_entry_paths.sh` 的第 3 项。

gate 提升 Beta 的建议要等上述数据。

#### 2026-12-05　换卡复核：RTX 2080 Ti（Turing）/ 595.84

测试机重置后 GPU 由 RTX 3080（Ampere）换成 RTX 2080 Ti（11 GiB），驱动仍是 595.84（开源内核模块），Ubuntu 24.04.3，内核 7.0.0-28-generic，
QEMU 虚拟机，宿主机非容器；Vulkan loader 1.3.275，驱动报告 Vulkan API 1.4.329；CUDA 工具链 13.0。上面各节的数据都是 3080 上测的，
不改；本节每条数据都是 **2080 Ti / 595.84**。

**记账前提复核**（`spike/vulkan-nvml-g0` 的 `run_g0.sh` 整套重跑，rc=0）：

| 项 | 2080 Ti 结果 | 与 3080 的结论 |
|---|---|---|
| G0-1 图形进程的 NVML 用量 | 外部观察进程在 instance / device / allocated 三个阶段都能在 graphics 与 compute 两个列表里看到该进程，分配 256 MiB 后进程用量 9388032 → 277823488（正好 +256 MiB）；图形队列与纯计算队列相同 | 一致 |
| G0-2 分配后立即提交 | 64 / 256 / 1024 MiB × 0 / 1 / 10 / 100 ms 四个时间点各 30/30 通过，增量都等于分配大小；对照组 120 次采样 0 次变化；纯计算队列 256 MiB 5/5 | 一致 |
| G0-3 释放后归还 | 平均 0.17～0.21 ms 内归还，3 s 内未归还 0/30 | 一致 |
| G0-4 同进程 Vulkan + CUDA | 三种顺序下 graphics 与 compute 列表的进程用量相同（`same=yes`）；CUDA 上下文 163577856 字节 | 一致 |
| G0-5 导入导出 | Vulkan↔Vulkan 同进程、跨进程，CUDA→Vulkan opaque fd、Vulkan→CUDA opaque fd 都成功；CUDA 导出 dma-buf 失败（801，不支持），与 3080 相同 | 一致 |
| G0-7 NVML 查询耗时 | 进程列表查询 p50：卡上 1 / 2 / 9 / 33 个图形进程时 56 / 123 / 606 / 2524 µs；`nvmlDeviceGetMemoryInfo` 12～17 µs | 量级一致（约 75 µs/进程） |
| G0-8 UUID | 五种实例配置的结果与 3080 逐项相同（1.0 实例不开扩展时得到全 0 / 预填值） | 一致 |

进程自身的 Vulkan 设备上下文 9388032 字节（约 9 MiB），宿主机图形进程 4677632 字节。

**孤儿记账前提复核**（`spike/orphan-export-epoll` 的 `run_s0.sh` 整套重跑，rc=0）：S0-1～S0-3 与 3080 逐项相同。S0-4：

| 状态 | 未归属（v1） | v1 增量 | 未归属（v2） |
|---|---|---|---|
| 空闲 | 469671936 | — | 4694016 |
| 基线（两个工作进程就绪，6 次相同） | 473833472 | 0 | 8855552 |
| Vulkan 1 GiB 存活 | 475930624 | +2097152 | 10952704 |
| Vulkan 1 GiB 孤儿 | 1547575296 | **+1073741824** | 1082597376 |
| CUDA 1 GiB 映射后立即 `cuMemRelease`（映射仍可读写） | 473833472 | **0** | 8855552 |
| CUDA 1 GiB 孤儿（解除映射，只剩 fd） | 1547575296 | +1073741824 | 1082597376 |
| 关闭 fd | 473833472 | 0 | 8855552 |

结论一致：孤儿使未归属量正好增加孤儿大小，映射中的内存不进入未归属。底噪不同：v2 reserved 在 2080 Ti 上是 464977920（3080 是 381878272），
v1 底噪约 474 MB（3080 约 446 MB），v2 底噪约 9 MB（3080 约 64 MB）。发现 A（最后一个导出 fd 关闭时才重新记账）在 2080 Ti 上同样成立。

**已在 3080 通过的验收，在 2080 Ti 上复跑**（各在自己的分支头上构建，rc 全为 0）：

| 验收 | 3080 | 2080 Ti |
|---|---|---|
| V2 映射（`run_physdev_map.sh`，`feat/vulkan-physdev-map` 1072292） | 全部场景映射正确；loader 在 local / global 作用域下 G0-8 五种实例都解析出 host 0 | 相同（local 作用域一组也跑了） |
| V1 直通（`run_layer_passthrough.sh`，`feat/vulkan-memprops` eeaf058） | `--summary` 0 差异；全量只差 llvmpipe 主机堆读数；探针 42 行 0 差异 | 相同 |
| V3 `2g` 限额下的显存堆 size / budget / usage / 可用（MiB） | 2048 / 9849 / 7809 / 2039 | 2048 / 10808 / 8767 / **2040** |
| V3 oversold（`4g`、RATIO=2） | 压到 2048（`real_memory`） | 相同 |
| V3 另一进程占 512 MiB 后的可用量 | 2039 → 1517（−522） | 2040 → 1519（−521） |
| V3 预算查询 p50：不加载层 / 层 + 1 进程 / 层 + 9 进程 | 9.5 / 81.1 / 650.4 µs | 10.7 / 85.0 / 630.6 µs |
| V4-1 2 GiB 限额，256 MiB 块 | 7 块后拒绝 | 7 块后拒绝，NVML 增长 1792 MiB |
| V4-2a CUDA 先占 1 GiB | Vulkan 再分 3 块 | 3 块 |
| V4-2b Vulkan 先占 1 GiB | CUDA 第 4 块被拒 | 第 4 块被拒 |
| V4-3 显存满后分主机类型 | 3 个主机类型全部成功 | 相同（flags 0x0 / 0x6 / 0xe） |
| V4-4 同进程导出 + 导入 600 MiB | 都成功 | 都成功 |
| V4-5 8 线程 64 MiB | 31 块，进程用量 1994 MiB | 31 块，进程用量 1992 MiB |
| V4-6 两进程同时 128 MiB | 共 1920 MiB，连同自身 1940 MiB | 4 + 11 块共 1920 MiB，连同自身 1937 MiB（NVML compute 列表 1936 MiB） |

两张卡上的判定结果全部相同；差别只在驱动自身开销（设备上下文约 9 MiB，两卡相近），以及卡的总量和预算读数。每次分配的耗时随块大小变化
（`vk_probe commit` 中最大单次分配耗时：64 MiB 3.9 ms，1 GiB 44.8 ms），不影响判定。原始日志随审计记录保存。

#### 2026-12-05　取到 vkAllocateMemory 的各条路径，以及直接打开驱动的修补（分支 `fix/vulkan-direct-icd`）

> 第四轮说明：下面“修补后”一列和修补的描述来自分支 `fix/vulkan-direct-icd`，该分支按 Q-21 挂起、未并入本系列。本系列（T8 现以 O3 为基）的行为是“修补前”一列：直接打开驱动可以绕过。第四轮在 T8 上复跑的结果见下文“第四轮：入口路径复跑”。

起因：评审问到 `vkGetInstanceProcAddr` 会不会像 `cuGetProcAddress` 那样，让应用按名字拿到驱动的函数、绕过限额。

**方法**（RTX 2080 Ti / 595.84，宿主机，loader 1.3.275）：新增探针 `vk_entry_probe` 与脚本 `run_entry_paths.sh`。2 GiB 限额，
每块 256 MiB，最多 16 块；每条路径各起一个进程，从实例开始建，用该路径拿到的 `vkAllocateMemory` 分配到被拒为止。“一律在同一块被拒”
才算这条路径受控。隐式层按节点上的形态装：隐式清单 + `VGPU_VULKAN_ENABLE=1` + 库预加载（`LD_PRELOAD`，对应节点上的 `ld.so.preload`）。

| 路径 | 修补前 | 修补后 |
|---|---|---|
| 对照：不加载层 | 16（到上限） | 16 |
| `vkGetDeviceProcAddr(device, …)` | 7 | 7 |
| **`vkGetInstanceProcAddr(instance, "vkAllocateMemory")`** | **7** | 7 |
| 经 GIPA 取得的 `vkGetDeviceProcAddr` | 7 | 7 |
| loader 导出的符号（`dlsym(libvulkan, …)`） | 7 | 7 |
| `dlsym(RTLD_DEFAULT, …)`（loader 在全局作用域） | 7 | 7 |
| 隐式层（节点形态）+ GDPA / GIPA | 7 | 7 |
| **直接 `dlopen` NVIDIA 驱动（`libGLX_nvidia.so.0`），从 `vk_icdGetInstanceProcAddr` 开始** | **16（绕过）** | **7** |
| 同上，但没有 `VGPU_VULKAN_ENABLE=1` | 16 | 16（开关语义不变） |
| `VK_LOADER_LAYERS_DISABLE=~implicit~` | 16 | 16 |
| `VGPU_VULKAN_DISABLE=1` | 16 | 16 |
| 不设 `VGPU_VULKAN_ENABLE` | 16 | 16 |

结论：

- `vkGetInstanceProcAddr` 不会绕过。经过 loader 拿到的设备函数是 loader 的 trampoline，派发时仍然经过层；层自己的 GIPA/GDPA 对
  `vkAllocateMemory`、`vkFreeMemory`、`vkGetMemoryFdKHR` 返回的也都是层的函数，与 `cuGetProcAddress` 的处理一致。
- 真正的缺口是**不经过 loader**：NVIDIA 驱动除了 ICD 接口（`vk_icdGetInstanceProcAddr` 等）之外，还直接导出了
  `vkGetInstanceProcAddr`、`vkCreateInstance` 和 3 个枚举函数。程序自己打开驱动时，进程里根本没有 loader，也就没有层。
- 后三行是设计上留给容器的开关，和 CUDA 侧的 `DISABLE_VGPU_CONTROL` 同属一个信任模型（见用户文档），本次不改。

**修补**：参照 CUDA 侧在 `dlsym` 里把驱动符号解析到钩子的做法。库是预加载的，它导出的 `dlsym` 能看到进程里所有的 `dlsym` 调用。
满足以下三条时，`dlsym` 返回包装入口（`src/vulkan/icd_wrap.c`）而不是驱动的函数：

1. 查的是驱动的入口名：`vk_icdGetInstanceProcAddr`、`vk_icdGetPhysicalDeviceProcAddr`、`vkGetInstanceProcAddr`、`vkCreateInstance`；
2. 找到的符号所在的库导出了 `vk_icdGetInstanceProcAddr`，即确实是驱动；
3. 调用方不是 loader（调用方代码所在文件名不以 `libvulkan.so` 开头），并且 `VGPU_VULKAN_ENABLE=1`。

调用方由入口汇编尾跳进 `vgpu_dlsym_dispatch` 后的返回地址得到，就是真正调用 `dlsym` 的代码。包装入口复用层的
`vkCreateInstance` / `vkCreateDevice` / GIPA：自己构造 loader 本该放进 `pNext` 的链接记录，把驱动当作下一层，所以限额判定、
属性视图、孤儿记账走的都是同一套代码，不另起一套。最多同时包装 4 个驱动库；更多的不包装，记 WARNING。

**双层的防护**：如果程序自带的 loader（不叫 `libvulkan.so`）也加载了本层，就会出现“层在上、包装在下”的两层。两层登记的是同一组句柄，
内层查到的会是外层的登记项，导致无限递归。所以包装入口在“层自己的 `vkCreateInstance` / `vkCreateDevice` 正在调用下一层”时
（线程内状态）不再插入层，而是把这个实例和它的设备整条透传给驱动；该实例被销毁时清除透传标记，因为句柄值可能马上被复用。

**单测**：`test_vk_icd_wrap`（43 项，mock 链充当驱动）和 `test_vk_icd_dlsym`（预加载构建好的库、假驱动，外加一个名为 `libvulkan.so`
的调用方）。红测试时失败的都是“没有包装”。9 种变异全部变红：

| 破坏 | 变红的检查 |
|---|---|
| 不区分 loader | asked by the loader: wrapped |
| 忽略 `VGPU_VULKAN_ENABLE` | wrapped without VGPU_VULKAN_ENABLE=1 |
| 不是驱动的库也包装 | the loader's export wrapped |
| 外层存在时不透传 | layered twice: the wrapper hooks an instance a layer above owns |
| 销毁不清透传标记 | a reused handle stayed passed through |
| 实例级命令都给驱动的 | vkAllocateMemory by GIPA is the driver's |
| 每次查询都占新槽 | the exported vkGetInstanceProcAddr is not the same wrapper |
| `dlsym` 不传调用方 | asked by the loader: wrapped |
| 建设备不经过层 | an allocation over the limit went to the driver |

**真机**：上表“修补后”一列；直接打开驱动时，日志显示包装介入 1 次，层建了 1 个实例、1 个设备，在第 7 块拒绝。节点形态下 loader
自己查驱动时没有被包装（层只有 1 个实例、1 个设备）。修补分支上 V1～V4、O3 的全部真机脚本重跑，rc 都是 0；和各自分支头上的 2080 Ti 结果逐行比对（去掉设备总用量这类随环境变化的读数），V4 的 6 行、V3 的 12 行、V2 的 45 行结果完全相同。预算查询耗时 p50：不加载层 10.7 µs，层 + 1 个进程 88.4 µs（修补前 85.0），层 + 9 个进程 632.8 µs（修补前 630.6）。

**驱动自己分配的内存**（不经过 `vkAllocateMemory`，层看不到；同样条件）：

| 对象 | 数量 | 进程显存增长 | 进程主机内存 |
|---|---|---|---|
| 时间戳查询池，每个 1M 条 | 32 | 0 | 688 MiB |
| 描述符池，每个 64K set × 2 种 64K 描述符 | 32 | 0 | 1952 MiB |
| 命令缓冲区，每个录 2 万条 barrier | 32 | 0 | 219 MiB |

这台驱动把三者都放在主机内存里，不占显存，不构成绕过。第一次试跑用的是每池 100 万 set，进程主机内存涨到约 15 GB，被内核 OOM 终止，
所以探针加了 4 GiB 的主机内存上限。

**仍不覆盖的情况（写进用户文档）**：链接期直接链接驱动库、不经过 `dlsym` 调用 `vk_icdGetInstanceProcAddr` 的程序；以及上面那几个
设计上的开关。

**踩坑**：这台机器的 loader 1.3.275 不认 `VK_ADD_IMPLICIT_LAYER_PATH`（这个变量是之后的 loader 版本才加的），只用它放隐式清单时，
层根本没有加载，结果看起来像“没有限额”。脚本另外把清单放进 `$XDG_DATA_HOME/vulkan/implicit_layer.d`，两种 loader 都能找到。
另外，预加载库时探针自己调用的 NVML 也会被库拦截，所以它报出的“进程增长”和不预加载时不同；判定只看块数。

#### 2026-12-05　V6　宿主机部分：RTX 2080 Ti / 595.84 补跑

环境同上一节“换卡复核”。分支 `test/vulkan-e2e`，当时已 rebase 到 `fix/vulkan-direct-icd` 之上（第四轮按 Q-21 改回以 O3 的头为基）；库与测试都从该头构建。
Blender 用官方 4.5.17 LTS 二进制包：Ubuntu 24.04 自带的 Blender 4.0.2 只有 OpenGL 后端（`--gpu-backend` 只接受 `opengl`）。

**脚本在第一次运行前后的修正**（都写在提交信息里）：

- 测试机的 loader（1.3.275）不认 `VK_ADD_IMPLICIT_LAYER_PATH`，只靠它放清单时层没有加载，开关几项会因为错误的原因显示“未加载”。
  现在清单也放到 `$XDG_DATA_HOME/vulkan/implicit_layer.d`。
- 隐式层用例改为同时预加载库，与节点上 `/etc/ld.so.preload` 的形态一致。
- 第一次运行时，Blender 在 512 MiB 限额下峰值 1165 MiB、0 次拒绝，看起来像“没限住”。实际原因是层根本不在进程里：loader 的调试输出写着
  `Layer "VK_LAYER_VGPU_MANAGER_vgpu" forced disabled because name matches filter of env var 'VK_LOADER_LAYERS_DISABLE'`，**Blender
  自己设置了 `VK_LOADER_LAYERS_DISABLE`**。这正是 V5 要注入 `VK_LOADER_LAYERS_ENABLE=本层名` 的原因。修正后，受限的几组都带上 V5
  注入的环境；另加不带它的对照组（第 24 组），并且每组都报告层实例数。另外，Blender 自带一个 loader（`lib/libvulkan.so.1.3.296`），
  文件名就是 `libvulkan.so`，所以按“调用方是 loader”的规则，直接打开驱动的包装不会介入，这是对的。

**1. 隐式层开关**（`vk_probe`）：

| 情况 | 结果 |
|---|---|
| 不设 `VGPU_VULKAN_ENABLE` | 未加载 |
| `VGPU_VULKAN_ENABLE=1` | 加载 |
| 再加 `VK_LOADER_LAYERS_DISABLE=~implicit~` | 未加载 |
| 再加 `VK_LOADER_LAYERS_ENABLE=本层名` | 加载 |
| `VGPU_VULKAN_ENABLE=1` + `VGPU_VULKAN_DISABLE=1` | 未加载 |

**2. Blender**（Vulkan 后端，EEVEE，默认场景，10 帧；峰值是运行期间 `nvidia-smi` compute 列表里的最大值）：

| 组 | 层实例 | 退出码 | 帧数 | 峰值 | 被拒次数 |
|---|---|---|---|---|---|
| 不设限额、不加载层 | 0 | 0 | 10 | 2053 MiB | 0 |
| 2 GiB | 2 | 0 | 10 | 1141 MiB | 0 |
| 512 MiB | 2 | 139（段错误） | 1 | 507 MiB | 16 |
| 512 MiB，不注入 `VK_LOADER_LAYERS_ENABLE`（对照） | 0 | 0 | 10 | 2063 MiB | 0 |

补测的限额梯度（同样条件，层加载）：

| 限额 | 退出码 | 帧数 | 被拒次数 | 第一次被拒的请求 |
|---|---|---|---|---|
| 768 MiB | 139 | 1 | 20 | 已用 711 MiB + 171 MiB |
| 1 GiB | 139 | 1 | 16 | 已用 1013 MiB + 25 MiB |
| 1280 MiB | 0 | 10 | 44 | 已用 1104 MiB + 512 MiB |
| 1536 MiB | 0 | 10 | 13 | 已用 1104 MiB + 512 MiB |

- 限额本身守住了：512 MiB 那组峰值 507 MiB，没有越过。
- Blender 能处理一部分分配失败（1280 / 1536 MiB 被拒几十次仍完成），1 GiB 及以下在第 1 帧之后段错误。崩溃时 Blender 写出的调用栈全在
  它自己的代码里（官方包无符号，地址无法还原到函数名），没有一帧在本库里。
- 对照：不加载层，用其他进程把整卡占到只剩 510 MiB，Blender 仍跑完 10 帧；同一条件下 `vk_probe fill 64` 分到 448 MiB 即被驱动拒绝，
  说明驱动没有超额分配。所以在“显存同样不够”时，Blender 对本层的拒绝比对驱动的真实拒绝更脆弱。根因未定位，已登记待议。推测：
  (a) 本层把显存堆报告成限额值，分配器在小堆上换用不同的分块策略——512 MiB 那组第一次被拒的正是“整堆大小”512 MiB；
  (b) 驱动拒绝显存后 Blender 可能退到主机内存类型，而本层把 ReBAR 类型也算作显存一并拒绝。
- 用户指引：限额要高于应用的峰值并留余量；Blender 默认场景实测至少 1.25 GiB。

**3. 预算查询频率（Q-1）**：2 GiB 限额、`LOGGER_LEVEL=5`，10 帧共 5.6 s：层加载（2 个实例），带预算结构的
`vkGetPhysicalDeviceMemoryProperties2` 查询 **0 次**。Blender 4.5 不查询预算，Q-1 担心的“每帧查一次”在它身上不存在。

**rebase 后的最终头复跑**：分支 rebase 到含包装锁改动的修补头之后，重新构建并复跑 `run_entry_paths.sh`、`run_alloc_limit.sh`、
`run_orphan_vulkan.sh`、`run_physdev_map.sh`、`run_memprops.sh` 和本脚本，rc 全为 0，结论与上面相同（直接打开驱动 7 块、未设开关 16 块；
Blender 512 MiB 组同样在第 1 帧后段错误，峰值 507 MiB；预算查询 0 次）。峰值读数波动较大：不设限额的组三次分别是 1165、2053、2063 MiB，
2 GiB 组两次是 1141、2019 MiB；峰值取自 `nvidia-smi` 每 0.2 s 的采样，只作参考，判定以被拒次数和层日志为准。

**4. CUDA 全量回归**（同一提交）：`make -C library test` 72 通过、0 失败、5 跳过（机器上没有 torch / tensorflow / mxnet）；`test-gpu-sanitize` 7 通过；`check-abi-signatures` 通过（85 个家族，0 冲突）；`test-probes` 通过。

---

#### 2026-12-05　第四轮：P0、预算与分配改判的真机复跑、入口路径、Q-20 实验

RTX 2080 Ti / 595.84，宿主机，Ubuntu 24.04，内核 7.0；分支链 V2 → V3 → V4 → O3 → T8（T8 按 Q-21 改回以 O3 的头为基）。

**1. P0：没有 libcuda 的纯图形容器**

- 复现方法：`unshare -m` 起私有挂载命名空间，用空文件 `mount --bind` 盖住机器上全部 libcuda 实体文件（驱动的
  `libcuda.so.595.84` 和 CUDA toolkit 的 stub），确认 `dlopen("libcuda.so.1")` 报 `file too short`；按节点形态（隐式清单 +
  库预加载 + `VGPU_VULKAN_ENABLE=1`）跑 `vk_probe icd`。脚本 `p0repro.sh`、`p0ns.sh` 在日志目录。

| 构建 | 不开层 | 开层 | 开层 + `VGPU_VULKAN_DISABLE=1` | 预加载库的 `nvidia-smi -L` |
|---|---|---|---|---|
| 修复前（V4 `b4a8803`） | rc=0 | **rc=1**，`FATAL can't find library libcuda.so.595.84` | rc=0 | **rc=1**（同一个 FATAL，main 上即如此） |
| 修复后（O3 `3019a05`） | rc=0 | rc=0 | rc=0 | rc=0 |

- 修法（用户拍板，不按“只改 Vulkan 入口”）：`loader.c` 里 libcuda 每进程只打开一次；打不开时记一条 WARNING、不再重试、不退出，
  CUDA 入口仍按 `RTLD_NEXT` 再找一次（应用用别的文件名加载了 libcuda 时照样拿到真入口），找不到就保持 NULL，CUDA 调用返回
  `CUDA_ERROR_NOT_FOUND`。这改变了 CUDA 路径在缺 libcuda 时的失败方式（退出 → 返回错误），NVML 工具和 Vulkan 层因此可用。
  单测 `test_cuda_absent`（驱动版本设成不存在的值，所以有没有 GPU 结果都一样）：红提交上进程被 FATAL 结束，修复后 4 项全过。
- 修复后同一命名空间里复跑 V4 各项（`NO_CUDA=1`：不构建 CUDA 工具，跳过需要 CUDA 的 2a/2b），与有 libcuda 时逐行一致：

| 项 | 有 libcuda | 无 libcuda |
|---|---|---|
| 1. 256 MiB 块直到被拒 | 7 块，-2 | 7 块，-2 |
| 2a / 2b | 3 块 / 第 4 轮被拒 | 跳过（无 CUDA） |
| 3. 显存满时主机内存类型 | 显存 7 块后三种主机类型各 256 MiB 均成功 | 同左 |
| 4. 同进程导出 + 导入 600 MiB | 都成功 | 同左 |
| 5. 8 线程 64 MiB 块 | 31 块 | 31 块 |
| 6. 两进程 128 MiB 块 | 6 + 9 块 | 6 + 9 块 |

  无 libcuda 时每个进程只出现一条 `can't find library libcuda.so.595.84: CUDA calls will fail, NVML and Vulkan are not affected`。

**2. Q-9 预算（V3 改判 + 补三点）真机**（`run_memprops.sh`，O3 `3019a05`；改判第一步 `4d2b1ef` 上也跑过一次，rc=0）：

| 情况 | 堆 0 大小 | heapBudget | heapUsage | 可用量 |
|---|---|---|---|---|
| 不加载层 | 11264 MiB | 10808 MiB | 0 | 10808 MiB |
| 2 GiB 限额 | 2048 MiB | 2043 MiB | 0（驱动值，不再调高） | 2043 MiB |
| 超卖（4 GiB 虚拟 / 2 GiB 物理） | 2048 MiB | 2043 MiB | 0 | 2043 MiB |
| 2 GiB 限额，另一进程占 512 MiB | — | — | — | 1522 MiB（降 521 MiB） |

- heapBudget 比 2048 MiB 少的 5 MiB 是宿主机兼容模式下同卡其他进程的用量（“其他进程”= 同一次 NVML 枚举的容器总量减本进程那一项）。
  ReBAR 小堆（246 MiB）的 heapBudget 241 MiB 不超过堆大小。所有 heapBudget 都不为 0、不超过堆大小。
- 预算查询耗时 p50：不加载层 10.8 µs，层 + 1 进程 90.5 µs，层 + 9 进程 620.9 µs，与第三轮（88.4 / 632.8 µs）同一水平：
  多出的本进程识别（宿主机兼容模式下直接比 `getpid()`）没有可见开销。

**3. Q-10 / Q-11 / Q-13（V4）与 O3 真机**：`run_alloc_limit.sh` 6 项 rc=0（数值见上表“有 libcuda”一列，与第三轮相同）；
`run_orphan_vulkan.sh` 3 项 rc=0（孤儿第 4 轮被拒、对照 3 块、不限额不拒；fd 关闭后分配恢复；CUDA 导入 Vulkan OPAQUE_FD 成功）。
虚拟总额检查在没有 vmem 用量时与原来的物理份额检查结果相同，所以这几项的数值不变；带 vmem 的情形由单测覆盖（`test_vk_alloc`
的 virtual_total / oversold_admission，4 种变异全部变红）。

**4. 入口路径（第一节第 2 步）**：T8 `55acb5f` 的 `run_entry_paths.sh`，两个 loader：

| 路径 | loader 1.3.275（系统） | loader 1.3.296（Blender 自带，`LD_LIBRARY_PATH`） |
|---|---|---|
| 不加载层（对照） | 16 | 16 |
| 经 loader 的 5 种取法（GDPA、GIPA、GIPA→GDPA、导出符号、`RTLD_DEFAULT`） | 全部 7 | 全部 7 |
| 直接打开驱动（未覆盖，L-5 / Q-21） | 16 | 16 |
| 节点形态隐式层（GDPA / GIPA） | 7 / 7 | 7 / 7 |
| `VK_LOADER_LAYERS_DISABLE=~implicit~` / `VGPU_VULKAN_DISABLE=1` / 不设 `VGPU_VULKAN_ENABLE` | 16 / 16 / 16 | 16 / 16 / 16 |
| **`VK_IMPLICIT_LAYER_PATH` = 空目录** | 7（这个 loader 不认该变量） | **16（绕过）** |
| 同上 + `VK_LOADER_LAYERS_ENABLE=本层名` | 7 | **16（绕过：找不到清单，强制开启无从谈起）** |
| `VK_IMPLICIT_LAYER_PATH` = 只放本层清单的目录（对照：变量生效） | 7 | 7 |

结论：较新的 loader 上，改写清单搜索路径和环境开关一样能关掉本层，写进用户文档“不覆盖的情况”。

**5. Q-20 限时实验**（基于 T8 第三轮头 `cfab36f` 的三个实验构建，未提交到任何功能分支；补丁、脚本、9 份日志在日志目录）：
Blender 4.5.17，Vulkan/EEVEE，默认场景 10 帧，1 GiB 限额，各 3 次：

| 构建 | 结果 | 被拒次数 | 峰值 |
|---|---|---|---|
| 基线 | 3/3 段错误（139），1 帧 | 16 | 1019 MiB |
| ① 不压堆大小、不改预算，只拦分配 | 3/3 段错误，1 帧 | 48 | 1019 MiB |
| ② ReBAR 类型（DEVICE_LOCAL + HOST_VISIBLE）不参与判定 | 3/3 跑完 10 帧 | 161 | 1041 MiB（超限额 17 MiB） |

崩溃与报告的堆大小无关，与 ReBAR 分配被拒有关；② 能消除崩溃，但 ReBAR 分配不再计入限额——这张卡没开 Resizable BAR，ReBAR 堆
只有 246 MiB，开了的卡上就是整块显存，等于限额失效。登记为待拍板项，设计不变；用户文档维持“Blender 默认场景至少 1.25 GiB”。

**6. 检查方锁外查找（Q-17）与导出拒绝（Q-15）**：数据在孤儿文档的第四轮各节。

**7. 最终头全量复跑**（第二节第 7 步；T8 `f8fb46d` 构建，之后 T8 只顺延到 O3 的文档提交 `61d3d3a`，库代码不变）：

| 项 | 结果 |
|---|---|
| `run_v6_host.sh`（隐式层开关 5 项 + Blender） | rc=0；开关 5 项全对；Blender：不限 10 帧 1165 MiB；2 GiB 10 帧 1141 MiB、0 拒；512 MiB 段错误（139）、峰值 507 MiB、16 拒；不注入 ENABLE 的对照层实例 0、1165 MiB；预算查询 0 次 |
| `make test` | 74 通过、0 失败、5 跳过（mxnet / torch / tensorflow 未安装） |
| `test-gpu-sanitize` | 7 个用例全过 |
| `check-abi-signatures` | 85 个版本化家族，0 矛盾 |
| `test-probes` | rc=0：表回收、fork、SESSION 隐式池回收、捕获查询、graph 数量限流 5 组通过；torch 多 graph 1 组因未装 torch 跳过 |

**8. Q-23：Vulkan 占用算进容器 SM 总和（只记数据，不改代码）**。同一会话（宿主机兼容模式：卡上 GPU 进程都算本容器），CUDA 负载是
连续发约 5 ms 忙 kernel 的小程序（每秒完成数为吞吐），Vulkan 负载是 Blender 渲染（EEVEE，400 帧，取 25 s），`nvidia-smi pmon` 每秒采样：

| 组 | CUDA kernel/s | CUDA SM% | Blender SM% |
|---|---|---|---|
| CUDA 单独，不限 | 193.4 | — | — |
| CUDA 单独，核心限额 50% | 124.8 | 51.0 | — |
| Blender 单独（同会话） | — | — | 24.4 |
| 两者同时，核心限额 50% | **24.7** | 48.2（8 个采样） | 42.5 |
| 对照：两者同时，**不限** | 212.9 | 94.7 | 78.7（6 个采样） |

不限时两者同跑，CUDA 吞吐不降反升（时钟提升），说明 GPU 本身没有被抢；限额 50% 时 CUDA 吞吐降到单独受限时的约 1/5，下降几乎全部
来自限流：Vulkan 进程的利用率被算进容器总和，CUDA 替它“买单”，而 Vulkan 本身不受限。待审计决定是否另开工作线。

#### 2026-12-06　第五轮：双卡新机器上的合入门槛验收

**环境**：2× RTX 2080 Ti（同型，11264 MiB），PCIe（`nvidia-smi topo -m` 为 PHB，无 NVLink；`topo -p2p r` 为 CNS，两卡之间不支持 P2P），
驱动 595.84（开源内核模块），CUDA 13.0 工具链，Vulkan loader 1.3.275，内核 7.0，Ubuntu 24.04。全部在宿主机上跑，
库按生产方式预加载，Vulkan 门控关闭（除 Vulkan 用例外）。

**记账前提复核**（`run_g0.sh`、`run_s0.sh` 整套重跑，rc 均为 0）：G0-2 在 64/256/1024 MiB 各 30 次都是“分配后立即可见、增量逐字节相等”，
释放后 0.2～0.6 ms 消失；S0-4 的 1 GiB 孤儿精确表现为未归属量，关掉 fd 后回到 0。结论与 RTX 3080、单卡 2080 Ti 一致。

**多卡默认 CUDA 路径（A1）**

| 项 | 方法 | 结果 |
|---|---|---|
| nccl-tests | all_reduce / all_gather × cuMem 开/关 × 单进程双卡 / mpirun 一卡一进程 × 加载库/不加载 × 3 次，共 48 次 | 全部 rc=0；平均总线带宽两边都在 2.8～3.7 GB/s（SHM 上限，差异在噪声内），初始化 0.36～0.66 s，两边无差。**两卡无 P2P，NCCL 全程走 SHM，登记表从未生成，导出钩子没有被触发**（强制 `NCCL_P2P_LEVEL=SYS`、`NCCL_P2P_USE_CUDA_MEMCPY=1` 也一样）；“NCCL 经过导出钩子”需要 NVLink 或支持 P2P 的 PCIe 机器，列入待集群清单（Q-26） |
| PyTorch DDP | torchrun 双卡、8 层 4096 MLP、200 步 × 3 | 每秒步数：加载库 6.68～6.78，不加载 6.61～6.72；初始化 0.79～0.86 s，loss 一致 |
| 跨进程共享张量 | `torch.multiprocessing` spawn，两卡各 256 MiB × 20 轮 | `expandable_segments:True` 时**确认经过导出钩子**（登记表 1 个槽、26 个被监视的 fd、两卡各 260 MiB），20/20 正确，用时与不加载库相当；不开 expandable_segments 时走 cudaIpc，没有导出 |
| vLLM 0.34.0 TP=2 | Qwen2.5-0.5B-Instruct、fp16、enforce_eager（Turing 用 TRITON_ATTN），64 条提示 × 128 token | 库在部署路径 `/etc/vgpu-manager/driver/` 时：加载库 1313.6 / 1342.6 tok/s，不加载 1345.6 / 1335.3 tok/s，初始化约 58 s，输出逐字相同；库不在部署路径时加载库就起不来（Q-29，修复后正常，见下） |
| 双卡映射与限额 | 两卡限额 1 GiB / 2 GiB，256 MiB 块 | CUDA 与 Vulkan 都是 3 / 7 块；配置顺序反过来时按 UUID 跟着走；`CUDA_VISIBLE_DEVICES=1` 时 CUDA 设备 0 = 第二张卡（7 块），Vulkan 不受影响；容器只有第二张卡时，Vulkan 的第一张卡不受管；第二张卡上的 1 GiB 孤儿只记在第二张卡（3 / 7），反过来同理。两卡不组成 Vulkan 设备组（每组 1 个设备），设备组跨卡在这台机器上无法实测 |
| 开销 | 2000 个 2 MiB 可导出分配：创建、导出、释放 | 本系列新增每次导出约 +26 µs（82 → 108 µs）、每次释放已导出对象约 +50 µs（22 → 71 µs）；`cuMemCreate` 270～540 µs 与 main 完全相同（main 既有的限额检查，随分配数增长）；2000 个句柄下导出、释放耗时持平，跟踪表线性查找看不出影响 |

**故障注入（A1.4）**，负载为 expandable_segments 跨进程共享张量：

| 情况 | Q-28 之前（拒绝导出） | Q-28 之后（基础设施故障放行） |
|---|---|---|
| 64 / 1024 个槽被活进程占满 | `RuntimeError: CUDA driver error: OS call failed`，接收端挂起至超时 | 10/10 正确，ERROR 一条 |
| 登记表锁被他人持有超过 100 ms | 同上 | 10/10 正确（每次导出等满锁上限，38 s） |
| 目录 root 0755、非 root 导出 | 同上 | 10/10 正确，ERROR 一条（`ptrace_scope=0` 下） |
| 登记表被改成 0644、非 root 导出 | 同上 | 10/10 正确，ERROR 一条（`ptrace_scope=0` 下） |
| root 在 umask 077 下先建、非 root 后导出 | 正常（库把目录放宽成 0777、文件 0666） | 正常 |

非 root 导出需要 `kernel.yama.ptrace_scope=0`：这是 PyTorch 用 `pidfd_getfd` 传 fd 的要求，不加载库时同样失败，与本系列无关；测试时临时改为 0，测完恢复 1。

**远程路径（A2）**：lupine v2.2.2 static server 进程级预加载库、远程模式；client 在盖住宿主 libcuda 的挂载命名空间里只能用 lupine 的 shim。
main 与本系列逐行一致：会话 2048 / 3072 MiB → 256 MiB 块 7 / 11；1024 MiB + 不限 → 3 / 41；没有配额的会话 fail-closed。最终头复跑一致。

**超卖（Q-27，`run_oversold.sh`，4g + RATIO=2 对照 2g）**

| 用例 | 超卖 4g/2 | 对照 2g |
|---|---|---|
| 256 MiB 填充 | 15 块，到总额才拒绝 | 7 块 |
| 堆大小 / heapBudget（MiB） | 4096 / 4091 | 2048 / 2043 |
| CUDA 先 `cuMemAlloc` 3 GiB（全部进了 vmem，NVML 只见 156 MiB），再 Vulkan 填充 | 3 块后拒绝：`used 982949888 + vmem 3221225472 + 268435456 > total 4294967296`，总额没有被突破 | — |
| 不加载层的进程占住约 9 GiB，超卖总额远大于整卡（32g/4） | 6 块后驱动返回 OOM，层拒绝 0 次、原样透传，进程正常退出 | — |
| Blender 默认场景 10 帧，各 3 次 | `2g + RATIO=2`：3/3 跑完 10 帧，层拒绝 0 次 | 1g：3/3 段错误、1 帧、层拒绝 16 次（与第四轮 Q-20 一致） |

注：第一版脚本的 Blender 部分没把层加载进去（层实例 0），那组数据作废；改用 `run_v6_host.sh` 的部署写法后重跑，以上为有效数据。

**入口路径补测（G-2）**：注入 `VK_LOADER_LAYERS_ENABLE` 按名字强制开启本层时，容器设 `VGPU_VULKAN_ENABLE=0` 关不掉本层（7 块，仍受限），
设 `VGPU_VULKAN_DISABLE=1` 能关（16 块）。用户文档原先写“`VGPU_VULKAN_ENABLE=0` 也能关”，已更正；脚本对 45 号用例加了断言。

**Q-29（main 既有问题，本系列修）**：库不在部署路径时，劫持的 `dlsym` 返回正确指针却残留 `dlerror()`
（库按部署路径 dlopen 自己失败留下的），Triton 先清 dlerror、dlsym、再查 dlerror，把成功当失败，在未持 GIL 处设异常而段错误，
vLLM 起不来；main 的库同样复现。修复后（`fix/dlsym-stale-dlerror`）：`test_dlsym_dlerror` 11 项 0 败（修复前 5 败），
Triton 最小用例两卡正常，vLLM TP=2 在库离开部署路径与在部署路径时都能起来。

**最终复跑**（T8 527c83c，含 Q-27、Q-29、Q-28 第一版；部署路径用指向被测构建的符号链接）：入口路径、分配限额、Vulkan 孤儿、物理卡映射、
显存属性、层直通、v6（含 Blender）、超卖、无 libcuda 命名空间、`make test`（35 通过 / 0 失败 / 5 跳过）、`test-gpu-sanitize`、ABI 检查、
A2、A1.4 故障注入、Q-29（dlerror、Triton、vLLM 离开/在部署路径）、`test-probes`（这次带上 torch，“多个活 torch graph”一项不再跳过）全部 rc=0。

**第二次补充审查修复后的补跑**（T8 35ea3b4：登记表失败的分类细化、检查方拿锁后读高水位）：Vulkan 孤儿 e2e、`make test`（35 / 0 / 5）、
A1.4 故障注入（root 与非 root 全部用例，数字见上表）全部 rc=0。其余项目不涉及这次改动的代码，沿用 527c83c 的结果。

两个否定结果和环境教训，也记在这里：
- 这一遍里 Q-29 的两次 vLLM 只有 80～82 tok/s。紧接着在同一台机器上对照：最终库 1332 / 1294 tok/s，不加载库 1286 tok/s，与 A1.3 一致。
  当时慢的原因没查到，无法复现；那段时间断网前的旧会话还在工作，是否有并行负载无法确认。结论：最终库没有吞吐回归。
- 把库**复制**到部署路径会让进程里出现两份库：库按部署路径 dlopen 自己，得到 inode 不同的第二份副本。passthrough 的映射检查因此失败，
  probes 的捕获期查询结果也变了。容器里预加载路径就是部署路径，不会这样；宿主机测试要用符号链接。
- 双卡宿主机上 CUDA 会看到配置之外的第二张卡，库按 main 既有行为直接 FATAL。e2e 的 `common.sh` 改为设置 `CUDA_VISIBLE_DEVICES=<配置的卡>`，模拟容器运行时。

## 10. 踩坑与边界经验

来源：旧分支开发记录，以及外部同类实现在 RTX 6000 Ada / RTX 3090 / 驱动 580.142 上的实测。

| # | 现象 | 原因 / 做法 |
|---|---|---|
| P-1 | 层"被加载"但所有调用都绕过它 | `-fvisibility=hidden` 加上新版头文件去掉 `VK_LAYER_EXPORT`，导致 `vkNegotiate…` 没导出。做法：定义处显式加 `visibility("default")`，构建后检查 `.dynsym` |
| P-2 | 应用在 `vkCreateInstance` 内部段错误（某引擎 5/5 必现） | GIPA 对 `instance=NULL` 的四个 Enumerate 返回 NULL。做法见 §6.2 第 4 点 |
| P-3 | `vkCreateInstance` 后应用拿不到驱动扩展 | `vkEnumerateInstanceExtensionProperties(NULL)` 返回了 SUCCESS+0。应返回 `VK_ERROR_LAYER_NOT_PRESENT` |
| P-4 | `vkCreateDevice` 扩展校验失败 | 设备扩展枚举没有转发给下一层 |
| P-5 | 未登记句柄导致空指针段错误 | 驱动在 `vkCreateInstance` 里回调 GIPA、上层包装句柄。做法：pending（线程局部）+ 缓存回退 |
| P-6 | deviceUUID 全零 | 1.0 实例没开 `properties2` 时驱动不写该字段（读到的是调用前的内容）。做法：补开扩展、调用前清零（§6.3），而不是猜卡 |
| P-7 | 软件渲染器上调用 Properties2 崩溃 | 先用 1.0 接口查 vendor |
| P-8 | 纯 Vulkan 进程访问 `g_vgpu_config` 段错误 | 没有 CUDA/NVML 钩子触发初始化。做法：`vkCreateInstance` 入口调 `load_necessary_data()` |
| P-9 | 引擎读到未压低的堆大小 | 只拦了 `…Properties2`，引擎用 `…Properties2KHR`。做法：KHR 别名指向同一函数 |
| P-10 | 压低 `heapBudget` 后 Isaac Sim PhysX 插件初始化死锁 | 原做法：保持 `heapBudget`、调高 `heapUsage`。**第四轮核实**：该证据来自上游未合入 main 的提交，未经复现；D-4 已改回按规范压低 `heapBudget`，PhysX 的 A/B 留作待集群回归项 |
| P-11 | 显存被拒后应用改用主机内存，结果主机内存也被拒 | 主机内存类型被当显存检查。做法：显存类型掩码（§6.5.1） |
| P-12 | 层完全不生效 | 应用自己设了 `VK_LOADER_LAYERS_DISABLE=~implicit~`（Blender）。做法：注入 `VK_LOADER_LAYERS_ENABLE` |
| P-13 | OBJECT 库并入共享库时链接失败 | 没开 PIC。做法：`POSITION_INDEPENDENT_CODE ON` |
| P-14 | 单测在 Release 下空转却显示通过 | 有副作用的调用写在 `assert()` 里，被 `-DNDEBUG` 删掉。做法：先求值再判断，失败用 `fprintf + exit` |
| P-15 | 测试 dlopen 本库失败 | `_dl_sym` 是 `GLIBC_PRIVATE`，普通 dlopen 解析不了。做法：`RTLD_LAZY`，测试只调不触发 CUDA 路径的入口 |
| P-16 | 旧版头文件编译失败 | `PFN_vkQueueSubmit2` 等只在 1.3+ 头文件里有。附带固定版本头文件后不再有这个问题 |
| P-17 | 自维护计数器在导出/导入、dup2、跨进程回收上不断出漏洞 | 计数器模型的固有代价。本设计用 NVML 模型规避；后备方案也只记本进程新分配、导入不入账 |
| P-18 | 每次 submit 扣 1 令牌的算力限流无效 | 一次 submit 的工作量不定。本期不做算力限流 |
| P-19 | 纯 Vulkan 进程出现在 NVML compute 列表 | 驱动行为（V0，595.84）：建设备后两个列表都有、数值相同。按 PID 去重对每个 Vulkan 进程都是必需的；也不能拿 compute 列表判断"有没有 CUDA" |
| P-20 | 显存占着卡却不记在任何进程名下 | 导出 fd 后释放内存对象、只留 fd（Vulkan 与 CUDA 相同）。见 D-8 |

---

## 11. 风险与待决策事项

### 11.1 决策点（推荐值为默认实施值，可由负责人更改）

| 编号 | 决策 | 推荐 |
|---|---|---|
| D-1 | Vulkan 头文件来源与默认编译 | 附带固定版本头文件，默认 ON |
| D-2 | gate 默认值 | Alpha 默认关，V6 通过后 Beta 默认开 |
| D-3 | 映射不出的 NVIDIA 卡 | 拒绝分配，不猜卡 |
| D-4 | 预算报告方式 | 第四轮改判（Q-9）：按规范压低 `heapBudget = min(驱动值, 上限 − 同 Pod 其他进程用量)`，`heapUsage` 保持驱动值；原做法（调高 `heapUsage`）的依据未经核实 |
| D-5 | 物理判定是否计 `vmem_used` | 第四轮改判（Q-10）：与 CUDA 一致，检查 `used + vmem + size ≤ total_memory`（含清理重读）；第五轮 Q-27 取代“另保留物理份额检查”：开超卖时与 CUDA 不能转 UVA 的接口同口径，只查总额，物理不够由驱动拒绝；vmem 残留不清理的既有问题见 Q-16(1) |
| D-6 | 单容器关闭方式 | `VGPU_VULKAN_DISABLE=1`（loader 闸门 + 层内运行时判断） |
| D-7 | 是否改写 `NVIDIA_DRIVER_CAPABILITIES` | 不改写，写进用户文档 |
| D-8 | 只剩导出 fd 的显存不记在任何进程名下（V0 发现 A，CUDA 与 Vulkan 同样可被利用来超限；应用漏关导出 fd 时也会挤占同卡其他 Pod） | **已决策：先做 A，后做 B。** A = CUDA 与 Vulkan 共用的"孤儿账本"：拦截导出（`vkGetMemoryFdKHR`、`cuMemExportToShareableHandle`），释放已导出的内存且 fd 仍存活时，把大小记入经 `session_path()` 派生的会话共享账本，fd 真正关闭后删除；限额判定改为 NVML 用量 + 孤儿账本。fd 存活判断用 epoll 注册加 `/proc/self/fdinfo`（k8s 默认 seccomp 禁用 kcmp），先做真机 spike 再实施，单独设计文档、单独分支，不改变 V1～V4 的范围。B = device-monitor 增加"设备总用量 − 已归属用量"指标用于告警，在 A 之后做 |
| D-9 | 直接打开驱动的绕过（Q-18） | Q-21 方向一：修补挂起在 `fix/vulkan-direct-icd`，不并入；用户文档如实列出全部已知绕过方式。**未来选项（方向二，本次不做）**：在 ICD 边界对所有调用方生效、取代隐式层——即总是由预加载库把层接在驱动上，不依赖 loader 加载隐式层；可同时堵住环境开关与清单搜索路径之外的入口，但要重新设计与 loader 的协作（双层防护、调用方识别）和单容器关闭方式，属于架构调整 |
| D-10 | 超卖时 Vulkan 的口径（Q-27，第五轮，用户拍板） | 与 CUDA 不能转 UVA 的接口（`cuMemCreate` 等）同口径：堆大小与 heapBudget 上限取 `total_memory`，分配只查 `used + vmem + size ≤ total_memory`，不查物理份额；物理显存真不够时由驱动返回 OOM、层原样透传（超卖的已知缺陷，最后申请的容器 OOM）。不开超卖时 `total == real`，行为逐字不变。取代 D-5 里“另保留物理份额检查”的部分；Q-13 随之关闭 |

### 11.2 风险

| 风险 | 等级 | 缓解 |
|---|---|---|
| NVIDIA Vulkan 驱动延迟提交显存，NVML 不能立即反映 | 高（决定方案） | G0-2 门槛；不通过走 §7.3 |
| 图形进程 `usedGpuMemory` 在某些环境下不可用 | 高 | G0-1；另见 §12 第 1 条 |
| 每次分配一次 NVML 进程枚举的开销（小块高频分配的应用） | 中 | G0-7 / V3 测量；主流引擎用大块子分配 |
| 预加载路径与清单路径不一致导致库被加载两份、状态分裂 | 中 | Go 生成清单时 `library_path` 逐字等于预加载路径；V5 用 `/proc/<pid>/maps` 确认只有一份映射 |
| 用户自设 `VK_LOADER_LAYERS_ENABLE` 与注入值冲突 | 低 | V5 实测并写进用户文档 |
| 不支持 `VK_LOADER_LAYERS_ENABLE` 的旧 loader（< 1.3.234）遇到禁用隐式层的应用 | 低 | 用户文档说明；`enable_environment` 仍对普通应用生效 |
| 设备组跨多卡 | 低 | 所有成员都检查，升序加锁 |
| 卡上 GPU 进程多时 NVML 查询变慢（V0：约 85 µs/进程） | 中 | 分配路径与 CUDA 相同代价；预算报告路径在 V3 结合真实查询频率决策 |

---

## 12. 已知既有问题（只登记，不在本期修）

1. `accumulate_used_memory` 直接累加 `usedGpuMemory`，没有防护 `NVML_VALUE_NOT_AVAILABLE`（全 1）。一旦出现，会让已用量回绕成错误值。Linux 上通常不会出现，但 G0-1 要专门确认 graphics 列表的情况。如需修复，单独开分支并先报告。
2. `library/CMakeLists.txt` 与 `exports.ld` 注释引用不存在的 `src/vulkan/layer.c`（旧分支残留），V1 落地后自然对上；若 V1 不做，则应单独修正注释。
3. `test-sanitize` 默认 120 s 单项超时对 delta 仿真余量太小：V1 测得两项空载单跑 87 s、88 s，与其他构建并行时超时。待在 main 上做对照确认是既有问题；确认后单独开分支处理（提高上限或缩小仿真规模），需先报告。
4. `library/hack/check_session_paths.sh` 对预处理失败的文件静默通过，等于没检查。V1 把扫描范围扩到 `src/vulkan/`，必须证明这些文件确实被预处理并检查到（变异测试），否则扩展是空转。工具本身的修复单独处理，需先报告。

---

## 13. 参考资料

- Khronos Vulkan-Loader：Layer Interface（协商、调用链、manifest 格式、`VK_LOADER_LAYERS_ENABLE/DISABLE`）
- Khronos Vulkan 规范：`VK_EXT_memory_budget`、`VK_KHR_external_memory_fd`、`VK_KHR_get_physical_device_properties2`、`VK_KHR_external_memory_capabilities`、Device Groups
- NVML API：`nvmlDeviceGetGraphicsRunningProcesses`、`nvmlProcessInfo_t`
- 仓库内：`docs/remote_gpu_pool_research_design.md`（服务端预加载与会话模型）、`docs/remote_gpu_k8s_integration_design.md`、`docs/lupine_env_reference.md`、`docs/feature_gates.md`、`docs/library_pid_identity_cache_design.md`

---

## 附录 A：旧分支 `feat/vulkan` 资产评估

| 资产 | 位置（旧分支） | 处理 |
|---|---|---|
| 调用链、协商、Create/Destroy | `library/src/vulkan/layer.c` | **参考**，按 §6.2 补上 pending GIPA、Enumerate 规则 |
| 实例/设备登记表 | `library/src/vulkan/dispatch.c` | **可取**（结构简单），改为互斥量并加 atfork 重置 |
| 未登记句柄回退 | 提交 `138e998` 及 `test_layer_fallback.c` | **可取**，测试思路尤其有价值 |
| 四个 Enumerate | 提交 `bf75656` | **可取**（返回值语义已经过实测修正） |
| 物理卡映射 | `physdev_index.c` | **参考**；去掉单卡零 UUID 回退，加补开扩展和 vendor 先行 |
| 堆大小压低 | `hooks_memory.c` | **可取**；oversold 分支只是写法差异，统一用 `real_memory` 即可（第五轮 Q-27 改为 `total_memory`，见 D-5） |
| 预算报告 `heapUsage` 调高 | 提交 `abd4481` | 原判**可取**；第四轮改判不再采用（D-4 改为压低 `heapBudget`），保留"扣除同 Pod 其他进程用量" |
| 导入分类 | `hooks_alloc.c` 的 `vk_alloc_is_import` | **可取**（含伪导入防御），挪到 `vk_budget.h` |
| 预算检查 `vgpu_check_alloc_budget` / `decide_path_with_used` | 旧分支 `cuda_hook.c` | **不可取**：依赖旧接口；按 §6.5 在当前 main 上新写 |
| 显存类型过滤 | 无 | 旧分支缺失（P-11），新写 |
| submit 限流、队列索引 | `hooks_submit.c`、`queue_index.c` | **不取**（本期不做算力限流，且依赖已废弃的限流接口） |
| 追踪开关 `VGPU_VK_TRACE` | `trace.h` | **不取**，统一用 `LOGGER` |
| 单测基建（桩、模拟调用链） | `library/test/vulkan/stubs.c`、`test_helpers.h` | **参考**，按当前接口重写 |
| 基线对照脚本（开关 ON/OFF 产物对比） | `library/test/vulkan/run_baseline.sh`（提交 `38c855d`） | **可取**：V1 用它证明 OFF/ON 的导出差集只有一个符号、无构造段、预加载到 `/bin/true` 无异常 |
| 静态检查 `check_vulkan_layer.sh` | `library/hack/` | **参考**，并入 `check_exported_symbols.sh` 的开关分支 |
| manifest | `library/deploy/vgpu_manager_implicit_layer.json` | **不取**静态文件，改由 Go 生成（§6.9.1）；名字 `VK_LAYER_VGPU_MANAGER_vgpu` 沿用 |
| `cuMemCreate` 按 `location` 计费等 CUDA 修复 | 提交 `09fe1ef`、`79c6cc3` | 与 Vulkan 无关，main 上已有等价修复，不取 |

## 附录 B：审计者每阶段核对清单模板

实施者每阶段汇报必须包含以下内容，审计者逐条核对：

1. **分支与提交**：分支名、提交列表（红测试提交在绿实现之前）、`git diff --stat`。
2. **范围核对**：本阶段只做了该阶段的事；没有顺手修别的东西（发现的问题列在"新发现"里，等待决策）。
3. **命令输出**：`make -C library check`、`test-nogpu`、`check-exports`、`test-sanitize`（以及 Go 的 `make lint`、`go test`）的结论行；**测试确实运行过**（列出测试数量，不能是 0 个或全部 SKIP 而无说明）。
4. **不变量**：逐条回应 §4.1 L-1 ~ L-9、§4.2 C-1 ~ C-6 中与本阶段相关的条目，附证据（`nm -D` 差集、`readelf -d`、SESSION 回归输出）。
5. **验收**：逐条回应该阶段的「验收」。
6. **审计要点**：逐条回应该阶段的「审计要点」。
7. **测试数据**：已追加到 §9.4（附提交号）。
8. **偏离与新发现**：与本文档不一致之处、决策点需要改动之处、新发现的问题（只报告，不顺手修）。

### 单卡回归：入口对照与无 libcuda 分配（2026-12-26）

GTX 1050 Ti、驱动 580.196.07、2 GiB 限额。首次执行 `run_entry_paths.sh` 与 `NO_CUDA=1 run_alloc_limit.sh` 因主机缺少 Vulkan 开发头而未编译；设置 `CPATH` 指向仓库自带的 `library/third_party/vulkan-headers` 后重跑。入口脚本中五个 loader 路径（GDPA、GIPA、GIPA→GDPA、导出符号、`RTLD_DEFAULT`）均在 7 个 256 MiB 块后由层返回 `VK_ERROR_OUT_OF_DEVICE_MEMORY`（−2）。脚本退出 1：同卡原生、direct ICD 及关闭层的对照均在 15 块遇到物理 OOM，达不到脚本写死的 16 块；这些对照不能按整套通过记录。

独立在私有挂载命名空间遮蔽 `ldconfig` 中的 libcuda 文件，确认 `dlopen("libcuda.so.1")` 失败后运行无 CUDA 版本。7 个 256 MiB 设备块后返回 −2，设备额度满时 9 个 host memory type 各成功分配 256 MiB，同进程 600 MiB 导出/导入成功。8 线程共取得 31 个 64 MiB 块，两进程共取得 15 个 128 MiB 块；两项均满足配额检查。脚本退出 0，CUDA/Vulkan 混合两项明确跳过。真机只提交符合 Vulkan 契约的参数。当前构建的 Vulkan mock 十项均通过；其中 `test_vk_alloc` 267 项检查无失败，覆盖 NULL 分配描述、NULL 输出和未知设备的转发。

为排除物理容量干扰，在临时脚本副本中将入口矩阵的块大小从 256 MiB 改为 224 MiB，保持 16 块上限和 2 GiB 配额。原生、direct ICD 和禁用层的对照均成功申请 16 块（3584 MiB）；五个显式 loader 入口和启用的隐式层均申请 9 块（2016 MiB），第 10 块返回 −2。脚本退出 0。空 `VK_IMPLICIT_LAYER_PATH` 两路也观察到 9 块；脚本仅对含本层 manifest 的路径断言限额，故不把空路径视为成功禁用层的证据。

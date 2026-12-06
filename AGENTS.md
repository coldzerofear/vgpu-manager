# AGENTS.md —— vgpu-manager 项目指南

> 给没有上下文的新 AI / 新工程师。读完本文件应能知道：项目做什么、每个组件在哪、哪些约束不能碰、怎么构建测试、
> 去哪篇文档找细节。本文件只写事实和指针，细节以 docs/ 为准；发现文档与代码冲突时以代码为准，先报告，确认后再修正文档。
> 工作方式规则（分支、提交、测试纪律）见 `CLAUDE.md`。

## 1. 项目是什么

vgpu-manager 是 Kubernetes 上的 GPU 虚拟化与调度项目：把一张 GPU 切成多个 vGPU（显存限额 + 算力限额）分给 Pod，
硬隔离由 `library/` 构建的 `libvgpu-control.so` 在容器内劫持 CUDA Driver API / NVML 实现。两大能力：

- **本地 vGPU**：Pod 跑在 GPU 节点上，经设备插件 + 调度器扩展（classic）或 DRA 驱动分配 vGPU。
- **远程 GPU**：Pod 跑在无 GPU 的节点上，通过 lupine（远程 CUDA 转发，C++）经 TCP 使用 GPU 节点的卡；
  隔离仍由 `libvgpu-control.so` 在 GPU 节点的 lupine-server 子进程里完成（按会话下发配额）。

## 2. 组件地图

### 2.1 `cmd/` 下的 7 个二进制

| 二进制 | 作用 | 部署位置 |
|---|---|---|
| `device-plugin` | classic 设备插件（`vgpu-number` 资源）+ 控制器；可兼任远程角色 `--remote-server` / `--remote-consumer`（需 `RemoteGPUSupport` 门控，见 §2.4） | classic 的 GPU 节点 / 消费节点 |
| `device-scheduler` | 调度器扩展（HTTP extender：filter / bind / preempt，另有给 Cluster Autoscaler 用的 filter dry-run） | 与 kube-scheduler 同 Pod 的 sidecar（classic） |
| `device-webhook` | 准入 webhook（pods、resourceclaims、volcano job） | 控制面（四套部署都有） |
| `device-monitor` | Prometheus 指标；`--enable-dra-monitor` 时走 DRA 采集器 | GPU 节点 |
| `kubelet-plugin` | DRA kubelet 插件；`--plugin-mode`（env `PLUGIN_MODE`）取 `server`（默认，GPU 节点完整驱动）或 `inject`（消费节点注入远程 GPU，需 `RemoteGPUSupport`） | DRA 的 GPU 节点 / 消费节点 |
| `remote-agent` | GPU 节点上与 lupine-server 并行的会话代理，gRPC 服务 `RemoteAgent` | 远程 GPU 的 GPU 节点 |
| `device-client` | 小 gRPC 客户端，由 `libvgpu-control.so` 调用向设备插件登记容器设备（`RegisterContainerDevice`）；不单独部署，随镜像安装 | 由库在容器内调用 |

kubelet-plugin 的两种模式见 `cmd/kubelet-plugin/main.go` 的 `RunPlugin` / `RunInjectPlugin` 与
`pkg/kubeletplugin/config.go` 的 `ModeServer` / `ModeInject`；`validateCLIFlags` 列出了各模式的门控约束。
NRI 模式由 DRA 门控 `NRISupport` 开启（默认关，依赖 `VGPUSupport`），把按容器的工作从 NodePrepare 挪到 NRI 的
CreateContainer（`pkg/kubeletplugin/nri`、`pkg/kubeletplugin/remote/nri.go`）。两套门控注册表见 `docs/feature_gates.md`。

### 2.2 `pkg/` 主要包

| 包 | 职责 |
|---|---|
| `api` | protobuf/gRPC：`registry`（设备登记，device-client 用）、`remoteagent`（RemoteAgent） |
| `scheduler` | 调度器扩展逻辑：`filter` / `bind` / `preempt` / `predicate` 等；远程 Pod 的筛选在 `filter` |
| `deviceplugin` | classic 设备插件：`vgpu`、`cdi`、`mig`、`nodedevice`（向调度器发布节点 GPU 信息）、`remote`（远程两角色） |
| `kubeletplugin` | DRA 驱动（源自 NVIDIA dra-driver 的 fork，版本见 `versions.mk`）：`featuregates`、`nri`、`remote`（inject 驱动） |
| `remoteagent` | GPU 节点会话代理：会话目录落盘（`SessionStore`）、claim / pod 两类属主、lupine-server 探测 |
| `device` | 设备模型与分配：`allocator`、`gpuallocator`、`manager`、`nvidia`、`remotegpu`（设备插件路径远程 vGPU 的共享契约） |
| `config` | 与 C 库共享的盘上/共享内存格式：`vgpu`（vgpu.config）、`vmem`、`watcher`（SM 利用率）；`node`（节点配置） |
| `claimresolve` | 解析 ResourceClaim 的 vGPU 分区（容器↔request 连通分量） |
| `controller` | controller-runtime 控制器注册，含 `reschedule`（`AllocationFailureReschedule`） |
| `metrics` | device-monitor 的采集器 |
| `webhook` | 准入 webhook 实现 |
| `client` / `route` / `util` / `version` | k8s 客户端助手 / extender 的 HTTP 路由 / 常量与工具 / 版本信息 |

### 2.3 `library/`（`libvgpu-control.so`）

纯 C 源码（CMake 工程，`library/CMakeLists.txt`），经 `LD_PRELOAD` 或 `/etc/ld.so.preload` 加载，劫持 `cu*` 与部分
`nvml*`：显存预算门、限额视图、SM 令牌桶限流、可选虚拟显存（vmem）。同一个 `.so` 在远程 GPU 下还兼任 lupine 的
checkpoint provider（导出 `lupinecr_get_lupine_provider_v1`，见 §4.2）。远程会话由 env 门控：未设
`VGPU_CONFIG_SESSION_PATH` 时所有路径回落到本地模式的历史位置（`library/include/session.h`）。

### 2.4 远程 GPU 的两条接入路径

- **classic（设备插件 + 调度器扩展）**：调度器把远程 Pod 的筛选落在 GPU server 节点上（`pkg/scheduler/filter`），
  Pod 绑定到消费节点；消费节点的 `device-plugin --remote-consumer` 在 Allocate 时为每个容器建会话
  （`pkg/deviceplugin/remote/consumer.go`）。令牌由 pod UID + 容器名派生（`remotegpu.SessionToken`）。
- **DRA**：消费节点的 `kubelet-plugin --plugin-mode=inject` 处理远程 claim。CDI 模式在 NodePrepare 时按分区建会话
  （`InjectDriver.prepareClaim`），NRI 模式在 CreateContainer 时按容器建会话（`InjectDriver.nriInjection`）；
  NodeUnprepare 时释放。令牌随机生成并记在 claim 注解上。
- **remote-agent**：gRPC 服务 `RemoteAgent` 只有 `EnsureSession`、`ServerInfo`、`ReleaseSessions` 三个 RPC
  （`pkg/api/remoteagent/api.proto`）。会话目录以令牌命名：`<session-base>/<token>`（默认
  `/etc/vgpu-manager/remote-sessions`，`util.RemoteSessionBasePath`）。会话属主 `--session-owner`（env `SESSION_OWNER`）
  取 `pod` / `claim` / `auto`（`pkg/remoteagent/session.go` 的 `OwnerPod` / `OwnerClaim` / `OwnerAuto`；proto 枚举只有
  CLAIM / POD，`auto` 是 agent 的配置值，表示两者都服务）。classic 部署用 `pod`，DRA 部署用 `claim`。

设计与决策：`docs/remote_gpu_k8s_integration_design.md`（DRA 主线）、`docs/deviceplugin_remote_gpu_integration_analysis.md`
（classic 路径）、`docs/remote_gpu_pool_research_design.md`（库侧方案 C 与会话模型）。

## 3. 部署形态（`deploy/`）

| 目录 | 内容 | 说明文档 |
|---|---|---|
| `deploy/classic-local/` | 本地 vGPU（classic）：device-plugin + device-monitor DaemonSet、kube-scheduler + device-scheduler、webhook | 无 README |
| `deploy/classic-remote/` | 远程 GPU（classic，不需要 DRA）：GPU 节点的 remote-gpu-server（agent + lupine-server + monitor）与 `--remote-server` 设备插件，消费节点的 `--remote-consumer` 设备插件，调度器、webhook、可选 NetworkPolicy | `deploy/classic-remote/README.md` |
| `deploy/dra-local/` | 本地 DRA 驱动：DeviceClass、kubelet-plugin + device-monitor DaemonSet、DRA webhook | 无 README；用法见 `docs/how_to_use_DRA_driver.md` |
| `deploy/dra-remote/` | 远程 GPU（DRA）：GPU 节点的 dra-gpu-server（agent + lupine-server + monitor）与只发布设备的 server 模式插件，消费节点的 inject 模式插件，DeviceClass、webhook、NetworkPolicy | `deploy/dra-remote/README.md` |

Helm chart 在 `charts/vgpu-manager`（classic）与 `charts/vgpu-manager-dra-driver`（DRA）。

## 4. 关键不变量与约定

### 4.1 工程约定

- **语言**：代码、注释、日志、status、生成的内容、提交信息一律英文；只有 `docs/`（以及本文件和 `CLAUDE.md`）用中文。
  源文件带 Apache-2.0 头（模板 `hack/boilerplate.txt`）；`hack/verify-license.sh` 只检查 Go 文件（跳过生成的 `*.pb.go`，
  接受上游沿用的版权头），`library/` 的 C 文件要自己留意。
- **兼容性以 k8s 容器为准**：只有裸容器、特权容器才会碰到的边界，写进文档，不进代码
  （示例：`docs/library_cgroup_ownership_boundaries.md`）。
- **新旧驱动行为不同**时沿用旧驱动的做法，旧方式不可用才回退到新方式。

### 4.2 远程 GPU / lupine 集成契约（权威：`docs/lupine_env_reference.md` §6）

- 同一个会话令牌同时注入 `LUPINE_SESSION` 与 `LUPINE_WORKLOAD_ID`，两者都长期保留（常量
  `EnvLupineSession` / `EnvLupineWorkloadID` 在 `pkg/kubeletplugin/remote/consts.go`，DRA 侧由 `partition.go` 的 `sessionEnv` 生成）。lupine v2.2 起客户端只读后者，请求头为
  `x-lupine-workload-id`。
- client shim **只能**由 init 容器（默认一个 `shim-install`）预置到 `<manager-dir>/driver/<版本>/`，插件不下载。init 容器按 sha256 清单
  比对，内容一致就跳过，不一致才把旧目录改名为 `.stale-*` 后整体替换；默认只装 13.3.1；追加版本就复制 init 容器，
  各份脚本逐字相同，只有容器名、镜像 tag 与 `ARTIFACT_VERSION` 不同，制品在镜像里的目录由 env `ARTIFACT_SRC` 指定（§6.1、§6.1.1）。插件启动时为每个版本目录重新生成 preload 列表（`RefreshLdPreloadFiles`）。
- client 与 server 镜像必须来自同一个 lupine release：426 构建校验已随上游删除，不一致只会表现为运行时错误。
- lupine 把 `LUPINE_WORKLOAD_ID` 当作 `/metrics`（14833 端口，无鉴权）的标签，令牌会暴露：这是有意接受的风险（§6.4）。
- 每次同步上游 lupine 都要检查 workload_id 是否被暴露到新的地方（§6.5）。
- 一个节点只能部署一种远程注入模式：classic consumer 与 DRA inject 共用同一个 artifacts 目录（§6.1）。
- **checkpoint provider**（`library/src/checkpoint_provider.c`）：lupine 在每条连接的子进程首个 RPC 前调用 `restore()`；
  它用 `valid_session_id` 校验会话 id，设置 `VGPU_CONFIG_SESSION_PATH`，会话配额读不到就返回失败、拒绝连接
  （fail-closed），并把子进程 pid 登记进会话的 `pids.config`；`stop()` 移除 pid。server 侧通过
  `LUPINE_CHECKPOINT_LIBRARY` 指向 `libvgpu-control.so` 并 `LD_PRELOAD` 它（见两份 gpu-server yaml）。
- **lupine fork**：我们用自己的 fork（GitHub 仓库 `coldzerofear/lupine`，上游 `lupinemachines/lupine`）。fork 独有
  静态构建：`lupine-client-static` / `lupine-server-static` 镜像以 rockylinux8 为构建底座、glibc 2.28 为上限
  （fork 的 `Dockerfile` 里 `MAX_GLIBC=2.28` 与 `io.lupine.min-glibc` 标签），上游没有 static 构建。部署用的镜像见
  `deploy/classic-remote/` 与 `deploy/dra-remote/` 的 yaml；制品形态见 `docs/remote_gpu_k8s_integration_design.md` §4.5（D11）。

### 4.3 library 硬约束

- **vgpu.config（`resource_data_t`，`library/include/hook.h`）由 Go 侧写、库只读映射**（`library/src/config_io.c` 的
  `mmap_file_to_config_path` 用 `PROT_READ`）。跨进程的动态状态放共享区（`sm_node` 等），不要放进 vgpu.config。
  版本化与 seqlock 见 `docs/resource_data_seqlock_versioning_design.md`。
- **`lastSeenTimeStamp` 是跨进程、与 NVML 对齐的墙钟（µs）**：库用 `gettimeofday` 生成并和 NVML 的样本时间比较，
  Go 侧（`pkg/config/watcher`、`pkg/metrics`）按墙钟读。不能改成 `CLOCK_MONOTONIC`；`CLOCK_MONOTONIC` 只用于本地时长。
- **CUDA 类型子集**：库不 include 真 `<cuda.h>` / `<nvml.h>`，用手维护的 `include/cuda-subset.h` / `nvml-subset.h`；
  布局由 `make -C library check-struct-layout`（`library/hack/check_struct_layout.py`）对照真实 `<cuda.h>` 校验，基准工具链见
  `library/Makefile` 的 `CUDA_BASE_IMAGE`。工具链头文件比子集旧时检查失败属预期，这种情况用
  `make -C library build CMAKE_EXTRA_ARGS=-DVGPU_RUN_HOOK_CHECKS=OFF`（只关 CMake 构建期的检查，不影响 `make -C library check`）。
- **SM 算力限流只有 delta 一种算法**（纯函数在 `include/sm_delta.h`），AIMD/auto 已删除；**共享令牌桶默认开启**，
  `CUDA_SM_SHARED_BUCKET=0` 可关，但远程会话里会被忽略。依据与真机数据：`docs/sm_delta_validation.md`、
  `docs/sm_multiproc_shared_bucket_design.md`。
- **新增 hook 要同步的地方**（`library/hack/check_cuda_hook_consistency.py` 校验 CUDA 侧的 1、2、4，对 3 只检查 ABI 冲突
  家族的基名不能出现在覆盖表里，`make -C library check-hook-consistency`）：
  1. 真符号表 `cuda_library_entry[]` / `nvml_library_entry[]`（`src/loader.c`）；
  2. 枚举 `cuda_entry_enum_t`（`include/cuda-helper.h`）/ `nvml_entry_enum_t`（`include/nvml-helper.h`），顺序与真符号表一致；
  3. 覆盖表 `cuda_hooks_entry[]`（`src/cuda_hook.c`）/ `nvml_hooks_entry[]`（`src/nvml_hook.c`）：**没有脚本检查新 hook 是否登记进
     覆盖表**，漏登记时 `cuGetProcAddress` 拿到的是直通实现，限额被绕过，必须手工确认；
  4. 直通实现 `src/cuda_originals.c` / `src/nvml_originals.c`；ABI 冲突家族还要维护 `is_abi_conflict_base()` 与脚本里的家族表；
  5. 导出脚本 `library/deploy/libvgpu-control.exports.ld`：按 `cu[A-Z]*` / `nvml[A-Z]*` 通配，普通 hook 不用改，
     新增不匹配的公开符号才要改（`make -C library check-exports` 校验）；
  6. 版本化家族的 wrapper 派发目标：`make -C library check-abi-signatures`（`library/hack/check_abi_signatures.py --check-wrappers`）。

  NVML 侧的表与枚举一致性没有脚本校验，要手工对。
- **fork 安全**：lupine-server 每条连接 fork 一个子进程；`loader_child_after_fork` 重置 once-guard 等状态，配置是否需要
  重读由 `load_controller_configuration` 按配置来源判断。改动这两处前先读它们的注释。

## 5. 构建、测试、检查

### 5.1 Go 侧（根 `Makefile`，`make help` 列出全部目标）

```bash
make build      # fmt + vet 后编译 cmd/ 下 7 个二进制到 bin/
make test       # fmt + vet + go test ./...（带覆盖率）
make lint       # golangci-lint（版本 GOLANGCI_LINT_VERSION，缺了会自动 go install）
make verify     # CI 跑的全部非 GPU 检查：license、lint、lint-actions、test，以及 library 的 check / test-nogpu / test-sanitize
make generate   # 重新生成 pkg/api/registry 与 pkg/api/remoteagent 的 protobuf 代码
make docker-build / docker-build-dra / docker-build-all
```

- **proto 生成**：`make generate` 直接调用 PATH 上的 `protoc`、`protoc-gen-go`、`protoc-gen-go-grpc`，版本没有在
  Makefile 里锁定，只记录在生成文件头里（`pkg/api/remoteagent/api.pb.go`、`api_grpc.pb.go`，registry 同）。
  重新生成前装同版本的工具，生成后确认文件头不变。
- Go 版本取自 `go.mod` 的 `toolchain`；DRA 驱动的上游版本在 `versions.mk`。

### 5.2 library 侧（`library/Makefile`，`make -C library help`）

```bash
make -C library build           # 编译 libvgpu-control.so（CMake）
make -C library check           # 全部静态检查：hook-consistency、struct-layout、abi-signatures、session-paths、cppcheck
make -C library check-exports   # 校验导出符号（ABI 冲突家族两个版本都导出）
make -C library test-nogpu      # 无 GPU 测试
make -C library test-sanitize   # 无 GPU 测试，ASan + UBSan
make -C library test            # 需 GPU：LD_PRELOAD 冒烟测试
make -C library test-gpu-sanitize   # 需 GPU：直接调驱动 API 的测试，跑在插桩的库上
make -C library test-probes     # 需 GPU：表回收、fork、限流等长时间探针（library/test/probes/README.md）
```

`library/build.sh` 是 Docker 构建用的一键脚本（在 `library/` 下运行，产物 `library/build/libvgpu-control.so`）。

## 6. 文档索引（`docs/`）

**远程 GPU**
- `remote_gpu_pool_research_design.md` — 远程 GPU 池的库侧隔离方案（方案 C、会话模型、设备访问控制）
- `remote_gpu_k8s_integration_design.md` — 远程 GPU 接入 k8s 控制面：上报、调度、分配、注入（DRA 主线，决策表）
- `deviceplugin_remote_gpu_integration_analysis.md` — 设备插件 + 调度器路径接入远程 GPU 的分析与实施记录
- `lupine_env_reference.md` — lupine 环境变量参考，§6 是 v2.2 适配与运维须知（升级、清理、风险）

**DRA**
- `dra_nri_integration_design.md` — DRA 与 NRI 协同架构（NRI 模式已实现）
- `dra_vgpu_multicontainer_claim_design.md` — 多个容器共享同一 ResourceClaim 的改造
- `dra_vgpu_dynamic_mig_coexistence_analysis.md` — DRA 本地模式下 vGPU 与动态 MIG 按卡互斥协作

**SM 限流**
- `sm_delta_validation.md` — delta 控制器 v13～v16 的仿真与真机验证报告
- `sm_multiproc_shared_bucket_design.md` — 容器内多进程共享令牌桶
- `sm_core_limit_gap_throttle_design.md` — 防大 kernel 绕过令牌桶的 GAP 路径节流（已实现，`gap_begin`；配了核心限额即生效，
  无环境变量开关）

**显存与记账**
- `library_graph_memory_accounting.md` — CUDA Graph 显存的限额检查与记账（含真机实测）
- `cuda_array_size_measurements.md` — CUDA array 各 format 分配尺寸的实测规则
- `library_pid_identity_cache_design.md` — 容器 PID 归属判定的审计与缓存方案
- `library_cgroup_ownership_boundaries.md` — 以 k8s 容器为准的 cgroup 归属判据边界
- `resource_data_seqlock_versioning_design.md` — resource_data_t 冻结区版本化 + 每设备 seqlock（已落地：`CONFIG_LAYOUT_VERSION`、
  `device_t.seq`、`get_device_snapshot()`；运行时改写接口 `ModifyDevice` 已就绪，目前没有调用方）
- `how_to_develop_vulkan_implicit_layer.md` — 用 Vulkan 隐式层把 Vulkan 显存纳入限额（已开发：层骨架、物理卡映射、显存属性与预算、分配限额、部署注入；Alpha，含真机数据）
- `vulkan_sm_limit_design.md` — Vulkan 算力限流（提交计价、同进程 CUDA 免扣、两个开关的设计与门控、真机矩阵与已知局限；Alpha）
- `library_orphan_export_accounting_design.md` — 只剩导出 fd 的"孤儿"显存计入限额（CUDA + Vulkan，epoll 存活判断 + 未归属显存封顶；已开发，含真机数据）

**拓扑调度**
- `scheduler_strategy_topology_refactor_design.md` — binpack/spread 策略与 NUMA/NVLink 分配重构（已落地）
- `link_topology_tiered_allocation_design.md` — 用分档选择器取代划分枚举的 link 拓扑分配
- `cross_pod_nvlink_topology_design.md` — 同节点跨 Pod 保持 NVLink 连通的亲和设计（历史稿）
- `multinode_topology_aware_scheduling_analysis.md` — 用节点 label + podAffinity 做多机拓扑聚拢
- `kueue_tas_integration.md` — 用 Kueue TAS 补齐跨节点拓扑亲和

**调度器扩展与容器生命周期**
- `ca_extender_dryrun_filter_design.md` — 给 Cluster Autoscaler 仿真用的只读 filter dry-run
- `init_container_vgpu_support_design.md` — init 容器的 vGPU 调度与分配（按峰值而非累加）

**使用指南**
- `how_to_use_DRA_driver.md` — DRA 驱动的前提、安装与使用（英文）
- `how_to_use_dra_dynamic_mig.md` — DRA 动态 MIG 的启用、申请及与 vGPU 同开
- `how_to_use_cdi_device_injection.md` — 设备插件的 CDI 注入策略
- `how_to_use_deviceplugin_nodeconfig.md` — 设备插件按节点配置 NodeConfig（英文）
- `how_to_use_gpu_topology.md` — numa/link/pcie 拓扑注解用法（英文）
- `how_to_use_gpu_virtual_memory.md` — 显存缩放比实现虚拟显存超卖（英文）
- `how_to_use_unified_memory_gpu.md` — 统一内存 GPU（如 GB10）手工指定显存（英文）
- `how_to_use_vgpu_resource_quota.md` — 用 ResourceQuota 限制命名空间的 vGPU 用量（英文）
- `how_to_use_vulkan_workload.md` — 用 `VulkanMemoryLimit` 让 Vulkan 显存、`VulkanCoreLimit` 让 Vulkan 算力受 vGPU 限额约束（两个独立门控，Alpha，待集群验证）
- `feature_gates.md` — 两套特性门注册表、默认值与开启方式（英文）

**对照分析**
- `gpu_go_analysis_and_lessons.md` — gpu-go（TensorFusion 客户端）分析与借鉴
- `tensor_fusion_analysis_and_lessons.md` — tensor-fusion 控制面分析与借鉴

## 7. 当前状态与待办

只列文档里明确标为未完成的条目，细节见原文。

- 远程 GPU：
  - 收紧 14833 端口的 NetworkPolicy（`lupine_env_reference.md` §6.4；`remote_gpu_k8s_integration_design.md` §7）。
  - 多租户前置能力（多维配额、单卡隔离模式锁）未做（`remote_gpu_k8s_integration_design.md` §10，D17）。
  - 旧 bundle 版本目录的兼容判断带 TODO，所有节点清理完后删除（`lupine_env_reference.md` §6.2）。
  - operator + CRD 后置（`remote_gpu_k8s_integration_design.md` §8）。
- SM 限流：下一代研究方向（kernel 切换卡顿、跨容器精度等）见 `sm_delta_validation.md` §12.17；GAP 节流的后续路线
  （BATCH 路径、多进程协同、反馈融合）见 `sm_core_limit_gap_throttle_design.md` §11。
- 显存：Vulkan 隐式层已开发，剩集群端到端验证（`how_to_develop_vulkan_implicit_layer.md` §9.4 待集群清单、
  `how_to_use_vulkan_workload.md` 第 9 节）；定位是防应用无意超用，不是对抗恶意租户的隔离边界。
- DRA：NRI 模式剩 Phase 2 清理与集群实测（`dra_nri_integration_design.md` §12.6）；DRA 动态 MIG 未做真机验证
  （`how_to_use_dra_dynamic_mig.md`、`dra_vgpu_dynamic_mig_coexistence_analysis.md` §6）。
- 调度器扩展：CA dry-run 的真机端到端验证未做（`ca_extender_dryrun_filter_design.md`）。

## 8. 常见坑

- **同机测试的本地路由假象**：lupine 客户端能加载到真 `libcuda.so.1` 时会把设备路由到本地 GPU，服务端库收不到调用，
  测出来的"限额生效 / 不生效"都可能是假象。远程验收必须用拿不到真驱动的客户端（远程 Pod 注入
  `NVIDIA_VISIBLE_DEVICES=void`）。背景见 `remote_gpu_pool_research_design.md` §4.3.2。
- **SESSION 记账模式要求 server Pod `hostPID: true`**：`pids.config` 记的是子进程 pid，PID 命名空间不同就对不上，
  显存用量恒为 0（`remote_gpu_k8s_integration_design.md` §1.6.6）。
- **服务端必须进程级 `LD_PRELOAD` 库**：lupine-server 的 handler 直接引用 `cu*`，dlopen 后置拦不住
  （`remote_gpu_pool_research_design.md` §4.0.1）。
- **会话内的共享区路径要走 `session_path()`**：`.sm_node`、`.vmem_node` 等不能用编译期固定路径，否则跨租户串扰；
  `make -C library check-session-paths` 会拦截。
- **init 容器脚本写在 yaml 的 args 里**：k8s 会把 `$(合法变量名)` 当变量替换、把 `$$` 转义成 `$`；改脚本后按
  `lupine_env_reference.md` §6.1.1 的方法重测，并保持各份脚本逐字相同。
- **升级 lupine server 后所有远程 Pod 必须重建**，换 client release 要和 server 一起换；运维步骤以
  `lupine_env_reference.md` §6.3 为准。

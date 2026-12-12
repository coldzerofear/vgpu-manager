# vGPU 检查点与恢复实施方案

基线为 `fix/gpu-lock-lifecycle` 的 `23a7371`，在 `research/gpu-live-migration` 逐步落地。先前的[设计](gpu_live_migration_design.md)保留为研究背景。本方案以[本地节点实测](gpu_live_migration_experiments.md)为依据，定义本期交付和代码验收。

## 1. 本期交付

给定一个由 vgpu-manager 分配的、运行普通 CUDA 工作负载的源容器，以及已经在兼容 GPU 上获得目标分配的容器，本期交付可供上层调用的 GPU 检查点和恢复能力。上层负责调度、容量预留、Pod 生命周期、CRI/OCI 恢复、检查点存储转移、网络和流量切换。vgpu-manager 提供源端准备、CUDA/CRIU 集成、目标侧状态重建、隔离复核和可判断的失败结果。初期通过节点工具或 CRIU 现有调用方接入，无须单独部署迁移服务。

- 首个可验收版本覆盖本地分配、一个容器、单进程、单 GPU、普通 CUDA 显存，并在显存与 SM 算力限额均启用时恢复隔离。先用 classic/cgroup 模式跑通，再补 Client 登记、多进程、classic 与 DRA 注入契约。最终验收还包括同节点异 UUID 和两个节点间异 UUID。
- 支持按能力识别原生 CUDA Context、stream、event、Graph 和 VMM 对象。各类对象先通过真机矩阵，再加入支持范围。进行中的 capture、存活 UVM、活跃 GPU fd 导出、未通过验证的 CUDA IPC/MIG/MPS、Vulkan/graphics 和远程会话首期返回明确的不支持结果。对库无法完整识别的对象，使用经过验证的工作负载范围和驱动能力作为准入条件。
- 成功指 GPU 数据和 CPU 进程状态能继续执行，并且 **首次**业务 CUDA/NVML 查询就使用目标配额，第二个进程同时看到恢复进程用量，SM watcher 在目标正常补给和限速。只有 Pod Ready 或 CUDA Restore 返回成功不足以判定。

## 2. 底层接口和阶段

公开接口先采用实验版内部协议。上层将其接入现有 CRIU 调用链时，再固定控制协议版本和错误码。

| 阶段 | 谁调用谁 | 交付结果 |
|---|---|---|
| Prepare | 上层调用节点工具，工具联系源端库控制入口 | 校验支持范围、关联迁移操作、冻结业务提交、排空库内操作、保存 vGPU 元数据 |
| Checkpoint | 现有 CRIU 进程请求 CUDA 插件执行 Lock/Checkpoint，并 dump CPU 进程 | 保存 CUDA 驱动状态和进程镜像，保留源分配决策。明确成功、可撤销失败或需人工处置 |
| PrepareTarget | 上层指明目标 Pod/容器分配，现有设备插件和迁移工具准备目标文件 | 获取真实目标 UUID、额度、设备挂载、目标登记身份与绑定代次，验证源→目标映射 |
| Restore | CRIU 恢复进程，`post-restore` 通过 RPC 验证目标身份并发布所需状态，CUDA 插件恢复设备 | 驱动接收完整 UUID 映射。Client 模式的 PID 名单和所有映射文件就绪 |
| Rebind + Verify | 恢复进程内的库在最先需要使用 GPU 状态的入口执行 | 完整发布目标绑定、恢复用量与算力隔离、输出可被上层确认的结果。失败时业务 GPU 调用保持关闭 |
| Abort | 上层以同一操作 ID 撤销或查询结果 | 幂等回收该尝试的资源，按已确认的 CUDA 状态决定恢复源、重试目标或终止 |

现有 CRIU CUDA 后端从控制进程执行 `cuCheckpointProcess*`，以 PID 操作目标。目标应用的具名 hook 在实测中命中零次。可选的自检查点 API 适配留给应用主动调用，库的正式配置重绑入口仍是受保护的业务入口和控制协议。外部控制端应以 CUDA 真实状态确认 Lock/Restore/Unlock，库在驱动锁住期间执行纯 CPU 准备工作。上线前优先核验部署运行时的 CRIU 接口和版本。 [CRIU CUDA 插件](https://github.com/checkpoint-restore/criu/blob/criu-dev/plugins/cuda/README.md) · [NVIDIA 状态机](https://docs.nvidia.com/cuda/cuda-driver-api/cuda_driver_api/group__CUDA__CHECKPOINT.html)

### 操作描述与来源

| 字段 | 来源和校验 |
|---|---|
| 操作 ID、尝试号、协议和能力版本 | 上层指定操作 ID，底层按目标尝试生成单独的绑定代次。重复请求只复用相同绑定，冲突立即拒绝 |
| 源 Pod UID、容器身份、源配置类型、源设备 UUID、逻辑设备顺序 | 从已生效的源分配读取，保存用于比对的限额和 ABI。源逻辑顺序与源 CUDA 枚举关系一并记录 |
| 目标 Pod UID、容器/分配身份、设备 UUID、目标槽位与限额 | 从目标节点设备插件、CRI/CDI 分配及目标 `vgpu.config` 读取，校验资源数量、芯片类型、可见性、显存容量和隔离配置 |
| CUDA GPU map | 将每个源 CUDA 可见设备按已验证的分配关系映射到目标 UUID，显式传给 CRIU。单卡也使用相同校验；多卡需要覆盖所有 checkpoint GPU，并校验一对一关系 |
| 驱动、库、CPU 镜像兼容性 | 首版固定源/目标 NVIDIA 驱动和 `.so` 构建版本并校验 CRIU 能力。由 CRIU 验证 CPU image，目标运行时负责正确装载驱动库和设备节点 |
| 目标 PID 集合 | 使用目标容器的内核 cgroup 与 PID namespace，校验实际身份。Client 复用设备 registry 执行宿主侧文件写入 |

先使用版本化的迁移元数据与独立的目标控制记录，保持当前 `resource_data_t` 与 vmem/SM 共享 ABI。控制记录由节点侧准备，目标按只读挂载消费，关联操作 ID、目标身份和当前尝试号。源 `vgpu.config` 随镜像出现时只用于核对源信息。真实配额、UUID、Pod UID 和注册身份都从目标分配取得。控制记录或目标文件 inode 改变时重新打开并校验实际后端。保留文件创建在 CRIU 恢复 mmap 之前。

### 接口草案与发布顺序

第一阶段的 C 接口保持在库内部，Go/节点工具通过受权控制通道传递请求。下面的类型和函数名用于拆分代码与测试，稳定接口在首次端到端验证后冻结。

```c
struct vgpu_binding;
struct vgpu_migration_request;
struct vgpu_migration_status;

int vgpu_binding_build(const struct vgpu_migration_request *, struct vgpu_binding **);
int vgpu_migration_prepare(const struct vgpu_migration_request *,
                           struct vgpu_migration_status *);
int vgpu_migration_rebind(const struct vgpu_migration_request *,
                          struct vgpu_migration_status *);
int vgpu_migration_resume_source(const struct vgpu_migration_request *,
                                 struct vgpu_migration_status *);
int vgpu_migration_status(struct vgpu_migration_status *);
```

快照内保存目标配置映射与文件身份、设备 UUID/ordinal/slot/NVML index 对应、每设备 NVML handle、对应文件与锁对象，以及目标归属判定的数据。恢复端先在临时快照中校验代次、设备、配额、文件和 PID 名单，再重建 watcher 所需状态。读者仍被拒绝时完成整个快照替换。失败时释放临时对象，返回明确阶段和原因。处于迁移状态的 hook 应返回对应 API 的可识别错误，显存不足仍由实际预算判定产生。

| 失败发生处 | 底层处理与上层可见状态 |
|---|---|
| 源端 Prepare 超时，驱动还未 Lock | 尝试恢复源端 watcher 和读者入口，确认成功后返回源仍可运行 |
| CUDA Lock 超时或 dump 失败 | 查询实际 CUDA 状态。只有确认源恢复运行后才重新发布业务就绪 |
| 目标配置、PID 或文件验证被拒，CUDA late resume 之前 | CRIU 中止此尝试，确认目标没有运行 GPU 工作。保留检查点，用新目标 sandbox 或由运行时确认旧 PID namespace 已完成清理后再试 |
| CUDA Restore 已调用，返回失败或超时 | 记录可观测的 GPU 和进程状态，保持目标业务暂停，标记结果需判定。由支持的驱动状态决定是否可重试 |
| CUDA Restore 成功，库重绑失败 | 目标仍不对外就绪。报告具体缺失项，清理本次可确认的状态，重试按新代次重新准备 |

## 3. 分步代码改造

### 变更 1：配置与设备绑定快照

- 在 `library/src/config_io.c` 增加可显式打开、校验、释放的目标配置载入路径。按一次打开的 fd 校验大小、magic、布局、身份及 dev/inode。初始配置仍使用现有加载方式。恢复路径校验失败应返回到调用方，由迁移状态决定拒绝恢复。
- 在 `library/src/loader.c` 拆出设备绑定快照构建，使用真实 CUDA/NVML 函数查询并填充三张表，即 CUDA ordinal→配置槽、CUDA ordinal→NVML index、NVML index→配置槽，同时生成 watcher 使用的 NVML handle 列表。完整校验后再发布。将稳定的逻辑 ordinal、物理 UUID 和本地配置槽明确区分。已有 NVML handle 的 API 输入通过驱动复核 UUID，旧句柄失效返回 NVML 错误。支持旧句柄继续使用要以双卡实测为前提。
- 源端记录当前绑定身份。实验里的 Pod UID 差异作为可复核信号，正式恢复使用迁移操作和目标绑定代次验证身份。恢复与现有 atfork 分开，避免丢弃仍有 CUDA 生命周期的私有记录或重复初始化驱动。
- 本变更通过无 GPU 的交换槽位、坏配置、缺失/重复 UUID、重新尝试和原子发布测试。GPU 回归复用现有 512→640 MiB 双入口探针。

### 变更 2：可恢复的调用栅栏

- 增加 `library/src/migration.c` 和内部头文件管理进程状态 `RUNNING → PREPARING → QUIESCED → REBINDING → RUNNING`，另有明确的失败状态。外部报告 GPU 阶段，内部只允许拥有本次操作的控制方推进。普通模式维持一条廉价的默认分支。
- 新的外层 CUDA/NVML 调用获取一次该代次的读者凭证，覆盖读配额、调驱动和更新账本的完整边界，嵌套调用复用凭证。后台 watcher 进入同一边界。线程进入后复核状态，退出释放凭证。准备阶段先关闭新读者，再排空在途操作和后台任务，随后允许驱动 Lock。控制调用和真实内部驱动调用分别走专用通路。
- 修改 `cuda_hook.c` 的分配、free、Graph、kernel/SM 路径以及 `nvml_hook.c` 的查询入口。检查直接绑定、`dlsym`、`cuGetProcAddress` 以及已缓存 function pointer 都能进入同一个受保护的 wrapper。更新静态 hook 检查覆盖主要入口。验证阻塞、超时、线程退出、嵌套调用、fork、重复 resume、失败后 reader 的行为。
- 对外控制入口初版用仅受权的节点工具能访问的每容器控制端点。将请求绑定到 Pod/容器、操作 ID 与代次，校验 Unix peer 身份，设有限时应答。源监听 fd 若需关闭，控制端应验证 quiesce 已完成和 fd 已释放后才 dump。恢复后的控制端点在目标侧重建。支持条件不满足时返回失败，并保持业务 GPU 请求状态可判定。

### 变更 3：共享区域、锁与 SM 生命周期

- 在 `library/src/lock.c` 增加显式迁移的排空/解绑接口，统计迁移过程中本进程是否仍有在途设备锁。核对 fd 的 inode 和命名路径。源端只释放本进程拥有的 fd、lease 和本地 watchdog。共享计数与其他进程的锁按原有生命周期处理。对已经恢复到目标 inode 的 mmap 也刷新缓存的文件标识。
- 在 `cuda_hook.c` 把 watcher 的线程停止、等待退出以及新绑定启动拆成可调用阶段。目标重建 NVML handles、进程归属条件、采样时间基准、AIMD/delta 状态、SM owner 和初始 token。目标共享桶由目标的分配创建。同一配额单元多个进程恢复时，使用已有采样所有权机制并验证只选一个 owner。
- 在 `loader.c`、`util.c` 区分进程内账本、共享 vmem、PID/namespace 缓存及 fd 对象。普通显存根据目标 NVML 和归属重算。v1 不接纳仍有存活 UVM、未完成 capture 或 orphan/导出账的检查点。未来支持的账项按源逻辑设备和目标槽位翻译，在内部记录与共享汇总同时就绪时一次性发布。vmem 本地 PID 与 `pids.config` 的宿主 PID 分别验证。
- 在本地用持续 kernel 和同机空载/有竞争对照验证，恢复后测 SM 限额区间、补给存活和第二进程共享隔离。验证目标出现新 inode、源 watcher 正在采样、source abort 后恢复及目标失败时 fd 清理。

### 变更 4：节点侧准备与 CRIU 适配

- classic 的配置准备接入 `pkg/deviceplugin/vgpu/vnum_plugin.go` 的 Allocate/PreStart 现有路径。DRA/CDI/NRI 接入 `pkg/kubeletplugin/vgpu.go` 对应的目标注入路径，提前生成 mmap 所需文件。用 `pkg/config/vgpu` 保持 Go 与 C 配置的一致性。
- 默认 cgroup 模式直接使用目标视图。Client 模式先复用 `pkg/device/registry/server.go` 的目标 cgroup 校验和名单写入。库也可走 `library/src/register.c` 的既有登记路径，使用目标分配身份。首期选择在 CRIU `post-restore` 安装完成实际名单后应答，保证首调隔离。对自动登记启用前必须验证 timeout、空名单、陈旧非空名单、并发登记以及权限。目标 `pids.config` 继续只读挂载给容器。
- 把现有 `migration-rpc-restore.c` 的文件信号对照收敛为受权、带操作 ID 的节点侧 RPC 适配。CRIU 回调处理目标 PID 与文件就绪，CUDA 插件继续负责驱动阶段。产物提供给现有迁移组件调用，并返回可用于单独判定 GPU-ready 的结果。目标发布拒绝发生在 CUDA late resume 前，已有实测证明业务线程不会运行。CUDA 已开始恢复后的失败只按可观测状态处置，单独实测。
- 探测 CRIU、插件、驱动和设备映射支持，开关默认关闭。缺少条件时返回明确错误。保持当前单进程和非迁移 CUDA 路径不额外启用 watcher 或控制线程。

### 变更 5：真机验收和支持范围

| 阶段 | 验证点 |
|---|---|
| 本地 GPU，无设备变化 | 准备→dump→恢复闭环，进程原地址数据，首次 CUDA/NVML 预算，配置文件替换，SM 带负载、锁生命周期、失败拒绝 |
| 本地 GPU，跨 Pod 和槽位变化 | 现有三个控制变量扩展到正式实现：槽位 0→1、宿主 PID 变更、目标 mmap inode 变化。复现实测的 110 MiB 归属对照与大请求拒绝。加 Client、多进程、classic 与 DRA 各自的目标文件检查 |
| 双 GPU，单节点异 UUID | 源到目标 UUID 映射，CUDA ordinal 与 NVML index 重排，旧 NVML handle 处理，目标设备实际用量、SM 约束、目标充足/不足和源 GPU 的资源释放 |
| 双节点，异 UUID | 新 host PID、ns inode、monotonic 时间基准和真实设备文件全变，检查镜像与 ABI，GPU 数据和资源隔离全链路恢复。覆盖源与目标并存的预留、目标验证拒绝、重复恢复、来源/目标回滚边界 |

测试除应用结果外还核对宿主 NVML、目标容器的 CUDA/NVML 视图、目标 vGPU 监控和第二进程的分配结果。拒绝类用例应确认没有提前执行 CUDA 工作、没有占用邻居资源，并给出源/目标留存状态。性能验证分别测禁用时额外开销、迁移期间停顿、恢复时重绑耗时。每次记录镜像、库和 CRIU 版本，状态和观测结果写回[实验记录](gpu_live_migration_experiments.md)。

本地单卡已证明索引刷新、Client PID 发布时间、目标共享账本读取、RPC 拒绝、以及无额外标记的首次入口重绑。单卡不作为异 UUID 验收证据。实施从变更 1 与 2 开始，变更 3 与 4 完成后才能宣称支持受限范围内的 vGPU 实时迁移。

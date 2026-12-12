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

## 4. 多进程与多 GPU

### 自查修订

- CUDA 驱动操作的单位是 **进程**，CPU 镜像的单位是 **CRIU 进程树**，配额和迁移发布的单位是 **完整的配额组**。classic 下通常对应容器，DRA 下同一个分区可能有多个消费者共享配置、设备锁、vmem 和 SM 目录。首版只接受完整归属于本次容器进程树的配额组。共享分区有其他消费者时，等支持配额组联合迁移后再开启。 [DRA 挂载与共享布局](../pkg/kubeletplugin/vgpu.go)
- 之前接口的“目标 PID”应扩展为“业务进程集合和每个进程的绑定结果”。CRIU `post-restore` 通知给出恢复树根 PID，根可能只是 CPU supervisor。以根 PID 关联目标 sandbox，再从已知进程树与 cgroup 核对全部成员和身份。CUDA API 使用进程 TGID，restore TID 由插件处理。CPU-only 成员由 CRIU 恢复，迟到 CUDA 初始化必须经过新代次的库栅栏。
- 仅发布进程自己的绑定不能作为整个容器成功。一个操作包含整组源成员和整组目标设备，只有所有必需成员、设备及隔离条件准备好，才发布整个尝试就绪。CPU 任务若可能在 CRIU 放行后处理外部请求，仍由上层保持不接流量；底层先关闭业务 GPU 入口。

### 四类设备与进程组合

| 拓扑 | 检查点和恢复策略 | 验收条件 |
|---|---|---|
| 多进程共享一张 GPU | 一次 dump 保存完整进程树。插件对每个有 CUDA 状态的进程操作一次，同用一个源→目标 GPU 映射。目标 Cgroup/Client 归属包含全部成员 | 每个进程从自己的原指针读回；同一目标 GPU 计入所有成员；新进程看到剩余配额；目标共享 SM 模式按设备只有一个有效采样 owner |
| 一个进程跨多张 GPU | 对进程做一次 CUDA checkpoint，覆盖它的所有 context 和设备。给一次 restore 传完整 GPU map。库以 UUID 整体重建这个进程可访问的所有设备和索引 | 分别校验每张卡的原有分配、CUDA/NVML 视图、显存与 SM 限额。交换目标物理顺序或 NVML index 后，原逻辑设备和预算仍匹配 |
| 多个进程各自使用一张 GPU | 进程使用集合可互斥。若 CUDA 可见顺序相同，只需同一容器映射，每个进程仍按自己的 TGID checkpoint/restore。示例为所有 worker 都看见 A、B，各自用 `cuDeviceGet`/应用绑卡选择设备 | A 上进程的用量只计 A，B 上进程的用量只计 B；逐卡验证空闲与拒绝阈值。进程独立使用不同 `CUDA_VISIBLE_DEVICES` 的组合按下文单列 |
| 多个进程跨多张 GPU，使用可能重叠 | 一次 CPU 进程树镜像，按 CUDA 进程操作，各进程的设备由同一逻辑映射确定。目标恢复以配额组为发布单位。无 GPU IPC/P2P 依赖的普通分配先验证 | 每张卡只累计该卡上的目标进程，进程在两张卡有状态时分别计入各自预算。逐进程核对数据，并对所有卡做第二进程额度与 SM 测试；中途任一进程或设备失败都不发布成功 |

显卡数量大于实际使用数量也要单独验证。CRIU 插件把设备清单记录成有序 CUDA 可见视图，NVIDIA 恢复要求映射覆盖相应 checkpoint GPU。首版要求一棵 CRIU 树中的 CUDA 进程具有一致的可见设备顺序，CRIU 在源端和目标端分别以对应的可见视图运行，设备映射按真实 UUID 生成。实际使用集合可不同。使用两张卡、只初始化其中一张的进程仍保留完整可见视图，供恢复后启用另一张卡。 [CRIU GPU 映射约束](https://github.com/checkpoint-restore/criu/blob/criu-dev/plugins/cuda/README.md) · [NVIDIA Checkpoint API](https://docs.nvidia.com/cuda/cuda-driver-api/cuda_driver_api/group__CUDA__CHECKPOINT.html)

如果多个 worker 各自把不同的物理卡映射成自己的 CUDA ordinal 0，便存在多个可见视图。当前 CRIU CUDA 插件文档要求同一镜像内的 CUDA 进程使用一致视图。首版在 Prepare 拒绝这种异构视图。后续需要上游插件按进程记录可见视图并传入不同 UUID 子集，或在没有共享 IPC、文件、CPU 进程关系与配额依赖且能做组提交时，研究多个镜像的协调恢复。允许的硬件拓扑还要单独验证 P2P/NVLink、跨卡复制、CUDA IPC 导入/导出和 NCCL 通信组。相同型号和相同 UUID 映射验证仅覆盖设备本身。

### 进程组准备、两级提交和失败

1. 节点工具通过源分配 cgroup 获得候选 TGID，并以 PID namespace、进程启动身份及运行时的容器身份消除 PID 重用。分别记录每个进程的 CUDA 可见序列和已发现的设备使用，来源可包括库侧上下文信息与 NVML。正在初始化或空闲的 CUDA 进程仍可能需要 checkpoint，不能用 NVML 是否显示当前显存作为唯一枚举依据。无法确认在 CRIU 进程树覆盖范围内的 GPU 进程让 Prepare 失败。
2. 先关闭整个配额组的新增 GPU 工作与新进程登记，再等各成员排空各自的 CUDA/NVML wrapper、watcher 和临时 fd。重复核对进程树与 TGID 边界。CPU 侧冻结和 CUDA 驱动恢复线程的时序继续由 CRIU 插件协调。准备全体通过后，才进入本次 CUDA checkpoint。组件分别保存每个进程的进度和已确认状态，检查点文件集完整后才宣布可传输。
3. 目标先就绪所有设备、配额和共享区域，再进入 CRIU restore。RPC `post-restore` 得到恢复树根后，核对本次需恢复的完整成员集合，Client 在一个更新中发布目标 host PID 列表。随后由插件完成所有成员的 CUDA late restore。库的内部重绑允许每个进程独立准备并确认同一目标代次，业务入口要等组许可。闲置 CUDA 进程的确认通过受控恢复入口完成，不能依赖每个进程都恰好先发来应用请求。
4. 最终许可依赖驱动完成结果和全部必需库确认。若某个进程失败，已成功的成员仍受业务栅栏和隔离，不对外宣布部分就绪。源/目标容量由上层在组状态确认之前保留。早期拒绝可用新的目标 sandbox 复用镜像。中途驱动失败或已失去回滚能力时，按每个进程状态报告并清理本次目标，源继续服务的结论须经核验。

当前 CRIU 源码先运行可阻止恢复的 `post-restore`，再遍历所有存活任务执行 `RESUME_DEVICES_LATE`，任一设备恢复错误都会进入失败路径。设备插件完成后，`pre-resume` 的失败只记录日志，随后仍会 detach 放行任务。因此设备恢复前可验证的目标文件和名单在 `post-restore` 拒绝，设备恢复后才能核验的绑定和隔离由库的组栅栏负责。 [CRIU 恢复阶段源码](https://github.com/checkpoint-restore/criu/blob/8b59b4b66742a10cd9ea77896e2bcd843d14e426/criu/cr-restore.c#L2307)

### 缓存、文件、账本和中间状态

| 对象 | 基数与恢复策略 |
|---|---|
| 设备绑定快照 | 每进程一份。重新构建该进程的 CUDA ordinal→UUID→目标 slot/NVML index，同时校验使用中的 context/stream/Graph 对象仍指向预期逻辑设备。进程局部的 NVML handle、pool 设备、采样缓存和时间基准按代次处理。 |
| `vgpu.config`、设备锁、`vmem_node`、`sm_node` | 每目标配额组一组目标节点生成的文件和锁 inode。所有恢复成员映射同一份目标组文件。每卡预算检查和写账按目标设备槽和设备锁执行。 |
| `pids.config` | 每目标登记单元一份排序去重后的 host TGID 列表，完整包含本次已核验成员。新成员按同一配置代次注册，Client 读取者只消费当次名单；cgroup 模式每次按当前归属判断。 |
| 普通设备显存 | 对每个目标物理 UUID 独立查询 NVML，按本设备的目标进程归属累加。在同一设备内去重 compute/graphics 的同 PID，跨设备的同 PID 分别在各自卡记账。库在恢复成功后使用目标实况，在迁移窗口中的资源预留由上层单独持有。 |
| 私有账本与共享 vmem | 私有条目在进程内按原对象身份保存，持有的设备引用由源逻辑设备翻译为目标槽位，不能只更新共享 PID 汇总。未来支持的状态按 `(绑定代次, 逻辑设备, 恢复进程身份)` 校验，分别计算目标进程私有汇总和目标共享条目，以绝对值、幂等提交。v1 准入排除无法恢复的存活 UVM、未完成 capture 和导出孤儿账。 |
| SM、Graph、跨进程对象 | 每卡分别重建目标令牌桶、NVML 采样和控制器冷启动状态，共享模式每卡选一个 owner。单卡/多卡 Graph 成本记录涉及多个设备时必须整体映射并在支持范围内重新核验，活跃 P2P/IPC 和 NCCL 仅按实测能力开启。成熟前分别拒绝无法处理的状态。 |

在代码上，变更 1 的 `vgpu_binding` 使用设备向量，变更 2 的发布记录使用进程成员集合和公共组代次，变更 3 的账本与 watcher 按 `配额组 × 目标 GPU` 管理。恢复记录逐个保存 TGID、目标成员身份、CUDA 状态、绑定确认和失败原因。单进程单卡是这些结构的最小实例，首版实现就用同一套索引和状态表示。

双卡验收应对每张 GPU 写不同的数据标记，故意交换目标 ordinal 对应的物理设备槽位，并提供能检测记错卡的非对称配额。分别对单进程跨卡、双进程各用一张、双进程共享部分设备、都跨双卡做正对照，对映射遗漏、冲突、部分进程恢复失败和部分进程未确认做负对照。只有逐卡用量正确、逐进程数据正确和整组恢复状态正确才算通过。

### 配额组设备集合与进程视图

目标配额组设备全集来自目标节点的设备插件实际分配。设备插件按目标 UUID、配置槽位和配额创建一份完整的 `vgpu.config`。NVML 可以按该文件里已经授权的 UUID 查找和校验设备，也可以按 UUID 取得实时用量。原始 NVML 的枚举范围受驱动和权限影响，`nvmlDeviceGetCount_v2` 甚至可能计入当前调用者无权获取句柄的设备。NVML index 和 CUDA ordinal 是独立的。恢复路径应先确定目标 UUID，再查询 NVML 句柄，禁止以枚举结果生成或扩大配额授权。 [NVIDIA NVML 设备查询](https://docs.nvidia.com/deploy/nvml-api/latest/api/group__nvmlDeviceQueries.html)

每个恢复进程使用恢复后的 CUDA 实际可见序列重建私有映射，覆盖所有可见设备，包括当前没有分配的设备。假设目标配额组有 A′ 和 B′，进程 P1 可见 A′，P2 可见 B′，则它们的 CUDA ordinal 0 分别映射到不同 UUID 和目标槽位。两个进程都读取包含 A′、B′ 的同一份 `vgpu.config`。共享配置只由目标分配者生成，进程各自提交绑定确认。这个例子描述未来支持进程异构视图时的库侧行为。现有 CRIU 插件仍要求同一镜像的 CUDA 进程共享有序可见视图，验证异构视图需要相应的驱动恢复接口与插件支持。 [CUDA 可见设备和顺序](https://docs.nvidia.com/cuda/cuda-programming-guide/05-appendices/environment-variables.html) · [CRIU CUDA GPU 映射限制](https://github.com/checkpoint-restore/criu/blob/criu-dev/plugins/cuda/README.md)

目标 Client 登记单元在 CUDA late restore 放行前发布完整的可验证 host TGID 集合。普通设备显存按 `NVML 目标 UUID × 属于该配额组的目标进程` 实时求和。A′ 的查询自然只计入 NVML 在 A′ 上列出的成员，B′ 同理。虚拟显存如果后续可迁移，则进程只发布自己持有的条目，对应到目标共享账本的槽位，按代次和进程身份做幂等更新。其他进程的账目、共享挂载和 PID 名单由各自权威路径管理。标准 CRIU 路径的库重绑触发仍来自业务入口或受控恢复入口。

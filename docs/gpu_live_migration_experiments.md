# GPU 热迁移实验记录

本期的代码阶段与验收要求见 [vGPU 检查点与恢复实施方案](gpu_live_migration_implementation.md)。

## 研究范围

- 跟踪 HAMi-core #474。基线为 `fix/gpu-lock-lifecycle` 的 `23a7371`，研究分支为 `research/gpu-live-migration`。
- [旧设计](gpu_live_migration_design.md)来自 `feat/gpu-live-migration` 的 `07fa74b`。#475 由另一个工作区处理，#477 已关闭讨论。
- 比较 CRIU CUDA 插件与进程内 CUDA checkpoint hook。两条路径都要检查恢复后的 CUDA 数据、目标 Pod 的显存归属、剩余配额和第二进程的分配结果。
- 参考源码为 CRIU `8b59b4b`、CUDA checkpoint `ffac063`。另在工作区保留 GPU-CR、cudackpt、live-pod-migration、lupine、tensor-fusion 和 mncr。

## 实验环境

2026-12-12。Ubuntu 24.04.3，Linux 7.0.0-31，单张 GTX 1050 Ti（4096 MiB），NVIDIA 580.173.02。Kubernetes v1.35.4 实际使用 CRI-O 1.32.2，节点也安装了 containerd 1.7.12 和 runc 1.1.11。只有一个实际 GPU 节点，另有两个 KWOK 节点。同卡跨 Pod 可以实测，其他 GPU UUID 和跨物理节点需要补测。

驱动导出 `cuCheckpointProcessLock/Checkpoint/Restore/Unlock/GetState/GetRestoreThreadId`。CUDA checkpoint CLI 在该节点可执行并识别 `--device-map`。已确认这些入口存在，具体显卡上的 checkpoint 能力以实际数据恢复结果为准。

## 第一轮真机结果

[CUDA 探针](../library/test/probes/probe_checkpoint.c)分配 64 MiB，写入固定数据，每次返回后从原 CUDA 指针读回，并记录 `cuMemGetInfo`。临时 interposer 只记录命中的四个具名 checkpoint 符号并透传真驱动。

| 路径 | 结果 | 目标进程中的 checkpoint hook |
|---|---|---|
| 进程内直接调用 NVIDIA 驱动 | 四个操作全部成功，读回正确 | 预加载对照组的四个符号全部命中 |
| 外部 NVIDIA CLI | checkpoint 后 NVML 未列出探针，restore/unlock 后探针继续运行，读回和恢复前的 free/total 一致 | 零命中 |
| CRIU 4.2.1 Driver API 后端 | dump/restore 成功，`device-map=auto` 成功；原指针读回，CPU tick 继续 | 零命中 |
| CRIU 4.2.1 CLI 后端 | dump/restore 成功，原指针读回，CPU tick 继续 | 零命中 |
| CRIU Driver API 后端，`--leave-running` | 镜像生成后源进程回到 CUDA `running`，原指针读回，CPU tick 继续 | 零命中 |

裸进程的恢复前后 free/total 都是 4,102,946,816 / 4,227,727,360 字节。本轮 `auto` 只有一张卡，验证的是同 UUID 路径。CLI 后端是对照实验，Driver API 后端可直接消费 CRIU 的设备映射参数。

节点的 CRI-O 容器级恢复处于禁用状态。上游已停止支持旧的注解 checkpoint 镜像恢复路线，因此当前实验用实验 Pod 内的 CRIU 直接迁移单一 CUDA 应用进程。此方式用于确认驱动与 vGPU 状态的边界，不代表 kubelet 已能恢复整个 Pod。 [CRI-O 上游说明](https://www.cncf.io/blog/2026/12/04/cri-o-ended-support-for-container-level-restore/)

## 两个 vGPU Pod 间的真机恢复

两个临时 Pod 分别由现有 vGPU 设备插件分配资源。源 Pod 有 512 MiB 配额。实验在源 Pod 内用 Driver API 后端 dump，保留共享实验目录的检查点，删除源 Pod 释放分配，再在目标 Pod 内 restore。普通设备显存用 NVML 进程记录与当前容器 cgroup 核对。此实验使用节点已部署的镜像。

| 源 → 目标配额 | 第二进程在恢复前看到的 free | 恢复后的 free | 同一请求的前后结果 |
|---|---:|---:|---|
| 512 → 512 MiB | 466 MiB | 356 MiB | 434 MiB，成功 → CUDA OOM |
| 512 → 640 MiB | 594 MiB | 484 MiB | 562 MiB，成功 → CUDA OOM |

两次恢复后都能从原 CUDA 指针读回内容。宿主 NVML 为恢复进程报告 110 MiB，包含该进程的分配和驱动开销。512 → 640 MiB 一轮里，恢复进程从恢复后的第一次 CUDA 查询起就看到 640 MiB，说明具有固定容器路径的配置映射在这条 CRIU 恢复路径上使用了目标配置。目标进程的容器 PID 保持不变，宿主 PID 改变。未验证 Client 模式的 `pids.config` 重建或 SM watcher 跨 Pod 状态。

随后用 CUDA 13.4 头文件构建了精确基线 `23a7371`。CUDA ABI 检查通过。通过实验 Pod 的私有 bind mount 在源和目标加载同一份构建产物，复测 512 → 640 MiB，free 仍为 594 → 484 MiB。同一笔 562 MiB 申请在恢复前成功，恢复后返回 `CUDA_ERROR_OUT_OF_MEMORY`。

同时提交源和目标时，目标曾报 `Insufficient vGPU memory`。本轮先释放源再启动目标，因此验证了重绑与预算，尚未验证有预留的生产切换或失败回滚。

## 复现

在专用 Linux GPU 实验节点准备独立目录，设置 `VGPU_MIGRATION_LAB_DIR`，把 [实验脚本](../library/test/probes/checkpoint/)和 [探针](../library/test/probes/probe_checkpoint.c)放入该目录。把 CRIU 固定版本放在 `criu-clean/` 并构建 `make cuda_plugin`，将 NVIDIA 工具放到同目录的 `cuda-checkpoint` 后给执行权限。使用节点的 CUDA 头文件和驱动库生成 `probe_checkpoint` 与 `checkpoint-updated` 两个同内容的实验二进制。

```bash
gcc -O2 -Wall -Wextra -I"${CUDA_HOME:-/usr/local/cuda}/include" probe_checkpoint.c -o probe_checkpoint -lcuda -ldl
cp probe_checkpoint checkpoint-updated
gcc -shared -fPIC -O2 -Wall -Wextra migration-checkpoint-hook.c -o checkpoint-hook.so -ldl
for mode in self external driver-api cuda-checkpoint driver-api-source-resume; do
    bash migration-process.sh "$mode" || exit
done
```

Pod 实验使用当前 kubeconfig、`vgpu-migration-lab` 命名空间、Ubuntu 24.04 镜像与默认 `nvidia.com` 资源域。脚本会创建特权实验 Pod，访问该节点上的实验目录，dump 成功后会删除当次源 Pod。设置 `VGPU_MIGRATION_DEST_MIB=640` 做不同配额对照。精确基线复测时，把构建产物放在 `pod-share/tool/vgpu-baseline.so`，再设置 `VGPU_MIGRATION_USE_BUILT_LIBRARY=1`。

```bash
bash migration-pods.sh
bash migration-cross-pod.sh
kubectl -n vgpu-migration-lab delete pod/source pod/destination --ignore-not-found
```

## 实施方向

选 CRIU CUDA Driver API 后端作为整 Pod 迁移的数据面，兼容验证过的 CLI 后端。由节点 agent 或迁移编排器驱动准备、暂停、检查点、恢复与发布。应用进程内 `cuCheckpointProcess*` hook 可以服务应用主动调用的进程级能力，CRIU 与外部 CLI 实测均不会执行这些目标进程内的符号。跨 Pod 要使用可显式调用的库协作入口，并把完成状态反馈给编排器。

第一版锁定单进程、单张 vGPU、普通 CUDA 显存。源端在驱动 lock 前排空库调用并停止后台采样。目标侧在驱动恢复和应用运行前完成设备分配与 UUID map。Client 模式应按目标实际 PID 发布 `pids.config`。共享文件从目标分配创建，并检查恢复后的文件身份、进程归属和配额。设备索引、NVML 句柄以及按 namespace 或时钟缓存的状态需要可重新初始化。已证明正常重绑的配置映射可继续使用，在文件身份或设备绑定变化时走明确的重新绑定路径。

整 Pod 生产交付仍需支持受信任检查点与目标 Pod 安全上下文的运行时接口，同时补上流量切换、容量预留和失败语义。当前结果支持开始实现库侧与节点 agent 的最小协作协议，并把第二进程的配额断言作为验收条件。跨物理 GPU 和跨节点需要两张兼容的卡，另外需验证多进程、Client 模式和 SM watcher。UVM/Managed Memory 的支持随 NVIDIA 驱动能力单独验证。 [CRIU CUDA 设备映射与限制](https://github.com/checkpoint-restore/criu/blob/criu-dev/plugins/cuda/README.md) · [NVIDIA CUDA Checkpoint API](https://docs.nvidia.com/cuda/cuda-driver-api/cuda_driver_api/group__CUDA__CHECKPOINT.html)

## 跨节点状态变更的隔离实验

实验仍在原授权节点执行，使用同一块 GTX 1050 Ti 和相同驱动。每次为恢复进程准备独立的目标 Pod，源配额 512 MiB，目标 640 MiB。不同 UUID、真实 PCI/设备节点变化、跨节点时钟和不同驱动组合留待真机验证。

### 设备索引与共享账本

| 对照 | 观察 |
|---|---|
| 相同物理 UUID，目标配置槽位 0 → 1，精确基线库 | 全新的进程在槽位 1 看到 640 MiB。已在源端缓存槽位 0 的恢复进程读回正确数据，但返回 4,227,727,360 字节的物理 total。目标配置本身正确，旧 CUDA ordinal → 槽位缓存仍生效。 |
| 相同槽位变更，实验版库按目标标记重建三张索引表 | 恢复进程看到 640 MiB 并读回原内容。目标第二进程的 free 从 594 MiB 降到 484 MiB；562 MiB 请求在恢复前成功、恢复后返回 CUDA OOM。验证了索引刷新能修复本次设备槽位变更。 |
| 目标独立 vmem 文件，槽位不变 | 恢复进程的共享映射匹配目标文件。向目标槽位写入 32 MiB 合成账目后，恢复进程的 free 从 530 MiB 降至 498 MiB。真实 GPU 仍只运行普通设备分配。这个对照验证共享账本的映射和读取，未验证存活的 Managed Memory 分配可迁移，亦未重放进程内的分配记录。 |
| CRIU `--leave-stopped` | 两次均在 CUDA 插件恢复阶段失败。CUDA 恢复线程收到 SIGSTOP，驱动随后报告 `CUDA_ERROR_OPERATING_SYSTEM`。因此这套插件和驱动组合的恢复栅栏需要保留 CUDA 恢复线程的正常恢复时序。 |

`post-restore` 对照使用独立目标配置，在 CRIU 恢复业务线程前从目标 PID namespace 取得本地 PID，再从宿主机校验对应的 host PID。容器内 PID 保持不变，host PID 改变。为隔离 Client 的读取逻辑，实验由宿主脚本直接生成目标 PID 名单，未启用全局 Client feature gate。

| Client PID 名单发布时间 | 恢复进程首次查询 | 后续观察 |
|---|---:|---|
| 先保留源 host PID，业务已运行后再更新 | 640 MiB free | 更新为新 host PID 后，无须重启，下一次查询变为 530 MiB free |
| `post-restore` 已写入新 host PID，再放行业务线程 | 530 MiB free | 首次查询便计入恢复进程的 110 MiB |

在 PID 晚发布对照中，宿主 `/proc/<pid>/maps` 显示 vmem 与 SM 共享区实际都已经指向目标 inode。恢复进程仍打印“映射旧账本／共享桶分裂”的告警，因为 `g_vmem_node_ino`、`g_sm_node_ino` 保留源端标识。重绑应验证实际映射与目标文件身份后刷新缓存。这个结果只验证了文件映射和文件身份缓存，未验证 SM 令牌、采样 owner 和限流速度。

`reset_cuda_index_mapping()` 当前只清理两张 CUDA 相关索引表。若要重建，还需要清理并重填 NVML index → 配置槽位，随后按目标分配生成新的 NVML 设备句柄及 watcher 状态。清理期间须挡住所有已缓存函数指针的调用者，否则可能读取到半完成的绑定。

### 生产端状态协议

| 状态 | 目标侧权威来源 | 恢复时处理 |
|---|---|---|
| 设备身份与分配 | 目标节点实际分配和 NVIDIA 的源 UUID → 目标 UUID map | 先验证目标 UUID、芯片类型、容量及设备可见性。库按恢复后 CUDA/NVML 返回的身份解析目标槽位，重新构建三张索引表。检查设备恢复前后保持的是逻辑分配及额度。 |
| Pod 元数据、配置和锁 | 目标分配生成的 `vgpu.config`、共享 inode 和锁目录 | 记录一个明确的绑定代次。进程通过 agent 协作入口获知代次变化，并核对实际映射和锁句柄的文件身份。相同容器路径可以成功恢复 mmap，也可能仍需显式重绑缓存和旧 fd。缺少目标绑定时保持业务调用暂停。 |
| 普通设备显存 | 目标 NVML 进程清单及目标 workload 的实际 cgroup | 用目标节点实时结果重算归属和用量。Client 模式用实际 cgroup 进程集合生成排序 host PID 名单，发布前核对 Pod/容器身份与进程存活。PID 列表应在业务线程可运行之前发布，避免空名单退出或陈旧非空名单漏计。 |
| 虚拟显存 | 进程内分配记录和目标共享 vmem 文件 | 首版仅允许没有存活 UVM 和未完成 capture 的工作负载，验证目标 vmem 起始为空及普通显存计入。将来支持迁移存活的库内记录时，需要同时翻译进程私有的 `host_index`、缓存汇总和共享区的 `(slot, PID, charge)`，按迁移代次一次性发布。Client 名单用 host PID，vmem 现有记录用本地 PID。 |
| SM 与导出账本 | 目标设备能力、目标时钟和目标进程 | SM 令牌、采样 lease、宿主时间水位和 watcher fd 在目标重新建立。首版限制活跃导出、跨进程 IPC 等复杂对象，并把 Graph、orphan registry 和缓存的 driver 对象放入独立实机矩阵。 |

节点 agent 顺序为预留目标资源 → 源进程断流并排空库调用 → CRIU dump → 校验目标分配并建立挂载 → CRIU 恢复 CPU 进程 → `post-restore` 核对身份并发布目标配置和 PID → CUDA 插件正常恢复 → 库完成绑定并校验用量 → 发布目标服务。读取新绑定的慢路径必须在应用 CUDA/NVML 调用前生效，验证失败时继续保持业务闸门关闭。源和目标的容量保留与释放按编排状态管理，冻结期间的 NVML 用量归零不能作为释放依据。

生产的第一个 CUDA 调用前就要能验证 `目标分配 ID + 目标启动代次 + GPU UUID map + 目标配置文件身份`。可以在所有库入口和 watcher 之外复用一个进程内的发布闸门，先在独立对象准备完整的新绑定，在旧读者全部退出后发布。不要在其他线程仍能访问索引、共享映射或 fd 时原地重置 `pthread_once`。目标配置覆盖挂载后，首次打开或重映射要核对 fd 的 dev/inode，避免恢复后的内存还指向旧文件，而锁却拿在新文件上。

跨节点还要检查以下条件。目标 CRIU 需要能恢复 CPU 指令集和进程 ABI。目标 runtime 必须用自己的 mount、cgroup 和 GPU 设备注入信息建立环境，并保持镜像库、vGPU 库和 NVIDIA 用户态驱动版本相容。CUDA UUID 映射应来自已预留的源目标分配，不能依赖 `auto` 在多卡节点碰巧按相同顺序枚举。真机验收需要确认映射成功、目标 host PID 归属、目标配额和 NVML 用量一致，再验证第二进程在同一码字节数上恢复前成功、恢复后按预期拒绝。 [NVIDIA CUDA Checkpoint API](https://docs.nvidia.com/cuda/cuda-driver-api/cuda_driver_api/group__CUDA__CHECKPOINT.html) · [CRIU CUDA 设备映射](https://github.com/checkpoint-restore/criu/blob/criu-dev/plugins/cuda/README.md)

新增对照使用 `VGPU_MIGRATION_TARGET_STATE=slot|client|ledger`。把 `migration-target-config.c`、`migration-post-restore.sh` 也复制到实验目录，使用对应基线的 `library/include/hook.h` 编译目标文件工具。

```bash
gcc -D_GNU_SOURCE -O2 -Wall -Wextra -Wno-unused-variable -I"$BASELINE_SOURCE/library" \
    migration-target-config.c -o pod-share/tool/migration-target-config
```

Client 对照在 `post-restore` 阶段等待宿主脚本根据目标 PID namespace 对应宿主 PID，并提供 `VGPU_MIGRATION_PID_PUBLISH=early|late`。容量使用 512 → 640 MiB。若要验证实验版设备索引刷新，在一个独立的基线源码副本上运行 `migration-rebind-prototype.py` 后构建库，把产物放到 `pod-share/tool/vgpu-rebind.so`，使用 `VGPU_MIGRATION_LIBRARY=vgpu-rebind.so` 和 `VGPU_MIGRATION_EXPECT_REBIND=1` 运行 slot 对照。该原型只覆盖单进程探针的 CUDA 内存路径，用于验证缓存原因。

### NVML 先于 CUDA 调用的边界

探针提前获取 NVML device handle 和查询函数指针，每一轮先调 NVML，再调 CUDA。物理 GPU 保持不变，目标设备配置槽位从 0 移到 1。

| 重绑触发位置 | 恢复进程第一次 NVML | 同一轮 CUDA | 新进程只调用 NVML |
|---|---|---|---|
| CUDA 索引查询 | 4 GiB total，约 183 MiB 物理 used | 640 MiB total，530 MiB free | 640 MiB total，110 MiB used |
| CUDA 与 NVML 索引查询 | 640 MiB total，110 MiB used | 640 MiB total，530 MiB free | 640 MiB total，110 MiB used |

双入口原型下，目标第二个 CUDA 进程的剩余配额仍从 594 MiB 降到 484 MiB，562 MiB 的请求由成功变为 CUDA OOM。生产上的重绑栅栏需要覆盖已经缓存的符号指针，以及 CUDA、NVML、watcher 等实际状态读取路径。该实验使用同一张卡的旧 NVML handle，仍需在异 UUID 下单独验证句柄失效与重建。

复现时为探针提供 CUDA 工具链的 `cuda.h` 和 `nvml.h`，设置 `VGPU_MIGRATION_NVML_FIRST=1`。原型脚本的 `--nvml-first` 选项将检查入口同时放到两条映射查询路径。仅 CUDA 的原型可设置 `VGPU_MIGRATION_EXPECT_STALE_NVML=1` 验证负对照。

### 恢复前的发布回调

实验通过同一版本的 `libcriu` 启动 `swrk`，在 `post-restore` RPC 通知中取得目标容器内 PID。宿主协调器据此查找目标 host PID 后，可以确认或拒绝发布。接受对照先发布目标 PID，再确认回调。恢复进程首次查询即看到 640 MiB 配额、530 MiB free，且从原地址读回正确数据。拒绝对照实测返回恢复失败，探针的 CPU tick 和显存校验计数均未增长，恢复任务退出，NVML 未出现该任务，且未产生成功恢复的 PID 文件。该拒绝发生在 CUDA 恢复插件的 late resume 之前，不能据此推断 CUDA 恢复已经开始后的回滚语义。

CLI action script 的一次试验在 `pre-restore` 发生异常，脚本退出 0，CRIU 自己的等待随后返回 `ECHILD`。重跑的 shell 拒绝试验到达了 `post-restore`，CRIU 记录子进程退出 42，并以内部错误码 -1 中止。RPC 通知直接用请求响应传递接受或拒绝，适合作为节点 agent 的直接集成接口。Shell 路径继续可用于手工诊断。

生产发布协议应把每个通知与唯一迁移操作和目标容器绑定，在应答中关联目标分配代次、实际 PID 集合与目标配置校验结果。一次迁移应有独立连接或有明确代次的会话，使重试能区分上一次拒绝后的进程、旧名单和旧确认。实验里的文件信号只用于协调同节点测试。

在实验目录构建并运行 RPC 对照。

```bash
make -C criu-clean lib
gcc -O2 -Wall -Wextra -Icriu-clean/lib/c -iquote criu-clean/images \
    -iquote criu-clean/criu/include migration-rpc-restore.c \
    criu-clean/lib/c/libcriu.a -lprotobuf-c -o pod-share/tool/migration-rpc-restore
export VGPU_MIGRATION_TARGET_STATE=client VGPU_MIGRATION_RESTORE_TRANSPORT=rpc
export VGPU_MIGRATION_PID_PUBLISH=early
# 额外设置 VGPU_MIGRATION_RESTORE_REJECT=1 可执行拒绝对照。
bash migration-pods.sh
bash migration-cross-pod.sh
```

## 由库自行发现恢复

CRIU 的 CUDA Driver API 后端在控制进程中用显式 `libcuda.so.1` handle 解析 checkpoint 符号，再将目标 PID 传给 API。CUDA 恢复需要唤醒目标进程中的驱动线程，这不会使公开的 `cuCheckpointProcessRestore` 调用经由目标应用的动态符号解析。CLI 后端同样由外部 helper 操作目标 PID。进程主动调用这些公开符号时，已有 hook 对照能拦截四个操作。基于这些调用的库内状态机只覆盖主动调用场景。 [CRIU CUDA Driver API 后端](https://github.com/checkpoint-restore/criu/blob/8b59b4b66742a10cd9ea77896e2bcd843d14e426/plugins/cuda/cuda_plugin_driver.c) · [NVIDIA CUDA Checkpoint API](https://docs.nvidia.com/cuda/cuda-driver-api/cuda_driver_api/group__CUDA__CHECKPOINT.html)

可以让库负责识别目标环境、重建缓存和校验自身用量。跨物理卡恢复仍由 CRIU 在调用驱动时提供源 UUID → 目标 UUID 的映射。映射应来自源和目标各自的实际分配；同型号、同额度是必要的兼容性约束，目标设备位置须由已验证的分配顺序或显式 UUID 对确定。驱动要在应用恢复运行之前消化映射，恢复完成后的 NVML 枚举用于复核结果。 [CRIU CUDA 设备映射](https://github.com/checkpoint-restore/criu/blob/criu-dev/plugins/cuda/README.md)

库读取目标分配下发的 `vgpu.config`，根据目标配置和驱动 UUID 重建进程内的索引。源配置最多用作迁移元数据，完整配置文件包含 Pod 身份、注册身份、配额和设备状态。保留目标节点设备插件生成的文件可让宿主采集器、新进程及恢复进程共享同一个权威视图。若 CRIU 需要恢复有文件后端的 mmap，目标 runtime 应在恢复前提供对应挂载和文件。classic Allocate/PreStart 已生成配置，DRA 的环境惰性生成路径需要额外保证第一次 CUDA 调用前这些恢复所需文件已就绪。

默认 cgroup 归属模式可从目标的 NVML 和 cgroup 重算普通显存，不使用 Client PID 名单。Client 模式的 `pids.config` 在 DRA 中只读挂载，保留了由节点侧验证实际归属的边界。可让恢复后的库调用已有的 device-client/registry 接口，使用目标配置中的 Pod 和注册身份，请已有管理进程生成名单。首轮验证还未覆盖自动重复注册、并发进程对同一个名单的等待或注册失败回退。仍可用迁移组件自身的 CRIU 回调发布该状态，无须另部署一个服务。

SM、账本和缓存的恢复要按状态性质处理。普通显存重新查询；SM 时钟水位、lease、设备句柄与 namespace 缓存重新建立；确需保留的分配记录逐条验证目标设备和进程归属，再发布共享汇总。首轮继续限定普通 CUDA 显存、无 UVM、无活跃导出和无遗留 capture。

自动重绑原型在源端首次读设备时记下配置中的 Pod UID，在恢复后第一次 CUDA 或 NVML 索引查询察觉目标 UID 改变，重建三张索引表。它仅验证 config 已由 CRIU 重映射到正确目标文件时，库能否在现有调用路径上自行重绑。生产还要核对文件身份、处理配置替换或加载失败、阻止并行 reader/watcher 进入旧绑定，并覆盖没有 Pod UID 或 UID 不变的恢复路径。源端若必须在 dump 之前主动释放不可恢复的 fd、锁或共享资源，首次调用检测的时机无法覆盖它，需要由现有迁移组件协调暂停。这个协调可由 CRIU 插件、RPC 回调或已有节点组件承担。

实机实验中，同一 checkpoint 探针库在进程主动执行四步时命中四次；跨 Pod 恢复后在目标进程的 `/proc/<pid>/maps` 仍能看到 probe DSO，目标日志命中零次。CRIU 使用常规 CLI 的 Driver API 后端，未调用 action script 或 RPC 发布回调。目标配额 640 MiB、槽位 0 → 1 的对照禁用了之前实验用的保留字段标记，仅使用目标 Pod UID。恢复进程的首次 NVML 查询得到 640 MiB 总额和 110 MiB 用量，CUDA 从原指针读回内容；第二进程的 free 从 594 MiB 变为 484 MiB，562 MiB 请求从成功变为 CUDA OOM。

第二轮使用相同 512 MiB 配额和设备插件原样生成的目标配置，既没有修改槽位，也没有添加迁移代次。库仍从 Pod UID 变化触发一次重绑；目标首次 NVML 查询为 512 MiB 总额、110 MiB 已用。第二进程的 free 从 466 MiB 变为 356 MiB，434 MiB 请求从成功变为 CUDA OOM。两轮均在同一张物理卡上完成，实际跨卡 UUID 映射还需兼容硬件验证。

复现可用 `migration-rebind-prototype.py DISPOSABLE_LOADER_C --pod-identity` 构建独立实验版库，将其和 checkpoint 探针 DSO 放到 `pod-share/tool`。在 `slot` 对照中启用 `VGPU_MIGRATION_POD_IDENTITY=1`、`VGPU_MIGRATION_TRACE_CHECKPOINT=1` 和 `VGPU_MIGRATION_NVML_FIRST=1`。目标槽位变更工具会保持原型旧用的标记字段为零。

## 恢复发布拒绝后的检查点复用

2026-12-13，在原本地 GPU 节点测试 CRIU RPC `post-restore` 拒绝。源配额 512 MiB，目标配额 640 MiB。拒绝后业务进程没有运行，NVML 没有恢复任务，但目标 namespace 里还存在 zombie。同一目标 namespace 原地恢复返回 `Can't fork ...: File exists`，CRIU 要求重建镜像内的 PID，该 PID 尚未释放。

保留原检查点并重建目标 Pod 后，同一个检查点恢复成功。新的尝试获得不同 host PID，容器内 PID 保持原值。发布本次 PID 名单后，原 CUDA 指针读回正确，首次查询显示 640 MiB 配额、530 MiB free。生产流程把未成功的目标尝试与 PID namespace 绑定，上层依据底层失败结果重建 sandbox 或确认 PID 已回收后才复用。该结果适用于 CUDA late resume 前拒绝。

复现沿用 RPC Client 实验，设置 `VGPU_MIGRATION_RESTORE_REJECT=1` 和 `VGPU_MIGRATION_RETRY_AFTER_REJECT=1`。脚本会用临时实验 Pod 执行拒绝、验证、重建目标和重试，并保留第一次拒绝日志。

## 单卡双进程检查点和恢复

2026-12-13，继续使用同一实体 GPU、同一驱动和精确基线 `23a7371`。用一个 CPU-only 进程启动两个 CUDA 子进程，每个 GPU 进程持有一块 64 MiB 的普通设备分配。CRIU Driver API 后端按整棵树执行一次 dump 和 restore。源、目标配额分别为 512 和 640 MiB。每个 worker 在恢复前后的 log 都要出现自己的 PID 和对原 GPU 指针的内容验证。

| 对照 | 结果 |
|---|---|
| 目标沿用 cgroup 模式 | 两个 CUDA 进程均恢复。宿主 NVML 分别报告 110 MiB。目标新进程可用量从 594 MiB 降到 374 MiB，差值为两名 worker 的 220 MiB。562 MiB 请求恢复前成功，恢复后返回 CUDA OOM。 |
| 目标使用 Client 模式的归属逻辑 | CRIU RPC 回调给出 CPU 进程树的根 PID。实验代码在目标 PID namespace 找到根进程和两个 worker 的 host TGID，在放行前一次写入完整的三个 TGID。两个 worker 各自第一次查询就得到 640 MiB 总额和 420 MiB 可用，均正确扣除两者的 220 MiB。 |

Client 对照继续使用独立的目标配置和测试写入器，验证的是库在恢复时消费整组目标 TGID 的行为。自动重新登记、多节点、真实异 UUID、跨卡存量和 SM 运行状态没有通过本轮验证。

复现使用 `VGPU_MIGRATION_WORKERS=2`。cgroup 对照设置 `VGPU_MIGRATION_TARGET_STATE=normal`。Client 对照设置 `VGPU_MIGRATION_TARGET_STATE=client`、`VGPU_MIGRATION_PID_PUBLISH=early` 与 `VGPU_MIGRATION_RESTORE_TRANSPORT=rpc`。

## 双卡异 UUID 驱动实验

2026-12-13，授权双 GPU 云主机运行 Ubuntu 24.04.3、Linux 7.0.0-28、NVIDIA 595.84、CUDA 13.0。两张 RTX 3080 均为 10240 MiB，经 PCIe 主机桥连接。实验启用驱动 persistence mode。以下按宿主 GPU index 把两张卡记为 A 和 B。探针在每个使用的 ordinal 保留原 primary context、stream 和 64 MiB 设备指针，各自写入不同值。宿主以独立的 `nvidia-smi` 查询物理卡上的进程用量。 [实验探针](../library/test/probes/checkpoint/migration-device-view.c) · [实验脚本](../library/test/probes/checkpoint/migration-device-map.sh)

| 外部 `cuda-checkpoint` 对照 | 观测结果 |
|---|---|
| `CUDA_VISIBLE_DEVICES=A`，不传映射 | 同卡恢复成功，继续从原指针读回，宿主 A 报告该进程占用 280 MiB。 |
| 两张均可见并使用，传 `A=B,B=A` | 两张都成功恢复。两个原 context、stream、指针和数据保留，ordinal 0 的 context UUID 变为 B，ordinal 1 变为 A。宿主每卡报告该进程占用 280 MiB。 |
| 两张均可见，只用 A，传 `A=B,B=A` | 恢复后原数据在 B，宿主只在 B 上看到 280 MiB。进程仍能枚举两个 ordinal。 |
| 两张均可见且使用，映射只列 `A=B` | Restore 返回 `invalid argument`，进程仍 `checkpointed`。 |
| `CUDA_VISIBLE_DEVICES=A`，只传 `A=A` 或 `A=B` | 两者均返回 `invalid argument`，进程仍 `checkpointed`。控制工具采用目标 CUDA 可见视图也未使 `A=B` 成功。 |
| `CUDA_VISIBLE_DEVICES=A`，传完整 `A=B,B=A` | 原指针、stream 和内容恢复。宿主 A 上没有该进程，B 上有 280 MiB。该实验的进程可以访问宿主两张卡的设备节点，不能用于证明有容器设备限制时也可传额外的映射。 |

在最后一项的首次恢复验证中，`cuDeviceGetUuid_v2(cuDeviceGet(0))` 仍返回 A，保存的 NVML handle 已返回 B，按 A 查 NVML handle 返回 999。同一轮再通过恢复的 context 查询 UUID 已返回 B，下一轮 CUDA ordinal 查询也返回 B。后续采样中，目标 B 在恢复进程内的 NVML index 为 0，宿主 NVML index 为 1。恢复进程的 CUDA PCI Bus ID 仍报告 A 的 `00:08.0`，而按目标 UUID 取得的 NVML handle 报告 B 的 `00:09.0`。因此库的重绑以目标分配为预期，按进程视图完成交叉校验后才发布。旧 NVML handle 在这些对照中可继续使用并返回目标 UUID。

### CRIU 后端与多个 CUDA 进程

同一主机编译固定版本 `8b59b4b66742a10cd9ea77896e2bcd843d14e426`，`criu --version` 为 4.2.1，`criu check` 通过基本检查。本次构建缺少 libnftables，测试是主机进程树恢复，未覆盖 Pod 网络状态。Driver API 后端识别驱动 API 13020。对多进程用例，CRIU 的根是 CPU-only shell，所有 worker 使用相同的有序 CUDA 可见视图。

| 用例 | 结果 |
|---|---|
| Driver API，两张均可见，一个进程使用两张，或只使用其中一张 | `A=B,B=A` 恢复成功，原指针数据与 stream 均可用。只用一张时，恢复后物理 B 上 280 MiB，物理 A 没有该进程。 |
| Driver API，两个 worker 各用一张 | 每个 worker 从原指针读回自己的标记，宿主记录两个 PID 交换了物理 GPU，每卡 280 MiB。 |
| Driver API，worker 0 只用 A，worker 1 同时用 A、B | 三笔数据均读回。恢复后物理 B 上是两个 worker，共 560 MiB，物理 A 上只有 worker 1，为 280 MiB。 |
| `cuda-checkpoint` 后端，两个 worker 各用一张 | 和 Driver API 的同用例一样，两个 worker 的数据、指针与目标 GPU 均正确。 |
| Driver API，CRIU 与 worker 都只通过 `CUDA_VISIBLE_DEVICES` 看见 A | 无映射的同卡恢复成功。`A=B` 通过插件的映射准备，但 late restore 返回 `CUDA_ERROR_INVALID_VALUE`。完整 `A=B,B=A` 在调用驱动前被插件拒绝，原因是 B 不在 checkpoint inventory。 |

前述单卡可见用例说明，在这组驱动、硬件和实验设置中，仅通过环境变量得到的 CUDA 可见序列不足以确定驱动可接受的 checkpoint GPU 集合。正式方案需单独验证具有实际设备 cgroup 限制的跨卡 Pod 恢复，保持目标分配授权。库侧索引重建解决的是驱动成功恢复之后的进程视图。

### 真实设备权限下的单卡换卡

用 systemd cgroup v2 `DevicePolicy=closed` 启动 CUDA 进程。源仅允许 `/dev/nvidia0` 和 NVIDIA 公共控制设备，checkpoint 完成后将计算设备权限切换为仅允许 `/dev/nvidia1`。外部工具用 `A=B` 恢复成功，仍可使用原 stream 和指针读回内容，宿主只在 B 上看到该进程的 280 MiB。同一设备限制下传 `A=B,B=A` 返回 `invalid argument`，进程仍处于 `checkpointed`。这与仅设置 `CUDA_VISIBLE_DEVICES=A` 的试验结果相反。恢复首轮还复现了 CUDA ordinal 暂时报源 UUID，此时通过源 UUID 查 NVML 句柄返回 `NVML_ERROR_NOT_FOUND`，后续查询收敛到 B。 [设备 cgroup 实验脚本](../library/test/probes/checkpoint/migration-device-cgroup.sh)

复测用 CRIU Driver API 后端分别在源、目标两个 systemd 设备 cgroup 执行 dump、restore。通过 `--manage-cgroups=ignore` 继承目标执行器的 cgroup，恢复后检查 `/proc/<pid>/cgroup` 已属于目标单元。`A=B` 成功，原 context、stream、指针和数据仍可用，宿主在 B 上记录 280 MiB。实验使用相同 PID namespace，目标 PID 与源相同。

### 异构 CUDA 可见视图对照

固定版本 CRIU 的 Driver API 后端以双卡视图运行，整个进程树实际获准访问两张卡，传完整显式映射 `A=B,B=A`。两个进程都跨两卡、分别设置 `CUDA_VISIBLE_DEVICES=A` 和 `B`、以及分别使用 `[A,B]` 和 `[B,A]` 三种对照均成功。后两种均使用各自的 ordinal 0。恢复后两个 worker 分别经原 context、stream 和指针读回自己的标记，宿主 NVML 验证物理设备互换。两个进程各只看见一张卡的用例仍各报告一个 CUDA ordinal。这组实验超出固定 CRIU 插件 README 声明的可见视图合同，且 worker 共享同一双卡设备授权，分别受不同设备 cgroup 限制的 worker 仍待验证。

### 双卡 vGPU 配额和超额恢复

在同一驱动上，以 CUDA 13.4 的开发头文件构建基线库和按 Pod 身份刷新三表的实验库，保留静态构建检查。测试在私有 mount namespace 中给探针挂载合成配置，并在外部 `cuda-checkpoint` 保存成功后更新该进程映射的配置文件。源是 A 槽 0、512 MiB 和 B 槽 1、768 MiB。目标换为 B 槽 2 和 A 槽 3，使用 `A=B,B=A`。此处保留同一进程和映射 inode，用于隔离 UUID、槽位变化和 quota 的影响。 [配额实验脚本](../library/test/probes/checkpoint/migration-device-budget.sh)

| 库和目标配额 | 恢复进程结果 |
|---|---|
| 基线，B 640 MiB / A 896 MiB | 数据读回成功。两个 ordinal 的 CUDA 与 NVML 查询均回退到物理卡总量。 |
| 实验版，B 640 MiB / A 896 MiB | 数据读回成功。两个 ordinal 的 CUDA 和 NVML 分别查询到 640 与 896 MiB。CUDA free 分别为 372,809,728 与 641,245,184 字节。 |
| 实验版，B 128 MiB / A 896 MiB | 驱动 Restore 成功，数据读回。NVML 在物理 B 上仍记录该进程用量 280 MiB，库显示 B 总额 128 MiB、可用 0。恢复前准入及恢复后的组栅栏需要识别此状态。 |

复测用独立 cgroup v2 归集恢复进程和第二进程，排除同机其他 GPU 进程。在 B 的 640 MiB 额度下，第二进程看到 144 MiB 可用，128 MiB 申请成功，256 MiB 返回 `CUDA_ERROR_OUT_OF_MEMORY`。B 额度降到 128 MiB 后，第二进程看到 0 可用，两次申请均返回 OOM。基线恢复进程仍可能报告物理容量，基线的新进程读取新配置后也能正确执行配额，因此第二进程通过不足以证明恢复进程已经重绑。

有一轮中，刷新三张表的实验库仍在首轮报告错误的 NVML 配额。ordinal 0 的旧 CUDA UUID A 查到了合法目标 A，读出 896 MiB，而该 ordinal 的恢复 context 已归属 B，CUDA 查询得到正确的 640 MiB。下一轮才收敛。这验证了只检查 UUID 是否存在于目标配置会接错卡，需要逐 ordinal 与预期 UUID 核对并挡住首调，或由受控入口完成整组校验后再放行。

### SM watcher 与目标槽位

在两张卡上配置 40% SM 限额，保存各自已加载的 kernel、原 stream 和设备指针。换卡并把配置槽从 0、1 改为 2、3 后，刷新三张索引表的实验库能继续在两张卡上执行原 kernel 并核对输出。共享区显示，源 slot 0、1 在 checkpoint 前已发布采样与补给时间戳。恢复后目标 slot 2、3 各被扣 32 个 token，两个槽的采样和补给时间戳仍为 0，源槽至少有一轮新采样。该对照确认 kernel 能运行和显存配额正确时，目标 SM watcher 仍可能没有接管。正式验收须确认目标槽位采样与补给持续推进，再做持续负载和限速对照。

### 双卡复现

在两张兼容卡的 Linux 实验节点上，把探针和脚本放在 `VGPU_MIGRATION_LAB_DIR`，同目录准备与驱动匹配的 `cuda-checkpoint`、以上固定版本的 CRIU 和基线库。设备 cgroup 脚本适用于 `nvidia-smi` 中两张物理 GPU 对应 `/dev/nvidia0`、`/dev/nvidia1` 的 cgroup v2 节点。配额脚本使用私有 mount namespace 和单独的 cgroup v2，避免其他 GPU 进程计入实验预算。

```bash
gcc -O2 -Wall -Wextra -Werror -I"${CUDA_HOME:-/usr/local/cuda}/include" migration-device-view.c \
    -o probe_device_view -l:libcuda.so.1 -l:libnvidia-ml.so.1
gcc -D_GNU_SOURCE -O2 -I"$VGPU_SOURCE/library" migration-target-config.c -o migration-target-config
bash migration-device-map.sh external one nomap
bash migration-device-map.sh external one full-swap
bash migration-device-map.sh driver-api both swap
bash migration-device-map.sh driver-api split swap
bash migration-device-map.sh driver-api shared swap
bash migration-device-map.sh cuda-checkpoint split swap
bash migration-device-cgroup.sh external subset
bash migration-device-budget.sh "$VGPU_BASELINE_SO" fit
bash migration-device-budget.sh "$VGPU_REBIND_PROTOTYPE_SO" fit
bash migration-device-budget.sh "$VGPU_REBIND_PROTOTYPE_SO" under
VGPU_MIGRATION_PROBE_CORE_LIMIT=40 VGPU_MIGRATION_PROBE_KERNEL=1 \
    bash migration-device-budget.sh "$VGPU_REBIND_PROTOTYPE_SO" fit
```

### 临时绑定快照的无 GPU 回归

在双卡实验节点用 CUDA 13.4 头文件完成库和启用的无 GPU 测试构建。`test_migration_binding` 验证源侧顺序仍返回两个目标合法 UUID 时报告 `EAGAIN`，输出快照保持原值。顺序收敛后，正确生成 CUDA ordinal 到目标配置槽的对应关系，包括 NVML index 为 28 的设备。用例还覆盖进程可见设备子集、NVML-only 视图、重复 UUID、目标缺失和 NVML index 冲突。`test_cuda_absent`、`test_gpu_device_lock`、`test_sm_node_shared`、`test_session_paths` 同轮通过。此次验证的是临时绑定生成，实际恢复时由业务栅栏发布快照和重启 watcher 的闭环仍待实现。

### 显存查询栅栏回归

双卡节点上的 CUDA 13.4 头文件构建通过。`test_migration_query_gate` 验证关闭阻挡新读者、在途查询未结束时拒绝放行、取消释放凭证、嵌套查询与 fork 的读者处理、以及重新开放后读取控制端写入的数据。`test_cuda_absent` 实际调用 CUDA 和 NVML v1/v2 四个入口，验证关闭时均返回各自的 `NOT_READY` 并保持输出参数原值，重开后 CUDA 恢复正常错误返回。绑定、设备锁和 SM 共享区回归均通过。

双卡配额探针在栅栏保持默认开放时，源端两卡仍读到 512、768 MiB。更换配置后的新进程读到 640 MiB 和 144 MiB 可用，128 MiB 申请成功、256 MiB 返回 OOM。恢复进程仍会命中旧设备映射并读到物理容量，这是目标快照尚未接入控制端和业务发布路径的对照。

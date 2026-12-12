# GPU 热迁移实验记录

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

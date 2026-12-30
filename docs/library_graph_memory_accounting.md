# CUDA Graph 显存记账（library）

本文记录 `libvgpu-control.so` 对 CUDA Graph 相关显存的限额检查与记账：设计依据、真机实测的驱动行为、测试结果与已知边界。

## 2026-12-27 Graph admission 修复复验

### R620 Kubernetes 验收边界

classic 路径已完成实际注入和单容器 Graph 验证：精确 `f7997f44` Release 库实际从
`/etc/vgpu-manager/driver/libvgpu-control.so` 加载，SHA256 为
`e5f29d0fba652d532978e3ed00ade8aa0bac5510e50d12fc06ea23af150ec428`。同 Pod 两容器
分配到相同 GPU UUID，但有各自的配置、显存和 SM 账本。1 GiB holder 使其所在容器的
余量从 `2994733056` 降至 `1694498816`，同 Pod 的另一容器仍为 `2994733056`；释放后
三容器余量恢复至基线。跨 Pod 对照也保持不变，但分配到另一 GPU，不能证明同卡跨 Pod
隔离。同 Pod 跨容器预算共享未通过。三个容器中的混合 Graph 夹具均退出 0，验证了各自的
紧额拒绝及释放重试。测试 Pod 已删除；设备插件停用后仍观测到容器账本目录残留。
证据目录为
`/var/tmp/vgpu-r620-k8s.DxMrSm/f799/classic-evidence/`。

DRA webhook 拒绝两个并发 app 容器引用同一 vGPU request。首轮 DaemonSet 因节点标签
不匹配没有实例；后续通过测试 overlay 匹配节点标签、只读挂载宿主
`/usr/bin/nvidia-cdi-hook`，并让插件注册端点和 monitor 对齐 K3s 的 kubelet root。
两个 claim 成功分配，两个 Pod Ready。PID 1 映射证明 claim 容器自然加载上述精确
`f7997f44` 库；CDI 注入 mode `102`、索引 1 的 UUID、3072 MiB/50% 限额及独立目录。
两个 claim 都分配到同一张 GPU。GPU 在容器内可见，库能生成 `vgpu.config`，但两个
claim 容器的 CUDA 初始化均报 `cuda device 0 cannot find the corresponding host device`。
DRA 配额共享、跨 Pod 隔离及释放重试未通过验收。删除 Pod 后两次
`NodeUnprepareResources` 均成功；对应 claim 的宿主目录和 CDI 文件均已消失。
驱动卸载后残留的实验 ResourceSlice 另行删除。
阶段日志归档在 `/var/tmp/vgpu-r620-k8s.DxMrSm/f799/dra-evidence/`，实际注入和退出
见 `graph-*-natural.log`、`exits.tsv`，删除回收见 `driver-after-delete.log` 和
`cleanup-paths.log`。

### DRA 稀疏索引修复与绿灯验收

红灯由真实 CDI 注入产生：容器环境包含空的 `MANAGER_VISIBLE_DEVICES`、仅有
`MANAGER_VISIBLE_DEVICE_1=GPU-87197876-39e8-4017-058c-a3b2d1d200cc` 以及
`CUDA_MEM_LIMIT_1=3072m`、`CUDA_CORE_LIMIT_1=50`、`CUDA_MEM_RATIO_1=1.00`；修复前
两个 claim 容器都在 `cuda_hook.c:2943` 报 `cuda device 0 cannot find the corresponding
host device`。修复提交为 `c07d386d`，只改 C loader，不改 Go CDI/NRI 生成路径或共享
配置布局：显式索引按原槽位保留空洞，逗号列表仍按紧凑顺序解析，缺少显式索引时仍
回退 NVIDIA 列表。

临时 Release 产物 `a7821a2d194c9e8bc454e080e36b01500941a173d9b188b82bbe8bf5e077d13a`
在 DRA DaemonSet init-install、CDI hostPath、容器 `/proc/1/maps` 和 `sha256sum` 中
一致。配置槽 0 和固定到第二张物理卡的配置槽 1 均初始化成功；槽位号是 CDI 配置索引，
单卡容器内的 CUDA ordinal 仍为 0。槽 1 实际记录
`MANAGER_VISIBLE_DEVICE_1=GPU-87197876-39e8-4017-058c-a3b2d1d200cc`、
`CUDA_MEM_LIMIT_1=3072m`、`CUDA_CORE_LIMIT_1=50`、`CUDA_MEM_RATIO_1=1.00`，CUDA
UUID 为 `8719787639e84017058ca3b2d1d200cc`。该 Pod 的 launch、upload、
`InstantiateWithParams+UPLOAD` 均返回紧额 OOM `2`，room/pool/output 保持，释放后
重试输出 `73`，结果为 `PASS`。并发 app 容器共用一个 request 的 webhook 负例仍拒绝。
证据目录为 `/var/tmp/vgpu-r620-dra-index.sI5Nlq/`；Vulkan 混合探针已由同构建生成，
探针 SHA256 为 `3106ccf2109611c91ffec82da5abcaf5b4e78bd905b208c3e208f6c366e00cda`。

按 namespace 和 Claim UID 对齐 `NodePrepareResources`、运行日志与回收记录：

| 配置槽 | Namespace / Pod | Claim UID | 删除后 |
| --- | --- | --- | --- |
| GPU0 / 0 | `graph-dra-green/graph-isolated-final` | `b63d124f-9081-40e7-a809-b2f4f2285f0a` | Unprepare 成功；checkpoint、CDI 和宿主目录均已移除 |
| GPU1 / 1 | `graph-dra-green/graph-isolated-gpu1` | `345a1e4c-55af-4bde-9493-9e9cc823bc23` | Unprepare 成功；checkpoint、CDI 和宿主目录均已移除 |

此前引用的 `c6f6a85e-91a7-49e4-8c25-2fe4acb99e12` 属于 `graph-dra/graph-isolated-green`，
审计时仍由运行中的 Pod `b7d1282d-524b-4b29-8fc8-fd4e868b18ac` 持有；ownerReference、
reservation 和 checkpoint 对齐。它的宿主目录不是上述已释放 claim 的残留。DRA 目录由
Unprepare 回收，classic monitor 的目录清理窗口不适用于 `claims/`。归档见
`/var/tmp/vgpu-r620-dra-index.sI5Nlq/cleanup-audit/`；历史已删除的两个 Pod 没有删除前
API 快照，因此没有用同名重建对象的 Pod UID 填补该证据缺口。

### DRA 同卡异额 claim 的隔离与回收

`dra-quota-vdijwl` 中两个单容器 Pod 都经 CDI 自然注入上述 `a7821a2d…` 库，固定到
`GPU-87197876-39e8-4017-058c-a3b2d1d200cc`（配置槽 1）。CUDA 与 NVML 的 UUID 及
总显存视图分别对应 2 GiB/30% 和 3 GiB/50% 的 claim；算力百分比来自注入环境。

| Pod / Pod UID | Claim UID | CUDA room：基线 / small 持有 / 释放后（字节） |
| --- | --- | --- |
| `small` / `87ed6556-0e63-42a8-b593-402b93b771cf` | `420ce6fc-2da7-48e1-8be8-280557e2cd7f` | 1920991232 / 620756992 / 1920991232 |
| `large` / `f0fd60e9-d0e3-45ee-a143-fbc35f0fbaf8` | `86ae347a-9de2-4c44-8617-92bdc6ccec1a` | 2994733056 / 2994733056 / 2994733056 |

small 的独立进程持有 1 GiB 分配和 216 MiB CUDA context，只有本 claim 的余量下降。
两 claim 各自通过 mixed Graph 的 launch、upload 和 `InstantiateWithParams+UPLOAD`：
紧额 OOM 保留 room/pool/输出哨兵 `0xa5`，释放后重试回读 `73`，trim 后池保留为零。
NVML 空闲视图分别为 2 GiB 和 3 GiB，used 均为 0。删除前后逐 UID 快照验证两次
`NodeUnprepareResources` 成功且 Pod、Claim、checkpoint、CDI 与宿主路径均已清除。
夹具 SHA256 与原始记录见 `/var/tmp/vgpu-dra-quota.vdijWL/`。

同一生产归档 Release `134cdd1a…` 复验了自然 CDI 注入。GPU1 两个 Pod 仍只有
`MANAGER_VISIBLE_DEVICE_1`，各自 CUDA/NVML 上限为 2 GiB、3 GiB；small 在持有期间
余量 `1920991232 → 620756992 → 1920991232`，large 始终 `2994733056`。GPU0
对照的 `slot-zero` 只有 `MANAGER_VISIBLE_DEVICE_0`，CUDA 上限 3 GiB；三 Pod 均
通过 mixed Graph 三入口的 OOM、池及输出不变、重试回读 `73` 和 trim 归零。

| Namespace/Pod | Pod UID | Claim UID |
| --- | --- | --- |
| `dra-quota-lzxan1/small` | `2c3f93d7-3753-422f-a41a-5591dd6486f2` | `7d4551c3-6d0d-4a8a-a3e0-7a5a228b592f` |
| `dra-quota-lzxan1/large` | `f8dea218-7dfa-49ab-a19f-fdd3fb29a427` | `5c4f6080-d1b8-4c8a-ae21-367643024b6e` |
| `dra-slot0-zr2oh1/slot-zero` | `21c669ca-41b5-4619-b4d2-2b888a05b06c` | `65757a1a-9c3a-4078-8e30-a46ab64b0410` |

按表中 UID 保存了删除前后的对象、checkpoint、CDI、宿主目录和插件日志。三个
Prepare/Unprepare 均成功，删除后两类对象和对应 checkpoint 条目、CDI 与目录均消失。
快照和夹具哈希见 `/var/tmp/vgpu-dra-quota.lZxAN1/`、`/var/tmp/vgpu-dra-slot0-final.zR2oH1/`。

无 GPU 回归 `test_device_config_env` 直接调用生产 loader，由 `make test-nogpu` 发现。
独立子进程分别覆盖仅 `_0`、仅 `_1`、非连续 `_1/_3`（异显存、算力、ratio）、
旧逗号列表优先和 NVIDIA 回退，同时断言空槽未激活。R620 上修复版五项通过；换回
`c07d386d` 父提交的 loader 后仅 `_1` 断言按预期失败。原始日志见
`/var/tmp/vgpu-env-test.AuIajm/{green,red}.log`。

### Classic 已删除 Pod 的宿主目录回收

用实际加载 `134cdd1a…` 的原配额用例对照删除前 Pod 对象和插件的配置路径日志。
`graph-classic/quota-holder`（`46874e60-c25d-433c-8aef-88197c5db15c`）和
`graph-classic/quota-neighbor`（`da4e09d5-42d6-466d-8aae-492aa1f17e76`）的 `first`
容器，均在同一 `device-monitor` 实例中有添加配置、释放映射与删除目录三条同 UID 日志。
该实例自 22:42:36 UTC 运行，Ready、重启数为 0；22:46:21 记录两项删除。23:43:47 UTC
快照确认两个 Pod 及 `/etc/vgpu-manager/<Pod UID>_first` 路径均不存在。审计退出 0，
原 UID、路径、monitor 状态和日志及输入哈希在
`/var/tmp/vgpu-r620-c07d386d.m7QvVM/classic-cleanup.zRYBgQ/`。

### R620 VMM 导出 fd 数字复用

在 GPU1 两次独立创建 64 MiB VMM 分配，导出后复用同一进程内的 fd 数字，分别
import/map、写入回读 `73`/`91`，再 unmap/release。原生和归档 Release 库
`134cdd1a…` 的 standard、PTSZ 四行均通过：每次活跃期余量恰好减少 67108864 字节，
释放后恢复到各自基线；两次的 fd 数字一致（原生 39、预加载 50）。这是顺序复用，
未覆盖两个并发 pending import 或跨设备归属。源码、二进制哈希和日志见
`/var/tmp/vgpu-r620-c07d386d.m7QvVM/vmm-reuse.gGMwGl/`。

补测两卡各有一个尚未 map 的 import，fd 数字复用时第一个 import 仍存活。两笔分别
为 64 MiB 和 128 MiB，后导入的先 map、回读 `91` 并释放；另一卡仍只保留自身
charge，随后独立回读 `73`、释放并恢复基线。正逆序 × 原生/Release × standard/PTSZ
八行均退出 0。此为单进程交叠生命周期，证据和哈希见
`/var/tmp/vgpu-r620-c07d386d.m7QvVM/vmm-pending.BiW8Yt/`。

### Classic 同容器共享与同卡跨 Pod 隔离

`graph-classic/quota-holder` 和 `quota-neighbor` 各 3072 MiB、50%，通过 UUID 选择器
固定到 GPU0。两 Pod PID 1 映射和容器 SHA256 均确认自然加载 Git 归档 Release 库
`134cdd1a…`。holder 在同一容器内由独立 CUDA 进程持有 1 GiB，peer 的 2 GiB
申请返回 OOM，余量在拒绝前后相同（392167424 字节）、回读为 `73`；释放后同一
申请成功，回读仍为 `73`。同一时段另一 Pod 的 2 GiB 申请成功且回读 `73`，其独立
账本未出现 1 GiB 扣减；进程间快照的空闲量差异不作为逐字节隔离断言。

同一容器的 mixed Graph 三入口也通过 OOM、余量/池/哨兵不变和释放后回读 `73`。
该夹具要求 `LD_PRELOAD` 字符串判据，所以执行 Graph 时显式传入已由容器天然加载的
同一路径；双进程配额夹具未传入 `LD_PRELOAD`。两个 Pod 已删除，对象快照和夹具哈希
见 `/var/tmp/vgpu-classic-quota.otu04x/`。

按上述两 Pod 的 UID 对齐 Allocate 和容器登记日志，Classic 插件为各自的 `first`
容器写入 `config/vgpu.config`（`device-plugin-by-uid.log`）；两容器加载归档库后均报告
3072 MiB 并执行上述配额断言。这提供了 Go 写入的 Classic 配置与本次 C loader 的实机兼容对照。

### R620 CUDA 13.4 构建与单卡 GPU 测试

使用 `c07d386d` 的 Git LF 归档在 R620（620.73.04）重建，`make build-tests` 成功。
CUDA 13.4 静态检查覆盖 62 个公共结构大小、12 个 ABI 冲突结构的字段偏移、87 个
版本家族、20 对冲突导出，以及 hook 一致性、会话路径、Vulkan 导出和 `DT_NEEDED`。
官方头文件没有对应的 `CUeglFrame`，该结构未作布局比对。

Release 库 SHA256：`134cdd1a3550272cd285f0c13b1cb439b58612b421f6c440b5a402eae0eae538`。
同源诊断库（附独立 patch）为 `1c95fe6ea7471e7f09b1924ed7c998793cfc814d4730beba7cb122d25f9c27a4`；
同源 ASan+UBSan 库为 `0b5ec0818fb4883cc6bdfd7f0b9040f1faf7c03e2b392eba31868e732978e667`。
原始哈希、夹具哈希、诊断 patch 和静态日志见 `/var/tmp/vgpu-r620-c07d386d.m7QvVM/`。

GPU0 完整单卡运行入口退出 0：39 项通过，C 测试 `test_fork_inherit` 因驱动不支持
初始化后 fork 的子进程 `cudaDeviceReset` 而跳过；另有 5 个框架用例缺依赖而跳过。
同一 Release 的首次双卡逆序与此运行存在时间重叠；单卡结果见 `single.log`、`single.exit`，
双卡结论以独占复验为准。

### R620 双卡独占复验与单成员 Vulkan

等待单卡作业结束后，以同一 Release `134cdd1a…` 独占 GPU，按 UUID 正、逆序重跑。
运行前 NVML 未列出计算进程。双卡矩阵的 88 个执行行退出 0，连同派生断言正、逆序各
54 个 PASS；入口额外执行的 50 个 context、显式同步及 locality 行也均退出 0。
两卡、两种顺序下的普通 Vulkan 和 CUDA/Vulkan mixed 单成员共 32 个 PASS 标记，覆盖
原生、关闭限流、开启限流和 UUID/限流归属校验；mixed 同时验证另一 CUDA 卡确实执行。
首轮与单卡重叠的逆序失败均未复现。总入口仍退出 1，唯一未满足的是实机非零 locality。
逐项退出码和原始日志见 `/var/tmp/vgpu-r620-c07d386d.m7QvVM/vgpu-final.LELNVq/`，
首轮保存在同一归档根目录下的 `vgpu-final.bI8jNm/`。

### 双卡未配置算力限额的邻居

用归档库 `134cdd1a…` 在两个 CUDA UUID 顺序下分别运行原生、两卡未配置算力限额、
仅 CUDA ordinal 0 配置 10% 的三个对照，六行退出 0。loader 显示邻居算力限额 disabled；
`gap_throttle` 和 `kernel_rate_limit_hit` 仅归属受限物理卡，双卡不限时无相应事件。
目标 Graph 发射率从 28.5 降至 2.8 次/秒、反序从 28.3 降至 2.6 次/秒；以邻居
context 为 current 的 launch 和 update 仍归目标 Graph 的设备。日志和夹具哈希在
`/var/tmp/vgpu-r620-c07d386d.m7QvVM/serial-followup.2KXEZa/`。

### 稀疏索引回归的 ASan/UBSan 验证

以 `46d88c97` 的 Git 归档执行 `make test-sanitize`，退出 0：无 GPU 40 项全过，
包含 `test_device_config_env`；Vulkan 9 项通过，`test_vk_dlsym` 因插桩库按设计不导出
`dlsym` 而跳过。此次插桩库 SHA256 为
`dc1bd2df8e1318ed6cf72b9db4c3ede18d678388eb246ee12b0ce8107fb6544a`，与仅归档生产提交
的插桩构建号分开记录。证据见 `/var/tmp/vgpu-46d88c97-sanitizer.9dgZYX/`。

### R620 硬件与节点验收前置

两张 RTX 3080 的 NVML 拓扑显示 PCIe Host Bridge、同一 CPU NUMA 节点，GPU NUMA ID
均为 N/A。CUDA 原生 locality 探针在两卡都能回读 `73`，但返回 `domain=-1`，
因此不能计为非零 locality 放置通过。使用 NVIDIA ICD 原生枚举 Vulkan 得到两个各有
一个成员的 physical device group；同节点双卡不能作为真实组内多成员提交的对照。

当前隔离 K3s 只注册 R620 GPU 节点，未接入真实 CPU-only kubelet/containerd worker；
宿主未发现 `/dev/kvm` 或 QEMU。远程 Kubernetes 验收及隔离 VM 上的真实 host PID
复用仍待这些前置，现有同机 session 测试与 PID 归属单测单独计入。节点与拓扑探针证据
见 `/var/tmp/vgpu-r620-c07d386d.m7QvVM/topology.PQXxSY/`，CUDA 原生调用见双卡日志。

### 归档库与远程会话配置兼容性

同机运行真实 CUDA 的 provider 探针，使用 `134cdd1a…`。原夹具的共享上限 1024 MiB
无法容纳两个各 216 MiB 的 context 加两笔 320 MiB 首分配，第二笔按限额返回 OOM。
将临时 runner 的共享、独立配额分别校准为 1280 MiB、640 MiB，保留原分配大小和
断言。完整 runner 退出 0：共享会话按两 PID 合计，同卡独立会话各自预算；两者的
拒绝均不改指针和余量，释放重试成功，provider 停止后 PID 清单为空。缺会话、缺配额、
缺或空 PID 清单按预期拒绝；按 `VGPU_CONFIG_SESSION_PATH` 加载有登记 PID 的会话，
报告 512 MiB。原始失败、校准 patch、哈希和结果分别见归档根目录的
`serial-followup.2KXEZa/` 和 `session-calibrated.SRSWEI/`。这是库侧 provider/路径
兼容证据，远程 Kubernetes 仍需真实 CPU-only worker。

### 双卡单侧 NVML 采样失败与恢复

在 `c07d386d` 单独诊断构建的 compute-process 枚举入口，按物理 UUID 仅让 GPU1 返回
`NVML_ERROR_UNKNOWN`，保持真实 CUDA 驱动和另一张卡的 NVML 调用。正、逆 CUDA
ordinal 下分别执行原生、普通库、注入故障三个对照，六行退出 0。故障期间 GPU1
的密集 mipmap 创建因后置采样不完整返回 999、清空句柄；GPU0 创建和回读正常。关闭
故障后 GPU1 创建恢复；和基线相同，释放后该卡余量恢复。此结果覆盖 mipmap 的严格
后置确认路径。注入命中、patch、库和夹具哈希见
`/var/tmp/vgpu-r620-c07d386d.m7QvVM/nvml-fault.HLuB8s/`。

### Mixed free 拒绝后保留计费并重试

在 `134cdd1a…` 下同时保留 32 MiB 默认 CUDA 池分配和一笔 oversold UVA 分配，
用 `CU_POINTER_ATTRIBUTE_IS_MANAGED` 确认后者真实进入退款账本。standard/PTSZ 都在
capture 中调用 `cuMemFreeAsync`，返回 900；capture 正常结束，两指针回读 `73/91`，
池的 33554432 字节与 UVA 的 1932735282 字节 charge 均不变。结束 capture 后用同一
入口重试成功、charge 归零；普通池分配用同步 free 清理，trim 后驻留归零。
夹具和库哈希在 `/var/tmp/vgpu-r620-c07d386d.m7QvVM/mixed-free.48jvf0/`，退出码和
日志在同一归档根目录的 `serial-followup.2KXEZa/`。

### 慢 PTX JIT 期间的同卡与跨卡并发

在 GPU0 使用 `CUDA_CACHE_DISABLE=1`、`CUDA_MODULE_LOADING=EAGER` 冷加载 PTX，
同时在 GPU0 的另一 context 和 GPU1 执行 async alloc/free 与 Graph launch，逐轮同步。
首轮 PTX 7.0 与目标 `sm_86` 不兼容，原生也返回 218；修为 PTX 7.1 并通过 `ptxas`
后，原生、冻结 main（`7c561dd2…`）、归档 Release（`134cdd1a…`）各三轮均退出 0，
回读 `73`。JIT 耗时 5.54–6.26 秒；下表为三轮内每种 API 的最大值（毫秒）。

| 对照 | 同卡 alloc / free / launch | 跨卡 alloc / free / launch |
| --- | --- | --- |
| 原生 | 10.675 / 0.405 / 0.040 | 9.352 / 5.502 / 0.117 |
| 冻结 main | 15.799 / 0.042 / 6.835 | 48.319 / 0.054 / 0.027 |
| 归档 Release | 38.335 / 0.034 / 0.025 | 39.233 / 0.029 / 0.027 |

另开 INFO 日志复跑：两版库在各卡第 2048 次成功获取设备锁的日志点，累计等待
24.6–26.3 ms，超时均为 0。冻结 main 此轮和后续 busy 对照的 Graph launch 峰值分别达
80.693 和 91.282 ms。这些是 API 耗时及采样点的锁累计值，未观察到与整段 JIT 等长的
停顿，不能据此把短时峰值归因到设备锁，或给出单次锁等待上界。

再用 idle/busy 对照保持两个已预热的 peer context 存活，直到卸载后余量采完；三种
库对照共六行退出 0。六行均在加载后观测到 GPU0 余量减少 8 MiB，卸载后恢复到各自
基线；并发池操作未改变本次观测到的净增量，进程退出前后外部 NVML 列表一致。
该对照测的是余量差，不是逐模块账本；也未覆盖紧额时的并发增长归因。原始失败、有效
PTX、日志、退出码和库/夹具哈希见 `/var/tmp/vgpu-r620-c07d386d.m7QvVM/` 下的
`serial-followup.2KXEZa/`、`jit.rnMNQo/`、`jit-final.CqjpUL/`、`jit-locks.gO4mcb/`
及 `jit-attribution.xml3Zl/`。

### 混合 graph 与 SM 成本复验

在精确生产源 `f7997f44` 上追加的 `[AB]` 夹具把 alloc、memset、kernel 和 memcpy
放在同一 graph 中，分别走普通 `cuGraphLaunch`、`cuGraphUpload` 和带
`CUDA_GRAPH_INSTANTIATE_FLAG_UPLOAD` 的 `cuGraphInstantiateWithParams`。R620 运行
证据 `/var/tmp/vgpu-r620-current-run.Gyjdie/` 使用当前源码构建：库 SHA256
`1375c45c40dc15d5fe244a47309d721228ef9042de071462361c0a992d0434db`，standard/PTSZ
夹具 SHA256 分别为 `c5fd76d2f34cf9f3a3e748e2e1c7078a18785433148cc823b6ac191150c4d193`
和 `5aef356b0a5b3d18c5c3fb20b8644350160d002940e3f970030a2ebedf4a0ba0`，两行退出码
均为 0。每个入口都实际断言紧额 OOM（`2`）、余量 `496541696` 不变、pool `0`
不变、输出保持 `0xa5`；释放 filler 后成功，输出为 `73`，销毁并 trim 后 pool 为 0。

`446bed3a` 将 1-token/GAP 兜底限定为 `kernels.incomplete && total == 0`。
R620 对照归档 `/var/tmp/vgpu-r620-sm-evidence.prsb2S/`。诊断构建在读取 grid=3
的 kernel 元数据时注入失败。standard/PTSZ 结果一致：

| 场景 | `6254c940` | `f7997f44` | 候选 | GPU 输出 |
| --- | ---: | ---: | ---: | --- |
| 已知大 kernel + 读取失败 | 1048576 | 1 | 1048576 | `73/73` |
| 只有读取失败的 kernel | 1 | 1 | 1 | `0/73` |
| conditional body 执行 | — | 1048576 | 1048576 | `73/0` |
| 已知 kernel 被禁用 | — | 0 | 0 | `0/0` |

表内数字为 token 请求值。上述首轮配置下正成本尝试 GAP，实际 `active=0`；零成本
未尝试。混合图把所有 kernel 元数据都标记为失败后，三条路径仍通过显存拒绝、余量和
输出保持、释放重试与 trim 断言。历史、基线与候选诊断库各自的 SHA256，以及两个夹具
的 SHA256，见该目录 `artifacts.sha256`；普通库只用于输出对照。

精确 `446bed3a` Git 归档复验见 `/var/tmp/vgpu-r620-446bed3a.LC78Le/` 的
`static.log` 和 `exits.tsv`。CUDA 13.4 静态、ABI、20 对冲突族导出、内部符号及动态
依赖检查通过。Release 库 SHA256 为
`ad18bf40cbcb4c859980bf1d726a9cf0916b34f90d0decd725bffb3416e80228`，插桩库为
`d2bc015a1707313ad3640c9c15379520376fdf1ed469205acfe58d95aa00dccb`，独立诊断库为
`b6c009d270691e7d6bca21e96a444f441df92c4ad2ac59ef7321676ab94e28d6`。普通夹具
standard/PTSZ 哈希分别为 `483e27be84623b4da18088ad6003cac6d39a58228360455235cb673364366611`
和 `3f82932858ee0e46ab3eb3809d98d7b5d48d5c99f4ef6969a753bbec99f4e6ab`；诊断夹具
分别为 `b3d5e48bc4369410efb54a102ba38423b8eca1cee11ba7eddfefc31606d14aa2` 和
`128335179cb7737f3cb2cf399fa06b00bbf6faa0bc03ab066c65115f77d9bd00`。

两种 ABI 的正逆序异成本 update 均返回成功，输出 `0/73`、请求 `532480` token；
conditional、未知成本、部分已知分别请求 `1048576`、`1`、`1048576`，输出
`73/0`、`0/73`、`73/73`。设置 `CUDA_CORE_LIMIT=50` 后这些正成本路径均观测到
GAP `attempted=1 active=1`；disabled 为零且 `0/0`。这里的 token 数值为请求而非
CAS 扣减观察。故障套件在 `GRAPH_TEST_FAIL=all` 下直接记录 `kept=1` 和
`foreign=1`，且对应记录为 `incomplete=1`；standard/PTSZ 两种 ABI 均退出 0，证明
side 记录与估价完整性独立保留。
精确插桩库 standard/PTSZ 各两项均 `PASS`，没有 ASan、UBSan 或未抑制 LSan 报告。

精确 Release 单卡套件首轮继承 `LOGGER_LEVEL=3`，导致 `test_dlsym_hijack` 观察不到
它要求的详细日志。取消外部日志级别后，`single-card-suite-default-logger.log` 汇总
为 39 PASS、0 FAIL、1 SKIP；唯一跳过 `test_fork_inherit`，子进程原生 CUDA 初始化
不支持。严格运行器因此退出 1；Python 用例在此轮未纳入。

R620 sanitizer 尝试归档在 `/var/tmp/vgpu-r620-mixed-asan.YWu5ek/`、
`/var/tmp/vgpu-r620-mixed-asan2.2z17jP/`、`/var/tmp/vgpu-r620-mixed-asan3.n2dD4x/`、
`/var/tmp/vgpu-r620-mixed-asan4.hw4ywq/`、`/var/tmp/vgpu-r620-mixed-asan5.oCfQvS/`
和 `/var/tmp/vgpu-r620-mixed-asan6.lzIxxu/`。这些运行分别因 `cuInit` 在受限配置下
返回 OOM、测试自跳过或 ASan runtime 装载顺序退出。随后按已有 CUDA sanitizer
运行器设置 `protect_shadow_gap=0`，以未插桩的 Driver API 测试程序配合插桩库运行；
`LD_PRELOAD=libasan.so:libvgpu-control.so`，`detect_leaks=1:halt_on_error=1`，
`UBSAN_OPTIONS=halt_on_error=1`，并清空 `LSAN_OPTIONS`。R620 归档
`/var/tmp/vgpu-r620-graph-lsan.w6hIxP/` 中 standard/PTSZ 的 `--mixed` 与
`--instantiate-upload` 四项均退出 0，无 ASan、UBSan 或 LSan 诊断，三条混合图路径
均断言 trim 后 pool 为 0。该轮插桩库 SHA256 为
`cfe20553362b3ae6726a93530c6a52ffb010a0a5e1b9999a1e801ae21de2aae4`。

提交 `f7997f44` 修复了 `cuGraphInstantiateWithParams` 携带
`CUDA_GRAPH_INSTANTIATE_FLAG_UPLOAD` 时的显存-only admission 路径。该路径只需要
alloc-node 显存模型，不提供 kernel 成本列表；因此 SM 估价完整性不能通过空的
kernel 列表表达，也不能解引用它。修复将显存模型、设备归属以及 held/foreign side
记录独立于 SM 成本列表保留。已知的 memcpy、memset、host/event、semaphore 和
batch-mem-op 节点不再使有效的显存模型丢失；未知节点或无法完成 SM 估价仍使用
历史的 1-token/GAP 保守回退。

常规入口：

```text
library/test/test_graph_mem_admission.c
library/test/test_graph_mem_admission_ptsz
```

`[D]` 支持 `--instantiate-upload` 定向运行。R620 隔离复验使用 CUDA 13.4、GPU 0
及 `CUDA_MEM_LIMIT=3072m`。两轮运行的库和证据分别为：

| 库来源 | 库 SHA256 | 运行日志目录 | standard / PTSZ |
|---|---|---|---|
| 工作树 Release 构建 | `5693fda4afcf7f17cedcefd1244c240346022361178af28b7f8468a80dfde99d` | `/var/tmp/vgpu-r620-upload-current.8xB25i/` | 0 / 0 |
| `f7997f44256b9be37319c0338aabe4ed56f735b4` Git 归档 Release 构建 | `e5f29d0fba652d532978e3ed00ade8aa0bac5510e50d12fc06ea23af150ec428` | `/var/tmp/vgpu-r620-f799-runtime.gPUJw6/` | 0 / 0 |

精确库的构建目录为 `/var/tmp/vgpu-r620-upload-f799.Kf540B/`，CMake 选项为
`Release`、`VGPU_RUN_HOOK_CHECKS=OFF`、`BUILD_VULKAN_LAYER=OFF`、`BUILD_TESTS=OFF`。
复验复用工作树构建的两个夹具（测试源码 Git blob 相同，二进制哈希见 `fixtures.sha`）。
`library.sha` 校验运行前后库文件，`loader-*.PID` 和 `loaded.log` 记录两个测试进程
的 `LD_DEBUG=files` 初始化路径，`exits.tsv` 保存实际退出码。复现入口为节点上的
`unshare -m --propagation private bash /var/tmp/r620-f799-runtime.sh`。

两种 ABI 均断言：

- 紧额实例化返回 `CUDA_ERROR_OUT_OF_MEMORY`，输出 exec 保持 NULL；
- 紧额拒绝调用前后余量和 graph pool 保持不变，输出仍为预填字节 `0xa5`；
- 释放后重新实例化、上传、launch 成功，输出字节更新为预期值；
- exec、graph、输出分配及 graph pool 均完成清理。

同一夹具对照：`6254c940` 与 `a02cff79` 的 standard/PTSZ 都能返回 OOM，
但会留下调用者预填的哨兵（未证明存在有效 exec）；两种修复库共四行通过。无 GPU
回归 `test_driver_growth_limit` 为 1394 checks、0 failures。不具备 host-device 映射的普通运行
会正确以 `cuda device 0 cannot find the corresponding host device` 终止，该退出
不作为功能结果。

## 1. 记账口径回顾

显存限额检查 = NVML 报告的进程实际占用 + 本进程"尚未被 NVML 看到"的在途记账（共享账本 `/tmp/.vmem_node`）。
在途记账只有捕获这一类（非捕获的异步分配在调用返回时 NVML 已可见，见 6.16）：

| 类型 | 何时记 | 何时释放 |
|---|---|---|
| `MEMORY_TYPE_CAPTURE` | 捕获期间的异步分配 | 捕获结束（成功或被作废）、graph 销毁、按指针释放、所属 context 销毁/重置、fork 子进程作废、进程退出清理 |

launch 之后显存由 NVML 计入，记账若继续持有会重复计数（误报 OOM），所以记账只覆盖"NVML 还看不到"的那段时间。

## 2. 真机实测的驱动行为（RTX 3080，驱动 595.84，CUDA 13.0，不加载本库）

探针程序直接调用驱动 API，逐步读取 NVML 进程占用和 `CU_GRAPH_MEM_ATTR_RESERVED_MEM_CURRENT`。

| 编号 | 问题 | 实测结果 |
|---|---|---|
| P1 | graph alloc node（1 GiB）何时被 NVML 看到 | `cuGraphAddMemAllocNode` 后 216 MiB（基线）；instantiate 后 216；**`cuGraphUpload` 后 1240**；launch 后 1240 |
| P1b | 不 upload 直接 launch | **launch 调用返回时（尚未同步）即 1240**，映射在 launch 调用内完成 |
| P1c | graph、exec 都销毁之后 | 仍 1240（graph 池保留物理页），`cuDeviceGraphMemTrim` 后回到 216 |
| P8 | 含内存节点的 graph 二次 instantiate | `CUDA_ERROR_NOT_SUPPORTED`：graph 与 exec 一对一 |
| P2 | 向捕获中的 graph 显式加 alloc node | `cuStreamBeginCaptureToGraph` 的 graph 与经 `cuStreamGetCaptureInfo` 拿到的捕获内部 graph **都允许** |
| P3 | 捕获进行中 instantiate 该 graph（`BeginCaptureToGraph`） | **成功**（与文档"捕获结束前不可 instantiate"不符） |
| P4 | 捕获被作废后 | `cuStreamGetCaptureInfo` 返回状态 2（INVALIDATED）、id=0，**graph 输出参数不写入**；`cuStreamEndCapture` 返回 `CUDA_ERROR_STREAM_CAPTURE_INVALIDATED`，graph 为 NULL |
| P9 | 经 event 接入捕获的 stream | 与发起 stream 的 capture id、graph 相同 |
| P10 | 接入的 stream 上做非法操作 | 整个捕获被作废，发起 stream 上 `EndCapture` 返回 INVALIDATED |
| P5 | primary context 状态 | Reset 后立即 `active=0`（即使仍持有引用）；最后一次 Release 后 `active=0`；重新 retain 后句柄值与之前相同 |
| P6 | 捕获未结束时 `cuCtxDestroy` | 成功 |

推论：
- alloc node 本身不分配物理显存，非捕获期间调用后 NVML 看不到；要等 upload/launch。
- 捕获被作废后无法再从驱动拿到 graph，必须在捕获**开始**时记下 graph，否则这次捕获里的记账永远没有释放键（main 上原有泄漏）。
- primary context 的句柄必须在 Reset/Release **之前**获取，之后它已是非活跃状态。

## 3. 实现

- **`cuGraphAddMemAllocNode`**（新 hook）：按 `poolProps.location`（device 类型）取设备，像 `cuMemAllocFromPoolAsync` 一样先做限额检查，超限返回 OOM。
  不记账（含加入捕获中 graph 的 alloc node，2026-11-04 起；见 6.5）：物理显存在 upload/launch 时映射，由那里的准入检查按整个 graph 检查。
- **捕获登记表**：hook `cuStreamBeginCapture` / `_v2` / `_ptsz` / `_v2_ptsz` / `cuStreamBeginCaptureToGraph` / `_ptsz`，开始捕获成功后记下
  "发起 stream → graph"（默认 per-thread stream 再按线程区分），64 个槽位，满了退回到结束时查询。`cuStreamBeginCaptureToGraph(_ptsz)` 原先不在驱动函数表里，现已加入。
  `cuStreamBeginCapture` 属 ABI 冲突族，已按先例加入 `R5_ALLOWLIST`（每个包装都调用自己同名的入口）。
- **`cuStreamEndCapture`**：graph 取自登记表（缺失时现场查询），在返回 `CUDA_SUCCESS`、`CUDA_ERROR_STREAM_CAPTURE_INVALIDATED`，
  或 End 失败但 stream 已不在捕获中（跨线程的 `WRONG_THREAD`、未汇合的 `UNJOINED`，驱动拒绝的同时已终止捕获，见 6.6）时释放；捕获还在（接入的 stream 上 End 的 `UNMATCHED`）不释放。
- **异步分配的设备**：`cuMemAllocAsync` 按 stream 所在的卡、`cuMemAllocFromPoolAsync` 按池所在的卡检查和记账，都不用当前 context（见 6.6、6.7）。
- **`cuStreamDestroy`**（新 hook）：销毁正在发起捕获的 stream 时释放该捕获的记账（见 6.7）。
- **context 拆除兜底**：记账记录增加 `ctx` 字段（进程私有，不涉及共享 ABI）。`cuCtxDestroy(_v2)`、`cuDevicePrimaryCtxReset(_v2)`、
  释放最后一个引用的 `cuDevicePrimaryCtxRelease(_v2)` 成功后按 context 清理记账与登记表。这 6 个入口从透传改为注册进 hook 表，
  `cudaDeviceReset` 等经 `cuGetProcAddress` 获取的调用也能覆盖。primary context 只在活跃时获取句柄（对非活跃的 retain 会创建它）。
- fork 子进程清空登记表并重新初始化其锁。

## 4. 测试

GPU 用例在 `library/test/test_alloc_async_accounting.c`（同源编译出 `_ptsz` 变体），直接读共享账本断言：

| 用例 | 内容 |
|---|---|
| [E] | 手工 graph：超限 alloc node 返回 OOM；限额内成功且不记账 |
| [F] | 加入捕获中 graph 的 alloc node：超限返回 OOM（捕获不受影响），限额内成功且不记账（2026-11-04 前为"记账、捕获结束释放"，见 6.5） |
| [G] | 捕获被作废：记账在 `EndCapture` 返回 INVALIDATED 后释放 |
| [H] | 捕获未结束即 `cuCtxDestroy`：记账释放 |
| [I] | 捕获未结束即 `cuDevicePrimaryCtxReset`：记账释放 |
| [J] | 捕获未结束即释放 primary context 最后一个引用：记账释放 |
| [K] | 分配在经 event 接入的 stream 上、在那里作废捕获，于发起 stream 上结束：记账释放 |
| [L] | `cuStreamBeginCaptureToGraph` 的捕获被作废：记账释放（作废后驱动连应用自己的 graph 一起销毁，再 `cuGraphDestroy` 返回 INVALID_VALUE，长时间运行的进程里会在驱动内死锁，所以测试不再销毁它） |

runtime 路径另有 `library/test/test_runtime_capture_accounting.cu`（runtime 经 `cuGetProcAddress` 取驱动入口，验证新 hook 的路由）：
[R1] `cudaStreamBeginCapture` + `cudaMallocAsync` 记账并在结束时释放；[R2] 作废的捕获释放；[R3] 捕获未结束时 `cudaDeviceReset` 释放。

RTX 3080 实测（限额 2048 MiB，每次 457 MiB），同一测试二进制，仅替换库：

| 用例 | 修正前（14e9131："仅成功时释放"，primary context 句柄在调用后获取） | 本次实现 |
|---|---|---|
| [E] | 通过 | 通过 |
| [F] | 失败：捕获中加的 node 未记账 | 通过 |
| [G] | 失败：作废后残留 457 MiB | 通过 |
| [H] | 受前序残留影响读数错乱 | 通过 |
| [I] | 失败：Reset 后残留 457 MiB | 通过 |
| [J] | 受前序残留影响读数错乱 | 通过 |
| [K] [L] | 失败（残留或读数错乱） | 通过 |
| [R1] | 通过 | 通过 |
| [R2] | 失败：作废后残留 403 MiB | 通过 |
| [R3] | 受前序残留影响读数错乱 | 通过 |

全量：`make test` 20 项无 GPU + 27 项 GPU 全部通过，普通与 `_ptsz` 两种编译都通过。
`python/limit_pytorch.py`（安装 PyTorch 2.14.1+cu130 后）失败是**既有的参数问题**：默认张量 1024³ float32 = 4 GiB，
而测试环境限额 `CUDA_MEM_LIMIT=2048m`，OOM 正是限额生效；改用 256×1024×1024（1 GiB）在修正前后两版都得到正确结果。脚本另需 numpy。

PyTorch 真实场景（`PYTORCH_CUDA_ALLOC_CONF=backend:cudaMallocAsync`，限额 2048 MiB）：

| 场景 | 不加载本库 | 14e9131 | 本次实现 |
|---|---|---|---|
| T1 capture 内分配临时张量 + replay（HAMi-core #387 的症状） | 正常 | 正常 | 正常，结果正确 |
| T2 先捕获 12 个 graph（每个 256 MiB 临时张量，合计 3072 MiB）再全部 replay | 正常 | 正常 | 正常，无误报 OOM，实际占用 1356 MiB |
| T3 capture 内申请超出限额 | 未拒（无限额） | 拒绝 | 拒绝，之后进程正常 |

T2 也是 6.1 节"不能把记账持有到首次 launch"的实证：持有的话 3072 MiB 的记账会在 2048 MiB 限额下误报 OOM。

## 5. 已知边界

- **空窗 B**（捕获结束/手工加完节点到首次 upload/launch 之间 graph 显存不在记账也不在 NVML）：由 upload/launch 时的准入检查覆盖（第 6 节），
  多 stream 并发 launch、graph 内依赖无关的并行分支与分配不释放的 graph 曾经会低估，6.15 已按驱动规则修正；其中不释放的块是可叠加的绕过。
- 手工 graph 的 alloc node 在创建时各自检查、不累加；upload/launch 时按整个 graph 的总量（扣除池已预留）再检查一次。
- alloc node 跨多个设备的 graph 逐卡检查、每张卡检查完立即放锁（6.5）：检查到 launch 之间别的进程若在已检查的卡上分配，会低估（仅多卡 graph 的首次映射）。
- 捕获登记表可增长（6.9），只有内存耗尽写不进去时才退回到结束时查询，此时被作废的捕获仍会遗留记账，直到 context 拆除或进程退出，捕获内的异步分配也按当前 context 查卡。接入捕获的 stream 同样按当前 context 查卡（6.6）。
- 导入的池、host 位置的池按当前 context 查卡（6.7）。
- 普通分配因本进程空闲的 graph 池超限时，先 trim 再检查（6.19）。有捕获打开时不 trim（仍误拒）；trim 与另一线程"增长为 0、不拿锁"的 graph launch 并发时可能越限，上限是那个 graph 的池内存（6.19）。

## 6. 空窗 B：研究与实现

### 6.1 原方案（用 event 把记账交接给 NVML）被实测否定

原设想：捕获结束后不释放记账，instantiate 时转挂到 exec，首次 launch/upload 后 record 一个 event，event 完成时释放。
RTX 3080 实测（不加载本库，`bprobe`）否定了它的两个前提：

| 编号 | 场景 | 实测 |
|---|---|---|
| Q1 | 捕获的 1 GiB alloc+free graph，launch 到被 host 回调卡住的 stream 上 | launch 调用返回时 NVML 216→1240 MiB、池预留 0→1024，此时 graph 还没开始执行 |
| Q2 | 同样卡住的 stream 上 `cuGraphUpload` | upload 返回时即 1240 MiB |
| Q3 | 两个 1 GiB alloc+free graph 在同一 stream 上先后 launch | 池预留只有 1024 MiB（复用） |
| Q3b | 同样两个 graph 在两个 stream 上并发 launch | 池预留 2048 MiB（不复用） |
| Q4 | 两个无 free node 的 1 GiB graph 先后 launch | 2048 MiB（显存一直被占着，不能复用） |
| Q5 | 先捕获 8 个 1 GiB alloc+free graph，再依次 launch | 物理显存只增加 1 GiB |

- 映射发生在 launch/upload **调用内部**（Q1/Q2），调用返回即对 NVML 可见，不需要 event。
- 在首次 launch 之前持有记账会**误报 OOM**（Q5）：vLLM 等先捕获几十个 graph 再回放的用法，记账总和远大于实际物理占用
  （8 个 graph 记 8 GiB，实际 1 GiB），在 4 GiB 限额下第 5 个捕获就会被拒。

### 6.2 改进方向：launch/upload 时准入检查

不在 launch 之前持有任何记账，改为在显存真正被映射的那一刻检查：
1. instantiate 时（已有的 `capture_graph_cost` 遍历节点）顺带统计该 exec 各设备的 alloc node 总量 `need`。
2. `cuGraphLaunch`/`cuGraphUpload` 前，对 `need > 0` 的 exec 估算池增长 `growth = max(0, need − 池已预留)`（`CU_GRAPH_MEM_ATTR_RESERVED_MEM_CURRENT`）。
3. `growth > 0` 时在设备锁下按 `growth` 做限额检查，超限返回 `CUDA_ERROR_OUT_OF_MEMORY` 不执行 launch；否则 launch，返回后释放锁（NVML 已可见）。
4. `growth == 0`（稳态回放）跳过检查，热路径只多一次属性查询。

估算准确度实测（`bprobe2`，每行：需求 | 预留变化 | 实际增长 / 估算）：

| 场景 | 实际增长 | 估算 | |
|---|---|---|---|
| 首次 1 GiB | 1024 | 1024 | 准确 |
| 已预留 1 GiB 后 2 GiB | 1024 | 1024 | 准确 |
| 512 MiB、另一个 2 GiB、回放 1 GiB/2 GiB | 0 | 0 | 准确 |
| 同一 stream 连续 launch 不同步 | 0 | 0 | 准确 |
| trim 之后 1 GiB | 1024 | 1024 | 准确 |
| 两个 stream 并发 2 GiB（第二个） | 2048 | 0 | **低估** |
| 无 free node 的第二个 1 GiB graph | 1024 | 0 | **低估** |

驱动的 `CU_GRAPH_MEM_ATTR_USED_MEM_CURRENT` 始终等于预留量，不能用来区分池里哪些显存还被占着，所以后两种低估无法靠属性修正。

### 6.3 实现（2026-11-03，已采纳："超限时 launch 返回 OOM"语义；两种低估作为已知边界）

- graph 成本缓存（按 exec，instantiate / `cuGraphExecUpdate` 时遍历节点填充，`cuGraphExecDestroy` 与 fork 子进程清空）
  新增每设备的 alloc node 总量 `mem_need`；遍历时识别 `CU_GRAPH_NODE_TYPE_MEM_ALLOC`（含子 graph）。
- `graph_mem_admit()`：对 `need > 0` 的设备查 `CU_GRAPH_MEM_ATTR_RESERVED_MEM_CURRENT`，增长 `need − reserved > 0` 时
  用 `prepare_memory_allocation` 在设备锁下检查，超限返回 `CUDA_ERROR_OUT_OF_MEMORY`；多设备按序号加锁。
- 调用点：`cuGraphLaunch(_ptsz)`、`cuGraphUpload(_ptsz)`（新 hook）、带 `CUDA_GRAPH_INSTANTIATE_FLAG_UPLOAD` 的
  `cuGraphInstantiateWithParams(_ptsz)`（实例化前对源 graph 遍历；拒绝时 `result_out = CUDA_GRAPH_INSTANTIATE_ERROR`）。
- 顺序：launch 先限流（`rate_limiter` 可能睡眠），再加锁检查，launch 返回后立即放锁，再走 `gap_end`（可能同步、睡眠）。
- 不写任何账本记录：捕获期间记账、捕获结束释放的原有语义不变；稳态 replay 估算增长为 0 直接跳过。
- 已知边界：多 stream 并发 launch、分配不释放的 graph（见 6.2 表）；成本缓存满（256 个存活 exec）时新 exec 不检查。

### 6.4 测试数据

`library/test/test_graph_mem_admission.c`（同源 `_ptsz` 变体），RTX 3080，限额 4096 MiB：

| 用例 | 7b36d05（无准入） | 本次 |
|---|---|---|
| [A] 捕获后普通分配占掉余量，launch | 成功，越限映射 1220 MiB | 返回 OOM、池未增长；释放后成功 |
| [B] 已映射 graph 在余量耗尽时连续 replay 50 次 | 通过 | 通过（无误拒） |
| [C] `cuGraphUpload` 同上 | 越限（池 1248 MiB） | OOM / 释放后成功 |
| [D] `InstantiateWithParams` + UPLOAD | 越限 | OOM 且 `result_out=ERROR` / 释放后成功 |
| [E] 手工 alloc node graph 的 launch | 越限 | OOM / 释放后成功 |
| [F] 池已有 small，再 launch 2×small 的 graph | 增长放得下与放不下都成功 | 放得下成功、放不下 OOM（只按增长检查） |

PyTorch（`library/test/python/limit_pytorch_graph.py`，`backend:cudaMallocAsync`，每项独立子进程）：

| 项 | 7b36d05 | 本次 |
|---|---|---|
| T1 capture + replay | 通过 | 通过 |
| T2 24 个 graph（临时张量合计 6144 MiB，限额 4096 MiB）先捕获后 replay | 通过 | 通过（无误报） |
| T4 捕获后其他分配占掉余量再 replay | **越限映射 1219 MiB** | replay 被拒；`empty_cache()` 后 replay 成功 |

PyTorch 侧的观察（与本库无关，不加载本库同样发生）：
- capture 内分配失败后 PyTorch 无法恢复：捕获作废，析构里 `cuMemFreeAsync` 报 INVALIDATED 后 `terminate`。所以 Python 测试不测
  "capture 内超限"（C 测试 [D] 覆盖）。
- 首次捕获前必须先在捕获外跑一次同样的操作（PyTorch 要求的 warm-up），否则懒初始化发生在捕获内使其作废。
- cudaMallocAsync 后端 `del` 张量后显存留在 PyTorch 的池里（驱动默认内存池，PyTorch 设为不自动释放），NVML 仍计入；
  graph 分配来自驱动的 graph 内存池，两池不能互用。所以释放张量后、graph replay 需要新显存时，要先 `torch.cuda.empty_cache()`
  把显存还给驱动。**这是 PyTorch 在真实硬件上的固有行为，不是本库引入的**——同一段代码（`ec.py`：占满显存 → `del` → replay）：

  | 环境 | `del` 后直接 replay | `empty_cache()` 后 replay |
  |---|---|---|
  | 不加载本库，真实 10 GiB GPU（`del` 后设备空闲 1534 MiB，PyTorch 预留 7776 MiB，graph 需 3122 MiB） | OOM | 成功 |
  | 加载本库，限额 4096 MiB（空闲 595 MiB，预留 3008 MiB，graph 需 1219 MiB） | OOM | 成功 |

  本库让一块 4 GiB 的 vGPU 与一块真实的 4 GiB GPU 表现一致；main 上同样的 replay 会静默越限（实测 1219 MiB）。
  只涉及显式启用 `cudaMallocAsync` 后端、在捕获内分配临时张量、且首次 replay（或 Trim 后）余量不足的组合；
  默认的原生缓存分配器在捕获期间分到的是真实 `cudaMalloc` 显存（NVML 立即可见），不产生 graph 分配节点，不受影响。
- uint8 张量 `.sum()` 先转 int64，会产生 8 倍临时张量。

并发与 fork（`test_alloc_async_accounting.c`）：[M] 8 线程 × 30 次捕获（1/3 作废）账本归零；[N] 同时 80 个捕获（超过登记表 64 槽）
全部释放；[O] 两线程同时在 per-thread 默认 stream 上捕获（一个作废）各自释放；[P] 后台线程持续捕获时 fork 40 次，子进程全部 10 s 内退出。

内存安全：ASan + UBSan 构建（因 ASan 初始化走 `dlsym`，测试构建不导出本库 `dlsym`；runtime 测试因此不经过本库，只作冒烟）跑全部 GPU 测试
零报告；`make test-sanitize`（无 GPU）20/20 通过。另发现 `VGPU_SANITIZE` CMake 选项不作用于 `libvgpu-control.so` 本身
（`add_compile_options` 位于目标定义之后），已在 6.11 修复。

热路径开销（`lbench`：带 1 MiB alloc+free 的 graph 稳态 replay 20000 次，10 轮中位数）：不加载本库 2.61 µs/次，
7b36d05 2.59 µs，本次 2.59 µs，准入检查无可测开销。

既有用例 [A]（在途异步分配必须记账）在 8 核满载下偶发失败：观察线程在 stream 被卡住后固定 sleep 50 ms 读一次账本，
而分配线程此时可能还在 hook 里记账之前（NVML 查询、设备锁）。交替对比 14e9131 与本次各 30 次：4/30 与 3/30，同为既有时序问题。
改为在 stream 被卡住期间轮询账本（最长 2 s）直到记账出现；满载下普通与 `_ptsz` 各 30 次 0 失败。

测试环境：`run_tests_with_env.sh` 限额 2048m → 4096m；框架脚本默认 4 GiB 张量加上 context 自身约 216 MiB 在 4096 MiB 下必然 OOM，
`run_all_tests.sh` 改为传 `--tensor_shape 512,1024,1024`（2 GiB，可用 `VGPU_TEST_TENSOR_SHAPE` 覆盖）。

### 6.5 简化：单设备准入（2026-11-04，分支 fix/graph-mem-admit-simplify）

起因：6.3 的实现对每个 exec 维护 `mem_need[16]`，launch 时遍历 16 个设备、按序号加多把设备锁，复杂度和多卡出错面都偏大。
核对官方文档：`The graph's nodes must all reside on a single device` 只约束条件节点的 body graph（§4.2.4.2）和设备端 launch 的
graph（§4.2.6.1.1），普通 graph 可以跨设备（kernel/memcpy 节点各带 context、跨设备 event、对端驻留的分配 §4.2.5.6），
所以不能假设单设备，也不能用 `cuCtxGetDevice` 代替分配所在设备。最终实现：

1. 每个 exec 只记**一个驻留设备 + 字节数**（来自 alloc node 的 `poolProps.location.id`，即 CUDA 序号，与 `cuMemAlloc` 的设备同一编号空间，
   无漂移）。alloc node 跨了多个设备时标记"多设备、不检查"，进程内只告警一次——已知边界，退回 main 之前的行为：不报错不卡死，之后 NVML 计入超出部分。
2. 准入只检查这一张卡、只拿一把设备锁（与 `cuMemAlloc` 经 `prepare_memory_allocation` 的模式相同）。
   每次 upload/launch 查一次池预留（~10 ns）；稳态回放估算增长为 0，不拿锁；不带 alloc node 的 graph 只判一次设备号即返回。
3. `cuGraphAddMemAllocNode` 去掉捕获期记账分支（只检查不记账），删除 `capture_reg_has_graph`；捕获登记表保留（作废捕获的泄漏修复依赖它）。

曾实现并否决的"方案 B"（只在首次 launch/upload 检查，之后凭"已映射"标记跳过，hook `cuDeviceGraphMemTrim` 清标记；提交 805fb48）：
驱动会在物理显存不足时**自行回收**空闲的 graph 池（见下），没有任何可 hook 的通知，"已映射就跳过"会漏检；而它省下的只是每次 launch ~10 ns
（一次 graph launch 约 2 µs，约 0.5%）。所以撤掉，`cuDeviceGraphMemTrim` 恢复透传。

检查顺序保持"先限流、再检查、launch、放锁"：检查超限要持跨进程设备锁直到 launch 返回（别的进程分配时才能在 NVML 看到这次映射），
而 `rate_limiter` 可能睡眠。若把检查挪到限流前，要么持锁睡眠（同卡所有进程的分配被卡住整个限流时长），要么检查后放锁再睡
（睡眠期间别的进程可分走余量，launch 照样越限映射，即空窗 B 换了个位置）。限流之后的检查在稳态只是一次 ~10 ns 查询，挪位置不减少开销。

#### 新发现：驱动会在物理显存不足时自行回收空闲的 graph 池（不经 trim）

不加载本库的探针（`probe_pool`，RTX 2080 Ti）：graph launch 后池预留 3552 MiB、设备空闲 7104 MiB，再 `cuMemAlloc(7104 + 1776)` **成功**，
池预留随即变为 0；之后再 launch 该 graph 驱动重新映射（显存不够时返回 OOM，并残留 1760 MiB 的部分映射）。`cuMemAllocAsync` 同样超出时
不回收（返回 OOM）。即"池里的页一直保留到 trim"只在没有物理显存压力时成立。

端到端复现（`reclaim.sh`：本库 SESSION 记账，只统计 A 自己的进程；另一个不加载本库的进程 B 占满物理显存只留 600 MiB；限额 4096 MiB）：

| 步骤 | 方案 B（805fb48） | main | 最终实现 |
|---|---|---|---|
| A1 graph launch，池预留 | 1216 MiB | 1216 MiB | 1216 MiB |
| A2 物理显存紧张时 `cuMemAlloc(1200 MiB)` | 成功，驱动回收池 → 0 | 同左 | 同左 |
| A3 B 释放后 A 分配到限额 | 剩余 64 MiB | 剩余 64 MiB | 剩余 64 MiB |
| A4 再 launch 该 exec | **跳过检查，成功并重新映射 1216 MiB** | 返回 OOM | 返回 OOM |
| A 的实际占用 | **5248 MiB，越限 1152 MiB** | 4032 MiB | 4032 MiB |

触发条件是同卡其他租户把物理显存用满（或超卖）；单租户且限额 ≤ 物理显存时不会发生（物理显存先于限额耗尽）。

复现注意：裸机上 `/etc/vgpu-manager/config/vgpu.config` 存在时优先于环境变量；HOST 模式会把同卡所有进程（含 B）计入；
CGROUP 模式在裸机 session scope 下识别不到本进程（占用为 0），都不能用来做这类多租户实验，要用 SESSION 模式（`MANAGER_COMPATIBILITY_MODE=300`）
+ `/etc/vgpu-manager/config/pids.config`。

#### 测试数据（RTX 2080 Ti 11 GiB，驱动 595.84，CUDA 13.0 工具链，限额 4096 MiB）

- 静态检查：hook 一致性 PASS（604 项，hook 69 个，与 main 相同）、ABI 签名 PASS、session 路径 PASS、导出符号 PASS；
  结构体布局检查在 13.0 头文件下有 4 处已知差异（`cuda-subset.h` 对齐 13.4），与本改动无关。`make test-nogpu` 全部通过。
- `make test`：29 项全部通过（python 框架脚本因未装框架 SKIP）。
- `test_graph_mem_admission`（普通与 `_ptsz`）：[A]–[G] 通过，[H]（两卡）本机单卡 SKIP。
  [G]"trim 后再次 launch 要重新检查"：在方案 B 版本上把 trim hook 去掉做变异构建，[G] 失败（越限映射 1312 MiB），说明用例能抓到"trim 后不再检查"。
- `test_alloc_async_accounting`（普通与 `_ptsz`）[A]–[P] 全部通过，[F] 改为"加入捕获中 graph 的 alloc node 超限返回 OOM、限额内不记账"
  （账本 0→0→0 MiB）；`test_runtime_capture_accounting` [R1]–[R3] 通过。
- 开销：`cuDeviceGetGraphMemAttribute` 单次 9.8 ns（`cuCtxGetDevice` 12.7 ns），一次 graph launch 约 2 µs。
  `bench_launch`（20000 次 × 5 轮取最好，4 组，单位 µs/次；launch 入队受 GPU 队列影响，有波动）：

  | | 普通 graph | 带 1 MiB alloc+free 的 graph |
  |---|---|---|
  | 不加载本库 | 1.15–1.71 | 2.02–2.20 |
  | main 841a111 | 2.04–2.09 | 2.29–2.72 |
  | 本分支（最终实现） | 1.97–2.00 | 2.18–2.32 |

  本分支与 main 持平，差异在波动范围内（带 alloc node 的 graph 4 组里 3 组略快：少了 16 设备循环）；相对不加载本库多出的 ~0.3 µs 是 launch hook 既有的限流/gap 路径。

  内存检查本身的开销（`bench2`：每批 256 次 launch 只计入队耗时、批间同步不计时，避开 GPU 队列满的阻塞；7 轮×200 批取中位数，
  5 组交替运行；对照 `nocheck` 为同一构建只把 `graph_mem_admit` 调用换成直接成功；限额 4096 MiB 生效、无算力限额），单位 ns/次：

  | 组 | 不加载本库 plain / alloc | nocheck plain / alloc | 本分支 plain / alloc | 检查开销（alloc：本分支 − nocheck） |
  |---|---|---|---|---|
  | 1 | 1721 / 2068 | 1941 / 2149 | 1927 / 2205 | +56 |
  | 2 | 1711 / 2123 | 2024 / 2239 | 1941 / 2350 | +111 |
  | 3 | 1715 / 2018 | 2030 / 2304 | 1977 / 2352 | +48 |
  | 4 | 1701 / 1992 | 2026 / 2280 | 1961 / 2287 | +7 |
  | 5 | 1693 / 2036 | 1933 / 2180 | 1994 / 2139 | −41 |

  带 alloc node 的 graph：检查开销平均 +36 ns、中位 +48 ns（约 +1.6%），与单独测得的属性查询 9.8 ns 同量级，组间噪声约 ±60 ns；
  普通 graph 不走查询，本分支与 nocheck 差值在 −83…+61 ns 之间随机分布，即无开销。

  内存限额关闭时（`vgpu.config` / `CUDA_MEM_LIMIT` 均未开，启动日志 `Memory Limit : disabled`）：当前实现对带 alloc node 的 graph
  仍会先查一次池预留（~10 ns），增长为 0 才返回；首次映射时进 `prepare_memory_allocation`，那里看到限额关闭，不拿锁、不查 NVML。
  不带 alloc node 的 graph 判 `dev < 0` 即返回。变体 `flag`：在查询前先用 `get_device_flag(host_index, memory_limit)`（一次原子读）
  判断，限额关闭直接返回。`bench2` 5 组交替（alloc graph 中位数，ns/次）：

  | 限额 | nocheck | 当前实现 | flag 变体 |
  |---|---|---|---|
  | 关 | 2279（2109–2354） | 2304（2154–2332） | 2241（1783–2319） |
  | 开 4096 MiB | 2142（1679–2272） | 2187（1548–2298） | 2272（2099–2289） |

  端到端噪声（±100 ns 以上，个别离群值）远大于两者 ~10 ns 的确定差别，测不出区分；确定的差别只有"一次驱动属性查询（9.8 ns）"
  对"一次数组查表 + 一次原子读（~1–2 ns）"。限额开启时 flag 变体多一次设备号换算（`prepare_memory_allocation` 内还会再做一次），可忽略。

  采纳 flag 变体（先判 `memory_limit` 再查池预留）。采纳后复测：`make test` 29/29、准入与记账测试（普通与 `_ptsz`）全部通过，
  隐式回收复现仍拒绝 relaunch（A 占用 4032 MiB），限额关闭时 `bench2` 正常运行（plain 2015 / alloc 2245 ns）。

#### 多卡 graph：按实际用到的卡逐卡检查（2026-11-04）

graph 可以跨卡（编程指南：单设备约束只针对条件节点 body 与设备端 launch 的 graph；alloc node 用 `poolProps.location.id` 指定驻留卡，
`accessDescs` 可映射给其他卡，§4.2.5.6；graph 内存池按设备，`cuDeviceGraphMemTrim` / `cuDeviceGetGraphMemAttribute` 都以设备为参数）。
所以把"多卡就不检查"改为：

- walk 时只登记实际分配到的卡：`graph_mem_t { n; d[n] = {CUDA 序号, 字节数} }`，同卡合并、饱和累加，序号超出 `MAX_DEVICE_COUNT` 的忽略
  （与 `cuMemAlloc` 一致，这些卡本来就不受限）。缓存查询只拷贝前 n 项：无 alloc node 的 graph 拷 0 项，单卡 graph 拷 1 项，热路径不变。
- 准入：`n == 0` 直接返回；`n == 1` 走原单卡路径（超限检查通过时持这一把锁到 launch 返回）；`n > 1` 逐卡"加锁 → 检查 → 立即放锁"，
  任一卡超限即返回 OOM。**任何时刻最多持有一把设备锁**，不存在加锁顺序，不可能死锁。
- 判断用分配所在的卡，不用 `cuCtxGetDevice`：限流用的当前 context 设备与分配驻留卡可以不同（手工 graph 的 `location.id` 指向别的卡，
  或在另一张卡的 stream 上 launch），按当前卡判断会完全漏检。
- 曾考虑多卡时按 host index 升序同时持锁到 launch 返回（更严格）：同容器内进程可设不同 `CUDA_VISIBLE_DEVICES` 顺序，按 CUDA 序号加锁会
  交叉等待（设备锁 10 s 超时后无锁继续，不会永久卡死）；为彻底排除死锁，采用"用完立即释放"，代价是上面 §5 的窄竞态。

验证（RTX 2080 Ti 单卡）：`make test` 29/29；准入与记账测试（普通与 `_ptsz`）通过；隐式回收复现仍拒绝 relaunch（4032 MiB）。
[H] 改为断言"当前卡余量被占、另一张卡余量被占时 launch 都返回 OOM，释放后成功"，单卡机 SKIP，**待双卡机器验证**
（另需确认：不配 `accessDescs` 时能否在设备 0 的 context 里向设备 1 加 alloc node）。

### 6.6 双卡真机验证与 VMM 可见时机（2026-11-05，两张 Tesla V100-PCIE-16GB，无 NVLink）

驱动 550.127.05（CUDA 12.4）与升级后的 580.178.04（CUDA 13.0）各测一遍，工具链 12.4；问题 2 的 API 行为和最终回归另测了 550.54.15、570.133.07（CUDA 12.8）。
老驱动的切换方法：官方 CDN 对这台机器返回 403，从 Ubuntu 软件包池下载 `nvidia-kernel-source-*`、`libnvidia-compute-*`，`dpkg -x` 解包、`make modules` 编内核模块，`rmmod` 后 `insmod`，用户态库走 `LD_LIBRARY_PATH`；不动 apt，`modprobe nvidia` 即可回到 580。

**graph 跨卡（`probe_multi`，不加载本库，每卡 1 GiB）**：graph 确实可以跨卡，每张卡一个池，且不要求配 `accessDescs`。

| 场景 | 550 | 580 |
|---|---|---|
| M1 当前 ctx=d0，alloc node 只在 d1 | 成功，池 d1=1024，NVML d1 +1024 | 同左 |
| M2 alloc node 分别在 d0、d1 | 成功，两池各 1024；relaunch 不增长；trim 后归零 | 同左 |
| M3 同上加 `accessDescs` 互相映射 | `CUDA_ERROR_PEER_ACCESS_UNSUPPORTED`（`cuDeviceCanAccessPeer`=0） | 成功（`CanAccessPeer`=1） |
| M4 memset 节点各带 ctx0/ctx1 | 成功 | 成功 |
| M5 捕获：d0 与 d1 的 stream 经 event 接入同一捕获，各分配一次 | 成功，graph 含 loc=0、loc=1 两个 alloc node，launch 后两池各 1024 | 同左 |
| M6 当前 ctx=d1，launch 到 d0 的 stream，分配在 d0 | 成功，映射在 d0 | 同左 |

M6 是"准入不能用 `cuCtxGetDevice`"的实证。M5 说明跨卡 graph 不止手工构建一种来源。

**本库双卡**：`test_graph_mem_admission` [H] 在 550、580 上都通过：当前卡或另一张卡余量被占时 launch 返回 OOM，释放后成功（用例不需要 `accessDescs`）。

**VMM 显存何时对 NVML 可见（`probe_vmm`，1 GiB）**，550 与 580 结果相同：

| 步骤 | NVML 进程占用 |
|---|---|
| 基线 | 306 |
| `cuMemCreate` 返回时（未映射） | 1330（连续 3 次都是首个采样即可见，create 耗时 0.03 ms） |
| map / setaccess / 写入 | 1330 |
| 仍映射时 `cuMemRelease` | 1330 |
| `cuMemUnmap` | 306 |
| 先 unmap 不 release | 1330，release 后 306 |
| retain（返回同一 handle 值）后 release 一次、unmap | 1330，最后一次 release 后 306 |
| 同一 handle 映射两次：release、unmap 一次 | 1330，第二次 unmap 后 306 |
| 从未映射：release | 306 |

结论：`cuMemCreate` 检查完放锁**没有空窗**（物理显存在 create 返回时已被 NVML 计入）；NVML 严格遵循"引用与映射都没了才释放"，
所以我们不写账本的做法不会出现 HAMi-core #390 的提前扣账。新增 `test_vmm_accounting`（[A]–[E]）把这些固定成回归测试，限额 4096 MiB 下 550、580 都通过。

**隐式回收（6.5）在 V100 上同样成立**：580 上池 5280 MiB、空闲 10552 MiB 时 `cuMemAlloc(13191 MiB)` 成功且池归 0；`reclaim.sh` 端到端拒绝 relaunch，占用 4032 MiB。

#### 问题 1：被拒绝的 End 造成记账泄漏（与 HAMi-core #393 同类，已修复）

`probe_end`（不加载本库，550 与 580 相同）：

| 操作 | 返回 | 之后的捕获状态 |
|---|---|---|
| GLOBAL / THREAD_LOCAL 捕获，另一线程 `EndCapture` | `WRONG_THREAD`（908），graph=NULL | **捕获已终止**（status=0）；发起线程再 End 返回 `ILLEGAL_STATE`（401） |
| RELAXED 捕获，另一线程 `EndCapture` | SUCCESS | 正常结束，本库已正确释放 |
| 在接入的 stream 上 `EndCapture` | `UNMATCHED`（903） | 捕获被作废（status=2）；发起 stream 上 End 返回 INVALIDATED，本库已正确释放 |

第 3 节"其他失败（如全局模式下换线程结束）捕获仍在进行，不释放"的判断是**错的**。本库实测（`probe_leak`，限额 4096 MiB）：捕获内分配 3588 MiB，
另一线程 End 后余量视图仍只有 200 MiB、`cuMemAlloc(3588 MiB)` 返回 OOM；5 s 后、其他 stream 上再捕获、同一 stream 上再捕获都清不掉，只能等 context 销毁或进程退出。
main 841a111 同样如此。新增用例 [Q] 复现（账本 0 / 947 / 947 MiB），[R] 覆盖接入 stream 的情况（已通过）。

修复：`end_capture_and_discharge` 在 SUCCESS、INVALIDATED 之外，End 失败后问 `cuStreamIsCapturing`（任何时候都合法），stream 已不在捕获中就释放。
不枚举错误码，因为 `UNJOINED`（904，有分支未汇合）同样是拒绝加终止，只写 `WRONG_THREAD` 会漏。[Q] 账本 0 / 947 / 0，`probe_leak` 余量恢复到 3788 MiB。
另外 `cuStreamEndCapture(s, NULL)` 三个版本都返回 SUCCESS 并结束捕获，不是拒绝（[S]）。

HAMi-core #393 的其余内容在本库不适用：它在捕获和 alloc node 上长期持有记账，要到 graph 销毁才释放，所以"从未运行的 graph 销毁时要退账"；
本库捕获结束即退账、alloc node 不记账，不存在这类残留（[B]、[E]、[F]）。作废捕获的释放本库已有（[G]、[K]、[L]）。

#### 问题 2：异步分配按当前 context 查卡，查错卡（既有，已修复；`cuMemAllocFromPoolAsync` 的修法以 6.7 为准）

`cuMemAllocAsync`、`cuMemAllocFromPoolAsync` 的显存落在 **stream 所在的卡**（`probe_end` A/A2/A3：ctx=d0、stream 在 d1，NVML d1 +1024，捕获得到的 alloc node loc=1），
而 hook 用 `cuCtxGetDevice` 检查和记账。`probe_cross`（本库，每卡限额 4096 MiB，550、580 相同）：

| 场景 | 结果 |
|---|---|
| d1 只剩 512 MiB，ctx=d0，`cuMemAllocAsync(1 GiB, d1 的 stream)` | **成功，d1 越限** |
| 同上 `cuMemAllocFromPoolAsync`（池和 stream 都在 d1） | **成功，d1 越限** |
| d0 只剩 512 MiB、d1 空闲，ctx=d0，`cuMemAllocAsync(1 GiB, d1 的 stream)` | **误报 OOM** |

能否在捕获中问 stream 的设备（`probe_sctx`/`probe_sctx2`，ns 为单次耗时）：

| API | 550.54.15（CUDA 12.4） | 570.133.07（12.8）、580（13.0） |
|---|---|---|
| 不在捕获中 `cuStreamGetCtx` | 正常 | 正常 |
| 不在捕获中 `cuStreamGetDevice` | 符号不存在 | 正常（22 ns） |
| 捕获中 `cuStreamGetCtx` | UNSUPPORTED（900）**并作废捕获**（每个 API 用独立的新捕获验证，End 返回 901） | 成功，捕获不受影响（23 ns） |
| 捕获中 `cuCtxPushCurrent` + `cuCtxGetDevice` + `cuCtxPopCurrent` | 成功，捕获不受影响 | 成功，捕获不受影响（63 ns） |
| 捕获中 `cuStreamGetDevice` | 符号不存在 | UNSUPPORTED（900）**并作废捕获** |
| `cuStreamGetCaptureInfo` | 合法 | 合法 |

所以"捕获中先调用、返回 UNSUPPORTED 再回退"不可行：拿到错误时捕获已被作废，老驱动上每个捕获内的异步分配都会坏掉；新驱动上 `cuStreamGetDevice` 也一样。
查接入捕获的 stream 同样不行（550：同卡接入，对照 End=0，查询后 End=901）。符号表（`nm -D`）：535、550 有 `cuStreamGetCtx`，无 `cuStreamGetDevice`、`_v2`；570 三个都有。
12.6、12.7 的 Ubuntu 包只是过渡空壳，查不到，`cuStreamGetDevice` 确切引入版本在 12.5 到 12.8 之间，官方发行说明里没查到明确记载。设计不依赖这个版本号。

实现（`async_alloc_device`）：
- 查设备的顺序：`cuStreamGetDevice` → `cuStreamGetCtx` 加 push/GetDevice/pop → `cuCtxGetDevice`，按符号是否存在选，不看驱动版本。`cuStreamGetDevice(_ptsz)` 为此加入驱动函数表（透传，不是 hook），表从 604 项增到 606 项。
- 捕获中绝不问驱动：`BeginCapture` 的 6 个 hook 在真正开始捕获之前查好设备号，存进捕获登记表，捕获中读登记表。stream 已经在捕获中（比如已接入别的捕获）时也不问。
- 回退到当前 context 的情况（已知边界）：登记表满（同时超过 64 个捕获）；接入捕获的 stream。后者的缺口基本是空的：接入的 stream 在别的卡且当前 context 没切过去时，驱动本身让捕获失败（End 返回 904，三个版本相同，`probe_join`）；切过去时当前 context 正好是对的卡（M5）。
- 默认 per-thread stream 就是当前 context 的，不查询。

修复后 `probe_cross`：d1 满时 X2、X3 返回 OOM，d0 满 d1 空时 X5 成功。新增用例 [T]（需要两张卡，单卡机不运行、不计 SKIP）覆盖普通、pool 和捕获内三种路径，并断言捕获不被作废、记账落在 stream 的卡上。

**测试环境注意**：`run_tests_with_env.sh` 只把第一张卡的 UUID 写进配置，裸机双卡上 CUDA 能看到第二张卡，库报 FATAL `cuda device 1 cannot find the corresponding host device`，所有测试 rc=1。
要么加 `CUDA_VISIBLE_DEVICES=0`，要么把两张卡的 UUID 都写进 `NVIDIA_VISIBLE_DEVICES` 再直接跑 `run_all_tests.sh`。这次两种都跑了。

**全量测试**（最终实现；C 测试用 CUDA 12.4 工具链编译）：

| 驱动 | 单卡（`CUDA_VISIBLE_DEVICES=0`） | 双卡（两张卡都配限额） |
|---|---|---|
| 550.54.15（12.4） | 30/30（torch 需要 12.6 以上驱动，python 用例 SKIP） | 30/30 |
| 570.133.07（12.8） | 32/32（含 PyTorch） | 32/32（含 PyTorch） |
| 580.178.04（13.0） | 32/32（含 PyTorch） | 32/32（含 PyTorch） |

另外 hook 一致性（606 项，hook 69 个）、ABI 签名、session 路径、导出符号检查通过，`make test-nogpu` 通过；`reclaim.sh` 拒绝 relaunch，占用 4032 MiB。修复前 [Q] 失败（账本残留 947 MiB），X2、X3 越限、X5 误报。PyTorch 2.14.1+cu126（`limit_pytorch_graph.py`，`backend:cudaMallocAsync`，限额 4096 MiB），`--device 0` 与 `--device 1` 都通过：
T2 24 个 graph（临时张量合计 6144 MiB）捕获加回放无误报；T4 占掉余量时回放被拒（`AcceleratorError`），释放后回放成功。
注意：torch 的 cu130 版不带 V100（CC 7.0）的 kernel，报 `no kernel image is available`，V100 要用 cu126 版。

### 6.7 复查发现（2026-11-05，针对提交 5a7c302；驱动 580.178.04，两张 V100）

**缺陷（5a7c302 引入，已修复）：`cuMemAllocFromPoolAsync` 不该按 stream 查卡。** 上文"问题 2"对这个 API 的结论不完整。`cuda.h` 写明"The specified memory pool may be from a device different
than that of the specified hStream"，`probe_pool2`（不加载本库）证实显存落在**池所在的卡**，与 stream、当前 context 都无关；捕获中得到的 alloc node 也是池的 location：

| 池 | stream | 当前 ctx | NVML 增长 | main 查的卡 | 5a7c302 查的卡 |
|---|---|---|---|---|---|
| d0 | d0 | d0 | d0 +1024 | d0 对 | d0 对 |
| d1 | d1 | d0 | d1 +1024 | d0 错 | d1 对 |
| d1 | d0 | d0 | d1 +1024 | d0 错 | d0 错 |
| d0 | d1 | d1 | d0 +1024 | d1 错 | d1 错 |
| d0 | d1 | d0 | 同上推断 d0 | d0 对 | **d1 错（回归）** |

`cuMemAllocAsync` 不受影响（落在 stream 的卡，见上文）。没有查询池所在设备的 API：`cuMemPoolGetAccess` 对所属卡和被授权的对端都返回 3（READWRITE），不能区分（`probe_edge`）。

修复：在池句柄的来源处记下它的设备。hook `cuMemPoolCreate`（device 类型的 location）、`cuDeviceGetDefaultMemPool`、`cuDeviceGetMemPool`，记入 64 槽的表，`cuMemPoolDestroy` 删除，fork 子进程清空并重新初始化锁。
`cuMemAllocFromPoolAsync` 查这张表，捕获中也不需要问驱动。查不到（导入的池、host 位置的池、表满）回退到当前 context，即 main 的行为。

**既有的窄残留（main 上同样存在）：**

| 场景（`probe_edge`，本库，限额 4096 MiB） | 结果 | 处理 |
|---|---|---|
| 捕获中 `cuStreamDestroy`（驱动返回 SUCCESS） | 记账留到 context 销毁或进程退出（free 2764） | 已修：hook `cuStreamDestroy(_v2)`，只针对登记表里的发起 stream；接入的 stream 销毁时捕获还在，不释放 |
| 当前 ctx=d0，捕获在 d1 的 stream 上并分配 1 GiB，然后 `cuDevicePrimaryCtxReset(d1)` | 记账留在 d1（free 2764），重新 retain 后仍在。记录的 ctx 是当前 context（c0），按 c1 清扫不到 | 不修，已知边界：等 c0 销毁或进程退出 |

**核实后没有问题的点：**
- `CU_STREAM_LEGACY`、`CU_STREAM_PER_THREAD`：`cuStreamGetDevice` 返回当前 context 的设备（ctx=d1 时都是 1），`cuStreamGetCtx(LEGACY)` 成功。
- `gap_begin` 在持设备锁时调用，但用 `trylock`，不会阻塞。
- 函数表未加载时 `fn_ptr` 为空：`stream_is_capturing`、`stream_device` 都判空，回退到 `cuCtxGetDevice`。
- 任何时刻最多一把设备锁；`capture_reg` 的互斥锁不跨驱动调用。
- fork：登记表（含新字段）被 `memset` 清空、锁重新初始化；graph 成本缓存同样。
- `make test-sanitize`（ASan+UBSan，无 GPU）20 项通过。注意 `VGPU_SANITIZE` 不作用于 `libvgpu-control.so` 本身（6.4），这项不覆盖 hook 代码。

捕获中 `cuMemPoolGetAttribute`、`cuMemPoolGetAccess` 在 580 上合法，捕获不受影响；老驱动未测。

**修复后的测试**：新增 [U]（捕获中销毁 stream）、[V]（池和 stream 不在同一张卡的组合，含默认池、当前池、捕获内）、[W]（80 个池超过表容量，销毁后可复用）；[T] 只留 `cuMemAllocAsync`。
同一批用例在 5a7c302 上失败 9 处，说明它们能抓到这两个问题。

| 驱动 | 单卡 | 双卡 |
|---|---|---|
| 550.54.15（12.4） | 30/30（torch 需要 12.6 以上驱动，python 用例 SKIP） | 30/30 |
| 570.133.07（12.8） | 32/32（含 PyTorch） | 32/32（含 PyTorch） |
| 580.178.04（13.0） | 32/32（含 PyTorch） | 32/32（含 PyTorch） |

hook 一致性（606 项，hook 75 个，比 main 多 6 个：4 个池相关、2 个 `cuStreamDestroy`）、ABI 签名、session 路径、导出符号通过，`make test-nogpu` 20 项通过。
`make cppcheck` 在这台机器（cppcheck 2.7）上报 2 处 `uninitvar`（`walk_graph_cost` 的 `type`、`loader.c` 的 `device_count`），main 上同样有且位置对应，不是这次引入的；CI 用的版本没有核对。
host 位置的池未实测，走回退。

### 6.8 槽位容量分析（2026-11-05，提交 a2538e2 上的数据；V100，驱动 580.178.04。改造见 6.9）

三张表都是固定大小、循环有界，写满**不会内存越界**，后果是功能退化：

| 表 | 占用方 | 写满后 |
|---|---|---|
| `GRAPH_COST_CACHE_SIZE`=256 | 每个有 kernel 或 alloc node 的存活 exec 一项 | 新 exec 不限流（tokens=1）、不做显存准入，只告警一次 |
| `CAPTURE_REG_SLOTS`=64 | 每个进行中的捕获一项 | 该捕获被作废时记账留到 context 销毁；捕获内异步分配按当前 context 查卡 |
| `POOL_DEV_SLOTS`=64 | 每个已知的内存池一项 | 该池回退到当前 context 查卡 |

**实测 `probe_cache`（限额 4096 MiB，1 GiB 的 graph，余量 512 MiB，launch）：**

| 存活 graph 数 | 结果 |
|---|---|
| 200、256 | 返回 OOM（正确） |
| 257、300 | **返回成功，越限映射**（告警 `graph cost cache full`） |

**缺陷：context 销毁不回收成本缓存槽位。** 缓存项只在 `cuGraphExecDestroy` 成功时释放，而 context 销毁时驱动直接回收 exec，应用不会再调用它。
循环"建 context、建 exec、销毁 context"：100 次后准入正常；300 次后没有任何存活 graph，表却已满，launch 同样越限。陈旧项本身无害（同地址的新 exec 会覆盖或清除），但占着槽位。

**线性扫描的开销**（`bench2` 式分批计时，中位数，ns/次；组间噪声约 ±100）：

| 表大小 / 存活数 | 命中第一项 | 命中最后一项 | 未命中（全表扫描） |
|---|---|---|---|
| 256 / 16 | 699 | 686 | 1740 |
| 256 / 64 | 674 | 733 | 1698 |
| 256 / 128 | 703 | 815 | 1581 |
| 256 / 256 | 673 | 847 | 1751 |
| 4096 / 0（变体，只改宏） | - | - | 3404（256 表同条件 1541） |

末项比首项多约 170 ns；只把宏改成 4096，**每个不进缓存的 graph 的每次 launch 多约 1.9 µs**，launch 本身才约 1.5 µs。所以不能只调大宏，要换成 O(1) 查找。缓存项现在约 280 字节，主要是 16 项的设备列表。

**实际用量：**
- vLLM 默认 `FULL_AND_PIECEWISE`：每个 piecewise 子模块（约每层一个）、每个 capture size 各捕获一个 graph，再加 full 模式的 decode graph。按源码推算上限：子模块数 × size 数 + decode size 数；
  默认 size 列表 `[1,2,4] + range(8,256,8) + range(256,513,16)` 共 51 项，32 层模型约 33×51+51 ≈ 1700，LoRA 还可能翻倍。子模块确切数量和分发键未逐行核实，是上限估算，未跑 vLLM 实测。
- 捕获是一个接一个进行的：PyTorch、vLLM 同时进行的捕获数约等于线程数。[N] 已验证同时 80 个捕获（超过 64）记账全部释放。

**驱动自身的限制**（`probe_many`）：每 graph 一个 2 MiB alloc node，第 1011 个 `cuGraphAddMemAllocNode` 返回 OOM，不加载本库时相同（free 15832 MiB），不是本库造成的，原因未查。

### 6.9 三张表改成可增长哈希表（2026-11-05）

`include/slot_table.h`：纯头文件、零配置静态初始化（库禁止 constructor，同 `vmem_table.h`），三张表共用。开放寻址 + 线性探测 + Fibonacci 哈希；负载超过 70% 翻倍；删除用向后移位，不留墓碑；
内存不足或到上限时继续用现有大小，满了才拒绝写入。fork 子进程放弃旧表（不读、不写、不释放）：别的线程可能正在扩容，继承的状态不可信；每代 fork 泄漏一份副本，换来不碰写时复制页。

| 表 | 初始槽数 | 上限 | 表项 |
|---|---|---|---|
| graph 成本（原 `GRAPH_COST_CACHE_SIZE`） | 4096 | 1 << 20 | 单卡信息内联，约 72 字节（原约 280）；跨卡 graph 的设备列表单独分配 |
| 捕获登记（原 `CAPTURE_REG_SLOTS`） | 64 | 1 << 16 | 键是 stream，per-thread 默认 stream 再加线程；NULL 映射成对应的特殊句柄 |
| 池（原 `POOL_DEV_SLOTS`） | 64 | 1 << 16 | 池 → 设备 |

回收 bug 的修复：成本表项记录 instantiate 时的当前 context，`cuCtxDestroy`、`cuDevicePrimaryCtxReset`、`cuDevicePrimaryCtxRelease`（最后一个引用）时一起清扫。

**已完成的验证：**
- `test_slot_table`（无 GPU，新增）：增长、key2、随机操作对比模型、高负载下的 `retire_if`、到上限和内存不足、句柄分散、abandon、8 线程。ASan+UBSan 通过。
  改坏 5 处（删除的移位条件、删除不清格、`retire_if` 不重看当前格、不按 70% 扩容、不留空格）全部能抓到；其中 `retire_if` 那处最初抓不到（等差句柄不冲突），补了高负载随机句柄的用例。
  随机对齐句柄 2800 个放进 4096 槽，最长探测 40。
- 静态检查：hook 一致性（606 项，hook 75 个）、ABI 签名、session 路径、导出符号通过；`make test-nogpu` 21 项通过；`make test-sanitize` 21 项通过；cppcheck 仍是 6.7 的 2 处。
- 用例有效性（驱动 580）：新增的 [I]（600 个存活 graph）、[J]（300 次 context 循环）在旧提交 a2538e2 上都失败（graph 未被检查）。
- launch 开销（`probe_cache`，驱动 580，3 组，ns/次）：

  | 存活 graph | a2538e2 未命中 / 首项 / 末项 | 本次 未命中 / 首项 / 末项 |
  |---|---|---|
  | 0 | 1690–1760 / - / - | 1570–1593 / - / - |
  | 256 | 1774–1822 / 671–705 / 845–878 | 1621–1664 / 689–703 / 693–721 |
  | 900 | 1696–1764 / 685–710 / 813–868 | 1579–1626 / 676–694 / 676–693 |

- 真实 kernel（`probe_kern`，驱动 580，`CUDA_CORE_LIMIT=10`，6000 个存活 graph，一边 instantiate 一边另一线程并发 launch，单次运行）：

  | | 第一个 graph | 第 6000 个 graph |
  |---|---|---|
  | a2538e2 | 4373 次/s | **32339 次/s（未限流）** |
  | 本次 | 12615 次/s | 13491 次/s（与第一个一致） |

  两次运行都没有崩溃，随后 fork 子进程正常退出、父进程继续 launch。"第一个 graph"的差距（4373 对 12615）的原因见下面的重复测量。

**全量 GPU 回归（提交 0286792，第一台测试机中途回收，在另一台同配置的双 V100 上跑完）：**

| 驱动 | 单卡 | 双卡 | 单独跑（两张卡可见） |
|---|---|---|---|
| 550.127.05（12.4） | 30/30（未装 torch，python 用例 SKIP） | 30/30 | 全部 rc=0，0 处 FAIL |
| 570.133.07（12.8） | 32/32（含 PyTorch） | 32/32（含 PyTorch） | 同上 |
| 580.178.04（13.0） | 32/32（含 PyTorch） | 32/32（含 PyTorch） | 同上 |

"单独跑"指 `test_graph_mem_admission(_ptsz)`、`test_alloc_async_accounting(_ptsz)`、`test_vmm_accounting`，含 [H]、[I]、[J]、[N]（80 个捕获，账本 0 -> 1894 -> 0）、[Q]、[V]、[W]（80 个池）。
三个驱动上跨卡 X2、X3 返回 OOM、X5 成功；`probe_leak` 跨线程 End 后余量恢复；`reclaim.sh` 拒绝 relaunch，占用 4032 MiB。静态检查和 `make test-nogpu`（21 项）同样通过。C 测试用 CUDA 12.4 工具链、PyTorch 2.14.1+cu126。

**`probe_kern` 重复测量**（`CUDA_CORE_LIMIT=10`，6000 个存活 graph，次/s；探针改成"首、末、首、末"的顺序，每驱动每版本多次）：

| 驱动 | 版本 | 首 | 末 | 首 | 末 |
|---|---|---|---|---|---|
| 550.127 | a2538e2 | 12677 | 32252 | 4985 | 32735 |
| 550.127 | 本次 | 12959 | 12683 | 12703 | 12881 |
| 570.133 | a2538e2 | 12928 | 31187 | 5010 | 33122 |
| 570.133 | 本次 | 12849 | 12408 | 12403 | 12399 |
| 580.178 | a2538e2 | 12799 | 27832 | 5568 | 27547 |
| 580.178 | 本次 | 12939 | 12739 | 12735 | 12738 |
| 不加载本库（580） | | 129582 | 130563 | 129747 | 130599 |

上面单次运行里"第一个 graph"的差距（4373 对 12615）查清了：a2538e2 上第一个 graph 首次测量同样约 12700，掉到 4000～5000 是在第 6000 个 graph 之后，因为后者没被计费、超发了算力，共享的令牌桶让下一个有计费的 graph 还账。
本次所有 graph 都稳定在约 12500 次/s，与首个 graph 一致，不影响限流精度。a2538e2 上未计费的 graph 比本次快约 2.5 倍，即修复前的限流绕过幅度；不限流是 10 倍。

**仍未做的：** 没有实际跑 vLLM（`cu130` 以上的 torch 不带 V100 的 kernel，vLLM 对 V100 的支持也没确认），graph 数量仍是按源码推算的上限。没有在 595 驱动上跑（V100 不适用）。

### 6.10 长时间运行的回收、内存安全与遗留项（2026-11-05，双 V100）

**三张表会不会无休止增长。** 用带统计的变体（进程退出时打印容量和项数）把每条回收路径单独循环：

| 路径（`probe_churn`，每种一个进程） | 次数 | 修复前 | 修复后 |
|---|---|---|---|
| exec 创建 + 销毁 | 3 万 | cost 容量 4096，项数 0 | 同左 |
| 跨卡 exec（设备列表单独分配） | 5000 | cost 4096 / 0 | 同左 |
| context 销毁（当前、非当前、带跨卡 exec） | 100–150 | 0 项 | 同左 |
| primary reset、release 最后一个引用 | 60 | 0 项 | 同左 |
| 捕获 + End | 20 万 | reg 容量 64，项数 0 | 同左 |
| 捕获被作废、跨线程 End、捕获中销毁 stream | 3000–1 万 | reg 64 / 0 | 同左 |
| 捕获中销毁 context | 150 | reg 64 / 0 | 同左 |
| **捕获在 X 的 stream 上、当前 context 是 Y，销毁 X** | 150 | **reg 容量 256，项数 150，记账残留** | reg 64 / 0，记账释放 |
| **线程带着打开的捕获退出** | 1 万 | 项数 1（线程 id 复用），但**被替换的旧 graph 记账再也退不掉** | 项数 1，旧记账在替换时释放 |
| 池创建 + 销毁 | 2 万 | pool 容量 64，项数 0 | 同左 |
| 反复取默认池、当前池 | 20 万 | pool 64 / 1 | 同左 |

修复：登记表记下 stream 自己的 context（`BeginCapture` 之前读），任一 context 销毁都清掉记录并按 graph 退记账；同一键被新捕获替换时退掉旧 graph 的记账。

有两条路径项数会涨，核实后是对的，项数等于应用真实持有的数量：
- 建池不销毁、然后 reset 设备（60 项）：池在 reset 后仍有效，`cuMemPoolDestroy` 返回 0。
- graph 建在 X、当前 context 为 Y 时 instantiate，然后销毁 X（150 项）：exec 归属 Y，X 销毁后 exec 仍能 launch 和销毁（`probe_ownr`）。

表只增不缩，容量上限是历史峰值的约 2 倍：表项小（成本 72 字节，其余约 48），不值得为缩容增加复杂度。RSS 在高频循环下不涨（exec 3 万次 154656 → 155424 kB）；涉及 context 或作废捕获的路径多约 15～30 MB，是驱动自身的，是否随循环次数线性增长没有单独测量。

**内存安全。** 之前 `VGPU_SANITIZE` 不覆盖 `libvgpu-control.so`，这次用测试专用构建（`-fsanitize=address,undefined` 作用于 hook 代码，导出表去掉 `dlsym`，`protect_shadow_gap=0`）在真机跑：
`test_graph_mem_admission(_ptsz)`、`test_alloc_async_accounting(_ptsz)`、`test_vmm_accounting`、7 种循环全部 0 个 ASan、0 个 UBSan 报告。runtime（`.cu`）测试因不导出 `dlsym` 不经过本库，不在覆盖内。

**遗留项：**

| 项 | 结果 |
|---|---|
| `cuGraphLaunch` 限流按当前 context 查卡 | **真 bug，已修**。`CUDA_CORE_LIMIT_0=10`，d0 stream 上的 graph：当前 context 切到 d1 时从约 15500 涨到 110820 次/s；修复后 12715、13318、12508。普通 kernel 不受影响，驱动直接返回 `invalid resource handle`。成本表项记下 instantiate 时的设备（`cuCtxGetDevice` 仍保留，见 6.12） |
| 捕获 stream 的 context 被销毁时的记账残留 | 已修（上表） |
| `run_tests_with_env.sh` 裸机双卡只配第一张 | 已改成配上全部 GPU；双卡上标准 `make test` 30/30，单卡机行为不变（只有一个 UUID） |
| 13.x 头文件 | 用 CUDA 13.4 的 `cuda.h`：结构体布局、ABI 签名检查通过；`test_graph_mem_admission`、`test_alloc_async_accounting`、`test_vmm_accounting`（含 `_ptsz`）编译通过，未运行 |
| cppcheck | 2.7 版只有 2 处 `uninitvar`（main 上同样有）；CI 用 ubuntu-24.04 自带版本，本次未核对 |

已知边界：kernel 节点跨卡的 graph 只计到 instantiate 时的卡；不在成本表里的 exec（没有 kernel）仍按当前 context。

**PyTorch 大量 graph**（`torch_many.py`，真实 `torch.cuda.CUDAGraph`，模拟 vLLM piecewise 的存活数量，驱动 580）：

| 分配器 | graph 数 | 限额 | 结果 |
|---|---|---|---|
| 默认 | 1700 | 8192 MiB | 存活、回放、释放，再捕获一遍，退出时 cost 容量 4096、项数 0 |
| 默认 | 5000 | 15500 MiB | 同上，容量自动扩到 8192，项数 0 |
| 默认 | 5000 | 8192 MiB | 第 3691 个 OOM，不加载本库能过。每个 graph 约占 2.2 MiB 显存，算下来正好撞限额，是限额在正常工作 |
| `cudaMallocAsync` | 1700 | 不加载本库 | 第 1010 个失败，即 6.8 的驱动 alloc node 上限，与本库无关 |

捕获 + 回放 + 释放循环 3000 次：cost 容量 4096、项数 0。按上面的显存占用，1700 个 graph 约 3.7 GiB，vLLM 实际用量要结合它的模型层数看，这里没有跑 vLLM。

**fork 压力**（`probe_fork`）：4 个线程持续改动三张表（含 800 个 graph 的增减），主线程反复 fork，每个子进程走一遍 hook 再 fork 一层：60 次 0 挂死 0 错误；ASan 构建下 25 次 0 报告。

**回归**（提交 7b72dd0 / d40a89b，两者只差 cppcheck 写法）：

| 驱动 | 单卡 | 双卡 |
|---|---|---|
| 550.54.15（12.4） | 30/30 | 30/30，单独跑的准入、记账（含 [X]、[Y]）全部通过 |
| 580.178.04（13.0） | 未跑完（节点到期前优先其他项） | 32/32（含 PyTorch），标准 `make test` 30/30 |
| 570.133.07（12.8） | 这两个提交未跑；上一提交 0286792 为 32/32 | 同左 |

静态检查、`make test-nogpu`（21 项）、`make test-sanitize`（21 项）通过；跨卡 X2、X3 返回 OOM、X5 成功；`reclaim.sh`（550.54）拒绝 relaunch，占用 4032 MiB；限流速率见上。
探针修正：`probe_fork` 最初在子进程传伪造句柄 `0x4321`，段错误在驱动内部，属于非法调用，已改用真实句柄。

### 6.11 探针入库与 `VGPU_SANITIZE`（2026-11-05，无 GPU 环境，未在真机运行）

**探针**：`library/test/probes/`，`make test-probes` 运行，`run_all_tests.sh` 不跑；用法和判定标准见其 `README.md`。上文提到的探针名与入库版本的对应：

| 上文 | 入库 | 差别 |
|---|---|---|
| `probe_churn` | `probe_churn.c` | 模式重命名，期望值写在 `run_probes.sh` 里并断言 |
| `probe_fork` | `probe_fork.c` | |
| `reclaim.sh` + `reclaim.c` | `probe_reclaim.c` + `run_probes.sh` | 自带断言，驱动没回收时跳过 |
| `probe_sctx3` | `probe_capture_apis.c` | 新驱动上要重跑：捕获中不问驱动的规则依赖它 |
| `probe_kern` | `probe_graph_throttle.cu` | |
| `probe_rate` | `probe_launch_device.cu` | |
| `torch_many.py` | `torch_many_graphs.py` | |

其余（`probe_multi`、`probe_vmm`、`probe_end`、`probe_join`、`probe_pool2`、`probe_cross`、`probe_leak`、`probe_cache`、`bench2` 等）一次性的驱动事实探针或已被 [H]、[Q]、[T]、[V] 等用例覆盖的，没有入库。

表统计不再靠临时变体：`check_no_constructors.sh` 禁止 destructor，改由现有退出处理打一行 VERBOSE 日志（`table stats: ...`，`LOGGER_LEVEL=4` 可见），不加载调试构建也能查。

入库时为了可读重写过，**重写后的版本没有上 GPU 跑过**，只验证了编译（C 探针用 CUDA 13.4 头文件；`.cu` 探针本机没有 nvcc，未编译）。逻辑和跑过的版本相同，第一次 `make test-probes` 时注意区分探针自身的问题。写的过程中查出一处：`cuCtxCreate` 在 13.x 头文件下是 `_v4` 的 4 参数形式，已改用 `CUCTX_CREATE`。

**`VGPU_SANITIZE`**：
- 原来 `add_compile_options` 在 `add_library(vgpu-control)` 之后，`.so` 根本没被插桩，`make test-sanitize` 只覆盖无 GPU 测试自己的代码。挪到目标定义之前。
- sanitize 构建的 `.so` 不导出 `dlsym`：ASan 启动时调 `dlsym`，导出的话会进到被插桩的 hook，此时 shadow 还没建好就崩了（6.4 的现象）。代价是经 `dlsym` 找驱动的代码（CUDA runtime 等）绕过本库，所以只用于测试。
- 新增 `make test-gpu-sanitize`（`test/run_gpu_sanitize.sh`）：测试程序不插桩，只有库插桩，预加载 ASan 运行时，跑 5 个直接调驱动 API 的 GPU 测试。方法和 6.10 手工构建的一样，但这个入口本身还没在 GPU 上跑过。

cppcheck：CI 用的 2.13（ubuntu-24.04）在全部代码上没有报告；6.9、6.10 记的 2 处 `uninitvar` 只出现在 2.7 上，是旧版本的误报。

### 6.12 合并前的独立审查（2026-11-05，无 GPU，只验证了构建和无 GPU 测试）

对整个分支做了一次独立审查，下面都已修复。**这些修复没有上过 GPU**，上面的真机数据都来自修复之前的提交（到 d40a89b 为止）。

| 问题 | 后果 | 修复 |
|---|---|---|
| launch 改用 exec 的设备后，当前 context 在别的卡时 `gap_events_ensure` 仍用当前 context 建事件，事件却按 exec 的设备索引，而且每卡只建一次 | 该卡之后每次 `cuEventRecord` 跨 context 失败，占空比 gap 被静默关掉，只剩令牌桶（读代码推断） | 当前 context 不是 exec 的卡时这次 launch 不走 gap。`cuCtxGetDevice` 因此保留，开销与 main 相同 |
| `cuGraphExecUpdate` 走 `graph_cost_remember` 时覆盖了表项的 context 和设备 | 在别的 context 下 update 后，令牌扣错卡，context 清扫也按错的 context | 更新时保留原值，新 exec 才写入 |
| 池来源漏了 `cuMemGetDefaultMemPool`、`cuMemGetMemPool` | 经它们拿到别的卡的池，查卡回退到当前 context，正是 6.7 要堵的洞 | 补 hook，函数表 608 项、hook 77 个 |
| 每个 context 有自己的 per-thread stream，登记表的键只有线程 | 同一线程在两个 context 上各开一个捕获时，第二个把第一个判为已结束并退账（只会少计） | 键加上当前 context |
| 按 begin 时的当前 context 清扫 | 销毁 X，而捕获在 Y 的 stream 上：记录被提前清掉 | 优先按 stream 的 context，未知时才用当前 context |
| `cuStreamGetDevice` 在别的 stream 上有 GLOBAL 捕获时是否安全，没有数据 | 可能把应用的捕获弄坏（`cuStreamGetCtx` 已实测安全） | 进程内有捕获时走 `cuStreamGetCtx` + push/pop，探针增加这一项，待上机确认后可放开 |
| `log_graph_table_stats()` 只声明、没有调用（改退出处理的替换没匹配上） | `make test-probes` 必然失败 | 补上调用 |
| `make test-sanitize` 的断言用 `grep -q`，配 `pipefail` 在 `nm` 收到 SIGPIPE 时误判 | CI 随机变红 | 改 `grep -c` |
| `probe_reclaim` 等待没有上限 | 对方进程死掉时 `run_probes.sh` 永远挂住 | 150 s 超时退出 |
| [J]、[W]、[Y] 断言不到声称的内容 | [J] 在可增长的表上看不出记录泄漏；[W] 丢记录时回退结果相同；[Y] 没记账也算过 | [J] 改名说明它测什么（泄漏靠 `probe_churn`）；[W] 增加另一张卡上的池；[Y] 检查返回值并断言确实记账 |
| sanitize 导出表未声明配置依赖、脚本未处理 `nvidia-smi` 失败 | 改导出表不重新生成；错误信息被当成 GPU 列表 | `CMAKE_CONFIGURE_DEPENDS`；检查退出码 |

仍是已知边界：销毁 begin 时的当前 context 会清掉记在它名下的记账，即使捕获在别的 context 的 stream 上还在进行（只会少计）；host 位置的池和导入的池按当前 context 查卡。

审查里没有发现问题的部分：`slot_table.h`（另有 2 万轮 `retire_if` 模糊测试）、加锁和锁顺序、设备锁在所有返回路径的释放、fork 重置、`mem_more` 的所有权。

### 6.13 双 RTX 5090 全量验证与补测（2026-11-05，两张 RTX 5090 32 GiB，无 NVLink，驱动 595.71.05，CUDA 13.2 工具链，PyTorch 2.14.1+cu130）

这是 6.12 的修复第一次上 GPU。先按审查里没覆盖到的项补了用例和探针，再跑全量。13.2 的头文件比 `cuda-subset.h`（13.4）旧，布局检查失败属预期，所以这台机器用 `-DVGPU_RUN_HOOK_CHECKS=OFF`；本地用 13.4 头文件跑了 `make check`。

#### 这轮改的两处库代码

| 问题 | 修法 | 依据 |
|---|---|---|
| `current != device` 的 graph launch 跳过 `gap_begin()`，也就不更新 `last_launch_ns`（评审指出）。下一次本设备 launch 被当成刚结束空闲，多走一次 GAP 路径，多一次同步和占空比 sleep。偏严、一次性，但不对 | `graph_gap_begin()`：跨设备 launch 只打活动戳，仍走令牌桶 | `probe_launch_device`，见下 |
| `stream_device()` 优先用 `cuStreamGetDevice`，有捕获时走 `cuStreamGetCtx`，多一条分支和一个"别的流有 GLOBAL 捕获时是否安全"的未知项 | **按"优先沿用旧驱动的处理方式"**：一律走 `cuStreamGetCtx` + push + `cuCtxGetDevice` + pop，它在 550/570/580/595 上都实测可用；只有它失败才回退 `cuStreamGetDevice`。删掉 `other_capture` 参数和 `capture_reg_any()` | `probe_capture_apis`，见下 |

#### 补的用例（缺口 → 用例）

| 缺口 | 用例 | 595 上的结果 |
|---|---|---|
| 捕获进行中对另一个流做异步分配（同卡、跨卡、捕获在另一张卡） | `test_alloc_async_accounting` [Z] | 捕获都正常结束，账本归零 |
| per-thread stream 在同一线程的两个 context 上各开一个捕获 | [AA] | 结束第二个或销毁其 context：96 → 64 → 0 MiB，互不影响 |
| begin 时的当前 context 先销毁，stream 的 context 还在 | [AB]，`probe_churn capture_begin_ctx_destroyed` | 捕获继续有效，End 成功，账本归零（没有重复退账），表 count=0 |
| `cuMemGetDefaultMemPool`、`cuMemGetMemPool` 按位置取别的卡的池 | [V]（`dlsym` 取符号，旧驱动没有则跳过；先于 `cuDevice*` 取池，否则同一句柄已被登记，测不到） | 该卡满时都返回 OOM |
| `cuGraphExecUpdate` 在别的 context 下更新后，记录仍归原 context | `test_graph_mem_admission` [K]，`probe_churn exec_update` | 那个 context 销毁后 launch 仍被拦截，表 count=0 |
| update 后 launch 仍扣原设备 | `probe_launch_device` | 见下 |
| 第一次 launch 就是跨设备时 GAP 事件不进错 context；跨设备 launch 算活动 | `probe_launch_device`（改成当前设备 1 先 launch） | 见下 |
| 库有没有改变捕获能承受的操作 | `run_probes.sh`：`probe_capture_apis` 裸跑和挂库跑，输出做 diff | 完全一致 |

`probe_capture_apis` 不再要求两张卡，单卡时用第二个 context 代替。

#### `probe_capture_apis`（595，裸跑和挂库输出相同；当前 context 与被捕获 stream 不同）

| 操作（GLOBAL 捕获中） | 返回 | End |
|---|---|---|
| 无 | 0 | 0 |
| `cuStreamGetCtx`（捕获中的流） | 0 | 0 |
| `cuStreamGetDevice`（捕获中的流） | 900 | **901，捕获被破坏** |
| `cuStreamGetCtx`（另一个空闲流） | 0 | 0 |
| `cuStreamGetDevice`（另一个空闲流） | 0 | 0（只有 595 的数据，库只把它当回退） |
| push + `cuCtxGetDevice` + pop | 0 | 0 |
| `cuCtxGetDevice` | 0 | 0 |
| `cuMemAllocAsync`（另一个空闲流） | 900 | 901：驱动的 GLOBAL 语义，裸跑相同，不是库造成的 |
| `cuMemAllocAsync`（捕获中的流） | 0 | 0 |

#### `probe_launch_device`（kernel 约 22 ms，设备 0 限 10%、设备 1 限 100%；稳定性测 3 轮）

| 指标 | 限 10/100 | 对照 100/100 |
|---|---|---|
| 空闲后 launch 调用耗时 | 222 ms（22 ms GPU + 200 ms 占空比，GAP 事件没被污染） | 0.007 ms |
| 紧跟跨设备 launch 的 launch 调用耗时 | 0.003 ms（取多轮最快；个别轮碰到令牌桶 sleep，为 60 ms） | 0.003 ms |
| 当前设备 0 / 1 / 0，launches/s | 4.6 / 4.6 / 4.6 | 44.3 / 44.1 / 43.9 |
| 设备 1 当前下 update 后，launches/s | 4.6 | 43.8 |

这个探针改了三次才可靠，记下来免得再踩：空 kernel 和 memset 在 5090 上压不出利用率，launch 速率反映不出限额（memset 图的 launch 调用本身就 25 ms）；kernel 大小的校准不能放在受限设备上（`rate_limiter` 的 sleep 落在墙钟和事件计时里，会选出过小的 n）；校准前要用相同网格预热一次，否则首次的模块加载和资源分配也会选出过小的 n。

#### 变异验证（故意改坏库，确认用例变红）

| 变异 | 结果 |
|---|---|
| M1 跨设备 launch 不打活动戳 | `probe_launch_device` 失败：紧跟的 launch 222 ms |
| M2 跨设备 launch 也进 `gap_begin` | `probe_launch_device` 失败：空闲后只有 0.59 ms，GAP 事件进了错的 context，占空比永久失效（证实 6.12 那条是真问题） |
| M3 update 覆盖记录的 context | [K] 失败 |
| M4 per-thread 键不含 context | [AA] 失败（期望 96/64/0） |
| M5 两个按位置取池的 hook 都不登记 | [V] 失败（期望 OOM，实际成功） |
| 只去掉其中一个 | 不变红：两个 API 这里返回同一句柄，互相掩盖。第一版用例在分配前调了 `cuDevice*` 取池，连都去掉也不变红，已调整顺序 |

没有做变异的：[Z]。它要防的是"对捕获中的流发查询"，而 595 上 `cuStreamGetCtx` 对捕获中的流是安全的，只有 550 才会破坏捕获，这台机器区分不出。

#### 全量结果（HEAD 为本节提交）

| 项 | 结果 |
|---|---|
| `make test`（双卡，含 PyTorch；两轮） | 32/32，跳过 3 个（mxnet、tensorflow×2 未安装）；第二轮含全部新用例 |
| `CUDA_VISIBLE_DEVICES=0` 单卡视图，accounting 和 `_ptsz`、graph 准入 | 通过；需要两张卡的用例打印未运行 |
| `make test-gpu-sanitize` | 5/5，无 ASan/UBSan 报告 |
| `make test-nogpu`、`make test-sanitize` | 各 21 项通过 |
| `make check`（本地，13.4 头文件）、cppcheck 2.13 | 通过；608 项、77 个 hook |
| `probe_fork` | 60 次 fork，0 挂死，0 异常 |
| `probe_reclaim` | 池被驱动回收（1216→0 MiB），重新 launch 被拒（返回 2） |
| `torch_many_graphs`（1700 个真实 torch CUDAGraph） | 全部捕获、重捕获、释放；cost capacity=4096 count=0，capture 64/0 |
| 6 个进程并发跑 accounting、graph 准入、VMM、pool 用例 3 轮（抢设备锁） | 无挂死（没有 timeout）。部分用例失败是预期的：账本共享，彼此算进用量 |

表回收（`make test-probes`，容量和数量都达到期望）：

| 模式 | N | 表 | capacity | count |
|---|---|---|---|---|
| exec / exec_multi / exec_update | 20000 / 3000 / 3000 | cost | 4096 | 0 |
| ctx / ctx_not_current / ctx_multi | 100 | cost | 4096 | 0 |
| primary_release / primary_reset | 50 | cost | 4096 | 0 |
| capture | 100000 | capture | 64 | 0 |
| capture_invalidated / _stream_destroyed | 5000 | capture | 64 | 0 |
| capture_wrong_thread | 3000 | capture | 64 | 0 |
| capture_ctx_destroyed / _other_ctx_destroyed / _begin_ctx_destroyed | 100 | capture | 64 | 0 |
| capture_thread_exit | 5000 | capture | 64 | 1（线程 id 复用，稳定在 1） |
| pool / pool_get | 10000 / 100000 | pool | 64 | 0 / 1 |

`probe_graph_throttle`（6000 个存活 graph，空 kernel）：不加载库和限 100 都是 244256 launches/s；限 10 时约 38770，首尾一致（首 41173，末 38774）。

#### TSan（一次性，未入库：把 `-fsanitize=address,undefined` 换成 `thread` 构建库，只有库被插桩）

`test_graph_mem_admission` 和 `test_alloc_async_accounting` 全部用例通过，`detect_deadlocks=1` 下**没有锁顺序或死锁报告**。各有一条 data race，都不是这个分支引入的（`git blame`）：

| 位置 | 判断 |
|---|---|
| `rate_limiter` 读令牌桶 vs watcher 的 CAS | 有意的无锁设计，读到旧值只影响一轮 |
| `get_used_gpu_virt_memory` vs `retire_capture_records` | 误报：两边都持跨进程文件锁，TSan 不认识 |

TSan 只覆盖这两个测试程序，不包含 fork，也不覆盖多进程。

#### 同一台机器切到驱动 570.133.07（CUDA 12.8）

5090 必须用开源内核模块和 GSP 固件（`nvidia-kernel-source-570-open`、`nvidia-firmware-570-570.133.07`），闭源模块报 "requires use of the NVIDIA open kernel modules"。550 不支持这张卡。

| 项 | 结果 |
|---|---|
| `probe_capture_apis` 裸跑和挂库 | 输出完全相同，也和 595 的表相同（同样 900→901） |
| accounting、`_ptsz`，graph 准入、`_ptsz`，VMM，test_alloc，pool async、`_ptsz`，test_mem_create | 全部 rc=0；[Z]、[AA]、[AB]、[K] 的数值和 595 相同 |
| [V] 按位置取池 | 570 没有这两个 API（返回 500），打印未运行；hook 不崩，只打告警 |
| `probe_churn`：exec_update、capture_begin_ctx_destroyed、capture_invalidated、capture_other_ctx_destroyed、ctx_multi、pool_get | 无失败，count 为 0（pool_get 为 1） |
| ASan+UBSan | 只跑完 `test_graph_mem_admission`，无报告。其余四项没有结果：100 秒的上限是这次时间不够设的，补跑时命令写错，没来得及再跑 |

这台机器上没有 CUDA 12 工具链，所以测试是用 13.2 头文件编译的，有两个限制：

- `.cu` 测试和 PyTorch cu130 在 570 上跑不了（"driver version is insufficient"）。所以 `probe_launch_device`、GAP 相关和 runtime 测试只有 595 的数据。
- 13.x 头文件把 `cuCtxCreate` 映射成 `cuCtxCreate_v4`，测试传 NULL 参数；570 的 `_v4` 不接受 NULL，直接段错误（最小程序不加载本库也复现，和库无关）。这次临时把测试里的建 context 改成 `_v2` 才跑通，未提交。用与驱动匹配的工具链编译的程序碰不到这个问题。

#### 没有验证的

- 550、580 上这次的提交（550 不支持 5090）。`stream_device()` 现在走的路径就是 550 上一直走的路径，这些查询在 6.6 已于 550/570/580 上测过，但这几个提交没有在这两个驱动上整体回归。
- 570 上的 `make test` 全量：缺 12.x 工具链，只跑了上表这些 C 用例和探针；570 上的 ASan 只覆盖一项。
- vLLM 本身。

### 6.14 graph 池复用与两处误报 OOM（2026-11-06，RTX 3080 10 GiB，驱动 595.84，CUDA 13.0，main c405ed7，torch 2.15.0+cu132）

复查同类问题时发现两个疑点，这里是实测结果。"每个存活 graph 都按完整大小记账"这种累加我们没有，见 6.4 的 T2；这两处是相近的症状：物理显存够，却报 OOM。两处都已修复，见本节末尾。下面"问题 1""问题 2"的表是修复前 main 的行为。

探针：`test/probes/probe_pool_reuse.c`（手工图和捕获）、`test/probes/torch_pool_reuse.py`（真实 torch graph，从源码目录直接运行）。

#### 驱动的池怎么复用（不加载库，`probe_pool_reuse inner / shapes / blocks`）

每行先 trim，读 `CU_GRAPH_MEM_ATTR_RESERVED_MEM_CURRENT`。B = 256 MiB；a/f 是一条依赖链上的 alloc/free 节点，`|` 表示另起一条没有依赖的线。

| 形状 | 总和 | 峰值 | 池实际 MiB | 说明 |
|---|---|---|---|---|
| 16×B 依次分配释放（手工、捕获都一样） | 4096 | 256 | **256** | 同一 graph 内会复用 |
| 8×1024 依次分配释放 | 8192 | 1024 | **1024** | |
| 16×B 同时持有 | 4096 | 4096 | 4096 | 对照 |
| 4×B 同时持有 | 1024 | 1024 | 1024 | 对照 |
| 同时最多两块 a0 a1 f0 a2 f1 f2（各 B） | 768 | 512 | 512 | |
| 两条无依赖的线 a0f0 \| a1f1 | 512 | 256 | **512** | 没有依赖就不复用 |
| 四条无依赖的线 | 1024 | 256 | **1024** | |
| 递增 B、2B、4B | 1792 | 1024 | **1792** | 等于总和，不是峰值 |
| 递减 4B、2B、B | 1792 | 1024 | 1024 | |
| 混合 B、2B、B/2、4B、B/4 | 1984 | 1024 | 1792 | |
| 2B，然后 B 和 B 同时持有 | 1024 | 512 | 512 | 空闲块能切分 |
| 4B，然后 4×B 同时持有 | 2048 | 1024 | 1024 | |
| B 和 B 都释放，然后 2B | 1024 | 512 | 512 | 相邻空闲块能合并 |
| B，然后 B + 2 MiB | 514 | 258 | 544 | 空闲块不能原地扩展；按 32 MiB 取整（258 → 288） |
| B，然后 B + 64 MiB | 576 | 320 | 576 | |
| B、2B、B | 1024 | 512 | 768 | |
| B、2B、B、2B | 1536 | 512 | 768 | |

结论：同一 graph 内的行为像一个按依赖顺序工作、可切分可合并、不能原地扩展的空闲块分配器，只有 alloc 依赖于 free 时才复用。**"峰值"不是正确的估算**：递增序列的实际值等于总和，改成峰值会低估。总和是上界（只差 32 MiB 取整）。这个模型只在 595.84 上测过。

#### 问题 1：捕获时不考虑空闲的 graph 池

捕获内分配和 `cuGraphAddMemAllocNode` 按完整大小检查 `NVML + 账本 + 请求`，而 NVML 已含空闲的池，之后 launch 能复用这部分。

| 场景（`probe_pool_reuse`） | 结果 |
|---|---|
| 不加载库，recapture 2048 | 第二次捕获成功，第二次 launch 池 2048 → 2048，不增长 |
| 限额 4096，recapture 2048 | **第二次捕获的 `cuMemAllocAsync` 返回 2**（误拒） |
| 限额 4096，recapture 1800（对照） | 通过，池 1824 → 1824 |
| 限额 4096，refill 2048 | `cuGraphAddMemAllocNode`、捕获内 `cuMemAllocFromPoolAsync` 也都返回 2 |
| 限额 4096，refill 1800（对照） | 都通过，池不增长 |

真实 torch（`PYTORCH_CUDA_ALLOC_CONF=backend:cudaMallocAsync`，`torch_pool_reuse.py recapture`，捕获后立刻回放，张量 1500 MiB + 同样大小的临时块）：

| 配置 | 结果 |
|---|---|
| 不加载库，3 次 | 全部成功，池稳定在 1504 MiB |
| 限额 4096，3×1500 | 第 1 次成功；**第 2 次捕获失败**，应用看到 `cudaErrorStreamCaptureInvalidated`，而张量和池合计约 3004 MiB，放得下 |
| 限额 4096，3×1000（对照） | 全部成功，池 1024 MiB |

触发条件：捕获后回放、再捕获，且临时块大于可用额度的大约一半。先全部捕获再回放的用法（6.4 的 T2、vLLM）不会触发。

#### 问题 2：launch 的 `need` 是总和

`graph_mem_add` 把所有 alloc 节点相加。捕获时 free 会退账，所以能通过；到首次 launch 才按总和检查。

| 场景 | 结果 |
|---|---|
| 不加载库，`inner 16 256` | 依次分配释放 256 MiB，同时持有 4096 MiB |
| 限额 2048，`inner 16 256` | 手工、捕获的依次分配释放都**返回 2（误拒，实际只要 256 MiB）**；同时持有返回 2（正确，修的时候不能放过这一行） |
| 限额 8192，`inner 16 256`（对照） | 都通过，池 256 / 4096 MiB |
| 不加载库，torch 链式 12×256（`y = y * 1.0001`） | 回放成功，池 512 MiB |
| 限额 2048，torch 链式 12×256 | **回放 OOM**，池 0 |
| 限额 2048，torch 链式 6×256 | **回放 OOM**，池 0 |
| 限额 6144，torch 链式 12×256（对照） | 成功，池 512 MiB |
| 限额 2048，torch 链式 12×256，默认 allocator | 成功，池 0 MiB：临时块不进 graph |

#### 影响范围

只影响 graph 内有 alloc 节点的负载：`cudaMallocAsync` 后端、直接用 `cuMemAllocAsync` 或内存节点的程序。PyTorch 默认 allocator 不受影响，上面最后一行就是证据。两者都是偏严的错误（拒绝合法请求），不会让容器超限。Warp、mjlab 是否属于这一类没有验证。

#### 修复（分支 fix/graph-pool-false-oom）

取舍：多算会让没超限的任务 OOM、服务不可用；少算的部分映射后 NVML 能看到，再次分配和新进程都会被限住。所以**宁可少算**，但能准就准。

| | 修法 | 代价 |
|---|---|---|
| 问题 1 | 捕获内的 `cuMemAllocAsync`、`cuMemAllocFromPoolAsync` 和 `cuGraphAddMemAllocNode` 改为检查 `NVML + 账本 + 请求 − min(池预留, 本进程捕获记账 + 请求)`。普通分配不变 | 捕获内每次分配多一次属性查询和一次记账表扫描，只在池非空时扫描 |
| 问题 2 | `include/graph_pool_sim.h`：instantiate 遍历节点时按节点顺序模拟驱动的分配器（选能放下的最小空闲块、切分、合并、不原地扩展、按 32 MiB 取整），得到 `need`。内存不足时退回总和；驱动没有 `cuGraphMemFreeNodeGetParams` 时同样是总和 | 只在 instantiate 走一次，launch 热路径不变；没有 alloc 节点的 graph 没有额外开销 |

没有做依赖可达性分析（代价大，收益只在并行分支）。

**模型准确度**，`probe_pool_reuse model`，随机序列（最多同时 4 GiB，大小 1–900 MiB，一条依赖线），600 个序列离线比较各种策略：

| 估算 | 完全一致 | 偏高（平均） | 偏低（平均，最差） |
|---|---|---|---|
| 总和（修复前） | 35 | 565 例（2405 MiB） | 0 |
| 峰值 | 81 | 0 | 519 例（336，1568 MiB） |
| first-fit | 424 | 67 例（137 MiB） | 109 例（231，1312 MiB） |
| **best-fit（采用）** | **440** | **52 例（87 MiB）** | **108 例（226，1312 MiB）** |
| worst-fit | 405 | 97 例（212 MiB） | 98 例（251，1312 MiB） |
| last-fit | 424 | 75 例（183 MiB） | 101 例（223，1312 MiB） |
| 从高地址切分（各策略） | 373–418 | 更多 | 相近 |
| 取整的余量不可复用（各策略） | 362–404 | 更多 | 略少 |

上机复核 300 个序列：219 个完全一致，21 个偏高（平均 58，最差 256 MiB），60 个偏低（平均 237，最差 1312 MiB）。这是专门挑的碎片化序列；上面表里的结构化形状全部精确，已写入 `test/nogpu/test_graph_pool_sim.c`。

#### 修复后的结果

| 场景 | 修复前 | 修复后 |
|---|---|---|
| 限额 4096，recapture 2048 | 第二次捕获返回 2 | 通过，池 2048 → 2048 |
| 限额 4096，refill 2048（节点、池内分配） | 都返回 2 | 都通过，池不增长 |
| 限额 2048，`inner 16 256` 依次分配释放 | 返回 2 | 通过，池 256 MiB |
| 限额 2048，`inner 16 256` 同时持有 | 返回 2 | **仍返回 2**（正确） |
| torch 限额 4096，recapture 3×1500 | 第 2 次捕获失败 | 全部成功，池 1504 MiB |
| torch 限额 2048，链式 12×256 / 6×256 | 回放 OOM | 成功，池 512 MiB |
| torch 对照（recapture 3×1000、限额 6144） | 成功 | 成功，池不变 |

新增用例：`test_graph_mem_admission` [L]（空闲池算数，但只到池的大小：同一捕获的第二块、超过池加余量的请求仍被拒）、[M]（链式不按总和；同时持有和递增序列仍被拒）、[N]（本捕获已记的也算在池内）；`test_graph_pool_sim`（实测表逐项比对，2000 轮随机序列的不变量：块不重叠且总量等于 top，top 介于峰值和取整总和之间）。

变异验证（`test_graph_mem_admission`）：

| 变异 | 结果 |
|---|---|
| 不折扣（等于 main） | [L]、[N] 失败 |
| 忽略捕获记账 C | [N] 失败 |
| 吸收量不以池大小为上限 | [L] 失败：第二块放过了 |
| 不看 free 节点（等于总和） | [M] 失败 |

#### 全量结果（RTX 3080 10 GiB，单卡）

| 项 | 595.84（CUDA 13.0 工具链，torch 2.15.0+cu132） | 580.178.04（同一工具链，无 torch） |
|---|---|---|
| `make test` / `run_tests_with_env.sh` | 32/32，跳过 3 个未安装的框架 | 30/30，torch 也跳过：cu132 需要更新的驱动 |
| `make test-gpu-sanitize` | 5/5，无报告 | 5/5，无报告 |
| `make test-sanitize`（无 GPU） | 22 项 | — |
| `probe_capture_apis`，含新增的 `cuDeviceGetGraphMemAttribute` | 捕获不受影响，挂库输出相同 | 相同 |
| `probe_pool_reuse` 形状表、300 个随机序列 | 见上 | **全部和 595 相同** |
| `make check`（本地 13.4 头文件）、cppcheck | 通过；608 项，77 个 hook | — |

TSan（一次性，换 `-fsanitize=thread` 构建；这台 7.0 内核要 `vm.mmap_rnd_bits=28` 和 `setarch -R`）：`test_graph_mem_admission`、`test_alloc_async_accounting` 全部通过，没有锁顺序或死锁报告。data race 报告都在已有位置：令牌桶的无锁读，以及 ledger（读写都持跨进程文件锁，TSan 不认识）。

这轮还修了两处测试本身的问题，都不是库的问题：

- `test_graph_mem_admission` [I] 写死 600 个存活 graph。驱动对存活 alloc 节点的限制因卡而异：不加载库时 RTX 3080 在 618 个 1 MiB 的 graph 处返回 2，518 个时 256 MiB 的节点就失败，418 个时 3000 MiB 仍能成功（V100 约 1010）。main 的库在这张卡上同样失败。改成 300，仍超过当初固定表的 256。
- `probe_churn primary_release` 单卡时不是最后一个引用，execs 留着是对的（count=50）。改成需要两张卡。

顺带确认的：`PYTORCH_CUDA_ALLOC_CONF=backend:cudaMallocAsync` 下，捕获中真正超限时 torch 会 terminate（析构里的 free 抛 `cudaErrorStreamCaptureInvalidated`）。main 和修复后相同，是 torch 的行为。

#### 已知边界和没有验证的

- 依赖无关的并行分支、并发 launch：按节点顺序模拟会低估（两条线各 256，实际 512，估算 256）。映射后 NVML 能看到。**6.15 已修正，并发现不释放的块会造成可叠加的绕过。**
- 捕获打开期间的**普通**分配（别的线程的 `cuMemAlloc`）还是 `NVML + 捕获记账`，和池重复计算：只在捕获窗口内，可能偏严。
- 空闲的 graph 池对普通分配仍然算占用，那是真实占用（6.5）。**6.19 更正**：驱动在物理显存不足时会为 `cuMemAlloc` 自行回收空闲池，限额下驱动看不到压力，于是这里会误拒；6.19 改为超限时先 trim。
- **570、550 没有验证**：这台机器内核 7.0，这两个驱动的模块编不过。捕获中查 `cuDeviceGetGraphMemAttribute` 的安全性和复用模型只在 580、595 上测过。如果旧驱动的模型不同，偏差方向由上表决定，少算有 NVML 兜底。
- 跨卡路径没有上 GPU（这台只有一张卡）：[H]、`exec_multi`、`ctx_multi` 打印跳过。每张卡一个模拟器，逻辑上互不相关，但没有跑过。
- Warp、mjlab、vLLM 本身没有跑。

### 6.15 持有、并发与依赖：把三处少算也修准（2026-11-08，两张 RTX 2080 Ti 11 GiB，无 NVLink，驱动 595.84，CUDA 13.0，torch 2.15.0+cu132）

6.14 修的是多算。按"宁可少算"处理的三处少算，这轮在双卡机上逐条测了驱动的规则，结果其中一处是**可以无限叠加的绕过**，所以都改成按规则计算。数据来自 `exp`、`exp2`、`exp3` 三个探针（不加载库，规则部分已整理进 `probe_pool_reuse` 和用例），以及 `hc` 探针（不释放的块、多 stream 运行中的场景）。

#### 发现的问题（修复前的 main 与 6.14 的分支都有）

| 问题 | 规则 | 后果 |
|---|---|---|
| 不释放的块 | graph 分配后不释放的块，launch 后一直归进程，exec、graph 销毁也不还，**context 销毁、primary reset 也不还**；只有任意 context 里的 `cuMemFree`/`cuMemFreeAsync`、或一个含它的 free 节点的 graph 运行后才还 | 池预留包含它，下一个 graph 以为池够大，增长算成 0。**限额 4096 下第二个不释放的 graph launch 成功，池到 5248 MiB，可以一直叠加**（`hc`） |
| 别的 stream 上还在跑的 graph | 驱动只在它在 GPU 上**执行完**后才复用它的池内存，和 host 是否同步无关；用 event 让后者等它也不复用；同一 stream 上复用 | 并发 launch 时池增长算成 0，N 个 stream 就能把池撑到 N 倍，池会留着这些页 |
| graph 内并行分支 | 只复用"祖先 free"释放的块；按**创建顺序**处理（后补的依赖不算）；互不先后的两个 free 释放的相邻块**不合并** | 两条无依赖的线各 x，按节点顺序模拟算成 x，实际 2x |

DAG 规则（B = 256 MiB，`exp dag`）：

| 形状 | 池 MiB |
|---|---|
| 链 a0 f0 a1 | 256 |
| 两条并行线 | 512 |
| 两条线的 free 之后分配 2B | 1024（不合并） |
| 只依赖其中一条线的 free 分配 B | 512 |
| 同一 free 之后的两个兄弟分配 | 512 |
| 依赖 a0、与 f0 并行 | 512 |
| 经空节点传递依赖 | 256 |
| 依赖 free 和另一个根 | 256 |
| 菱形（free 在一侧，分配在另一侧） | 512 |
| a1 先创建，之后补上对 f0 的依赖 | 512（按创建顺序） |

并发规则（1 GiB，`exp conc`）：

| 情况 | 池 MiB（之前 → 之后） |
|---|---|
| A 在 s1 跑完并同步，B 在 s2 | 1024 → 1024 |
| A 在 s1 被挂住，B 在 s2 | 1024 → **2048** |
| A 在 s1 已在 GPU 上跑完，host 没同步，B 在 s2 | 1024 → 1024 |
| A 在 s1 被挂住，s2 用 event 等它，B 在 s2 | 1024 → **2048** |
| A 在 s1 被挂住，B 也在 s1 | 1024 → 1024 |
| 同一个 exec 在 s1 挂住时又在 s2 launch | 1024 → 1024 |

不释放的块（1 GiB，`exp unfreed`、`exp2`、`exp3`）：

| 情况 | 结果 |
|---|---|
| U 不释放已 launch，F（分配加释放）launch | 池 1024 → 2048 |
| `cuMemFree(U 的块)` 后 F | 池不变，复用 |
| `cuMemFreeAsync` 后 F | 复用 |
| U 的块还被持有时再 launch U | 驱动返回 1 |
| AUTO_FREE_ON_LAUNCH 的 U 再 launch | 复用自己的块 |
| AUTO_FREE 的 U launch 后 F | 2048：直到 U 再 launch 都持有 |
| exec（无论 AUTO_FREE 与否）和 graph 销毁后 F | 2048：仍持有，之后 `cuMemFree` 成功 |
| 只 upload 不 launch，F | 1024：映射了但不算持有；此时 `cuMemFree` 返回 1 |
| 另一个 graph 的 free 节点运行后 F | 复用 |
| context 销毁、primary reset | 仍持有；从别的 context `cuMemFree` 成功，池随即可 trim 到 0 |
| 持有时 trim | 不还 |


580.178.04 上三组规则与 595.84 逐行相同。

#### 修复（分支 fix/graph-pool-false-oom）

| 部分 | 做法 | 代价 |
|---|---|---|
| 依赖 | instantiate 遍历时，graph 既有分配又有 free 才算：`cuGraphGetEdges`（失败或 `LOSSY` 再用 `_v2`）取边，按拓扑序传播"依赖了哪些 free 节点"的位图。模拟器只复用祖先 free 释放的块，只合并一方依赖另一方的相邻块，仍按创建顺序处理。位图超过 1M 个 64 位字或取不到边，退回按节点顺序 | 只在 instantiate 时 |
| 持有 | `dptr -> 卡、字节` 的表（可增长哈希表）。launch 成功后加入 graph 不释放的块（地址来自模拟器），`cuMemFree`、不在捕获中的 `cuMemFreeAsync`、含其 free 节点的 graph launch 移除；context 拆除**不**移除。可用池 = 预留 − 持有 + 本 exec 自己正被持有的块（按地址逐个核对，AUTO_FREE 的 exec 再 launch 时拿回来）。捕获时的折扣（6.14 问题 1）也扣掉持有 | free 热路径只多一次原子读；只有带不释放块的 exec 才查表 |
| 在途 | 每个 stream 一条记录。某张卡只见过一个 stream 时不做别的；见到第二个 stream 起，每次 launch 后记 event，之前没有 event 的记录问一次 `cuStreamQuery`（先确认不在捕获中）。可用池再扣掉别的 stream 上未完成 graph 的需要量 | 见下面的开销 |

没有做的：在途只看 graph 的第一张卡；per-thread 默认流在线程之间当作同一个 stream；子 graph 里的 free 节点不被任何分配看作祖先（只会多算，子 graph 里有内存节点本来就少见）。

#### 修复前后（`hc`，限额 4096 MiB）

| 场景 | 6.14 的分支 | 本节 |
|---|---|---|
| 第二个不释放的 graph（先 launch 第一个再建第二个） | launch 成功，池 5248 MiB，可叠加 | 节点创建时就被拒 |
| 三种捕获模式下，池能容纳第一块、不能容纳第二块 | 正确 | 正确 |
| `cuStreamQuery` 作废捕获后余量 | 恢复 | 恢复 |
| 同时打开的捕获拿到相同地址 | 200 对中 0 次 | 同左（按 `dptr` 做键是安全的） |

main 上若两个不释放的 graph 都先建好、再依次 launch，同样绕过（`[O]` 就是这个顺序）。

#### 新用例（`test_graph_mem_admission`）与变异验证

| 用例 | 内容 |
|---|---|
| [L]、[N] | 改为三种捕获模式各跑一次 |
| [O] | 第二个不释放的 graph 被拒；`cuMemFree`、`cuMemFreeAsync`、另一个 graph 的 free 节点之后放行；只 upload 不算持有；AUTO_FREE 再 launch 不误拒；context 销毁后块仍持有，从别的 context 释放后放行 |
| [P] | 另一 stream 上的 graph 未运行时拒绝，运行完或同一 stream 时放行 |
| [Q] | 两条并行线拒绝，链式放行 |

`probe_churn` 新增 `held`（1 万轮）、`held_ctx`（100 轮，context 销毁后从主 context 释放）两种模式，持有表都回到 0。

| 变异 | 打红的用例 |
|---|---|
| 持有不计入 | [O]（6 处） |
| `cuMemFree` 不移除持有 | [O] |
| 在途永远视为已完成 | [P] |
| 不算依赖 | [Q] |
| 不加回本 exec 自己的持有 | [O]（AUTO_FREE 再 launch 被误拒） |
| 忽略外来 free 节点 | [O] |

#### 模型准确度（随机 DAG，最多三条线、带跨线边，`probe_pool_reuse dagmodel 600`，595.84）

| 估算 | 完全一致 | 偏高（平均，最差） | 偏低（平均，最差） |
|---|---|---|---|
| 总和（6.14 之前） | 38 | 562 例（2239，6784 MiB） | 0 |
| 按节点顺序（6.14） | 197 | 27 例（146，448 MiB） | 376 例（910，3712 MiB） |
| **带依赖（本节）** | **335** | 124 例（316，1376 MiB） | 141 例（389，1440 MiB） |

580.178.04 上 400 个图：222 / 126 / 20 例完全一致，比例相同。一条线的随机序列（`model 300`）两个驱动都是 219 例一致。

离线比较了 24 种变体（可见性、合并规则、块选择、按拓扑序处理、只对总量取整、余量不与带标签块合并、可跨块取段），都不比现在好。随机 DAG 上剩下的偏差没有找到规律，就此打住：规整形状（链、并行线、菱形、兄弟、传递依赖）全部精确，写进了 `test_graph_pool_sim`。取 `min(带依赖, 按节点顺序)` 等于退回按节点顺序。

#### 热路径开销（`exp/bench`，单位 µs/launch，三轮，单 stream 与双 stream 在不同进程里测）

| | 不加载库 | main | 本节（复核修正后） |
|---|---|---|---|
| 空节点 graph | 0.23 | 0.31–0.33 | 0.34–0.35 |
| alloc+free graph，单 stream | 0.54–0.57 | 0.67–0.70 | 0.87–0.91 |
| alloc+free graph，两个 stream 交替 | 0.77–1.26 | 0.90–1.37 | 1.74–2.19 |

第一版每次 launch 都记 event，单 stream 是 1.43 µs，改成"见到第二个 stream 才记"后是 0.80–0.83；复核后每次 launch 要先看有没有打开的捕获（取一次登记表的锁），又多约 0.08 µs。一个进程见过两个 stream 后不会再回到单 stream 的做法。

#### 全量结果（两张 RTX 2080 Ti，本节最终代码）

| 项 | 595.84（torch 2.15.0+cu132） | 580.178.04 |
|---|---|---|
| `make test` / `run_tests_with_env.sh`（双卡） | 32/32，跳过 3 个未安装的框架 | 32/32 |
| `make test-gpu-sanitize` | 5/5，无报告 | 5/5，无报告 |
| `make test-sanitize`（无 GPU） | 22 项 | — |
| `make test-probes` | 全部通过；churn 各表回到 0（`capture_thread_exit` 1、`pool_get` 1 是预期的）；fork 60 次无挂死；驱动隐式回收后重新 launch 被拒 | — |
| `probe_launch_device` | 本节与 main 各 3 次全部通过 | — |
| torch（`cudaMallocAsync` 后端）：recapture 3×1500/3×1000、链式 12×256/6×256 限额 2048、对照 6144 | 全部成功，池 1504/1024/512 MiB | — |
| `make check`（本地 13.4 头文件）、cppcheck | 通过；608 项、77 个 hook | — |
| TSan（一次性，`vm.mmap_rnd_bits=28` 加 `setarch -R`） | 两个测试全部通过，**没有锁顺序或死锁报告**；data race 都在已有位置（令牌桶无锁读、TSan 不认识的跨进程文件锁） | — |
| 6 个进程并发 3 轮 | 18 个进程都没有超时；失败是共用账本互相算进用量，预期之内 | — |

这轮还修了两处测试本身的问题：`probe_launch_device` 的校准改为同一尺寸连续两次都 ≥20 ms 才采用（空闲卡起步时钟低），从设备 1 发起的那次 launch 改用极小的 graph（原来的大 kernel 会掏空设备 0 那 10% 的令牌桶，使下一次 launch 等令牌，测出 50–100 ms）。改之前 main 和本节在这台卡上都间歇失败。

记一个过程上的教训：网络断开后，旧的会话进程没有退出，和新会话同时用同一台 GPU 机器和同一个工作区跑了约半小时。这期间并发跑的结果（包括一次开销测量和 `probe_launch_device` 的失败）已全部作废，上面的数据都是在机器只有一个会话时重跑的。

#### 已知边界和没有验证的

- 随机 DAG 上模型仍有约 20% 偏高、约 24% 偏低（见上表），规整形状精确。
- 在途只看 graph 的第一张卡；per-thread 默认流跨线程视为同一个 stream。
- 捕获打开期间的**普通**分配仍会把捕获记账和池重复计算（只在捕获窗口内偏严）。
- 570、550 没有验证：这两台机器的内核是 7.0，模块编不过。
- Warp、mjlab、vLLM 本身没有跑。

#### 独立复核与修正（同日，代码只读复核两路：库代码、测试覆盖；修完上 GPU 验证）

| 复核发现 | 判断 | 修正 | 验证 |
|---|---|---|---|
| 在途记录用的 `cuEventRecord`/`cuEventQuery` 不看进程里有没有别的捕获 | **成立，严重**：别的线程以 global 模式捕获时，记 event 会把它弄坏（对方 End 返回 901）。main 没有这些调用，是本分支引入的 | 进程里有任何捕获打开（捕获登记表非空）就不查询、不记 event，按已完成算（6.20 起：查询改为切到 RELAXED 后照查，record 仍不做） | 新用例 [R]；去掉记 event 前的检查，[R] 两次都红（901）；去掉查询前的检查不变红：这个驱动上 `cuEventQuery` 不弄坏捕获，检查留作防御 |
| 往捕获里 launch graph 也会进上面的路径 | 驱动本身就拒绝：无论有没有内存节点、哪种模式，不加载库也返回 900 并作废捕获 | 只改注释 | `exp/intocap`，加载与不加载库结果相同 |
| 单 stream 过渡时问 `cuStreamQuery`，那个流一直有别的工作就一直算作在途 | 成立：会持续多算，还在应用的流上调用 | 去掉 `cuStreamQuery`：第二个 stream 出现时，之前没有 event 的记录直接算完成（只在那一刻可能少算） | [P] 第一段 |
| per-thread 默认流是所有线程共用的一个句柄；legacy 流的记录跨设备会被覆盖 | 成立，少算或问错流 | per-thread 默认流不做在途记录；记录匹配加上设备 | — |
| 流销毁后记录还在，地址复用会被新流认领 | 成立 | 流销毁的 hook 清掉它的记录（event 留给同一 context 复用） | `probe_churn running_streams` 2 万轮 |
| instantiate 带 UPLOAD 的路径读了未初始化的 `own_held` | **成立，未定义行为** | 建表时置 0 | — |
| `cuGraphGetEdges` 计数成功、取边返回 `LOSSY` 时没有改用 `_v2` | 成立 | 两个入口各自完整试一遍 | — |
| 增长余量与带标签块合并后取标签，可能多算一个 32 MiB | 机制成立 | 不改：离线比较这样更贴近驱动（600 个图 345 对 258），注释写明 | — |
| [P] 的覆盖随用例顺序变化（多 stream 标志在进程内不复位） | 成立 | [P] 移到第一个用到第二个 stream 的位置，先测过渡再测 event 路径，补"同一 exec 换 stream" | — |
| [O]/[P] 前一条期望失败会提前返回、挂住流 | 成立 | 释放改成不返回；[P] 返回前一定放开挂住的流 | — |
| 捕获里 `cuMemFreeAsync` 不应立即释放持有，没有测 | 成立 | [O] 补上：只捕获时仍拒绝，那个 graph 运行后放行 | — |
| 位图超过一个字（>64 个 free）没有测 | 成立 | [Q] 加 70 个 free 节点的版本 | — |
| 单元测试没钉住 best-fit、合并后的标签、余量带依赖；不变量没查重叠 | 成立 | 补三条规则和"每个字节恰在一个块里"的不变量；best-fit 那条实测驱动也是 832 MiB；换成 first-fit 该用例变红 | — |
| context 轮换时在途 event 的处理没有探针 | 成立 | `probe_churn running_ctx` 200 轮 | — |

修正后的全量结果（两张 RTX 2080 Ti）：

| 项 | 595.84 | 580.178.04 |
|---|---|---|
| `make test` / `run_tests_with_env.sh` | 32/32（含 torch） | 32/32 |
| `make test-gpu-sanitize` | 5/5 | 5/5 |
| `make test-sanitize` | 22 项 | — |
| `make test-probes` | 全部通过，新增 `running_ctx`、`running_streams` 无失败、表不增长 | — |
| 变异（[O]–[R]） | 持有不计入、free 不移除、在途视为完成、不算依赖、不加回自己的持有、忽略外来 free、记 event 前不看捕获：全部变红 | — |
| TSan | 没有锁顺序或死锁报告；data race 仍只在已有位置 | — |
| 6 进程并发 3 轮 | 18 个都没有超时 | — |
| 驱动规则、`probe_capture_apis`、`hc` | — | 与 595 相同 |

#### 第三轮复核（2026-11-09，代码只读；修正后**尚未上 GPU**，测试机已回收）

| 复核发现 | 判断 | 修正 |
|---|---|---|
| "有捕获就不碰 event"是先检查后调用，中间另一个线程可能刚开始 global 捕获，event 调用落进它的捕获 | 成立：窗口很小，但后果是应用的捕获失败 | 读写锁 `g_capture_gate`：开始捕获的六个 hook 在驱动调用和登记期间持写锁，"检查 + event 调用"持读锁；glibc 下写者优先 |
| 登记表收不下的捕获（拿不到 graph、表满）不会让"有捕获"成立 | 成立 | 这时置一个粘滞标志，此后都按有捕获处理（不记 event，只会少算） |
| `prepare_async_allocation` 对每次 `cuMemAllocAsync` 先问一次是否在捕获，没有限额的卡也问 | 成立，热路径变慢 | 只在不打折就超限时才问是否在捕获、才查池 |
| 两个线程同时在两个 stream 上 launch，都看到同一份空闲池 | 成立，main 一样 | 不改，记为边界 |
| launch 返回到登记持有之间，另一线程 `cuMemFree` 了那个块，持有表留下旧记录 | 成立，但这本身是应用的错误用法（graph 刚产出块就从别处释放） | 不改，记为边界 |
| 在途状态用 0/1/2；`graph_pool_sim_free` 注释说"最新优先"但删除会换位；`GRAPH_DEPS_MAX_WORDS` 说明不清 | 成立 | 改为 `GRAPH_RUN_*` 命名常量，修正两处注释 |

新增用例 [S]：一个线程反复开始/结束 global 捕获（最多 2000 次），主线程同时在两个 stream 上 launch 带分配的 graph，要求所有捕获都正常结束。

本地验证：库编译无警告，`make check`（含 cppcheck）通过，`test_graph_pool_sim` 在 ASan/UBSan 下通过，GPU 用例与探针在普通和 `_ptsz` 两种定义下编译无错误。**GPU 上的全量回归、[S] 与变异验证待补。**

#### 库额外发起的 CUDA 调用与别的线程的捕获（2026-11-09，RTX 3080 10 GiB，驱动 595.84）

第三轮复核之后，按同一类问题把整个库扫了一遍：库在 hook 里替应用多做的调用，会不会弄坏**别的线程**正开着的 global 模式捕获。先测驱动规则（`xt` 探针，不加载库）：

另一个线程开着 global 捕获时，本线程调用：

| 调用 | 返回 | 对方结束捕获 |
|---|---|---|
| 什么都不做 | — | 0 |
| `cuEventRecord`（本线程的流） | 0 | 0 |
| `cuEventCreate`、`cuMemGetInfo` | 0 | 0 |
| `cuStreamSynchronize`、`cuStreamQuery`（本线程的流） | 900 | **901** |
| `cuEventQuery`、`cuEventSynchronize` | 900 | **901** |
| `cuMemAllocAsync`、`cuMemFreeAsync`（本线程的流） | 900 | **901** |
| `cuMemAlloc`、`cuMemFree`、`cuMemAllocManaged`、`cuMemFree`（托管） | 900 | **901** |

据此修正两处之前的说法：弄坏捕获的是 `cuEventQuery` 而不是 `cuEventRecord`（6.15 的变异里，打破 [R] 的那次也经过了查询）；以及，别的线程开着 global 捕获时，应用自己的异步/同步分配和释放就会被驱动拒绝。

另测 `cuMemAllocAsync` 何时对 NVML 可见：

| 情形 | NVML |
|---|---|
| 空池，流被挂住，调用返回后 | 602 → 1626 MiB（已可见） |
| 池里留着 1 GiB，从中分配 | 1626 → 1626 |
| 另一个被挂住的流上有 1 GiB 待释放，在别的流上分配 | 1626 → 2650（当场扩池） |

结论（逐处）：

| 位置 | 库多做了什么 | 结论 |
|---|---|---|
| 非捕获的 `cuMemAllocAsync`/`cuMemAllocFromPoolAsync` 之后 `cuStreamSynchronize`（为让 NVML 看见再退掉过渡记账） | 同步 | 不会多弄坏捕获：别的线程开着 global 捕获时，应用的这次分配本身就被拒（900），走不到同步。但同步本身是多余的：595 上调用返回时 NVML 已可见。去掉它要先在旧驱动上测过，本次不改 |
| 超分 UVA 内存的 `cuMemFreeAsync` 改为同步后 `cuMemFree` | 同步、释放 | 同上：应用原本的 `cuMemFreeAsync` 也会被拒，结果不比不用库更糟。不改 |
| 算力占空比：空闲后第一次 launch 的 `gap_end` 里 `cuEventSynchronize` | 同步 | **会**：应用自己的 launch 是允许的，库加的同步把对方弄坏。已修：有捕获打开时不走占空比，`gap_end` 在 `g_capture_gate` 读锁下再查一次，sleep 在锁外 |
| 在途记录的 `cuEventQuery` | 查询 | 已在 6.15 修（有捕获打开时不查）；6.20 起改为切到 RELAXED 后照查 |

验证（RTX 3080 单卡，595.84，无 torch）：

| 项 | 结果 |
|---|---|
| `test_graph_mem_admission` 及 `_ptsz`（含 [R] 的空闲后 launch、[S]） | 通过；[S] 2000 次捕获 0 次被破坏，但同期 launch 只有 31 到 85 次（捕获跑得快），对竞争窗口的压力有限 |
| 拿掉占空比路径上的捕获检查 | [R] 变红，对方结束捕获返回 901 |
| `make test` | 单卡 30 项：除上面两个当时待修的用例外全部通过；这两个修正后单独通过，未再跑一次完整 `make test` |
| `make test-gpu-sanitize` | 5/5，无报告 |
| 未做 | 读写锁的 TSan；拿掉读写锁的变异（竞争不确定，难以稳定复现）；旧驱动上的同样测试 |

中途的用例问题，记下来免得再踩：[S] 第一版在循环里调 `cuStreamSynchronize`，这本身就是 global 捕获禁止的调用，破坏捕获的是用例自己。[Q] 的 70 个小节点放在大节点之前时，这张卡上第二个大节点偶尔被库拒绝（OOM）；隔离实验里小节点不改变用量，两个大节点也都通过，最可能是 trim 之后池预留已归零而 NVML 尚未更新的短暂时序，**没有证实**。小节点已挪到大节点之后。这类时序不是本分支引入的：任何释放后紧接分配都可能碰到。

### 6.16 去掉异步分配后的同步（2026-11-09，RTX 3080 10 GiB，驱动 595.84 与 580.178.04）

非捕获的 `cuMemAllocAsync`、`cuMemAllocFromPoolAsync`（各含 `_ptsz`）原来会先记一笔过渡记账，再 `cuStreamSynchronize` 等 stream 跑完，然后退账，理由是"stream 执行到它才真正提交物理显存"。这个前提一直没有实测过，实测是错的。

**何时可见**（探针 `xt2/vis`）：3 种入口（`cuMemAllocAsync`、默认池、自建池）× 2 种阻塞（host 回调挂住、前面排着 24 次 2 GiB memset）× 3 种大小（16、256、1024 MiB），每组 10 轮，普通与 `_ptsz` 各一遍，两个驱动共 72 组、720 次。分配前后都用 `cuStreamQuery` 确认 stream 为 NOT_READY。

| 观察 | 结果 |
|---|---|
| stream 分配前、后都处于忙状态 | 全部 |
| 调用返回后第一次采样，整卡用量（`nvmlDeviceGetMemoryInfo`）已增加 | 全部 |
| 同时，按进程用量（`nvmlDeviceGetComputeRunningProcesses_v3`）已增加 | 全部 |
| 最大延迟 | 0 µs（第一次采样就可见） |
| 调用耗时 | 16 MiB 约 0.15 ms，1 GiB 约 1.8 ms，与 stream 是否忙无关 |
| 另一个被挂住的流上有 1 GiB 待释放，在别的流上分配 | 当场扩池，第一次采样 +1024 MiB |

**同步的副作用**（`xt2/dep`）：stream 上排着一个要等分配返回后才放行的回调（应用用 event 建立这种依赖完全合法）。

| | `cuMemAllocAsync` 耗时 |
|---|---|
| 不加载库 | 0.028 s |
| 带同步的库 | 5.352 s（卡到回调自带的 5 s 上限，没有上限就是死锁） |
| 去掉同步 | 0.030 s |

**限额没有被突破**（`xt2/race`）：4 个进程各抢 1536 MiB，限额 4096 MiB，stream 上排着 memset，独立进程以每秒数万次采样 NVML 峰值（驱动 595.84）：

| | 基础占用 | 峰值 |
|---|---|---|
| 不加载库 | 378 MiB | 7250 MiB |
| 带同步 | 378 MiB | 4434 / 4453 MiB |
| 去掉同步 | 378 MiB | 4434 / 4434 MiB |

580.178.04 上去掉同步的版本峰值 4152 / 4195 MiB（基础占用 118 MiB），扣除基础占用都在 4096 以内；580 上没有带同步的版本做对照。

**改动**：4 处入口去掉过渡记账和同步，捕获分支、设备锁都不变；删除 `MEMORY_TYPE_ASYNC_BRIDGE`。UVA 异步释放的同步（托管内存没有异步释放接口，要靠它保证 stream 顺序）和占空比的 `cuEventSynchronize` 与此无关，保留。用例 [A] 重写：stream 挂住时分配立即返回，stream 仍忙，限额视图已减少，账本没有残留，`cuMemAllocAsync` 与 `cuMemAllocFromPoolAsync` 各测一遍。

**没有验证的**：570、550（这台机器内核 7.0，这两个驱动的模块编不过）。这些驱动上如果提交时机不同，后果是分配后极短时间内少算一次，别的进程可能多分配，之后 NVML 能看到。

**回归**（RTX 3080 单卡，本节最终代码，已包含 6.14、6.15 的全部修复）：

| 项 | 595.84（torch 2.15.0+cu132） | 580.178.04 |
|---|---|---|
| `make test` / `run_tests_with_env.sh` | 32/32，跳过 3 个未安装的框架 | 30/30（无 torch：cu132 需要更新的驱动） |
| `make test-gpu-sanitize` | 5/5，无报告 | 5/5，无报告 |
| `make test-sanitize` | 22 项 | — |
| `make test-probes` | 通过；各表回到 0，`capture_thread_exit`、`pool_get`、`running_streams` 的 1 是预期；需要两张卡的三个 churn 模式和 `probe_launch_device` 跳过 | — |
| `test_graph_mem_admission` 及 `_ptsz` 各 5 次 | 10/10 通过 | — |
| 驱动规则（DAG、并发、不释放）、捕获中查询 | — | 与 595 相同 |
| TSan（含 `g_capture_gate`） | 两个测试通过，**没有锁顺序或死锁报告**；data race 仍只在已有位置（令牌桶、跨进程文件锁保护的账本） | — |
| 6 进程并发 3 轮 | 18 个都没有超时；失败是共用账本互相算进用量 | — |

变异验证（595）：

| 变异 | 结果 |
|---|---|
| 持有不计入、free 不移除、在途视为完成、不算依赖、不加回自己的持有、忽略外来 free | [O]/[P]/[Q] 变红 |
| `graph_launched` 记录在途前不查捕获 | [R]、[S] 变红（对方捕获被破坏） |
| 把同步加回 `cuMemAllocAsync` | [A] 变红（调用等了 stream） |
| 只去掉 `gap_end` 里的复查 | **不变红**：`gap_begin` 的检查还在，复查防的是两者之间才开始的捕获，竞争窗口无法稳定复现。两处都去掉时 [R] 变红（6.15） |

没有验证的：双卡路径（这台只有一张卡，a96fa9e 之后的提交没有上过双卡）；570、550；[S] 同期 launch 只有 15 到 40 次，对竞争窗口的压力有限，但 `graph_launched` 的保护去掉时它能变红。

### 6.17 锁里不等：复核发现的永久挂起与修复（2026-11-11，两张 RTX 2080 Ti 11 GiB，无 NVLink，驱动 595.84，CUDA 13.0，torch 2.15.0+cu132）

#### 复核发现

合并前又做了一次独立只读复核（只给代码，不给之前的结论）。最严重的一条：`gap_end` 持 `g_capture_gate` 读锁做 `cuEventSynchronize`。另一个线程此时开始捕获，就会在写锁上等这个 stream 跑完；gate 是写优先的，之后所有带内存节点的 launch 也排在写锁后面。如果这个 stream 正好在等其中某个线程（例如等它 launch 之后才 record 的 event），三个线程就永远互等。main 上 `gap_end` 不持锁，这是 a96fa9e 引入的回归。复核的其余条目见本节末尾。

顺着这条往下查：库还在哪些锁里调用了可能阻塞的驱动函数。

#### 驱动在满队列下的行为（不加载库，`prb`、`prf`、`pcb` 探针）

- 单线程往一个被 host 回调挂住的 stream 上入队 `cuMemsetD8Async`：第 988 个调用阻塞（前 987 个入队）。同一个 stream 上反复 `cuEventRecord` 40 万次、与 memset 交替 986 次都不阻塞。
- **另一个线程卡在这个 stream 的入队里时**（队列满），本线程调用：

| 调用 | 结果 |
|---|---|
| `cuEventQuery`、`cuEventElapsedTime`（该 stream 上的事件） | 立即返回 |
| `cuEventRecord`（另一个 stream） | 立即返回 |
| `cuCtxGetCurrent`、`cuCtxGetDevice`、`cuStreamGetCtx` | 立即返回 |
| `cuStreamIsCapturing`、`cuStreamGetCaptureInfo`（该 stream 或别的 stream） | 立即返回 |
| `cuGraphGetNodes`、`cuGraphNodeGetType`、`cuGraphGetEdges`、`cuGraphMemAllocNodeGetParams`、`cuGraphInstantiate` | 立即返回 |
| `cuDeviceGetGraphMemAttribute`、`cuMemGetInfo`、`cuPointerGetAttribute` | 立即返回 |
| `cuGraphLaunch`（别的 stream，扩池 1 MiB / 480 MiB） | 立即返回 |
| `cuEventRecord`（该 stream） | **阻塞到队列放开** |
| `cuEventCreate`、`cuEventDestroy` | **阻塞**（同一 context 内，与 stream 无关） |
| `cuStreamBeginCapture`（别的 stream，relaxed 与 global 都是） | **阻塞** |
| `cuStreamCreate`、`cuMemAlloc` | **阻塞** |
| `cuGraphLaunch`（别的 stream，扩池 2.3 GiB） | **阻塞**（映射之后、返回之前，见下文"新发现的边界"） |

另一个线程开着 global 捕获时（补 6.15 的表）：`cuEventDestroy`（已完成、未 record、仍在等待的事件）、`cuEventElapsedTime`、`cuEventCreate` + `cuEventRecord`、`cuStreamIsCapturing` 都**不破坏**对方的捕获（结束返回 0）。

#### 由此确认的三处挂起（修复前的分支代码；main 上都没有）

| 位置 | 锁内的阻塞调用 | 被挡住的 |
|---|---|---|
| `gap_end`（a96fa9e） | 读锁内 `cuEventSynchronize` | 开始捕获的线程（写锁），以及排在它后面的所有带内存节点的 launch |
| 6 个 capture begin 包装（a96fa9e） | 写锁内调用驱动的 `cuStreamBeginCapture` | 所有带内存节点的 launch（读锁） |
| `graph_running_note`（7de2cf5） | `g_graph_use_lock` 和读锁内 `cuEventCreate` / `Destroy` / `Record` | 所有带内存节点的 launch（`graph_pool_available` 要这把锁） |

后两处甚至不需要有捕获：只要一个线程卡在满队列的入队里，而放开队列要靠另一个线程先 launch 一个带内存节点的 graph。

#### 修复

原则：**库自己的锁里只调用上表中实测立即返回的函数**。持锁期间调用的驱动函数只剩 `cuEventQuery`、`cuEventElapsedTime` 和 graph / stream 的只读查询。

- **capture begin**：写锁里只把 `g_capture_beginning` 加一（`capture_announce`），放锁后再调驱动；登记完成后减一（`capture_settled`，release 语义）。`capture_reg_any()` 同时看这个计数（acquire 语义）。读侧在读锁里检查后做 query：要么整个发生在加一之前（此时还没有捕获），要么会看到计数，原子性和以前一样。
- **`gap_end`**：end 事件在锁外 record（不破坏别人的捕获，见上）。之后轮询：每轮持读锁复查一次没有捕获，再 `cuEventQuery`，成功就在同一次持锁内 `cuEventElapsedTime`；放锁后睡 20 µs，每轮翻倍，最多 512 µs。期间有捕获开始就放弃这次测量，不睡。耗时取自事件时间戳，轮询不影响测量值；只是 launch 返回最多晚约 0.5 ms，这条路径本来就只在空闲 200 ms 后的第一次 launch 上走。
- **`graph_running_note`** 分三步：
  1. 持读锁和 `g_graph_use_lock` 选槽，把事件从槽里取出，状态置为 `GRAPH_RUN_PENDING`（按运行中计）。
  2. 不持锁：别的 context 的旧事件就地销毁，没有事件就 create，然后 record。
  3. 再拿 `g_graph_use_lock` 写回。如果这期间槽被别的 launch 接管（序号变了），就销毁自己的事件。

  在锁外销毁事件和 `cuCtxDestroy` 清理之间的竞争，由新增的 `g_graph_ev_lock` 加 context 代数计数处理：只有在代数没变（期间没有 context 被清理）时才销毁；代数变了就不销毁，最坏情况是罕见竞争下泄漏一个事件，不会误销毁。launch 路径从不取这把锁。
- fork 后的子进程里，gate 从初始化器复制，仍然写优先（以前 `pthread_rwlock_init` 会丢掉写优先）。

#### 新用例与对照（`test_graph_mem_admission`，旧库为 dc657df）

- **[T]**：T1 空闲 300 ms 后在挂住的 stream 上 launch，进入 `gap_end` 等待；T2 开始 global 捕获；T3 launch 一个带内存节点的 graph，之后才放开 stream。
- **[U]**：在单独的 context 里，F 把一个挂住的 stream 填到驱动阻塞；T1 在新 stream 上 launch（要 create 事件）；T2 开始 global 捕获；T3 在第三个挂住的 stream 上 launch，之后放开。

host 回调自带 30 s 上限，所以旧库会卡到上限而不是永远挂死；用例按耗时判定（超过 2 s 即失败）。

| | 旧库（dc657df） | 新库 |
|---|---|---|
| [T] 捕获开始用时 | 超过 5 s（测到上限） | 0.001 s |
| [T] T3 的 launch | 26.8 s | 0.000 s |
| [U] T3 的 launch | 31.6 s | 0.000 s |
| 对方捕获结束 | 0 | 0 |

变异（每次只改回一处）：

| 变异 | 结果 |
|---|---|
| M21 `gap_end` 恢复持读锁 `cuEventSynchronize` | [T] 变红（T3 26.7 s） |
| M22 capture begin 恢复持写锁调驱动 | [U] 变红（T3 31.6 s） |
| M23 `note` 恢复在锁内 create / record | [U] 变红（T3 31.6 s） |
| M24 PENDING 不按运行中计 | **不变红**，见下 |

M24 当时没有稳定的用例：T1 常常在映射之后、库收到通知之前，就被驱动挡在 `cuGraphLaunch` 里，PENDING 窗口撑不开。这一点由下一小节的修复解决：登记提前到准入后，T1 无论卡在驱动里还是卡在我们的 `cuEventCreate` 上都处于 PENDING，[V] 因此能稳定判定，M24 也随之变红（见 6.18 的变异表）。

其余变异在本节最终代码上重跑（595）：6.15、6.16 的 M11–M16、M18、M20 都仍然变红。M19（轮询里不复查捕获）上一轮不变红，这次由 [T] 抓到：T2 的捕获被 T1 的查询破坏。M25（`capture_reg_any()` 忽略 `g_capture_beginning`）**不变红**：它防的是驱动 begin 返回到登记完成之间的窗口，[S] 的 2000 次捕获都没撞上。

#### 回归（两张 RTX 2080 Ti，595.84，本节最终代码）

| 项 | 结果 |
|---|---|
| `make test` | 32/32，跳过 3 个未安装的框架（torch 2.15.0+cu132 在） |
| `make test-gpu-sanitize` | 5/5，无报告 |
| `make test-sanitize` | 22 项 |
| `make test-probes` | 通过，**含双卡模式**（`exec_multi`、`ctx_multi`、`primary_release`、`probe_launch_device`）；各表回到 0，`capture_thread_exit`、`pool_get`、`running_streams` 的 1 是预期 |
| `test_graph_mem_admission` 及 `_ptsz` 各 5 次 | 10/10；[T] 每次 0.001–0.002 s，[U] 每次 0.000 s |
| TSan | 两个测试通过，**没有锁顺序或死锁报告**。data race 报告都在 main 已有的无锁读取上：令牌桶（`rate_limiter`、`change_token`、`delta`），以及 `gap_begin` 读 `last_launch_ns`。后者是 [T] 让两个线程同时走空闲后 launch 才报出来的。账本那几处由跨进程文件锁保护 |
| 6 进程并发 3 轮 | 18 个都没有超时；13 个 rc=1 是共用账本互相算进用量，与 6.16 相同 |
| launch 开销（µs/launch，三轮） | 见下表 |

| | 空 graph | alloc 节点，单 stream | alloc 节点，双 stream |
|---|---|---|---|
| 不加载库 | 0.28 | 0.63 | 0.88 |
| main | 0.36 | 0.74 | 1.09–1.21 |
| dc657df | 0.36 | 0.95 | 1.87 |
| 本节 | 0.36 | 0.94 | 1.91 |

两步拆分没有带来可测的开销。直接运行 `probe_launch_device`（限额 10%）时，新库第 1 次限流生效（约 4 次/s），第 2、3 次和 main 的 3 次都没有（约 1000 次/s）；test-probes 里那次生效。新库和 main 表现一致，不是本分支引入的，原因没有追查。

驱动 580 本轮没有重跑：本节的改动不涉及驱动 API 的行为差异，只是调整锁的范围。（尝试切换时 595 模块正被占用、卸载失败，那几秒的结果作废。）

#### 映射到登记之间的窗口（同日修复）

排查 M24 时发现：launch 要等驱动返回后才登记为运行中（`graph_launched` → `note`）。驱动映射完池内存到登记完成之间，`RESERVED_MEM_CURRENT` 已经包含这块内存，运行表里却还没有它。这时别的 stream 上的 launch 做准入，会把它算成空闲可复用（`增长 = 0`），既不检查限额，也不拿设备锁。而驱动并不会复用一个还没跑完的 graph 的块（6.15），只能再扩池。

- 正常情况下窗口只有驱动返回到登记之间的几条指令。
- 驱动的 launch 在映射之后被挡住时，窗口会一直开着。上表里，另一个线程卡在满队列时，扩池 2.3 GiB 的 launch 每次都被挡，480 MiB 的有时被挡。实测：限额 4096 MiB，T1 映射 2272 MiB 后被挡在驱动里，T3 在另一个 stream 上的同尺寸 graph 被放行（0.010 s），池到 4544 MiB，超过限额。（**6.18 更正**：T1 当时卡住的位置后来查明多半不是驱动，而是库在 launch 返回后为新 stream 调的 `cuEventCreate`；见 6.18 变异表后的 M26 说明。）
- "两个 launch 同时做准入、都看到空闲池"是同一类问题（6.15 的已知边界）。
- main 根本不追踪运行中的 graph，别的 stream 上的 graph 无论在不在跑，它的内存都会被当成可复用。这不是回归，本分支只剩这个窗口。

**修复**：把登记提前到准入，和准入在同一次持锁里完成。`graph_pool_available` 算完"可用"之后，在同一次持有 gate（读）和 `g_graph_use_lock` 时直接选槽、标记 PENDING（`graph_running_claim_locked`），结果作为票据（`graph_run_ticket_t`）带回 launch 路径：

- 驱动 launch 成功：`graph_launched` 只做 record 事件和写回（`graph_running_finish`）；
- 准入被拒、多设备 graph 后面的设备被拒、驱动报错、launch 进了捕获：撤销票据（`graph_running_cancel`）。槽的序号没变时恢复登记前的整个槽（连同取出的事件）；变了，说明被别的 launch 接管，就销毁自己取出的事件；
- 拿不到票据的情况（该卡没开内存限额，准入时有捕获打开，不是当前设备，per-thread 默认 stream）照旧在 launch 后登记。

这样 T1 一定先登记、后映射，之后的准入都能看到它；两次准入在 `g_graph_use_lock` 上串行，同时 launch 那一条也一并修掉。只追踪第一张卡的限制不变。upload 不登记（6.15：upload 不持有块）。

#### 仍然存在的边界

1. **hook 额外调用的 `cuEventCreate` / `Destroy`**（槽位首次使用、`gap_events_ensure`）：同一 context 里有线程卡在满队列时，这些调用会阻塞。即使不持锁，也会让一个本该返回的 launch 卡住；如果放开队列的正是这个线程，就会死锁。槽位事件会复用，只在新 stream、新 context 首次用槽位时 create。main 上的 `gap_events_ensure` 也有同样的情况。
2. **main 上就有**：设备文件锁（跨进程）持有期间会调用 `cuMemAlloc`、`cuMemAllocAsync`，这两个调用在同样的条件下会阻塞，此时同一张卡上其他进程的分配要等。不是死锁，除非存在跨进程的依赖。

#### 复核的其余条目

| 条目 | 处理 |
|---|---|
| 同一 stream 一直忙时保留最大的 `need`，可能让别的 stream 多算 | 接受，已在已知边界中 |
| 线程在捕获中退出或登记表满时 `capture_reg_any()` 一直为真，在途追踪和空闲后的占空比睡眠关闭 | 接受；令牌桶限流仍然生效 |
| 子图里的 free 节点不计入依赖，内存会多估 | 接受，形状窄 |
| `graph_running_busy_locked` 查询出错时丢弃事件而不销毁 | 只在事件的 context 已经销毁时出错，此时不能也不需要销毁 |
| 去掉同步只在 580、595 上测过 | 570、550 仍未验证 |
| 小项：`vmem_table.h` 注释仍提到 bridge、测试函数名不准确、6.15 里一处外部项目引用、fork 后丢失写优先、`g_graph_use_lock` 注释写着"不阻塞" | 都已修 |

### 6.18 per-thread 默认 stream、同步、去掉淘汰、所有设备（2026-11-11，两张 RTX 2080 Ti 11 GiB，驱动 595.84）

对照一个外部项目同期的同类改动（只读代码），把它做得比我们好的三处补上，第四处（stream / context 的身份）比较后保留我们的做法。

#### 改动

| 项 | 之前 | 现在 |
|---|---|---|
| per-thread 默认 stream | 不追踪（一个句柄对应多少个线程就是多少个 stream） | 按"context + 线程序号"作为一个 stream。线程序号原子递增、永不复用：线程退出后，新线程不会撞上旧记录 |
| legacy 默认 stream | 各 context 共用一个 key | 按 context 区分 |
| 同步 | 不 hook。stream 一直忙时保留它跑过的最大 need，要等别的 stream 查到事件完成才清 | hook `cuStreamSynchronize`（含 `_ptsz`）和 `cuCtxSynchronize`：调用前取"已返回的 launch"计数快照，成功后把该 stream / 该 context 里计数不超过快照的 EVENT 记录置为完成。PENDING 和同步开始后才返回的 launch 不动。没有任何记录时只多一次 relaxed load |
| 记录数 | 固定 32 个槽，满了淘汰最老的，**即使它还在运行** | 可增长的表（初始 32，上限 65536），按 stream 身份查找。超过 64 条后，新 stream 优先回收一条空闲记录（连同它的事件），**正在运行的记录从不回收** |
| 设备 | 只追踪 graph 的第一张卡，而且只在 exec 所在设备是当前设备时追踪 | 每条记录按设备存 need，graph 用到的每张卡都计入 |
| 事件的 context | 在当前 context 创建；stream 属于别的 context 时 record 失败，这次 launch 就不计入 | record 失败时取 stream 所属的 context（`cuStreamGetCtx`），临时 push 后创建事件，每个 stream 只发生一次 |

**stream / context 身份（第四项）比较**：

| | 外部项目（`cuStreamGetId` + `cuCtxGetId`，没有时用 epoch 兜底） | 我们（销毁 hook + context 代数计数） |
|---|---|---|
| 每次 launch 的额外开销 | `cuStreamGetId` 约 28 ns，`cuCtxGetId` 约 15 ns，另外还调 `cuStreamGetCtx` 约 27 ns（`pids` 探针，595.84） | 具名 stream 0 次驱动调用 |
| 捕获安全 | 对正被别的线程 global 捕获的 stream 调 `cuStreamGetId` 返回 900，**对方结束捕获返回 901** | 不调 |
| 句柄复用 | 精确 | stream、context 的所有销毁路径都有 hook（`cuStreamDestroy`、`cuCtxDestroy`、primary release / reset）。剩下一个窄缝：单 stream 阶段的 NO_EVENT 记录，如果它的 stream 属于另一个随后被销毁的 context，记录会留下；句柄被复用时，新 stream 会继承旧的 need 一次（多算，不会少算） |

结论：保留我们的做法。

#### 新用例（`test_graph_mem_admission`）

| 用例 | 内容 |
|---|---|
| [W] | 线程 T 在自己的 per-thread stream 上停住并 launch 一个 graph；本线程 per-thread stream 上同样大小的 graph 在余量不够时被拒；T 在自己的 stream 上再次 launch 则放行（同一 stream 复用） |
| [X] | S1 先跑一个大 graph，同步，再停住 S1 跑一个小的；S2 上中等大小的 graph 应放行（S1 只按小的计）。`cuStreamSynchronize` 和 `cuCtxSynchronize` 两个变体 |
| [Y] | 70 个停住的 stream 各 launch 一个不同的 exec，然后第 71 个在余量不够时被拒。70 既超过旧的 32 个槽，也超过 64 条的回收阈值 |
| [Z] | 别的 context 当前时，向本 context 停住的 S1 launch，再在本 context 的 S2 上 launch 同样大小的 graph，应被拒（单卡可测）；graph 在第一张卡上分配一点、在第二张卡上分配很多，停住，再在别的 stream 上向第二张卡 launch 同样多，应被拒（需要两张卡） |

用例设计上踩到的一点：测试环境设了 `CUDA_CORE_LIMIT=30`，空闲 200 ms 后的第一次 launch 会走占空比路径，**按设计等 stream 跑完**；如果这次 launch 落在一个停住的 stream 上，就会一直等到 host 回调的 30 s 上限。[Z] 第一版因为在停住 S1 之后才创建 context（0.2–0.4 s），命中了这一点。不加载库时，host 回调执行期间 `cuCtxCreate`、`cuDevicePrimaryCtxRetain`、`cuMemAlloc` 都不会等它（`phb` 探针）；加载库时也不会等，等的是 launch 本身。修法：往停住的 stream 上 launch 之前，先在 `g_stream` 上做一次 launch 并同步（`keep_busy`），把需要时间的准备工作都放到停住之前。[W]、[X]、[Y] 也加上了同样的处理，避免碰运气。这是 main 上就有的限流行为，不是本节引入的。

`probe_churn` 新增 `running_threads` 模式：反复创建线程，在各自的 per-thread stream 上 launch、同步后退出。running 表应稳定在回收阈值以内（容量不超过 128，记录数不超过 64）。`running_ctx` 和 `running_streams` 也加上了对 running 表的检查（分别应为 0 条和 1 条）。退出时打印的 table stats 增加了 running 表。

#### 新用例在旧库上的对照

| 用例 | fb3c64c（上一提交） | 本节 |
|---|---|---|
| [W] per-thread stream | FAIL | PASS |
| [X] 同步后只按小 graph 计（stream / context 两个变体） | FAIL / FAIL | PASS / PASS |
| [Y] 70 个 stream 都计入，第 71 个被拒 | FAIL | PASS（70/70 被追踪） |
| [Z] 别的 context 当前、第二张卡 | FAIL | PASS（两部分都 OOM，launch 都没超过 2 s） |

#### 回归（两张 RTX 2080 Ti，595.84，本节最终代码）

| 项 | 结果 |
|---|---|
| `make test` | 32/32，跳过 3 个未安装的框架 |
| `make test-probes` | rc=0。running 表在 churn 后：`running_ctx` 容量 32、0 条；`running_streams` 32、1 条；`running_threads` 128、64 条（回收阈值） |
| `test_graph_mem_admission` 及 `_ptsz` 各 5 次 | 10/10，无失败，无驱动 API 报错 |
| `probe_launch_device` 3 次（新库、main） | 都 rc=0。新库第 1 次限流生效（约 4 次/s），之后两次和 main 的 3 次都约 1000–2000 次/s，与 6.17 相同 |
| TSan | 两个测试通过，**锁顺序/死锁报告 0**。data race 只在 main 已有的位置：令牌桶 `delta`、`rate_limiter`，`gap_begin`，以及 `loader.c` 里由跨进程文件锁保护的账本 |
| 6 进程并发 3 轮 | 18 个都没有超时、没有崩溃；17 个 rc=1 是共用账本互相算进用量（6.16 起一直如此） |
| `make test-gpu-sanitize` | 5/5，无报告 |
| `make test-sanitize` | 22 项通过 |

launch 开销（µs/launch，`exp/bench`，三轮，中位数）：

| | 空 graph | alloc 节点，单 stream | alloc 节点，双 stream |
|---|---|---|---|
| 不加载库 | 0.28 | 0.63 | 0.94 |
| main | 0.36 | 0.75 | 1.03 |
| fb3c64c | 0.37 | 0.95 | 1.93 |
| 本节 | 0.37 | 1.04 | 1.60 |

没有 alloc 节点的 graph（PyTorch / vLLM 的 CUDA graph 用私有内存池，不走 alloc 节点）开销与 main 相同。带 alloc 节点时，单 stream 比 fb3c64c 多约 0.09 µs（准入时登记多一次选槽），双 stream 反而少约 0.3 µs；相对 main 分别多约 0.3 µs 和 0.6 µs，这是追踪运行中 graph 的代价（main 根本不追踪，会把别的 stream 上还在跑的 graph 的内存当成可复用）。

#### 变异（每个变异只改一处，跑 `test_graph_mem_admission` 和 `test_alloc_async_accounting`）

| 变异 | 抓到它的用例 |
|---|---|
| M11 held 不累加 | [O] |
| M12 free 不释放 held | [O]、[W]、[X] |
| M13 运行中从不算忙 | [P]、[V]、[W]、[Y]、[Z] |
| M14 不建依赖 | [Q] |
| M15 忽略自己持有的块 | [O] |
| M16 忽略外来 free | [O]、[W]、[X] |
| M19 轮询时不复查捕获 | [T] |
| M20 异步分配后同步放回 | [A] |
| M21 空闲间隙的同步放回锁内 | [P]、[T]（launch 等了 26.8 s） |
| M22 begin 放回锁内 | [U]（31.5 s） |
| M23 事件操作放回锁内 | [P]、[U]、[V]（31–32 s） |
| M24 PENDING 不算忙 | [V] |
| M27 不追踪 per-thread stream | [W] |
| M28 同步不清理 | [X]（两个变体） |
| M29 回收正在运行的记录 | [Y] |
| M30 事件只在当前 context 创建 | [Z] 第一部分 |
| M31 只追踪第一张卡 | [Z] 第二部分 |
| M18 launch 后登记前不查捕获 | **没抓到**，见下 |
| M25 忽略 `g_capture_beginning` | **没抓到**（竞争窗口太窄，6.17 起如此） |
| M26 准入时不登记（改回 launch 后登记） | **没抓到**，见下 |

M18：准入时登记之后，`graph_running_note` 只剩"准入时有捕获打开、没拿到票据"这一条路径。登记本身不查询事件，只有记录超过 64 条、需要回收空闲记录时才会 `cuEventQuery`，而 record、create 在别的线程捕获时是安全的（6.17 的表）。所以在 [R]、[S] 的条件下这个变异等价，保护只在超过 64 条记录时才起作用，保留。真正关键的守卫是 `graph_pool_available` 里的 `quiet`（遍历时会查询事件）。

M26：准入时不登记，改回 launch 返回后由 `graph_running_note` 登记。[V] 在这个变异上、在 fb3c64c 上都通过（T3 被拒），所以 [V] 区分不了这一项。机器回收前最后几次对照（595，各 1 次）：

| 配置 | fb3c64c | M26 | 本节 |
|---|---|---|---|
| [V] 原样（x = 余量/8，池 512 MiB） | T1 卡住，T3 被拒 | T1 卡住，T3 被拒 | T1 卡住，T3 被拒 |
| x = 余量×10/16（池 2400 MiB） | 同上 | 同上 | 同上 |
| 同上，且 s4 先跑过一次、事件已建好 | T1 卡住，T3 被拒 | **T1 没被挡**，T3 放行（T1 已跑完，合法复用） | **T1 没被挡**，同左 |

结论：T1 "卡在 launch 里"卡的是库在驱动返回后为新 stream 调的 `cuEventCreate`（满队列时会阻塞，6.17 的边界 1），不是驱动本身；而 fb3c64c 和 M26 的 `note` 都是先登记、再建事件，所以 T3 都能看到 T1。事件建好以后，扩池 2.4 GiB 的 launch 在 595 上并没有被满队列挡住。因此：

- 6.17 说的"驱动映射之后被挡住，窗口一直开着"在 595 上**没有被证实**；6.17 那次 T3 被放行（池到 4544 MiB）的情形，T1 当时卡在哪一步，现在无法复查。
- 准入时登记仍然保留：它让"驱动返回到登记之间"的窗口和"两个 launch 同时准入、都看到空闲池"（6.15 的已知边界）都不复存在。代价是单 stream 带 alloc 节点的 launch 约多 0.09 µs。但**没有用例能证明它的必要性**，M26 不变红如实记为测试缺口。
- 想真正测到这一项，需要让驱动在映射之后、返回之前停住（或在两次准入之间插入延迟的测试钩子），留待以后。

测试机已在补这组对照后回收，上表每格只跑了 1 次。

#### 合并前的自查与收敛（2026-11-12，代码只读；测试机已回收，以下改动**未上 GPU**）

**逐项评估是否过度设计**。标准：上机有没有"旧代码失败、新代码通过"的对照；场景在真实负载里会不会出现；代价多大。

| 机制 | 相对 main | 上机对照 | 场景 | 代价 | 结论 |
|---|---|---|---|---|---|
| 空闲池可复用（6.14） | 修误报 OOM | 有 | 一次捕获几十张 graph | 小 | 保留 |
| graph 内按依赖复用（6.14） | 修误报 OOM | 有 | 带临时张量的 graph | 中（`graph_pool_sim.h`） | 保留 |
| 未释放的块、别的 stream 上在跑的 graph（6.15） | 堵超限：每个 stream 停一张 graph，池能无限长 | 有（`hc`、[O]、[P]） | 多 stream 带 alloc 节点的 graph | 事件 + 槽 | 保留 |
| 捕获期间不做事件调用（gate） | 修上一行引入的捕获破坏（901） | 有（[R]、[S]） | 多线程、有线程在捕获 | 读写锁 + 计数 | 保留。其中 begin 计数（M25）从未变红，只有几行，保留 |
| 锁内不调会阻塞的驱动函数（fb3c64c） | 修本分支引入的三处挂起（main 上没有） | 有（[T]、[U]） | 满队列 + 多线程 | 锁外轮询 | 保留 |
| 1. per-thread 默认 stream（借鉴外部项目） | 补少算（不追踪时与 main 相同） | 有（[W]） | 按 per-thread 编译的多线程程序 | 小（key + 线程序号） | 保留 |
| 2. 同步后清记录（借鉴） | 消除本分支"同一 stream 保留最大 need"带来的多算（误报 OOM 方向） | 有（[X]） | 同一 stream 先大后小 | 小（3 个 hook，没有记录时一次 load） | 保留 |
| 3. 不淘汰运行中的记录、所有设备、stream 所属 context 的事件（借鉴） | 补少算（与 main 相同） | 有（[Y]、[Z]） | 超过 32 个 stream、多卡 graph、跨 context launch | 中（复用已有 `slot_table`） | 保留 |
| 准入时登记 | 关"驱动返回到登记"之间的窗口、两次准入同时看到空闲池 | **没有**（M26 不变红） | 多线程在不同 stream 上同时 launch | 中（票据、撤销） | 保留：机制上成立，且已在 595 全量回归里测过；拆掉反而要在没有 GPU 的情况下大改。如实记为测试缺口 |

结论：没有需要抛弃的项。会被质疑的只有"准入时登记"，它的必要性没有用例证明。之前"整体回退 6003720"的提议是错的：那样会把借鉴来的 1、2、3 一起丢掉，而它们都有上机对照。

**自查发现的三处问题，已修（共 18 行）**：

| # | 问题 | 来源 | 修法 |
|---|---|---|---|
| 1 | launch 路径（`finish`、`cancel`）要拿 `g_graph_ev_lock`，而这把锁在 `cuEventDestroy` 期间一直持有。同一 context 有线程卡在满队列时，`cuEventDestroy` 会阻塞，别的 context、别的卡的 launch 也会被拖住。锁的注释写着"launch 不拿"，与代码不符 | fb3c64c 起就有，6003720 扩大了触发面 | 改成读写锁：销毁事件拿读锁，彼此不互斥；`forget_ctx`（context 销毁时）拿写锁。launch 不会再等一个无关的销毁，只有 context 销毁会等 |
| 2 | 两个线程同时往同一 stream launch：X 登记、Y 登记、X 完成（序号对不上，丢掉事件）、Y 被拒，撤销时恢复成 X 当时的 PENDING。之后没有任何操作会清它，别的 stream 一直把它算作在用（多算） | 6003720 | 撤销时恢复出的是 PENDING 就改成 DONE。X 那次可能少算，方向符合"宁可少算" |
| 3 | 销毁 stream 时，先调驱动销毁，再清记录。间隙里别的线程新建的同地址 stream 的记录会被清掉（少算） | fb3c64c 起就有 | 先清记录再销毁。销毁失败时只是丢一条记录（少算） |

验证：本地编译无警告，`make check`、hook 一致性（80 条）通过，`make test-nogpu` 全部通过，`make test-sanitize` 除两项外都通过：`test_delta_gen_campaign`、`test_delta_gen_hard` 是 SM 限流的纯仿真，不链接这里改的代码，在这台无 GPU 的开发机上用 ASan 跑约 131 s，超过默认 120 s 时限；单独放宽时限重跑都 rc=0，没有 sanitizer 报告（测试机上 6.18 的 22 项都在时限内）。**没有上 GPU**：第 1 处可以从代码审查确认；第 2、3 处要稳定复现需要插入控制时序的测试钩子，没有做。下一次有 GPU 时，应至少重跑 `test_graph_mem_admission`（含 `_ptsz`）、`test-probes`、TSan。

#### fork 安全与内存安全复查（2026-11-12，代码只读；**未上 GPU**）

**fork**：本分支新增或改动的锁、表和计数在子进程里都有处理（`child_after_fork` → 各模块的 `*_reset_after_fork`）：

| 状态 | 子进程里 |
|---|---|
| `g_capture_gate`（读写锁，写优先） | 从静态初始化器 memcpy，保留写优先属性 |
| `g_capture_reg_lock`、`g_graph_cost_lock`、`g_graph_use_lock`、`g_pool_dev_lock`、`g_gap_lock[]` | `pthread_mutex_init` |
| `g_graph_ev_lock`（本轮改成读写锁，默认属性） | `pthread_rwlock_init`，等价于静态初始化器 |
| capture 登记表、cost 表、held 表、running 表、pool 表 | `slot_table_abandon`：只丢指针，不 free（父进程别的线程可能正在用，子进程里 free 不安全）；之后的 find、遍历在容量为 0 时直接返回，insert 会重新分配 |
| `g_capture_beginning`、`g_graph_held_bytes`、`g_graph_held_count`、`g_graph_running_count`、`g_graph_streams` | 清零 |
| 父进程的事件句柄 | 随表一起丢弃，不销毁（CUDA context 不跨 fork） |
| `g_graph_running_seq`、`g_graph_submitted`、`g_graph_ctx_gen`、`g_graph_threads`、`t_graph_thread` | 不清。都是单调递增的计数，子进程表是空的，旧值不会匹配到任何记录；`t_graph_thread` 只在 fork 的那个线程里存活，号码仍然唯一 |

fork 时别的线程正握着票据，或者正在锁外 record / 销毁事件：这些线程在子进程里不存在，相关状态随表一起丢弃。子进程处理函数里只有 init、memset、赋值，没有 malloc 和驱动调用。结论：不需要额外处理。

**内存安全复查发现两处句柄复用问题，已修**：

| # | 问题 | 来源 | 修法 |
|---|---|---|---|
| 4 | 回收空闲记录时，会把它的事件连同记录一起交给新 stream 的 launch，而那个事件可能属于**另一个 context**。从登记到锁外 record 之间（跨越驱动 launch），如果别的线程正当地销毁了那个 context，句柄就失效了；应用这时新建的事件可能拿到同一个地址，我们的 `cuEventRecord` 就会记到**应用的事件**上，悄悄改变应用的同步语义 | 6003720（回收） | 只接手属于当前 context 的事件；属于别的 context 的放进票据的 `dropped`，在锁外按代数检查销毁 |
| 5 | `cuCtxDestroy`、primary reset 在驱动销毁 context **之后**才清记录、递增代数。这中间别的线程在锁外销毁该 context 的事件时，代数检查仍然通过，可能销毁应用新建的、地址相同的事件 | 7de2cf5 起（事件随 6.15 引入） | 把 `graph_use_forget_ctx` 挪到驱动调用**之前**：写锁先等正在进行的销毁结束，再递增代数，之后的销毁都会跳过。销毁失败时只丢记录、泄漏事件，都无害 |

primary release 仍在驱动调用之后清理：调用前无法知道这是不是最后一次 release（只有最后一次才会重置 context），所以 #5 的窗口在这条路径上还在。窗口只有驱动返回到加写锁之间的几条指令，还要恰好有一个该 context 的事件在锁外被销毁，并且应用同时新建的事件拿到了同一个地址。记为已知边界。

其余核对过、没有问题的：`need[]` 和 `g_graph_streams[]` 的下标都检查了 `0 <= dev < MAX_DEVICE_COUNT`；slot 表采用后移删除，代码里删除之后都不再用旧指针，回收那里删除后立即 insert，删除后 insert 一定能找到空位；票据（含 `saved`，约 200 字节）在栈上，不跨线程；撤销时按 key 重新查找，不用登记时的指针（中间可能扩容）。

验证：本地编译无警告，`make check`、hook 一致性通过，`make test-nogpu` 全部通过，`make test-sanitize`（时限放宽到 300 s）22 项全部通过，没有 sanitizer 报告。#4、#5 都要构造跨线程的 context 销毁和句柄复用才能复现，没有用例覆盖；下一次有 GPU 时，应连同 88e48a7 一起重跑 `test_graph_mem_admission`（含 `_ptsz`）、`test-probes`（`running_ctx`、`ctx_multi`、`primary_release`）、TSan。

#### 88e48a7、eb811f3 上机回归（2026-11-12，单卡 RTX 3080 10 GiB，驱动 595.84，CUDA 13.0 工具链）

| 项 | 结果 |
|---|---|
| `make test` | 29/30，跳过 5 个未安装的框架。失败的是 `test_graph_mem_admission_ptsz` 的 [P]，见下 |
| `make test-probes` | rc=0。各表回到 0；`capture_thread_exit`、`pool_get`、`running_streams` 的 1 和 `running_threads` 的 64 是预期；`running_ctx` 容量 32、0 条。fork 循环 60 次，0 挂起、0 异常。双卡模式（`exec_multi`、`ctx_multi`、`primary_release`）因单卡跳过 |
| `test_graph_mem_admission` 及 `_ptsz` 各 5 次 | 10/10，无驱动 API 报错。[Z] 第二部分（第二张卡）跳过 |
| TSan | 两个测试通过，**锁顺序/死锁报告 0**。data race 只在 main 已有的位置（令牌桶 `delta`、`rate_limiter`、`change_token`，`gap_begin`，`loader.c` 里由跨进程文件锁保护的账本） |
| 6 进程并发 3 轮 | 18 个都没有超时、没有崩溃；12 个 rc=1 是共用账本互相算进用量 |
| `make test-gpu-sanitize` | 5/5，无报告 |
| `make test-sanitize` | 22 项通过 |

launch 开销（µs/launch，三轮）：

| | 空 graph | alloc 节点，单 stream | alloc 节点，双 stream |
|---|---|---|---|
| 不加载库 | 0.21 | 0.47 | 0.65 |
| main | 0.27 | 0.54 | 0.74 |
| 6003720 | 0.28 | 0.71 | 1.19 |
| 本轮（eb811f3） | 0.28 | 0.75 | 1.14 |

本轮的修复没有带来可测的开销（单 stream 多出的 0.04 µs 在 6003720 自身三轮 0.69–2.04 的波动之内）。

**[P] 偶发失败**：`make test` 里那次失败后，两个变体又各重跑了 20 次（一次只跑一个，环境和 `make test` 相同）。第 8 次 `_ptsz` 的 [P] 再次失败：hold 住 `g_stream` 后在上面 launch a，再在另一个 stream 上 launch 同样大小的 b，期望 b 被拒，实际放行。这次运行用了 121 s，其他每次约 90 s，多出的 30 s 正是 `hold_stream` 的超时。原因：[P] 在 hold 之前刚做过 `trim_pool`（把约 2.6 GiB 的池放掉），偶尔超过 200 ms；于是 a 的 launch 成了闲置后的第一次 launch，走占空比路径，**按设计**一直等它的 stream 跑完，直到 30 s 后 hold 放手，a 已经跑完，b 放行是对的。这是测试的问题，不是库的问题，路径在 main 上就有，和 6.18 [Z] 第一版是同一回事。[U]、[V] 也会往刚 hold 住的 stream 上 launch，有同样的隐患（这次没撞上）。

修法（只改测试）：新增 `keep_busy_on(stream)`，在当前 context 里建一个空 graph，在要 hold 的 stream 上 launch 并同步，[P] 的四次 hold 和 [U]、[V] 的 hold 之前都调用。[W]–[Z] 原来的 `keep_busy` 不变。修后的重复结果见下。

修后重复：节点回收前跑完 20 次（`_ptsz` 10 次、普通 10 次交替），**20/20 通过**，原计划 40 次。每次约 90 s，只有第 3 次 `_ptsz` 用了 316 s（多出约 226 s），但通过了，输出里各段耗时（[T]、[U]、[V] 的 took）和别的轮次一样。机器回收前没来得及定位慢在哪里；没有 FAIL，也不是 30 s 超时的整数倍，只能记为未解释的现象，下一次有 GPU 时给用例加分段计时再看。

#### 慢运行与偶发失败的根因；占空比路径的等待加上限（2026-11-12，单卡 RTX 3080，595.84）

给每个用例加时间戳重复运行（`_ptsz` 和普通各若干次），并在输出停顿时用 gdb 抓栈。结论有三条：

**1. [P] 每次多出约 30 s：驱动本身的行为，不是库的问题。** 卡在最后一步"同一个 exec 换一条 stream launch"：调用栈停在 libcuda 的 `cuGraphLaunch_ptsz` 内部（由 hook 调用真实驱动的那一行进入）。原生探针 `preplay` 重放 [P] 的全部 launch：不加载库时这一步 0.000 s；加载库、限额 4096 MiB 时 8.5 s（探针 hold 8 s）；限额 9000 MiB 时 0.1 s；**不加载库但跳过那次被拒的 b 时同样 8.5 s**。也就是说，池里没有空闲块时，驱动会把同一个带内存节点的 exec 在别的 stream 上的 launch 挡在主机侧，直到它上一次 launch 跑完。库按设计拒绝了 b，池里就少了一块，于是撞上了这条驱动行为。准入本身是对的（同一个 exec 的内存不算占用）。测试改为 0.3 s 后从另一个线程放开 hold。

**2. [P] 的偶发失败、[Y] 偶尔多出 30/97 s：占空比路径无上限地等 stream（main 上就有）。** 算力限额小于 100 时，设备闲置超过 200 ms 后的第一次 launch，hook 会 record 开始和结束两个事件，并一直等结束事件完成才返回。结束事件要等**这条 stream 上 launch 之前排着的所有工作**都跑完。

- [P]：hold 之前的 `trim_pool` 偶尔超过 200 ms，a 的 launch 走进这条路径，等满 hold 的 30 s，a 已经跑完，b 放行是对的（上一节的 `keep_busy_on` 规避了它）。
- [Y]：70 条 stream 各挂一个 hold 回调，回调都要等到循环结束才放手（上限 30 s），驱动依次执行这些回调。限流的令牌桶让循环里某次 launch 睡眠超过 200 ms 时，下一次 launch 就被当成"闲置之后"，等自己的 stream，而那条 stream 前面的回调要一个个等满 30 s，所以耗时是 30 s 的倍数。单独的探针 `yplay`（同样 70 条 stream）没有复现，令牌桶状态取决于前面跑过的用例；结论依据是耗时是 30 s 的倍数，以及只有这条路径会等 stream。附带说明：被限流时，令牌桶自己的睡眠也会让下一次 launch 被当成"闲置之后"。

真实负载下的后果（`gapdead` 探针，限额 30）：

| stream 上排着的工作 | 不加载库 | main、修复前的本分支 |
|---|---|---|
| host 回调，等本线程 launch 之后才设置的标志（回调自带 20 s 上限） | launch 立即返回 | 21 s |
| `cuStreamWaitValue32`，等本线程 launch 之后才写的主机内存 | 立即返回 | **永久死锁**（60 s 超时被杀） |

gdb：`cuGraphLaunch` → `gap_end` → 轮询（main 上是 `cuEventSynchronize`）。所有 kernel launch hook 和 graph launch 都走这里。会触发的写法：`cuStreamWaitValue` 做主机-GPU 同步、外部信号量（Vulkan/DX 互操作）、host 回调等待应用线程、kernel 轮询主机在 launch 之后才写的标志。

**修复**：`gap_end` 最多等 1 s（`GAP_WAIT_MAX_NS`），到点还没完成就放弃这次测量，不注入睡眠，照常记最后 launch 时间。代价是 GPU 时间超过 1 s 的 launch 拿不到这一次的占空比睡眠；这样长的 kernel 本来就由约 100 ms 一次的 NVML 采样控制，令牌桶不受影响。上限取 1 s：不至于漏掉正常 kernel 的测量（占空比睡眠本身封顶 500 ms），又把死锁变成一次最多 1 s 的延迟。

**新用例 `test_gap_wait_bounded`**（driver API，随 `make test` 跑）：闲置 300 ms 后，stream 上排一个 `cuStreamWaitValue32`，等本线程在 launch 返回后才写的主机内存，graph launch 和 kernel launch（PTX JIT 的空 kernel）各一次；10 s 后看门狗写入，旧库判失败而不是挂死；0.5 s 内返回说明 gap 路径没有生效，判 SKIP。

| | 旧库（eb811f3） | 新库 |
|---|---|---|
| graph launch | 10.0 s，FAIL | 1.0 s，PASS |
| kernel launch | 10.0 s，FAIL | 1.0 s，PASS |
| `gapdead waitvalue` | 永久死锁 | 1.0 s 返回 |
| 不设算力限额 | — | SKIP |

**3. [J] 每次约 47 s**：300 次 context 创建销毁本身的耗时，不是卡住。

**修复后的重复**（新库，[P] 改为 0.3 s 放开）：`_ptsz` 和普通各 8 次，**16/16 通过**，每次 58–62 s（之前 90–316 s）。[Y] 16 次里 12 次 0.1–0.4 s，4 次 1.3–1.4 s：后者正是撞上占空比路径、被 1 s 上限截住，印证了上面对 [Y] 的判断。[P] 1.3–1.9 s。

**回归（新库）**：`make test` 31/31 通过（跳过 5 个未安装的框架），含 `test_gap_wait_bounded` 和原有的占空比用例 `test_runtime_launch_gap`；`make test-probes` rc=0，fork 循环 60 次 0 挂起，graph 限流探针与之前一致（约 2.6 万次/s）；`make test-gpu-sanitize` 5/5。

### 6.19 普通分配超限时先 trim 本进程空闲的 graph 池（2026-11-18，分支 fix/graph-pool-trim-on-oom；Tesla V100-PCIE-16GB，驱动 550.127.05，CUDA 12.4 工具链）

#### 问题

6.5 实测过：物理显存不够时，`cuMemAlloc` 会让驱动自行回收进程里空闲的 graph 池，然后分配成功（`cuMemAllocAsync` 不会）。限额小于物理显存时，驱动看不到压力，不会回收；NVML 又把空闲池算作占用，于是库会拒掉一次在"大小等于限额的卡"上能成功的分配。6.14 当时记为"那是真实占用"，没有考虑到驱动会隐式回收。

触发条件：同一进程既用 graph 内存节点（`cudaMallocAsync` 后端捕获、手工建的分配节点），又做普通分配（cuBLAS workspace、NCCL、别的库的 `cudaMalloc`），且接近限额。

#### 实现

`prepare_allocation()` 判定超限后、返回 OOM 之前（在超分账本清理之后），对**不属于 graph 的分配**调用 `graph_pool_trim(device, 缺口)`：

1. 查 `CU_GRAPH_MEM_ATTR_RESERVED_MEM_CURRENT`（`before`），小于缺口就不 trim。
2. 有捕获打开（`capture_reg_any()`）不 trim：trim 在别的线程的 global 捕获旁边是否安全没有数据（`probe_capture_apis` 没测过它）。
3. 估计空闲部分：`graph_pool_idle()` = 池 − 持有块 − 所有仍在运行的 launch 的需求（复用 `graph_pool_available()`，不指定 stream）。不足以补上缺口就不 trim：trim 了也放不下，只会让下一次 launch 重新映射。
4. `cuDeviceGraphMemTrim(device)`，再查一次池（`after`），把 `before − after` 从 NVML 用量里扣掉，重新判定。用池的差值而不是重读 NVML：差值是驱动给的精确数，NVML 在 trim 之后可能还没更新（6.15 [Q] 疑似见过，未证实）。估计只用来决定"要不要试"，扣多少只看实测差值：驱动不会放掉正在运行或排队待运行的 graph 的块（单 stream 的运行记录不带事件，估计会把它们算成空闲，这时 trim 放不掉，差值为 0，照旧拒绝）。

哪些路径会 trim（`in_graph` 参数）：

| 调用 | 会不会 trim | 原因 |
|---|---|---|
| `cuMemAlloc`、`cuMemAllocPitch`、`cuMemAllocManaged`、数组、`cuMemCreate`、`cuMemHostAlloc`/`cuMemHostRegister` 的事后检查 | 会 | 不属于 graph |
| `cuMemAllocAsync`/`cuMemAllocFromPoolAsync`（含 `_ptsz`），stream 不在捕获中 | 会 | 同上。原生驱动对它不回收，这里比原生宽松，但 trim 只放空闲页，没有副作用 |
| 同上，stream 在捕获中；`cuGraphAddMemAllocNode` | 不会 | 从池里拿，空闲部分已由 `graph_pool_absorbs()` 计入 |
| graph upload/launch、带 UPLOAD 的 instantiate 的增长量检查（`graph_mem_admit_dev`，新增 `in_graph = 3`） | 不会 | 增长量已扣掉池的空闲部分（`graph_pool_available()`）；trim 放掉的正是它要复用的页，放行反而越限。用例 [G] 专门检查这一条 |

开销：正常路径（没超限）不变，只多一个整型比较。只有判定超限后才查池（约 10 ns）；有空闲池且足够时才 trim。trim 在持有设备文件锁时调用，和 hook 随后调用的 `cuMemAlloc` 一样；锁的顺序是"文件锁 → `g_capture_gate` 读锁 → `g_graph_use_lock`"，没有反向的路径（文件锁在 `load_limited_memory_view` 和 `nvml_hook.c` 的显存查询里拿，这些地方都不持 gate、`g_graph_use_lock` 或捕获登记表的锁；持这些锁的地方都不拿文件锁），gate 和 `g_graph_use_lock` 里只调用 `cuEventQuery`，不会阻塞。没有新增全局状态和堆内存，fork 后沿用已有的重置。

#### 已知边界

- **与"增长为 0"的 graph launch 并发**：另一线程的 launch 在准入时看到空闲池、算出增长为 0，就不拿设备锁；如果 trim 正好发生在它准入之后、驱动映射之前，它会重新映射新页，而 trim 这边已经把这部分算作释放并放行了分配。越限的上限是那个 graph 的池内存。要关掉这个窗口，launch 的热路径就得加原子计数或读写锁（每次 launch 十几到几十 ns），不划算；驱动自己的隐式回收也有同样的竞争（原生下表现为 launch 返回 OOM）。窗口只在"普通分配正好在限额边界"与"另一线程 launch 带内存节点的 graph"同时发生时出现。
- **有捕获打开时不 trim**：仍按旧行为误拒。
- **只 trim 本进程的池**：同容器别的进程的空闲池不动。
- **超分（oversold）时**：只在超过限额时 trim；没超限额但超过物理显存、走 UVA 的分配不会先 trim（少了一次优化，不会越限）。
- **trim 会不会等正在运行的 graph、会不会被别的线程塞满的 stream 挡住（6.17 那类）**：没有数据，[D] 用看门狗兜底并计时，上机确认。若会挡住，和 hook 在同一把文件锁下调用的 `cuMemAlloc` 是同一类暴露。

#### 新用例 `test_graph_pool_trim`（driver API，随 `make test` 跑；需 `CUDA_MEM_LIMIT`）

| 用例 | 场景 | 期望 |
|---|---|---|
| [A] | 一个 graph 跑完留下约 1/3 余量大小的空闲池，`cuMemAlloc(余量 + need/2)` | 放行，池归 0；随后 launch 该 graph 被拒（不越限），释放后 launch 成功 |
| [B] | 同上，用不在捕获中的 `cuMemAllocAsync` | 放行，池归 0 |
| [C] | 请求超过"余量 + 整个池" | 拒绝，池不变（不做无用的 trim） |
| [D] | graph 排在 `cuStreamWaitValue32` 后面、已映射未运行，请求要用到它的池内存 | 拒绝（trim 放不掉，差值为 0）；放开后再请求放行 |
| [E] | 池里既有 graph 留下的持有块 H，又有空闲块 I；请求的缺口大于 I、小于 H+I | 拒绝，池不变（把持有块算成空闲就会 trim、放掉 I，池变小，用例失败）；`cuMemFree` 持有块后放行 |
| [F] | 另一个 stream 上开着 relaxed 捕获 | 拒绝，池不变；结束捕获后放行 |
| [G] | 空闲池 a，另一个 graph 需要 2a，余量只剩 a/2 | launch 被拒，池不变（graph 准入不 trim） |

变异预期（上机时验证）：去掉 trim → [A][B][D 第二步][E 第二步][F 第二步] 失败；用估计值代替实测差值 → [D] 越限放行；graph 准入也 trim → [G] 放行；去掉捕获检查 → [F] 第一步放行、池归 0；去掉"空闲不足不 trim" → [C] 池被清空；估计时不扣持有块 → [E] 第一步池变小。[D] 依赖单 stream 的运行记录不带事件（库会尝试 trim），如果之前的用例在第二条 stream 上 launch 过，[D] 就不再覆盖"按实测差值"这一点。

#### 本地验证（无 GPU）

`make build` 无告警；`make check` 通过（hook 一致性 608 项；结构体布局、ABI 签名因本机没有 CUDA 头跳过，本次没有改结构体）；`make cppcheck` 无报告；`make test-nogpu` 22/22；`make test-sanitize`（ASan+UBSan）22/22；独立代码审查一轮：没有阻断问题，指出的文档措辞、[E] 测不到持有块、[D] 的前提已据此修正；新用例和 `test_graph_mem_admission` 用 CUDA 13.4 的 `cuda.h` 做了 `-Wall -Wextra` 语法检查。**GPU 上的用例、回归和变异都还没有跑。**

#### 上机验证（Tesla V100-PCIE-16GB 单卡，驱动 550.127.05，CUDA 12.4 工具链；限额 4096 MiB、算力 30）

本节之前的所有 graph 记账验证都没有覆盖 550，这是第一次在 550 上跑。

新用例 `test_graph_pool_trim`，分支与 main 对照：

| 用例 | 分支 | main |
|---|---|---|
| [A] 池 1280 MiB 空闲、余量 2506 MiB，`cuMemAlloc(余量 + 640 MiB)` | 放行，池归 0；随后 launch 被拒，释放后成功 | **拒绝** |
| [B] 同上，`cuMemAllocAsync` | 放行 | **拒绝** |
| [C] 超过余量 + 整个池 | 拒绝，池不变 | 拒绝 |
| [D] graph 排在 `cuStreamWaitValue32` 后面 | 拒绝；日志显示**尝试了 trim、放掉 0 字节**；分配 0.000 s 返回（trim 不等正在运行的 graph）；graph 跑完后放行 | 第一步拒绝，第二步**拒绝** |
| [E] 持有块 + 空闲块（池 1440 MiB） | 拒绝，池不变；释放持有块后放行 | 第二步**拒绝** |
| [F] 另一个 stream 开着 relaxed 捕获 | 拒绝，池不变；结束捕获后放行 | 第二步**拒绝** |
| [G] graph launch 增长超过余量 | 拒绝，池不变 | 拒绝 |
| 结果 | **PASS**，1.0 s | FAIL（5 处，与预期一致） |

变异（只换 `cuda_hook.c`，其余相同）：

| 变异 | 结果 |
|---|---|
| graph 增长量检查也 trim（`in_graph = 0`） | [G] 失败：launch 被放行 |
| 去掉捕获检查 | [F] 失败：捕获打开时被放行（顺带看到：另一个 stream 开着 relaxed 捕获时 trim，捕获仍正常结束） |
| 估计空闲时不扣持有块 | [E] 失败：池从 1440 MiB 掉到 960 MiB |
| 用估计值代替实测差值 | [D] 失败：graph 仍在用池时放行，越限 |
| 去掉"空闲不足不 trim" | [C] 失败：池从 1280 MiB 被清空到 0；[E] 失败：池从 1440 MiB 掉到 960 MiB |
| 去掉 trim | [A]、[B]、[D] 第二步、[E] 第二步、[F] 第二步失败（与 main 相同） |

trim 在捕获旁边是否安全（`probe_capture_apis`，550）：本线程开着 global 捕获时调用 `cuDeviceGraphMemTrim`，返回 0，捕获正常结束（0）；去掉捕获检查的变异里，另一个 stream 开着 relaxed 捕获时 trim，捕获也正常结束。库仍然在有捕获时不 trim：别的驱动版本、别的线程的 global 捕获都没有数据。

trim 会不会等正在运行的 graph：[D] 里 graph 被 `cuStreamWaitValue32` 挡着，分配 0.000 s 返回，trim 放掉 0 字节，不等。

回归（分支）：

| 项目 | 结果 |
|---|---|
| `make test`（`run_tests_with_env.sh`） | 32/32 通过，5 个框架测试因未安装跳过（本机没有 torch） |
| `test_graph_mem_admission` 及 `_ptsz` | 包含在上面，通过 |
| `make test-probes` | rc=0；fork 循环 60 次，0 挂起、0 异常；graph 限流探针 6000 个 graph 4.57 s 实例化（36399 次 launch 同时进行） |
| `make test-gpu-sanitize` | 6/6（`test_graph_pool_trim` 已加入列表） |
| `test_graph_pool_trim` 重复 20 次 | 20/20，每次 0.76–3.26 s |

没有验证的：PyTorch（本机未装）；双卡；570、580、595 上的 trim 用例（595 上的旧用例照旧）。

### 6.20 实验：切到 RELAXED 能否让内部查询不弄坏别的线程的 GLOBAL 捕获（2026-11-18，Tesla V100-PCIE-16GB，驱动 550.127.05，不加载本库）

背景：库现在的做法是"进程里有捕获打开就不查 event、不记 event"（`capture_reg_any()` + `g_capture_gate`），代价是捕获期间运行中的 launch 一律按已完成算（少算）。另一种做法是在内部调用前后用 `cuThreadExchangeStreamCaptureMode` 把本线程切到 RELAXED 再切回来。这里实测它是否真的有效。

方法（探针 `xmode`）：线程 A 在自己的 stream 上开始捕获并放入一个节点，然后线程 B 做一次调用，最后 A 结束捕获。每一项都重新开一次捕获，互不影响。"pending" 是一个排在 `cuStreamWaitValue32`（等一个直到最后才写的主机内存）后面的 event，"done" 是已经完成的 event。

| A 的捕获 | B 的做法 | B 的调用 | B 得到 | A 结束捕获 |
|---|---|---|---|---|
| GLOBAL | 默认模式 | 什么都不做 | — | 0 |
| GLOBAL | 默认模式 | `cuEventQuery`（done 与 pending）、`cuEventSynchronize`、`cuStreamQuery`/`cuStreamSynchronize`（B 自己的 stream）、`cuMemAlloc` | 900 | **901（被弄坏）** |
| GLOBAL | 默认模式 | `cuEventRecord`（B 自己的 stream）、`cuEventCreate`+`Destroy`、`cuDeviceGetGraphMemAttribute`、`cuDeviceGraphMemTrim` | 0 | 0 |
| GLOBAL | **调用前后切 RELAXED** | `cuEventQuery`（done 0、pending 600）、`cuEventSynchronize`、`cuStreamQuery`、`cuStreamSynchronize`、record、create/destroy、池查询、trim | 正常结果 | **0（不受影响）** |
| GLOBAL | 切 RELAXED 再切回，然后调用 | `cuEventQuery`(pending) | 900 | 901：切回确实生效 |
| THREAD_LOCAL、RELAXED | 默认模式 | `cuEventQuery`(pending) | 600 | 0：只有 GLOBAL 捕获会牵连别的线程 |
| 本线程自己的 GLOBAL 捕获 | 默认模式 | `cuEventQuery`(pending) | 900 | 901 |
| 本线程自己的 GLOBAL 捕获 | 调用前后切 RELAXED | `cuEventQuery`(pending) | 600 | 0 |

开销：切过去再切回来一次 14.4 ns；同一台机器上 `cuEventQuery`（已完成的 event）一次约 1.1 µs。

结论：

1. 与 CUDA 文档描述的一致：调用前后切到 RELAXED，查询类调用就不会弄坏别的线程（以及本线程自己）的 GLOBAL 捕获。切回之后又恢复限制。
2. **RELAXED 只是不再拒绝，调用该做的事照做**：`cuMemAlloc`+`cuMemFree` 在 RELAXED 下不再返回 900，而是真的做隐式同步，被那条一直挂着的 stream 挡住，探针在这一步卡死（已从 RELAXED 组里去掉）。所以它解决不了 6.17 那类阻塞问题，也解决不了"record 被捕获进用户 graph"的问题（与模式无关）。
3. 附带：别的线程开着 GLOBAL 捕获时，`cuDeviceGetGraphMemAttribute` 和 `cuDeviceGraphMemTrim` 在默认模式下也不会弄坏它（550）。加上 6.19 的结果（本线程 GLOBAL、另一 stream 的 relaxed 捕获），trim 在 550 上没发现不安全的情况；库仍保留"有捕获就不 trim"，因为别的驱动版本没有数据。

#### 据此修改：有捕获打开时仍判断已有的运行记录（同日，同一台 V100、550）

原来有捕获打开（`capture_reg_any()`）时，`graph_pool_available()` 完全不看运行记录，**正在运行的 launch 一律当作已完成**。别的 stream 上的 launch 因此会算出增长为 0、不检查限额，而驱动不会复用正在用的块，只能映射新页，最多越限那个 graph 的池内存（6.15 那类绕过，只出现在捕获期间）。

改法（`graph_event_query_relaxed()`、`graph_running_busy_locked(r, quiet)`）：有捕获打开时，对已有的、带事件的运行记录仍然 `cuEventQuery`，查询前后把本线程切到 RELAXED 再切回。只改查询：仍然不新建记录、不 claim、不 record（record 可能落进捕获，与模式无关）；capture gate 保留；占空比路径不变。切换失败或查询返回别的错误时，按旧行为当作已完成，记录不动。正常路径（没有捕获打开）不变；有捕获打开时每次查询多两次切换（约 29 ns）。

新用例 `test_graph_capture_running`（已加入 `run_gpu_sanitize.sh`）：两条 stream 都 launch 过（运行记录带事件），余量只剩半个 graph；G1 挂在 s1 上运行，另一个线程开着 GLOBAL 捕获，在 s2 上 launch 同样大小的 G2。

| | 新库 | 旧库（c6e049b） | 变异：查询不切换 |
|---|---|---|---|
| [A] G1 在跑时 launch G2 | **拒绝** | 放行（越限） | 放行（查询被拒，当作已完成） |
| [B] G1 跑完后 launch G2 | 放行 | 放行 | 放行 |
| 另一线程结束捕获 | 0 | 0 | **901（被弄坏）** |
| 结果 | PASS，重复 10 次 10/10 | FAIL | FAIL |

回归（新库）：`test_graph_mem_admission_ptsz`、`test_graph_pool_trim`、`test_gap_wait_bounded`、`test_alloc_async_accounting` 通过；`make test-gpu-sanitize` 7/7（含两个新用例）。`test_graph_mem_admission` 第一次 [Z] 的前置检查失败（"the launch on the parked stream waited 2.5 s: not set up as meant"，即用例自己的 setup 没达到预期，不是断言失败），重跑通过。[Z] 里没有打开的捕获，与本次改动无关；推测是占空比路径的 1 s 上限加上限流睡眠偶尔超过用例的 2 s 门限，**未查实**，记为待查。

没有跑的（机器 13:32 回收）：全量 `make test`、`test-probes` 没有在这次修改后重跑（修改前的 c6e049b 全量 32/32、probes rc=0）；`test_graph_mem_admission` 只跑了两遍。只验证了 550。

#### 合并前验证（2026-11-19，RTX 3080 10 GiB，驱动 595.84，CUDA 13.0 工具链，分支 e3542da）

6.19、6.20 的修改之前只在 V100/550 上验证过，最终提交没有跑过全量回归。这一轮在 595 上补齐：

| 项目 | 结果 |
|---|---|
| `make test`（`run_tests_with_env.sh`） | **33/33 通过**（含 `test_graph_pool_trim`、`test_graph_capture_running`），5 个框架测试因未安装跳过 |
| `make test-probes` | rc=0；fork 循环 60 次，0 挂起、0 异常；graph 限流探针 6000 个 graph 3.47 s 实例化（48601 次 launch 同时进行）；`probe_capture_apis` 加载库与不加载库输出一致，本线程 global 捕获中 `cuDeviceGraphMemTrim` 不破坏捕获 |
| `make test-gpu-sanitize` | 7/7（含两个新用例），无 ASan/UBSan 报告 |
| `test_graph_mem_admission` 与 `_ptsz` 交替各 3 次 | 6/6，每次 59–61 s；连同全量里的各 1 次共 8 次，[Z] 的前置检查都没有再失败（V100/550 上那一次仍未复现，记为待查） |
| main 的库跑两个新用例（对照） | `test_graph_pool_trim` 5 处失败、`test_graph_capture_running` [A] 越限放行，与 550 上一致 |
| `xmode` 探针（不加载库） | 与 550 完全一致：默认模式下查询/同步/`cuMemAlloc` 弄坏别的线程的 GLOBAL 捕获，前后切 RELAXED 则不会，切回后恢复；本线程自己的 GLOBAL 捕获同样；`cuDeviceGetGraphMemAttribute`、`cuDeviceGraphMemTrim` 在默认模式下也不破坏。切换一次 26.7 ns，`cuEventQuery`（已完成）229 ns |

### Managed Memory 随 CUDA context 销毁的退账

本节对应 HAMi-core #475。实际通过 `cuMemAllocManaged` 得到的 `UVA_SYNC` 和 `UVA_ASYNC` 会记入虚拟显存。分配成功后查询 `CU_POINTER_ATTRIBUTE_CONTEXT`，把归属记入进程私有记录。查询失败仍按已通过预算检查的设备入账，由显式 free 或进程退出清理。只有实际以 `GLOBAL` 分配的指针入账，`ATTACH_HOST` 保留原有口径。

`ctx` 决定哪次销毁结束记录的生命周期，`host_index` 决定退回原先扣过的设备槽位。显式 free 记录调用前的分配序号，context 销毁记录调用前的序号上界，避免旧操作消费后来复用地址或 context 句柄的记录。私有表在互斥锁内维护每卡总量，持共享区写锁后发布最新总量。这样还能处理同地址在不同设备槽位重新登记，避免把差值全部记到新槽位。共享区写锁获取失败时保留待发布的总量。共享文件布局保持原样，fork 子进程仅清空继承的私有记录、序号和各卡总量。

#### 双卡实测

两张 RTX 3080 10 GiB，驱动 595.84，CUDA 13.0 工具链。基线为 `094f882`，开启 `VMEMORY_NODE_ENABLED=1`，总配额 4 GiB，用例设置超卖比例 2。测试先检查指针确实来自 Managed 回退，再检查分配 context、各设备槽位和销毁后的指针状态。

| 场景 | 基线 | 修复版 |
|---|---|---|
| 设备 0 的 context 为当前 context，设备 1 上的 stream 成功走 async Managed 回退 | 指针归属设备 0，设备 1 入账 2,576,980,374 字节。显式 async free 归零。再次分配，省略 free 并销毁设备 0 的分配 context 后，指针查询返回 `CUDA_ERROR_INVALID_VALUE`，设备 1 仍保留整笔账 | 显式 free 和销毁分配 context 都使设备 1 归零，其他槽位保持原值，设备 1 的 stream 仍可同步 |
| 显式 `GLOBAL` 分配 32 MiB 后直接 `cuCtxDestroy` | 驱动已释放指针，旧账保留 32 MiB | 恢复分配前账本值 |
| primary reset 与最后一次 primary release | 驱动已释放指针。在同一进程反复执行时，地址复用与旧记录叠加，新分配的增量也出现错误 | reset 和最后一次 release 各退清 32 MiB，非最后一次 release 保留原账 |

跨设备回退沿用按请求 stream 设备做预算和记账的行为。分配 context 用于生命周期清理，因此修复退账时可以保留这个已能成功执行的调用路径。

#### 回归方法

- `test_alloc_pool_async` 与 `test_alloc_pool_async_ptsz` 使用同一份用例源码。修复前返回 1，修复后两版均返回 0，新增用例均实际执行。`ATTACH_HOST` 申请和释放前后账本一致。
- legacy `cuCtxDetach` 由原生探针确认：非最后一次 detach 后，context ID 和 Managed 指针都还可查询；最后一次之后，`cuCtxGetId` 返回 `CUDA_ERROR_CONTEXT_IS_DESTROYED`，指针属性返回 `CUDA_ERROR_INVALID_VALUE`。修复版以驱动确认销毁为条件退清 32 MiB。
- 无 GPU 测试 35 项与 Vulkan mock 10 项通过；vmem 表与共享区并发测试及上述两版 CUDA 定向用例通过 ASan/UBSan。fork 探针 60 轮，0 挂起、0 异常。
- 该节点的 CUDA 13.0 头文件对基线和修复版均报四个未修改的 CUDA 类型大小不匹配。真机构建因此关闭 CMake 的自动检查，另外核对 hook 注册一致性、session 路径、cppcheck、导出符号与动态依赖。
- CUDA C/C++ 回归 35/35 通过，无跳过。首轮用 60 秒上限时 Graph admission 普通与 _ptsz 超时；最终使用 150 秒上限完成全套。框架侧 Python smoke 不在本次运行范围。CUDA wrapper ABI 签名也单独检查通过。

合并前复核补了三个边界：UVA async free 在同步 stream 前就确定记录序号，等待后沿用同一个序号；legacy detach 只退实际 Managed 分配，既有 Graph 清理入口继续负责捕获账；双卡和 legacy 子用例缺少运行条件时单独报告，单卡基础回归仍有独立的通过或失败结果。复核用同一节点跑普通和 _ptsz 两版：双卡定向用例通过 ASan/UBSan；只暴露一张卡时，两版均通过，跨卡子用例明确报告未运行。
复核后的双卡 CUDA 全套 35/35 通过，无跳过，含 Graph capture/admission、fork 继承、VMM 和运行时用例；hook 一致性、session 路径和 cppcheck 也通过。

### 跨 context 的 Graph free 回归

`test_graph_mem_admission` 的 [AA] 在同一 GPU 上创建两个 context。第一个 Graph 留下显存占用，同一笔普通分配经 vGPU 返回 OOM，经原生 libcuda 成功，证明物理显存仍充足。第二个 context 提交 free node，经原生 libcuda 同步后销毁该 context。回到第一个 context 直接重试普通分配，由 vGPU 自动 trim 已可回收的 Graph 池。用例在重试前保留池，以便检测外部 free 后仍将该块视为占用的回归。

2026-12-11 在 GTX 1050 Ti 4 GiB、驱动 580.173.02、CUDA 12.9 工具链上构建 Release 版。测试进程在独立挂载命名空间内使用私有配置和临时目录。以 `CUDA_MEM_LIMIT=1024m` 和 `--context-free` 运行普通版和 `_ptsz` 版，两版均通过。建好两个 context 后剩余预算约 928 MiB，Graph 持有约 618 MiB，普通分配请求约 464 MiB。两版均实际观察到持有期间 vGPU 返回 OOM、原生分配成功，释放方 context 销毁后 vGPU 分配成功。

- 负对照仅在临时构建中屏蔽外部 free 移除持有记录的逻辑。普通版与 `_ptsz` 版的原生分配仍成功，两版均在 context 销毁后的重试处返回 OOM，进程退出码为 1。
- 2 GiB 配额下，`test_graph_pool_trim`、`test_graph_capture_running`、`test_runtime_graph_launch` 和 `test_runtime_capture_accounting` 通过。两版完整 Graph admission 都通过 [AA]，但在既有的 [I] 处只创建了 252 个活跃 Graph，未达到测试所需的 300 个，随后部分子用例也无法创建 Graph。同节点、同配额下，未包含 [AA] 的 `342ffe1` 测试在 [I] 同样只创建了 252 个并失败。双卡场景在该单卡节点未运行。

#### 信号与进程退出的账本清理

应用收到信号后可以继续处理 CUDA 调用，账本条目需保留到正常退出。库用 `atexit` 删除本 PID 的记录。进入退出清理即标记停止发布，清理和发布按相同顺序获取设备文件锁和进程内表锁，发布持锁后再检查状态。这样，已经通过状态检查的写入先完成，再由清理删除；等待锁的发布者看到退出标记后跳过。未经 `atexit` 终止的进程沿用失效 PID 回收，fork 子进程重置退出标记。

回归使用 GTX 1050 Ti 4 GiB、驱动 580.173.02、CUDA 12.9。`test_vmem_exit` 由子进程安装一个返回的 `SIGTERM` handler，分配两笔 32 MiB Managed Memory，发送信号并释放一笔。父进程等待它正常退出后直接读共享账本，避免 CUDA 初始化顺带回收失效 PID 而掩盖问题。

| 阶段 | 基线 `bccea25` | 修复后 |
|---|---:|---:|
| 发送信号前 | 64 MiB | 64 MiB |
| handler 返回后 | 0 MiB | 64 MiB |
| 显式释放一笔后 | 32 MiB | 32 MiB |
| 子进程真正退出后 | 残留 PID 和 32 MiB | PID 条目消失 |

基线回归返回 1，最终修复版连续 10 次返回 0。

- 定向用例使用与插桩库链接一致的 ASan 运行时复测通过。第一次从默认 `gcc` 取到不同版本的 ASan，进程在用例执行前因 shadow memory 映射冲突退出。fork 探针 60 轮，0 挂起、0 异常。
- 4 GiB 配额下，CUDA C/C++ 回归 33 项通过、3 项失败。失败为 `test_graph_mem_admission` 普通与 `_ptsz` 的建图失败，以及 `test_graph_pool_trim` 的 idle pool 断言。用同一批测试二进制换回基线库，三项均复现。修复版以 2 GiB 配额复测时，pool trim 通过，两项 Graph admission 仍有建图失败。Python 框架 smoke 未运行。
- 无 GPU 回归 34/35 通过，`test_container_pid` 的权限拒绝断言在基线与修复版均失败。Vulkan mock 10/10 通过。CUDA hook 一致性、构造器和 `dlsym` 检查、session 路由、导出符号与动态依赖检查通过。

#### 默认 SIGTERM 后的退账与 Graph 池回收

CUDA 请求超限且设备有虚拟显存记账时，先回收失效 PID 并重读用量，再按剩余缺口判断能否归还空闲 Graph 池。两步各自只能补足一部分缺口时，同一次分配仍可通过。配额内请求沿用原路径。

在同一台 GTX 1050 Ti 上用 `CUDA_MEM_LIMIT=1536m` 运行 `test_graph_pool_trim`。新增 [H] 和 [I] 分别启动一个记录了 256 MiB Managed Memory 的 worker，确认它由默认 SIGTERM 终止，且第一次分配前账本里仍有其记录。用 NVML 的虚拟余量计算请求。[I] 另有 384 MiB 空闲 Graph 池，初始缺口超过池容量，退账后剩余缺口可由池覆盖。

| 场景 | 修复前 `dcc48dc` | 修复后 |
| --- | --- | --- |
| [H] 只需回收失效 PID | 第一次分配成功，残账归零 | 第一次分配成功，残账归零 |
| [I] 同时需要退账和 trim | 第一次分配返回 OOM，残账 256 MiB，池保持 384 MiB | 第一次分配成功，残账归零，池从 384 MiB 降到 0 |

修复版完整 `test_graph_pool_trim` 连续通过 5 次，每轮 [H]、[I] 都执行。原有 `test_vmem_exit` 同配置复测通过。

同节点的 4 GiB 配额 CUDA 全套为 33/36。[H] 和 [I] 仍通过，三个失败项与此前的基线对照一致。无 GPU 回归 35/35，Vulkan 模拟 10/10，库导出及依赖检查通过。回归构建关闭了该节点已有差异的 CUDA SDK 自动布局检查，hook 一致性、session 路由、构造器和 `dlsym` 检查单独通过。

#### 虚拟显存账本使用 POSIX 记录锁时的进程内互斥

账本首次加锁时选择 OFD 或 POSIX。OFD 保留按设备槽加锁。POSIX 模式额外用一把进程内互斥锁覆盖账本 `open()` 到 `close()`，包括头部初始化、设备槽读写、失效 PID 回收和退出清理。同一进程关闭账本的任意 fd 会释放该进程在账本文件上的全部 POSIX 记录锁，因此互斥范围覆盖整个文件。fork 后子进程重置互斥状态并重新探测锁模式。

`test_vmem_region_concurrency` 的 [6] 将 OFD 加锁模拟为 `EINVAL`，使生产代码实际使用 POSIX 记录锁。负对照只移除进程内互斥，设备 1 的读线程提前完成并关闭 fd，另一进程随即获得仍应由父进程持有的设备 0 写锁。修复版连续 5 次通过，读线程等待父进程释放锁，子进程可在 fork 后使用账本，且在父进程主动解锁前始终无法取得设备 0 写锁。

该用例通过 ASan/UBSan 复测。原生 OFD 探针同时持有两个设备槽的锁。GTX 1050 Ti 节点以 1536 MiB 配额运行 `test_graph_pool_trim` 和 `test_vmem_exit`，两者均通过，包括默认 SIGTERM 后回收、Graph 池 trim 及正常退出退账。

无 GPU 回归 35/35，Vulkan 模拟 10/10，库导出及依赖、hook 一致性和 session 路由检查均通过。回归构建沿用该节点的 `-DVGPU_RUN_HOOK_CHECKS=OFF`，以跳过已有差异的 CUDA SDK 自动布局检查。

#### 账本操作中的线程取消

在 `50ef81e` 上强制走 POSIX 锁。一个线程在 `F_SETLKW` 等待设备 0 的写锁时被取消；外部持锁进程退出后，同一进程仍无法读取设备 1，探针在 7 秒后超时。账本现在在加锁前注册取消清理，覆盖 fd、文件锁及进程内互斥锁的整个生命周期。`open()` 返回 fd 后先登记所有权，清理时先关闭 fd 再释放互斥锁。初始化取消时回收尚未发布的映射。回收失效 PID 时，单次 `/proc/<pid>/stat` 的读取及关闭完成后再处理取消。

`test_vmem_region_concurrency` 的 [7] 分别取消正在等待文件锁和已持锁的线程。两种场景都断言线程已取消、账本 fd 已关闭、外部进程可重新取锁、同进程可继续读取其他设备槽。两种场景均连续通过 5 次，并通过 ASan/UBSan。单卡 CUDA 定向用例 `test_graph_pool_trim` 和 `test_vmem_exit` 通过。`test_fork_inherit` 父进程正常完成，子进程的 CUDA 初始化被驱动拒绝，该部分未执行。

故障探针确认 `open()` 失败和 `F_SETLKW` 返回 `EINTR` 后均可重新取锁，原生 OFD 模式仍可同时持有不同设备槽。无 GPU 回归 35/35，Vulkan 模拟 10/10，导出和动态依赖检查通过。

#### 设备分配锁和共享配置文件的生命周期

CUDA、NVML 和 Vulkan 共用的设备分配锁按设备隔离。OFD 模式由内核互斥，POSIX 回退模式在打开每张卡的锁文件之前先在进程内占用这个设备槽，关闭 fd 后才放开。等待期间支持延迟取消，取到锁后延迟处理取消，直至完成分配和锁内记账。Graph launch 在设备锁释放后提交运行记录并完成 GAP 清理，再恢复调用线程的取消状态。fork 子进程关闭继承的设备锁和共享配置锁 fd，父进程持续持有自己的锁。子进程重置锁模式和本地状态，fork 前的锁记录按代次失效。

`vgpu.config` 和 SM watcher 文件分别保护本进程内从打开到关闭的全过程，包括仅用来建立映射的 fd。`vgpu.config` 的 seqlock 快路径仍然不加锁。配置映射建立后会显式释放文件头的读锁，避免映射存活期间一直阻塞另一进程的写锁。虚拟显存账本的初始化失败恢复原有 WARNING 级别，按设备加锁失败保留 ERROR 级别，并恢复非法设备号诊断。

`test_gpu_device_lock` 对照原生 OFD 和强制 POSIX 回退，检查同卡互斥、不同卡独立、等待线程被取消后释放 fd、持锁线程完成事务后响应取消，以及 fork 后 fd 数字复用。配置和 watcher 用例在同进程用另一个线程尝试打开文件，并用另一进程探测原持有的锁是否仍有效。另用外部写锁验证配置文件头读锁在映射存活期间已释放。基线探针确认设备 POSIX 锁会被同一进程的第二个线程提前释放，配置映射也会一直阻塞外部写锁至 `munmap()`。

在 GTX 1050 Ti 节点上对照 `3cb560b`，以原生 OFD 测单线程设备文件锁加解锁。两个版本交错测试，各运行 5 轮，每轮 50,000 次。基线中位数是 5.876 µs，修复版是 5.871 µs。

同样的方法用于虚拟显存账本的设备槽读锁。加取消清理前的 `50ef81e` 中位数为 4.385 µs，当前版本为 4.593 µs，每次相差约 0.21 µs。另在 ASan/UBSan 下让 48 个线程同时等待一把 OFD 设备锁，覆盖 fd 记录扩容。fork 子进程关闭所有继承的锁 fd，父进程能取消并回收全部等待线程。

#### GTX 1050 Ti 回归及 CUDA fork 跳过判定

这台节点的 CUDA 驱动在 fork 子进程中对 `cudaDeviceReset()` 返回 `cudaErrorInitializationError`。旧的 `test_fork_inherit` 在这里返回 0，导致总表计为通过。更新后，父进程断言通过且子进程遇到该初始化错误时，测试返回 77。其他 reset 错误或父进程断言失败仍按失败报告。复核早期双卡结果时，应查看子进程实际执行的断言。

在同一节点用同一批 C/C++ 用例和 4 GiB 配额分别加载 `3cb560b` 和修复库，均为 32 项通过、3 项失败、1 项跳过。两版 Graph admission 的建图失败和 Graph pool trim 的闲置池断言一致，fork 项均因同一个初始化错误跳过。以 1536 MiB 配额独立执行时，普通与 `_ptsz` 的 Graph [AA]、Graph pool trim 的 [H] 和 [I]、`test_vmem_exit` 及 `test_gap_wait_bounded` 均通过。Python 框架测试和双卡回归留待后续运行。

无 GPU 回归 36/36，Vulkan mock 10/10。设备锁、孤儿注册表和 vmem 并发定向用例通过 ASan/UBSan。hook 一致性、CUDA ABI 签名、session 路由、cppcheck、导出和动态依赖检查通过。CUDA SDK 布局检查在修复库和基线均报告同样的四处差异，真机构建关闭 CMake 的自动布局检查。

#### 账本锁的 fork 引用和初始化映射

账本 fd 加入现有的 fork 登记，子进程关闭继承的副本并重新探测锁模式。代次号区分 fork 前后的锁记录。初始化在持有文件头锁时用独立的文件描述建立账本映射，核对两次打开访问的是同一个 inode。POSIX 回退在显式解锁后关闭两个 fd，随后放开进程内互斥锁。

`test_vmem_region_concurrency` 使用生产锁接口覆盖日常设备槽和文件头初始化两条路径。父进程持锁时 fork，第三进程确认冲突并向父进程发送 SIGKILL，随后在子进程仍存活时取得锁。文件头用例还确认子进程继承的映射可读。去掉账本锁 fd 登记，两项都能复现阻塞。保留登记但用持锁 fd 直接建立映射，设备槽通过，文件头仍阻塞。强制 POSIX 的用例确认文件头锁在映射建立后继续有效，并在映射存活时释放。

定向用例连续 5 次通过，ASan/UBSan 复测通过。GTX 1050 Ti 上以原生 OFD 测量单线程账本设备槽读锁加解锁，基线 `7a78bd2` 与修复版各运行 5 轮，每轮 50,000 次交错运行。中位数分别为 7.096 µs 和 6.817 µs。

无 GPU 回归 36/36，Vulkan mock 10/10。GTX 1050 Ti 的 CUDA C/C++ 全套为 32 项通过、3 项失败、1 项跳过，与 `3cb560b` 和 `7a78bd2` 的记录一致。两个 Graph admission 建图用例及 Graph 池 trim 的失败断言与基线一致。1536 MiB 配额下，普通版和 `_ptsz` 的 [AA]、Graph 池 trim 的 [H]/[I] 及退出退账均通过。CUDA SDK 布局检查仍报告四处已知差异，hook 一致性、ABI 签名、session 路由、cppcheck、导出和动态依赖检查通过。

#### Go 侧的共享文件锁和失效进程用量

Go 侧通过设备号和 inode 识别共享文件。等锁时用 `O_PATH` 固定 inode，取得本地互斥后才打开数据 fd。POSIX 模式在操作完成并关闭 fd 后释放本地互斥。OFD 模式允许独立的 fd 并行持有不同记录锁。映射建立后关闭对应 fd，后续加锁校验文件身份，文件替换时由既有的重载路径处理。

Go 侧单次账本或配置记录锁等待上限为 100 ms。每个抓取周期有 1 s 的账本记录锁等待预算，包含 DRA 的映射头部锁和账本槽位锁，预算用完后仍尝试立即加锁。watcher 单卡记录锁等待上限为 10 ms，超时保留该卡上一次采样并继续处理其他卡。

已有的 classic 和 DRA 显存指标在取得账本快照后，按容器 cgroup 或对应会话重新获取 PID，并通过 procfs 核对进程状态和 PID namespace。证据缺失时按账本原值汇总。账本条目只有 PID，PID 复用时可能保留同号历史用量。容器内的 NVML 和 `cuMemGetInfo` 查询仍可能在失效 PID 回收前看到残账。容器内查询的回收策略涉及显存查询热路径。

Go 判活与 C 库的僵尸进程判定一致。线程组首线程状态为 `Z` 时，只有 `Threads` 明确不超过 1 才排除该进程。较旧的内核可能没有 `NStgid` 或 `NSpid`（例如审计环境中的 RHEL 7 3.10），此时使用账本原值。读取账本锁超时时，本轮指标省略受影响的虚拟显存部分，采集器保留详细级别日志。

Linux 7.0 节点的 pthread 探针确认，主线程退出后可观察到 `State=Z`、`Threads=2`，且 `cgroup.procs` 仍包含该进程。工作线程也退出后变为 `State=Z`、`Threads=1`。新增回归断言在基线得到 28，修复后得到预期的 104。真实 procfs 的账本快照测试、PID 判活及会话名单测试均在 `-race` 下通过且实际执行。指标和 remote-agent 相关包的测试、构建和 `go vet` 通过。

##### Go 工具与 C 文件锁协议

| 文件 | 两侧协作的锁范围 | Go 入口 |
| --- | --- | --- |
| `vgpu.config` | 头部字节 0，每卡 `device_t.seq` 的首字节 | 构造器和大小检查先取头部读锁。`ModifyDevice` 用每卡写锁发布 seqlock 更新。创建或更换完整配置使用覆盖上述范围的整文件写锁，供容器启动前调用。 |
| `vmem_node.config` | 初始化锁为字节 0，每卡锁为槽位的 `lock_byte` | 构造器读取头部时持读锁，`RLockContext` 和 `SnapshotDeviceMemory` 读指定卡。 |
| `sm_util.config` | 每卡锁为槽位的 `lock_byte` | 采样按卡加锁。建区和修复使用整文件写锁，Go 的建映射路径持字节 0 的读锁。修复在原 inode 完成。 |
| `pids.config` | 整文件 BSD `flock` | `LockFlock` 提供共享或独占锁。采集和 DRA 重置共用原语，保留各自等待上限。 |
| `vgpu_<index>.lock`、`sm_node.config`、`orphan_registry.v2.config` | 整文件记录锁 | 独立工具可用 `WithRecordLock`，传入 `RecordRange{}`。 |
| `sm_node.lock` | 按物理卡号加一字节采样权锁 | 独立工具可用 `WithRecordLock`，传入 `RecordRange{Offset: int64(hostIndex), Length: 1}`。 |

`WithRecordLock` 通过回调借用 fd。POSIX 回退要求同一个进程对该 inode 的常规 fd 开关都走同一份保护，因此回调内不能重新打开、关闭或复制该 fd。Go 和 C 运行在独立进程时由内核对同一 inode 的同一范围做互斥。若同一工具进程通过 cgo 同时访问这些文件，POSIX 模式下应由同一侧负责该 inode 的全部访问。映射校验使用独立 fd，显式解锁后才关闭它，保留下来的映射不会延长 OFD 锁的寿命。

保留 `FcntlRecordLock` 的函数签名供已有下游编译。这一接口只能操作调用者持有的 OFD fd。内核不支持 OFD 时返回 `EOPNOTSUPP`，需要兼容 POSIX 的调用方可以迁移到 `WithRecordLock`。共享区的只读构造器适用于只读挂载。`GetResource` 返回完整配置的副本，运行时写入走 `ModifyDevice`。watcher 和账本的 `SnapshotDevice*` 可在解锁后继续使用，旧的借用指针要在对应锁释放前读完。

配置快照在 amd64 上保留 seqlock 快路径。其他架构使用每卡读锁，避免普通数据拷贝与第二次序号加载在弱内存序上重排。写端在发布奇数序号前完成回调，即使回调 panic 也不会发布半笔更新。

外部组件要与分配路径协作更新已有设备的配额，可以在同一个容器或会话对应的锁目录中用 `util.WithGPUDeviceLock`，随后在回调里调用 `MmapResourceData.ModifyDeviceContext`。设备号是物理卡索引，配置映射和锁目录要指向与 C 库相同的文件。正常持锁的分配按设备锁、配置或账本锁的顺序执行。外部更新回调返回错误或在发布前发现取消时，保留原配置。

运行时可发布当前有效设备的配额数值。降低显存上限影响后续分配判定，已经完成的分配需要由使用者释放。算力控制器会在后续周期读取配置。设备 UUID、激活设备集合、文件布局和影响启动时初始化的开关仍按容器或会话生命周期管理。配置工具不应该删除或替换运行中的配置和锁文件。

在 GTX 1050 Ti 的 Linux amd64 节点上，`go build ./...` 和 `go vet ./...` 通过，`go test -count=1 ./...` 有 45 个包实际运行测试并通过。7 个包的定向 `go test -race -v` 通过，实际执行了原生 OFD 和强制 POSIX 的跨进程互斥、映射后解锁、按卡分配锁、失败或 panic 的配置更新、账本初始化争用、watcher 原 inode 修复和 PID 文件超时。ARM64 真机及外部调额与 CUDA 调用的联合验证仍待运行。

#### 双卡回归（2026-12-13，2 × RTX 3080 10 GiB，驱动 595.84，CUDA 13.0 工具链，分支 23a7371）

修复版 `23a7371` 与基线 `main`（`1cc711a`）在同一节点分别构建 Release 版，关闭 CMake 自动布局检查（`-DVGPU_RUN_HOOK_CHECKS=OFF`）。每轮测试在私有挂载命名空间内运行，使用独立的 `/etc/vgpu-manager` 和 tmpfs `/tmp`，轮次之间清空账本和配置。测试期间每 2 秒采样 `nvidia-smi`，两张卡上没有测试以外的计算进程。

| 项目 | 修复版 | 基线 |
|---|---|---|
| CUDA C/C++ 全套，4 GiB 配额，两张卡都配置 | 卡 0 第 1 轮 35/36，卡 1 35/36，卡 0 第 3 轮 34/36 | 卡 0 35/35 |
| 无 GPU 用例与 Vulkan mock | 47/47 | 44/45 |
| ASan/UBSan 下的驱动 API GPU 用例（`run_gpu_sanitize.sh`） | 7/7 | 未运行 |
| 长时间探针（`run_probes.sh`） | 全部通过 | 未运行 |
| PyTorch 2.11 `limit_pytorch_graph.py`，卡 0、卡 1 | 均通过 | 未运行 |
| PyTorch 双卡 `DataParallel` 训练 60 步 | 通过 | 未运行 |

- 修复版每轮的 1 项跳过是 `test_fork_inherit`：父进程断言通过，子进程的 `cudaDeviceReset()` 返回初始化错误，用例返回 77。基线的同一用例在这种情况下返回 0，因此总数少 1 项。
- 基线无 GPU 用例中失败的是 `test_sm_node_shared` 的 [7]（带 drain 的测量值比扣减值多 18）。随后两版各重跑 10 次，全部通过，按偶发处理。
- 探针结果：表在反复增删后容量保持上限，fork 循环 60 次、0 挂起、0 异常；SESSION 记账下的隐式池回收把 1216 MiB 的池降到 0；跨卡 graph 的启动按 exec 所在设备计费。
- `DataParallel` 用例在 4 GiB 配额下，两张卡的 `mem_get_info` 总量都是 4096 MiB，loss 从 2.314 降到 2.265。之后每卡申请 5 GiB 被拒绝，申请 2 GiB 成功。
- `limit_pytorch.py` 在两张卡上都在最后一步打印 `.numpy()` 时失败，原因是所用的 Python 环境没有 numpy。张量分配和求和已经完成，这两项不计入结果。

##### 双卡多进程压测

压测程序每个进程开 4 个线程，各自随机选择卡 0 或卡 1，申请 16 到 128 MiB。四分之一的申请走 `cuMemAllocManaged`（进入虚拟显存账本），其余走 `cuMemAlloc` 并写满，持有 0 到 30 ms 后释放。每组同时运行 4 个进程。强杀组每 3 秒随机 `SIGKILL` 一个进程，并补启一个新进程。所有进程结束后，先直接读取共享账本，再由一个新进程在每张卡上以 16 MiB 为单位尽量申请，确认能拿回扣除自身 context 后的全部余量。

| 配额（卡 0 / 卡 1） | 时长 | 强杀 | 版本 | 存活进程成功 / 超限拒绝 | 最慢一次申请 | 结束后可申请（卡 0 / 卡 1） |
|---|---|---|---|---|---|---|
| 3072 / 2048 MiB | 60 s | 无 | 修复版 | 47,158 / 5 | 77 ms | 2848 / 1824 MiB |
| 3072 / 2048 MiB | 60 s | 无 | 基线 | 47,345 / 5 | 79 ms | 2848 / 1824 MiB |
| 3072 / 2048 MiB | 60 s | 17 次 | 修复版 | 8,726 / 1 | 126 ms | 2848 / 1824 MiB |
| 3072 / 2048 MiB | 60 s | 17 次 | 基线 | 9,998 / 0 | 100 ms | 2848 / 1824 MiB |
| 1536 / 1280 MiB | 20 s | 4 次 | 修复版 | 10,180 / 4,101 | 143 ms | 1312 / 1056 MiB |
| 1536 / 1280 MiB | 20 s | 4 次 | 基线 | 9,252 / 4,335 | 135 ms | 1312 / 1056 MiB |

六组都没有进程超时，也没有超限以外的 CUDA 错误。强杀组结束时，账本里留有被杀进程的条目，例如 3072 MiB 修复版留下 2 条。随后的新进程首次初始化时识别出这些进程已退出并剔除条目，之后账本为空，可申请量与无强杀组一致。强杀组的成功次数只统计正常结束的进程。

##### [Z] 的单次失败

修复版卡 0 的第 3 轮全套中，`test_graph_mem_admission` 的 [Z] 失败一次，输出为 `the launch on the parked stream waited 2.4 s: not set up as meant`。这是用例的前置检查：它要求在已停住的 stream 上启动不被空闲间隔等待挡住，因此后面的记账断言没有执行。同一轮的 `_ptsz` 版和其他三轮全套都通过。

两种复现方式都没有再次出现：

- 同一份用例源码只保留 [Z]，在同一个测试二进制上交替加载两版库，各跑 64 次，全部通过。
- 保留 [V] 到 [Z] 并打印两处启动耗时，两版各跑 39 次，全部通过。修复版的最大耗时为 8 ms，基线为 9 ms。

2.4 s 超过了库在空闲间隔路径上的等待上限（1 s）与休眠上限（0.5 s）之和，等待来源尚未查明。基线全套只运行了 1 轮，因此不能排除该偶发在基线上同样存在。

##### Go 测试

在同一 Linux 7.0 节点上，`pkg/util`、`pkg/config/{vgpu,vmem,watcher}`、`pkg/device/{manager,registry}`、`pkg/metrics/collector` 和 `pkg/remoteagent` 的测试以 `-race` 编译后运行，共 277 项通过，0 失败，0 跳过，无数据竞争报告。`TestVMemUsageChecksLivenessAfterTakingSnapshot` 和 `TestLiveLedgerPIDNamespace` 均实际执行。

### CUDA 过程查询保留不可用的结果（2026-12-25）

CUDA 过程查询只在驱动成功返回可调用的入口时替换函数指针。CUDA 12.9 头文件规定，`cuGetProcAddress_v2` 可以返回 `CUDA_SUCCESS`，同时用空指针表示请求的 ABI 不可用。`symbolStatus` 可以省略。此前库的名称回退可能覆盖这个空结果。

2026-12-25 在 GTX 1050 Ti、驱动 580.196.07、CUDA 12.9 工具链上对照原生驱动、基线和修复库。以 CUDA 10.0 查询 `cuGraphExecUpdate` 时，原生驱动返回成功、空指针和版本不足；基线在传入及省略 status 的两种情况下均错误返回非空指针。修复后这两项及现有分配、per-thread launch 和 context 创建的过程查询回归均通过。扩展查询矩阵的返回码、status 和指针是否为空均与原生驱动一致。

### 驱动自行占用的显存：context、模块和 context 上限（2026-12-16）

Context 创建、模块加载和调高 context 上限都可能在驱动内部占用显存，调用前无法知道大小，也不返回可记账的指针。NVML 会把这部分计入进程用量。为在调用点执行限额，库在调用成功后检查实际增长。

#### 处理方式

调用返回后重读 NVML。容器用量超过限额，并且比调用前更多时，撤销这次调用并返回 `CUDA_ERROR_OUT_OF_MEMORY`。不新增账本。没有配置显存限额的设备不读 NVML，也不加锁。

| 调用 | 撤销方式 | 设备锁 |
|---|---|---|
| `cuCtxSetLimit`（仅调高时检查） | 恢复旧值 | 设定调用由每设备 mutex 串行；设备锁仅在调用后复查和恢复时持有 |
| `cuCtxCreate`、`_v2`、`_v3`、`_v4` | 销毁新 context | 仅检查时持有 |
| `cuDevicePrimaryCtxRetain`（仅 context 尚未激活时检查） | 释放这次引用 | 仅检查时持有 |
| `cuModuleLoad`、`LoadData`、`LoadDataEx`、`LoadFatBinary` | 卸载新模块 | 仅检查时持有 |

- `cuCtxSetLimit` 的读旧值、设定和恢复由每设备 mutex 串行，两个线程同时设置时不会把对方刚设好的值恢复成旧值。驱动调用本身不持设备锁：驱动可能为 `CU_LIMIT_STACK_SIZE` 等待该 context 的已有工作，持设备锁会把等待扩大到整张卡。设备锁只在调用后读取用量、判断增长和恢复时持有。
- `cuDevicePrimaryCtxRetain`、`_cuDevicePrimaryCtxRelease` 与 `_cuDevicePrimaryCtxReset` 共用每设备 primary 生命周期 mutex，覆盖活跃状态检查、释放/重置时获取句柄的临时 retain/release、驱动调用、retain 的增长检查和撤销以及清理。没有它时，另一线程的 retain 可能在创建者刚返回、增长检查尚未拒绝时读到 `active=1`，跳过准入并让超限的 primary context 保持活跃；release/reset 也可能插入 retain 的活跃检查和探测句柄之间，把 primary 重置后由 retain 无检查地重建。该 mutex 不是设备锁：驱动调用可能等待，但不会阻塞其它 context 的分配；设备锁只在增长检查内持有。`child_after_fork` 重置所有设备的 primary 与 limit mutex。
- 模块加载可能包含较长的 PTX 编译，设备锁的等待上限是 10 s，因此不在驱动调用期间持锁。检查在锁内进行已经足够：并发的分配与这次调用，后做检查的一方能看到双方的用量。
- 要求"用量比调用前更多"，是因为超限可能由别的原因造成。没有新占显存的调用不应被拒绝，拒绝它也腾不出显存。
- 检查沿用普通分配的规则：先回收失效 PID 的残账，再尝试归还本进程空闲的 graph 池，仍超限才拒绝。
- 撤销失败（销毁 context、卸载 module、释放 primary 引用或恢复旧上限返回错误）时，保留仍然有效的句柄、引用或已提高的上限，返回驱动原本的成功结果并记录告警，让调用者可以自行清理；只有撤销成功才清空句柄/恢复上限并返回 OOM。这与 CUDA library、pitch、array/mipmap 和 pinned host 的既有处理一致。

#### 行为变化

限额余量不足以容纳一个 context 时，创建会返回 OOM。此前创建能成功，但后续分配会失败。限额很小的容器，或显存将满时再启动新进程的容器，会更早看到错误，与一张同样大小的物理卡一致。

#### 测试

`test/nogpu/test_driver_growth_limit` 在桩驱动和桩 NVML 上运行真实的 hook 代码，两者共用一个用量数值。覆盖恰好等于限额、超限撤销、已超限但无新增、驱动自身失败、空闲 graph 池先归还、无限额设备不查询、已激活的 primary context、调低上限、锁的持有范围和线程取消状态。实现前 221 项检查中 35 项失败，实现后 234 项全部通过。

2026-12-26 追加回滚失败覆盖：context 销毁、primary 释放、module 卸载和上限恢复分别注入错误，检查返回驱动的成功结果、保留可清理的上下文/模块句柄或引用、保持已提高的上限并释放设备锁。修复前 9 项失败（输出被清空并返回 OOM）；修复后普通与 ASan/UBSan 运行均为 1041 项检查、0 失败，无 GPU 全套 38 项通过，hook 一致性、ABI 签名、会话路径、cppcheck 和导出/依赖检查通过。

2026-12-26 追加 `cuCtxSetLimit` 锁等待修复覆盖：假驱动在首次设定中等待条件变量，检查第二个线程被每设备 mutex 串行（未进入驱动）以及驱动调用期间设备锁空闲。修复前该用例与锁断言共 3 项失败；修复后普通与 ASan/UBSan 运行均为 1060 项检查、0 失败，无 GPU 全套 38 项、hook 一致性、ABI 签名、会话路径、cppcheck 和导出/依赖检查通过。

2026-12-26 追加 primary context 生命周期竞争覆盖。桩驱动改为只在引用计数降到零时执行释放撤销，新增 reset 假入口、retain/release/reset 调用计数及可阻塞的 post-retain NVML 采样和 active-state 检查。修复前 7 项断言失败：并发紧配额 retain 中第二个 retain 在第一个尚未完成增长检查时进入驱动并成功，留下 `refs=1`、`used=513 MiB`；retain 与 release 竞争时 release 在 retain 等待 active-state 时进入并重建 primary（`refs=1`、`used=448 MiB`）；retain 与 reset 竞争时 reset 先执行，随后 retain 重建 primary（`refs=1`、`used=448 MiB`）。修复后普通与 ASan/UBSan 运行均为 1087 项检查、0 失败，无 GPU 38 项和 `test-sanitize` 47 项通过（`test_vk_dlsym` 在 sanitize 下按设计 SKIP，未计入），hook 一致性 616 library/616 enum/103 hook/616 wrapper、ABI 签名 85 families、会话路径、cppcheck 2.13（27 文件）、导出符号和 DT_NEEDED 通过；struct-layout 仍只有 CUDA 12.9 头文件的 4 项既有尺寸差异。真机 GTX 1050 Ti、驱动 580.196.07、CUDA 12.9、3072 MiB 配额下，按 `filler_bytes=3147350016` 留出约 19.55 MiB 物理余量并让 2/4/8 线程反复并发 retain：修复前 8 线程 15 轮中有 5 轮异常（1–2 个 retain 成功、其余 OOM，`held=0.00 MiB`、`active=1`）；修复后 2/4/8 线程各 15 轮全部所有 retain 返回 OOM、ctx 为空、`active=0`、余量保持 19.55 MiB，释放填充后恢复 3021.5 MiB。同填充原生 4 线程对照 15 轮全部成功、`active=1`（余量 974.94→928.94 MiB）。充足额度下 4 线程各 8 次 retain/release 循环在原生和预加载两路均 0 失败、结束后 `active=0`、余量无变化；`test_ctx_module_limit` 单卡 56 项通过；启用 vmem 账本的 `test_alloc_async_accounting` 通过，包含 primary reset 和最后一次 release 清空未结束 capture 的 752 MiB 账本归零。

2026-12-26 追加 NVML 采样失败、设备锁超时和 Graph stack 锁失败覆盖。桩 NVML 现在可按调用序列分别注入 compute/graphics 进程列表失败和句柄查询失败，并可把部分用量放在 graphics 列表。实测：`cuCtxCreate_v2` 在调用前采样失败、容器已超限且调用零增长（`LIMIT+2M`）时，把失败采样的 0 当成前值，拒绝并撤销驱动已成功的调用（返回 OOM 2、ctx 为空、用量回到 `LIMIT+2M`）；对照采样或 prepare 采样失败时得到 0 且不大于前值，超限调用被放行（`used=LIMIT+1M`、`undone=0`）；compute 列表失败时只保留 graphics 的 32 MiB，prepare 误判未超限并放行，后续恢复采样得到完整 `LIMIT+1M`；graphics 列表在 prepare 采样失败时少算 32 MiB，使创建后的 `LIMIT+1M` 落到 `LIMIT-31M` 而放行；句柄查询失败返回 -1 且写 0，其前后采样失败行为相同。这些均为现有生产行为，未据此修改代码。另在桩中让父线程持有 `vgpu_0.lock` 的 OFD 写锁，调用前余量 64 MiB、context 取 65 MiB 时 `cuCtxCreate_v2` 等待约 10 s（日志 `lock timeout for device 0`，断言 9.9–15 s），超时后无锁继续增长判断，拒绝并撤销，返回 OOM 2、ctx 为空、用量保持 `LIMIT-64M`，释放锁后锁文件空闲。Graph stack 锁失败覆盖以可用锁为对照：实例化扩栈到 64 KiB 超限，销毁 exec、恢复 1 KiB stack、返回 OOM 2、用量保持 `LIMIT-10M` 并采样 NVML 一次；把同一锁路径换成目录使 `lock_gpu_device` 返回 -1 后，`graph_stack_begin` 跳过 stack 准入，实例化返回 0、exec 非空、stack 升到 64 KiB、用量 `LIMIT+53M` 且未采样 NVML，解除阻塞后锁文件可获取，显式恢复 stack 回到 `LIMIT-10M`。即锁打开失败/超时时增长与分配路径无锁继续判断，而 Graph stack 准入整体跳过，日志记录 `cannot open lock file for device 0: Is a directory`；无生产改动。普通与 ASan/UBSan 运行均 1194 项检查、0 失败（新增 69 项）。

变异验证，每项单独改动后用例都失败：去掉"用量比调用前更多"的条件、每次 retain 都检查、`cuCtxSetLimit` 不持设备锁（当时全程持锁；2026-12-26 改为每设备 mutex 串行设定，见上）、调低上限也检查、持锁时重复加锁。后两项最初没有被用例发现，补充了"调低上限时另一进程正在增长"和"线程仍可取消"两个断言。

2026-12-25 在 GTX 1050 Ti、驱动 580.196.07、CUDA 12.9 工具链运行 `test_ctx_module_limit`。模块采用 EAGER 加载。限额 3072 MiB 时，64 KiB stack、128 MiB globals 的 module 和 context 返回后分别观察到约 802、128 和 46 MiB 增长。压低余量后均返回 OOM，旧 stack 限制、调用者的 current context 和可用显存均恢复，活跃 primary retain 通过。

同一环境补测 `cuModuleLoadDataEx` 和从 PTX 文件加载的 `cuModuleLoad`。两者分别测得 128 MiB 增长，余量约 63.5 MiB 时返回 OOM、清空 module 输出且恢复余量。扩展后的单卡用例通过 25 项检查。

2026-12-26 补测受支持的 context ABI 和 `cuModuleLoadFatBinary`。GTX 1050 Ti、580.196.07、CUDA 12.9、3072 MiB 下，原生和库的 `cuCtxCreate_v2`、`cuCtxCreate_v3`、`cuCtxCreate_v4`（NULL 参数和空参数结构）均返回 0、context 非空、返回时增长 48,234,496 字节、current 切到新 context，销毁后余量完全恢复；SM 亲和性为 1 的 `cuCtxCreate_v4` 两路均返回 224（`CUDA_ERROR_UNSUPPORTED_EXEC_AFFINITY`）、context 为空、无增长。库紧配额下四种受支持入口均返回 2 OOM、context 为空、current 保持、余量不变，释放填充后重试成功；原生同填充对照成功。`cuModuleLoadFatBinary` 加载 128 MiB globals 的 cubin 和有效 PTX fatbin，在 EAGER/LAZY 两路均测得 134,217,728 字节增长、`cuModuleGetFunction` 无新增、卸载归还 128 MiB，原生与库一致；库紧配额返回 2 OOM、module 为空、余量不变，重试成功，原生同填充对照成功。

2026-12-26 补测重复/冷热模块加载。GTX 1050 Ti、580.196.07、CUDA 12.9、3072 MiB 下，原生与库、EAGER/LAZY 的 cubin 和有效 PTX fatbin（232 字节，128 MiB globals）均在同一 context 连续 3 次加载/取 `touch`/卸载，以及在新建 context 中连续 2 次（每个 fatbin 新建并销毁 context）。同一 context 每轮加载均增长 134,217,728 字节、取函数无新增、卸载后余量完全回到基线（recover=0）；新 context 创建增长 48,234,496 字节，两轮加载/卸载后回到该 context 基线，销毁后恢复主 context 余量，原生与库一致。库余量 63.5 MiB 时热加载 cubin 和 PTX fatbin 均返回 2 OOM、module 为空、余量变化 0，释放填充后重试成功并完全恢复；原生用相同填充（物理余量 1018.9 MiB）加载成功。另用 nvcc 12.9 `--fatbin -arch=compute_50` 生成相同内容的 PTX fatbin，库中加载测得 134,217,728 字节增长并完整卸载恢复；该 232 字节内容已嵌入 `test_ctx_module_limit`，新增 `cuModuleLoadFatBinary` 紧配额拒绝、同 context 3 轮及新 context 2 轮加载检查，单卡用例通过 56 项检查。未发现新的生产缺陷；完整 GPU 套件中的模块测试和双卡仍未重跑。

同一环境对照支持的其他 limit：`PRINTF_FIFO_SIZE`、`MALLOC_HEAP_SIZE`、`DEV_RUNTIME_SYNC_DEPTH`、`DEV_RUNTIME_PENDING_LAUNCH_COUNT`、`MAX_L2_FETCH_GRANULARITY` 的设置、回读（含驱动舍入）和恢复均成功，无显存增长；`PERSISTING_L2_CACHE_SIZE` 在原生和库均返回 215（不支持的 limit）。库填充 3,159,932,928 字节（余约 8 MiB）和原生同等余量对照下，这些 limit 均返回 0、回读正确、恢复成功且余量不变。

限额 4096 MiB 时，原用例三轮都因拒绝 stack 扩张后可用显存增加 22 MiB 而报失败。保留实际 stack limit 检查，显存断言只拒绝超过 16 MiB 的残留占用。用例同时检查失败的 module 与 context 调用没有产生输出句柄。更新后在两个额度分别运行三轮，每轮 11 项检查均通过。4096 MiB 贴近物理容量，驱动自身 OOM 可能先发生；3072 MiB 用于验证库的限额拒绝与撤销。这些早期待验项中，受支持 context ABI、首次 primary retain、其余 module 入口和 `cuCtxSetLimit` 等待已补测（见上）；双卡仍待单独验证。

#### 已知边界

2026-12-25 补测首次 primary retain。GTX 1050 Ti 上首次 retain 增加约 46 MiB。用普通 context 将 3072 MiB 配额余量压至其下后，retain 返回 OOM，primary 保持未激活，调用者的 current context 保持原样。释放填充后重新 retain 成功。

2026-12-26 实测 `cuCtxSetLimit` 等待对其它 context 的影响。A context 的非阻塞 stream 上 host 回调休眠 800 ms 时，原生修改 A 的 `CU_LIMIT_STACK_SIZE`（升或降）约 800 ms，期间另一 context B 的 1 MiB 分配仅 0.2 ms。修复前库持有设备锁使 B 分配阻塞约 700 ms；回调休眠 12 s 时 B 阻塞 10,000.6 ms 直至锁超时日志后解锁继续。改为每设备 mutex 串行设定调用、设备锁仅用于调用后复查和恢复后，库中 B 分配为 0.3–0.4 ms，两路 setter 仍为 800/12000 ms，与原生一致且无锁超时。其余五个受支持 limit 的修改本身约 0.0–0.4 ms，原生及库的 B 分配均约 1 ms，无此等待。

- NVML 采样失败不区分原因：调用前采样失败会把已超限的零增长调用误判为增长并拒绝撤销；调用后或 prepare 采样失败、部分进程列表失败或句柄查询失败会少算用量或按零增长放行超限调用（桩实测，见上）。设备锁打开失败或 10 s 超时按既有设计无锁继续；Graph stack 准入在拿不到锁时直接跳过。
- 驱动推迟到之后才占用的显存不在检查范围内，例如默认的模块延迟加载（`CUDA_MODULE_LOADING=LAZY`）和首次 launch 时的分配。NVML 会计入，由后续分配的检查承担。
- CUDA runtime 自带的模块加载可能不经过 `cuModuleLoad*`。CUDA library 的加载和首次取函数是独立入口。
- 在 GTX 1050 Ti、580.196.07 上用两个 context 加载含 128 MiB globals 的 CUDA library。EAGER 模式的 `cuLibraryLoadData` 返回后，占用共增加 256 MiB。LAZY 模式的 load 和 get kernel 没有可见增长，两个 context 各自首次调用 `cuKernelGetFunction` 时增加 128 MiB。卸载后回到原用量。预先将虚拟余量压至约 64 MiB 时，EAGER load 与 LAZY get function 仍各自成功，表明这两条路径都能在普通分配检查前越过配额。当前实测只覆盖单卡、同设备双 context。
- 同一环境的 `probe_library_residency file` 使用 `cuLibraryLoadFromFile`。原生驱动 EAGER 加载增长 256 MiB，LAZY 在两个 context 获取函数时各增长 128 MiB，两种模式卸载后均恢复原用量。

单可见 GPU 下，`cuLibraryLoadData` 和 `cuLibraryLoadFromFile` 现在使用该卡的容器用量检查调用返回时的增长，包括同卡多个 context。超限时卸载尚未返回的 library，卸载成功后清空输出并返回 OOM。卸载失败会保留可供调用方清理的句柄并记录告警。检查不根据加载模式环境变量猜测实际增长。多可见 GPU 的加载时回滚、活动 capture 和缺少卸载入口仍需各自验证；LAZY 首次取函数的策略和范围见下。

GTX 1050 Ti、580.196.07、CUDA 12.9，两个 context，3072 MiB 配额。内存及文件两路各测试直接调用和过程查询。EAGER 且余量为 66,633,728 字节时，旧库四组均加载成功并耗尽额度。修复版四组均返回 OOM、句柄为空、current context 保留且余量恢复。释放填充后重试，两个 context 均成功取函数并执行。LAZY 充足配额下的内存和文件控制组通过。

在相同单卡环境用 `probe_library_residency lazy-quota` 验证首次取函数。第一个 context 已执行并读回 73 后，将第二个 context 取函数前的配额余量压到 66,633,728 字节。内存和文件两路的 `cuKernelGetFunction` 均成功并将余量耗尽，两次探针均因这个越限退出 1。第一个 context 在紧配额下仍能用原函数重新执行，释放填充后第二个 context 重新取函数并执行，两路均读回 73。该结果记录修复前的缺口；修复后结果与覆盖边界见下。

#### CUDA library LAZY 首次取函数的准入（2026-12-26）

驱动契约先在 GTX 1050 Ti、驱动 580.196.07、CUDA 12.9 上用内存和文件两种加载路径核实：

- `CUDA_MODULE_LOADING=LAZY` 下 `cuLibraryLoadData`/`cuLibraryLoadFromFile` 和 `cuLibraryGetKernel` 不增加可见占用；每个新 context 首次调用 `cuKernelGetFunction` 时增加 134,217,728 字节（128 MiB），卸载 library 后归还。`CUDA_MODULE_DATA_LOADING` 为 `LAZY` 或 `EAGER` 不影响这一时机。
- 在没有驻留的新 context 中，`cuKernelEnumerateKernels`、`cuKernelGetAttribute`、`cuKernelGetLibrary`、`cuKernelGetName` 不增加可见占用，也不触发该 context 的驻留；`cuLibraryGetGlobal`、`cuKernelGetParamInfo`、`cuLibraryGetModule` 直接触发整份驻留，随后 `cuKernelGetFunction` 不再增加占用。`cuLibraryGetUnifiedFunction` 在该驱动返回 `CUDA_ERROR_INVALID_VALUE` 且不增长。这些查询不能当作无分配的体积预检。
- `cuLibraryGetGlobal` 按头文件契约只要求 `dptr` 和 `bytes` 至少一个非空，`cuKernelGetParamInfo` 允许 `paramSize` 为空，`cuLibraryGetModule` 要求 `pMod` 与 library 均非空；`cuLibraryGetGlobal(NULL, &bytes, ...)` 在真机实测可成功并触发整份驻留。通过 `cuLibraryGetModule`/`cuFuncGetModule` 取得 library 所属 module 后调用 `cuModuleUnload` 返回 `CUDA_ERROR_NOT_PERMITTED`（800），占用不减少。只有整库 `cuLibraryUnload` 能归还各 context 的占用，但会同时让其他 context 已取得的函数失效。拒绝一个 context 的首次 materialization 时不能使用整库卸载回滚，也没有按 context 卸载的公开入口。

2026-12-26 审计发现 `82e5208f` 只挂接了 `cuKernelGetFunction`，另三条会触发整份驻留的入口未跟踪，导致两类混合入口缺陷：任一 context 先通过 `cuLibraryGetGlobal`/`cuKernelGetParamInfo`/`cuLibraryGetModule` 驻留后，已驻留 context 仍会进入按 learned cost 的检查并被误拒；反之若首样本取自预驻留 context，NVML 零增长会被缓存成零成本，随后真正冷的 context 可越过配额。修复将四条 materializing 入口纳入同一准入和学习路径，并且不再把零增长或缺失样本缓存为成本。

因此实现采用只依赖已观测增长的正向准入：某个 `(library, device)` 第一次在任一 context 成功调用四条 materializing 入口之一时保持直通，在设备锁内读取调用前后 NVML 容器用量并记录最大正增长，作为该 library 在该设备的后续成本；零增长或样本缺失不记录，避免 NVML 迟报和未知预驻留状态被当作零成本。之后的新 context 在调用驱动前用已知正成本走普通 `prepare_memory_allocation` 检查；余量不足时返回 `CUDA_ERROR_OUT_OF_MEMORY`、按入口契约只清空非空输出、记录限额 OOM 指标，不调用驱动也不改变占用/current context/余量。未知成本的新 context 仍在设备锁内直通并尝试学习正增长；真实零成本 library 保持准入，但每个 fresh context 仍会加设备锁并采样 NVML，因此不会因迟报或不确定证据绕过后续冷检查。成功调用后的 `(library, context)` 标记为驻留，后续该 context 的四个入口不再重复检查或查询 NVML。首个 context 的首次 materialization 不拒绝，这是无法预检或按 context 回滚造成的已知覆盖边界；验收用例先在 context 0 装载并执行，再检查 context 1。

缓存使用与普通 hook 相同的 `slot_table_t` 和有界容量（初始 256、最多 65536 项）。kernel 到 library 的映射在 hook 的 `cuLibraryGetKernel` 成功返回时建立；通过 `cuLibraryEnumerateKernels` 或 CUDA runtime 等其他入口取得的 kernel 在首次经 materializing 入口使用时调用一次 `cuKernelGetLibrary` 解析并缓存映射，驱动无法识别时保持直通。无 current context、null 参数、无显存限额、未知 kernel 或无法取得当前设备时直通。成功 `cuLibraryUnload` 清除该 library 的 kernel 映射、成本和驻留；context 销毁、detach、primary release/reset 清除对应驻留；`child_after_fork` 丢弃并重建缓存和互斥锁。新 context 的准入、NVML 前后采样和驱动调用在设备锁内完成，缓存互斥锁不会在持有期间获取设备锁；驻留 context 不获取设备锁，零成本 fresh context 仍获取设备锁并采样 NVML。多可见设备时使用当前 context 的设备，单元测试覆盖两可见设备；真实多卡仍未实测，capture 内的 materialization 见下。版本化入口仍按既有 wrapper/dispatch 表校验；ABI 签名脚本未覆盖的 `cuKernelGetLibrary` 以直通 wrapper 加入 loader、枚举与 `cuda_originals.c`，不加入覆盖表。

`test/nogpu/test_driver_growth_limit` 的桩驱动和桩 NVML 覆盖按 context 的 LAZY 装载/释放、当前 context 和 kernel 映射：首 context 学习、驻留快速路径、余量不足拒绝且不调用驱动、已有 context 保持可用、释放填充后重试、恰好等于限额、驱动失败不标记、无限额/空参数/未知 kernel/无 current context 直通、两可见设备、context 销毁后句柄复用、卸载后清除旧成本并重新学习、fork 重置；新增三条 materializing 入口的混合路径（先驻留后取函数不误拒、先经其他入口 materialize 后学习并拒绝冷 context）、驱动失败不标记与重试、driver error 保留输出、拒绝只清非空输出、全局变量单输出/双 NULL 透传、`cuKernelGetParamInfo` 的 `paramSize` 可空与 `library_kernel_resolve` 的 `cuKernelGetLibrary` 解析、NVML 迟报零样本不缓存、真实零成本控制组每个 fresh context 仍加锁并采样，以及卸载/失败/拒绝后的清理。普通和 ASan/UBSan 运行均为 778 项检查、0 失败；无 GPU 全套 38 项、Vulkan mock 全套 10 项通过，hook 一致性（616 library/616 enum/100 hook/616 wrapper）、ABI 签名（85 families）、会话路径、导出符号和 DT_NEEDED 检查通过。远端 cppcheck 2.13 在 `cuda_hook.c:6713` 报既有 `internalAstError`（`82e5208f` HEAD 版本单独送检在 6706 行同样失败）；CUDA 12.9 头文件上 struct-layout 仍有既有 4 项尺寸差异（`CUDA_EVENT_RECORD_NODE_PARAMS`、`CUDA_EXT_SEM_SIGNAL_NODE_PARAMS_v2`、`CUDA_EXT_SEM_WAIT_NODE_PARAMS_v2`、`CUDA_HOST_NODE_PARAMS_v2`），未新增。

真机验收（GTX 1050 Ti、驱动 580.196.07、CUDA 12.9、3072 MiB 配额、私有 `/etc/vgpu-manager` 挂载与 32 MiB `/tmp` tmpfs）在同一双 context 探针上运行。修复前两路均成功、非空句柄且余量归零，见上。修复后的 LAZY 内存和文件两路在 context 0 执行后把 context 1 取函数前余量压到 66,633,728 字节：`cuKernelGetFunction` 返回 `CUDA_ERROR_OUT_OF_MEMORY`（2）、函数为空、余量仍为 66,633,728 字节，切回 context 0 用原函数执行仍读回 73，释放填充后 context 1 重试取得函数并执行也读回 73，卸载 library 后占用恢复到 101,138,432 字节、空闲 3,120,087,040 字节。EAGER 的 `quota` 内存和文件控制组、LAZY/EAGER 正常加载控制组均通过。

同一环境追加运行 16 组混合入口真机探针（`global`/`param`、内存/文件两路、`resident`/`materialize` 两流程、原生/预加载各一组）。修复前 `82e5208f` 的 8 组原生对照全部通过，而 8 组预加载均在 resident 流程误拒（`B get ret=2 OOM`, `fn=nil`, 余量不变）或在 materialize 流程泄漏（`A pre +134217728`, `A first-get 0`, `B cold get ret=0`, 余量从 66,633,728 归零）。修复后 16 组全部 `rc=0`：4 组 resident 的预加载用例中 `B pre` 增加 134,217,728 字节后 `B get` 返回 0、函数非空、B 与 A 均读回 73，占用和余量保持 3,154,591,744 / 66,633,728；4 组 materialize 的预加载用例中 `A pre` 增加 134,217,728 字节、`A first-get` 增量为 0，冷 context B 的 `cuKernelGetFunction` 返回 `CUDA_ERROR_OUT_OF_MEMORY`（2）、函数为空、占用和余量不变，切回 A 仍输出 73，释放填充后 B 重试成功并输出 73，卸载后占用回到 101,138,432 字节。`cuLibraryGetGlobal`、`cuKernelGetParamInfo`、`cuLibraryGetModule`、`cuLibraryEnumerateKernels`、`cuKernelGetAttribute`、`cuKernelGetLibrary`、`cuKernelGetName`、`cuLibraryGetUnifiedFunction` 的补充原生探针结果见上；`cuKernelGetFunction` 内的 capture、真实多卡、`cuLibraryGetManaged`、完整 GPU C/C++ 全套、Python 和 fork GPU 节点本轮未运行。

#### LAZY materializer 失败路径与 capture/managed 可达性（2026-12-26）

GTX 1050 Ti、驱动 580.196.07、CUDA 12.9、3072 MiB 配额下补测错误语义。原生驱动在冷 context B 中以下两类失败都会先触发整份驻留：`cuLibraryGetGlobal` 对不存在的 global 名字返回 `CUDA_ERROR_NOT_FOUND`（500），`cuKernelGetParamInfo` 对越界 `paramIndex` 返回 `CUDA_ERROR_INVALID_VALUE`（1）；两者调用前后 NVML 增量均为 134,217,728 字节，调用者输出哨兵保持不变，随后的有效调用不再增长并成功输出 73。原 `367c295a` 的 `library_call_finish()` 只在 `CUDA_SUCCESS` 时记录正增长，真机实测因此暴露两个后果：在 `learn` 场景中，A 的首次 materializing 调用失败但已增长 134,217,728 字节，成本未记录，冷 B 在余量 66,633,728 字节时被无检查放行并把占用推到限额 3,221,225,472 字节；在 `after` 场景中，A 已学成本后 B 的非法调用已驻留，但失败未标记 B，紧余量下后续有效调用被库保守拒绝，而原生因已驻留零增长成功。

修复保持驱动错误码和输出语义不变，仅让 `library_call_finish()` 在设备锁内对失败调用也采样 NVML 并记录正增长；零增长或缺失样本仍不缓存。`(library, context)` 驻留仍只在驱动成功时标记：失败调用不能可靠证明整份状态可用，且 NVML 迟报或容器内其他增长可能被误归因到此次失败，仅凭增长推断驻留会放过后续增长；未识别成本或失败后未驻留的 context 在紧余量下可能被保守拒绝，属于已知边界，不新增名字或索引校验缓存。桩测试新增失败前增长场景，覆盖四条入口首 context 失败学习、冷 context 拒绝、原 context 未标记直至成功、已知成本失败增长仍不驻留；普通和 ASan/UBSan 运行均为 989 项检查、0 失败。无 GPU 38 项、Vulkan mock 10 项（sanitize 下 `test_vk_dlsym` 按设计 SKIP）、hook 一致性 616 library/616 enum/100 hook/616 wrapper、ABI 签名 85 families、会话路径、导出符号和 DT_NEEDED 检查通过；远端 cppcheck 2.13 仍在 `cuda_hook.c:6713` 报既有 `internalAstError`，struct-layout 的 4 项既有 CUDA 12.9 尺寸差异未新增。

真机复跑结果：`native`/`ample` 的非法 global/param 与原生一致（返回 500/1、输出哨兵保持、增长 134,217,728 字节，随后有效调用成功、增量 0、输出 73）；紧余量 66,633,728 字节时预加载的非法调用和有效调用都在驱动前返回 `CUDA_ERROR_OUT_OF_MEMORY`（2），按入口只清空非空输出，增量 0 且余量不变，释放填充后有效调用增长 134,217,728 字节并输出 73，卸载回到基线。`learn` 场景修复后，A 首次非法调用返回 500/1、保留输出并记录增长 134,217,728 字节，冷 B 在余量 66,633,728 字节时返回 OOM 2、输出清空、占用和余量不变（关闭原越限），释放填充后 B 重试增长 134,217,728 字节并输出 73，卸载回基线。`after` 场景中 B 的非法调用仍返回 500/1、保留输出并增长 134,217,728 字节，但 B 不标记驻留；后续紧配额有效调用仍返回 OOM 2，原生同条件为成功且增量 0；释放填充后重试成功、增量 0、输出 73，卸载回基线。首个 context 首次 materialization 及失败后未驻留 context 的保守拒绝保留为已知边界。

同一环境补测 capture 内四条 materializing 入口：原生和预加载充足配额下 `cuKernelGetFunction`/`cuLibraryGetGlobal`/`cuKernelGetParamInfo`/`cuLibraryGetModule` 均在活动 GLOBAL capture 中成功并增长 134,217,728 字节，capture 状态保持 active（1），`cuStreamEndCapture` 返回 0 和非空 graph，结束 capture 后重试增量 0 并输出 73；紧余量 66,633,728 字节下预加载调用在驱动前返回 OOM 2、按入口清空输出、增量 0、capture 状态仍为 1，`cuStreamEndCapture` 仍成功返回非空 graph，释放填充后重试增长 134,217,728 字节并输出 73，卸载回基线。capture 不改变成功准入或失败拒绝路径，未新增代码。

`cuLibraryGetManaged` 用修正后的 `.visible .global .attribute(.managed)` PTX 复测：原生和预加载的基本、冷 B、非法名、有效 global 各用例均返回成功、非空指针、128 MiB 大小，NVML 增量和 get-function 增量均为 0；非法名返回 500 并保留输出，卸载回基线。预加载在余量 66,633,728 字节时仍成功且增长 0，之后 get-function 增长 0 并输出 73。此前 `CUDA_ERROR_NOT_FOUND`（218）来自无效的 `.visible .managed` 语法而非权限拒绝；未复现增长或配额影响，不安排 hook。

#### 首次 launch 的局部内存增长

**已知限制。** 直接 launch 触发的隐式 stack 扩张仍可能越过显存配额。该项暂缓，探针保留用于复现。恢复实施时需验证拒绝发生在 kernel 提交前，且原生参数错误、capture、跨 context 以及其他 context 的并发分配行为得到保持。

入口范围实测（GTX 1050 Ti、驱动 580.196.07、CUDA 12.9）：`cuLaunchCooperativeKernel` 的普通及 `_ptsz` 入口，以及 `cuLaunch`、`cuLaunchGrid` 和 `cuLaunchGridAsync`，在 EAGER 与 LAZY 下均实际执行并验证 128 项输出，stack 从 1024 增至 65536 字节，原生余量减少 840,957,952 字节。预加载后，在 3072 MiB 配额下将余量压到 418,955,264 字节，以上入口仍成功执行、扩栈并耗尽额度。普通和 `_ptsz` 构建共运行 16 组紧配额测试，其中 legacy API 由两种构建重复调用同一符号。填充发生在获取函数和设置 launch 参数之后，因此只检查函数取出时的当前余量无法覆盖该场景。

`cuLaunchKernel` 和 `cuLaunchKernelEx` 的普通及 `_ptsz` 入口另在 GLOBAL capture 中各跑 EAGER 与 LAZY。原生和预加载组均在 capture 结束时保持原 stack 和余量，在实例化时扩栈，Graph 执行后的 128 项输出正确。该对照使用充足配额。多设备 cooperative launch 在此单卡实验之外。

在 GTX 1050 Ti、580.196.07 上，`probe_launch_stack_quota` 使用实际局部帧为 65536 字节的 kernel。原生 EAGER 和 LAZY 均在第一次提交时将 stack limit 从 1024 提升至 65536，余量减少 840,957,952 字节，全部 128 个输出值正确。显式调高 stack 得到相同的用量，显式恢复后用量回到原值。

3072 MiB 限额下仅剩 418,955,264 字节时，当前库的 launch 成功且写入输出，stack 升至 65536、余量归零。探针的 `quota` 模式因此失败。未来修复要在提交之前拒绝，断言输出维持为零、stack 和余量恢复，并在释放填充后验证同一 kernel 写满全部预期输出。还需验证驱动原始参数错误、不同流及 context、capture 和并发修改 stack 的语义，避免把显式调高 stack 的副作用带进这些路径。

同一节点上，`cuLaunchKernel` 和 `cuLaunchKernelEx` 各覆盖普通与 `_ptsz` 入口、默认与显式 nonblocking stream、EAGER 与 LAZY，共 16 组。对应原生驱动对照全部通过。预加载库在紧配额下 16 组全部提交成功并写出 128 个结果，探针均以失败退出。零线程及超过函数上限的 block 在两侧均返回 `CUDA_ERROR_INVALID_VALUE`，stack 和余量保持原状。配额探针在释放填充后重新清零输出，再提交并检查 128 个结果，避免首次提交的输出掩盖重试失败。

显式 stream 的归属用同卡两个 context 验证。在 context A 建立 kernel、输出及 nonblocking stream，切到 context B 后提交。`cuLaunchKernel` 和 `cuLaunchKernelEx` 的普通及 `_ptsz` 入口在 EAGER 与 LAZY 下共 8 组都成功。调用返回后 B 仍为 current，stack 为 1024 字节。切回 A 并同步，其 stack 为 65536 字节，128 项输出全部正确。预检需要以实际执行的 context 为准，并保留调用线程的 current context。

设置 `VGPU_PROBE_LAUNCH_FOREIGN=1` 可复跑上述矩阵。在 3072 MiB 限额与 418,955,264 字节余量下，当前预加载库的 8 组紧配额用例均成功提交，A 的 stack 扩至 65536 字节，余量归零，探针退出 1。B 在首次提交和重试后均保持 current 且 stack 不变。移除填充并清零后，重试的 128 项输出全部正确。

临时 Graph 节点只用作诊断。在 GTX 1050 Ti、驱动 580.196.07、CUDA 12.9 上，EAGER 和 LAZY 两组中，添加节点均不改变 stack 或可用显存。零线程、block 超限、动态共享内存超限、缺少 kernel 参数和 grid 维度超限均与直接 launch 返回相同的 INVALID_VALUE。跨 context 对照显示校验语义不同：在 B 为 current 时，添加引用 A 的 kernel 节点成功，使用 A 所属显式 stream 的直接 launch 也成功，但使用 B 的默认 stream 直接 launch 返回 INVALID_HANDLE（400）。因此添加临时节点本身不足以作为通用提交前校验。

同一节点的 Graph 探针在原生与预加载、EAGER 与 LAZY 四组对照中均观察到 capture 不增长，`cuGraphInstantiateWithFlags` 返回时已增加 840,957,952 字节，upload 和首次 launch 无额外增长，执行结果通过全部 128 个输出检查。`graph-quota` 在两种加载模式下均复现余量约 400 MiB 时实例化成功并耗尽配额。显式销毁 exec 后显存未归还，恢复原 stack limit 后余量恢复，释放填充后同一 Graph 可以重新实例化并执行。

`graph-foreign` 使用同设备的两个 context。在第二个 context 为 current 时实例化成功，其 stack 仍是 1024 字节，捕获 kernel 的第一个 context 则升至 65536 字节。这一结果约束了准入和回滚的归属。后续实现需要识别实际受影响的 context，覆盖 child graph 和多 context 节点，并评估带 upload 的实例化入口。

对驱动能从顶层 kernel 节点明确报告唯一 context 的 Graph，普通实例化和不带 upload 的 WithParams 现在检查该 context。设备锁覆盖读取旧 stack、实例化和必要的撤销。超限时先销毁尚未返回的 exec，再恢复原 stack、清空输出并返回 OOM。销毁失败保留可供应用清理的 exec，恢复失败记录告警。锁内的实例化耗时会影响同设备分配，后续需测并发和长时间实例化。

GTX 1050 Ti 上，Flags 和 WithParams 的紧配额探针验证了 OOM、空 exec、stack 和余量恢复以及释放填充后能够执行。WithParams 普通与 `_ptsz` 入口各跑 EAGER/LAZY 及相同/异 current context，共八组通过。子图、多 kernel context、旧驱动无法报告 context、存在活动 capture 和带 upload 的实例化需要独立验证。

带 upload 的 WithParams 先执行原有 alloc-node 准入，再检查可识别的唯一 kernel context。若预检已经持有同一卡的设备锁，stack 检查复用同一把锁；若锁属于另一张卡，保留原有 upload 路径，避免同时持有两把设备锁。

GTX 1050 Ti 上，纯 kernel 图的普通/ptsz 和 EAGER/LAZY 四组对照均在旧库成功越限、修复库返回 OOM，空 exec、stack 和余量恢复，释放填充后重试的 128 个结果正确。带 8 MiB alloc/free 节点的四组均拒绝超限实例化并恢复 stack。驱动在销毁 exec 后仍报告 Graph 池保留 32 MiB，显式 trim 后池内用量归零且余量恢复。用例同时验证这一段余量差全部由池解释，避免把 stack 残留误算作池保留。

嵌入式 child graph 会把同一个 kernel context 的增长带进父 Graph 实例化。单卡在旧库复现父图实例化成功并耗尽额度。修复后沿 child 节点收集 kernel context。只有所有 kernel 节点的 context 均可识别才执行该检查。父图的 EAGER/LAZY、有无 upload、同一或另一个 current context 共八组均验证拒绝、恢复和 128 个正确的重试输出。conditional 节点随后已完成单卡实现与验证（见下节），跨设备的归属、并发及撤销仍待验证。

同卡多个 kernel context 的实例化现在对各 context 去重，在同一设备锁下记录每个 stack 的旧值。观察到扩栈且实际用量超限时，销毁待返回的 exec，并逐个恢复发生增长的 stack。每次调用的临时快照在退出前释放。跨设备和 conditional 节点曾需独立处理，其中 conditional 节点的单卡路径已在下一节闭环。

`probe_launch_stack_quota graph-mixed-quota` 在两个 context 各建一个 kernel 节点。GTX 1050 Ti 上，两者若都扩张需要约 1.57 GiB。配额只剩约 1.17 GiB 时，原库在 EAGER 和 LAZY 均实例化成功，两条 stack 都从 1 KiB 升到 64 KiB。修复库在两种模式均返回 OOM、清空 exec、恢复两个 stack 和全部可观测余量。释放填充后同一图重试通过两个 kernel 共 256 个输出检查。 WithParams 普通及 `_ptsz` 各运行 EAGER 和 LAZY，四组均通过。
- 两个进程同时越限时，双方的检查可能都看到对方的占用而都被拒绝。
- primary context 的 retain/release/reset 已由每设备生命周期 mutex 串行化（见上节），检查期间并发 retain 会先等待撤销完成，不再留下活跃的超限 context。

#### Conditional 节点的归属与可达性（2026-12-26）

GTX 1050 Ti、驱动 580.196.07、CUDA 12.9、3072 MiB 配额下先验证可达性（探针 `probe_graph_conditional`）：原生与预加载的 `CU_GRAPH_COND_TYPE_IF`、`IFELSE`、`WHILE`、`SWITCH`、嵌套 conditional、body 内 child graph、嵌套 child graph，以及 body 在创建后通过 `cuStreamBeginCaptureToGraph` 填充，均能实例化并得到正确输出。内核在 body 内的 stack 增长只发生在实例化，upload 和 launch 不增加占用；两种 `cuGraphAddNode`/`_v2` 入口均覆盖。CUDA 12.9 禁止把含 conditional 节点的图作为 child graph、按 clone 节点加入或整体 `cuGraphClone`，三条入口均返回 801；body 与 child 组合、重复销毁均保持原生结果。

旧库对带 conditional 节点的图完全跳过 stack 准入：紧配额预加载下 `IF`、`IFELSE`、`WHILE`、`SWITCH`、嵌套、child 和 `_v2` 均在实例化返回 0，余量减少 418,955,264 字节，stack 从 1024 升到 65536；跨同一设备两个 context 的 body 用例仍在当前 context 扩栈到 65536 并把 1,257,816,064 字节余量耗尽。驱动在 `cuGraphAddNode` 成功时才通过 `phGraph_out` 返回本节点所有 body graph 句柄，且数组只在该节点生命周期内有效；库没有可用的 `cuGraphConditionalNodeGetParams` 读取入口，因此必须在添加节点时记录。

实现将 `cuGraphAddNode` 与 `cuGraphAddNode_v2` 挂入库：驱动成功后复制 `phGraph_out` 的 body 数组，连同 owner graph、conditional context 和 size 存入带互斥锁的 `slot_table`；节点句柄复用时覆盖旧记录，fork 子进程重置锁并丢弃继承的记录。实例化递归遍历 conditional body 与 child graph，按图去重防止环，收集 conditional context 及所有 kernel 节点 context；conditional 记录缺失、body 数组无效或任一 body 无法验证时返回显式拒绝，而不是按未知节点跳过。实例化入口在调用驱动前对拒绝返回 `CUDA_ERROR_OUT_OF_MEMORY`（2）、清空 exec，WithParams 同时写 `CUDA_GRAPH_INSTANTIATE_ERROR`；若 upload 准入已持有同卡设备锁，拒绝路径也释放锁并回收遍历快照。`cuGraphDestroyNode` 清理该节点及递归 body 自有记录，`cuGraphDestroy` 清理图自有记录和引用被销毁 body 的父记录，context destroy/detach/primary release/reset 按记录的 context 清理。

修复后条件矩阵预加载紧配额均返回 OOM 2、exec 为空、余量及 stack 不变，输出保持为零；释放填充后重试实例化返回 0，launch 输出正确，stack 从 1024 升到 65536，显式恢复后余量和 1024 stack 复原。`IF`/`IFELSE`/`SWITCH`/`WHILE`、嵌套、child、嵌套 child、capture body、销毁重建和 200 轮交替销毁节点/图压力等组全部通过。跨 context 的 conditional body 紧配额下同样 OOM 2，两个 context 的 stack 均保持 1024 且余量不变；释放填充后重试使两个 context 的 stack 均升至 65536（合计新增 1,681,915,904 字节占用）并输出两个 kernel 的正确结果，仅恢复当前 context 时另一 context 保持 65536。对应的 owner 路径矩阵（`probe_graph_stack_owner`：kernel `ctx` 为空、`func` 缺 `ctx`、异 context kernel、graph move/clone、conditional 跨 context）在原生、预加载充足配额及预加载紧配额下全部与驱动语义一致：拒绝后无残留并可重试。

静态回归：hook 一致性 616 library/616 enum/103 hook/616 wrapper，ABI 签名 85 families，会话路径、导出符号、DT_NEEDED 通过；拆分被 cppcheck 误解析的比较表达式后 cppcheck 2.13 也通过，不再保留旧 `internalAstError`；struct-layout 仍有 CUDA 12.9 头文件的 4 项既有尺寸差异。无 GPU 38 项测试全部通过。未覆盖：conditional 记录分配失败或驱动异常缺记录只能走代码审查的安全拒绝路径，公开 API 无法无故障注入触发；跨设备 conditional（各 context 在不同 GPU）仍等待双卡节点，当前沿用多设备跳过准入的既有边界。普通 launch 首次隐式扩栈仍是已登记的已知缺陷。

### 显式 host NUMA pool 的预算归属（2026-12-25）

显式异步分配的位置由 pool 决定。成功创建或取得 host NUMA pool 后，库在原有进程内 pool 表中登记其位置。该 pool 的显式分配交由驱动执行，设备显存预算和 capture 显存账本不计入其宿主内存。CUDA 12.9 的驱动契约规定导入 pool 不支持新分配，该入口的未知 pool 回退策略保持原样。

GTX 1050 Ti、驱动 580.196.07、CUDA 12.9 工具链，GPU 限额 3072 MiB。原生 CUDA 支持创建及分配此类 pool。用常规设备分配把剩余额度压到约 15.5 MiB 后，再从 host NUMA pool 申请 32 MiB。原库普通及 `_ptsz` 入口均误报 OOM，修复后两路都分配成功并释放。现有普通和 `_ptsz` 的设备 pool 测试均通过单卡用例，异卡用例待双 GPU 验证。

### Pitched 分配按实际行跨度检查预算（2026-12-25）

设备分配以驱动返回的 `pitch` 和行数复核准入时的总预算。若装不下，从设备锁退出后释放尚未交给调用方的分配，避免在共享设备锁下等待驱动。释放成功时清空输出并返回配额 OOM。释放失败时保留调用方可清理的指针和 pitch，并记录告警。UVA 分支仍按实际申请的连续大小记账。无效参数和无法表示的 pitch 尺寸交由驱动处理，准入预算的加法保持精确到超过 `size_t` 的范围。

GTX 1050 Ti、驱动 580.196.07、CUDA 12.9 工具链，GPU 限额 3072 MiB。宽 1 字节、32768 行的合法请求返回 512 字节 pitch，占 16 MiB。在只剩约 7.5 MiB 时，基线分配成功；修复版返回 OOM，余量保持不变。无 GPU 桩覆盖恰好用满、超限撤销、撤销失败、取消状态、无效 pitch 参数和预算加法越界。

### NVML v2 配额视图（2026-12-25）

限额生效时，NVML v1 和 v2 的 `total`、`used` 和 `free` 按配额及可归属的用量生成。v2 的 `reserved` 在该视图中为零，物理固件保留量由无限额视图和内部原生 NVML 查询提供。

在 GTX 1050 Ti、驱动 580.196.07、CUDA 12.9 工具链上，3072 MiB 限额的原视图仍带着 67,239,936 字节的物理保留量，甚至超过该视图当时的 `used`。修复后 `test_nvml_memory_view` 核对 v2 的保留量、总额和余量关系并通过。同一块卡在无限额下的 v1/v2 快照与直接调用原生 NVML 的结果一致。

### Pinned host 内存的设备增长检查（2026-12-25）

`cuMemHostAlloc` 和 `cuMemHostRegister` 仅在驱动调用新增设备占用且超出限额时撤销。宿主内存申请沿用驱动和操作系统的资源限制。若撤销失败，库记录故障并保留成功结果，让调用者仍能显式清理。

在 GTX 1050 Ti、580.196.07 上，用两个 context 的 EAGER CUDA library 初始化制造既有显存超额，然后分别申请和注册 1 MiB 的映射宿主内存。原库两者均报 OOM，修复后两者都成功并释放。无 GPU 桩覆盖无增长的既有超额、有增长的超限与撤销失败，ASan/UBSan 下共 292 项检查通过。

### Graph 压力测试的驱动容量边界（2026-12-25）

GTX 1050 Ti、580.196.07 上的原生 CUDA 对照在同时保留 252 个含 1 MiB alloc node 的 exec 后，下一次添加 alloc node 返回 OOM。循环销毁 context 而保留 exec 也在 252 次后到达该边界。每次显式销毁 exec 的对照完成 300 次。用例 [I] 报告硬件容量限制导致的分项跳过，用例 [J] 显式销毁 exec 后再进入下一轮。

普通和 `_ptsz` 的 [J] 均完成 300 次并验证了后续 launch 的准入。其余若干 Graph 断言仍失败，保留为单卡待查项。

用例 [P] 原先假设它首次在设备上提交到第二条 stream，但前序用例已使用多条 stream。现在主动向第二条 stream 提交并同步，随后检查两条 stream 的复用和准入。GTX 1050 Ti 上，独立运行 [AA] 和修订后的 [P] 时，跨 stream 的不同 exec 在前一次未完成时被拒绝，前一次完成后通过，同一 stream 的复用也通过。同一 exec 跨 stream 仍返回 OOM，该断言保留。

保持 [P] 的前序调用，只把最后一次同 exec 跨 stream 提交替换成原生驱动调用，580.196.07 同样返回 OOM。相同测试二进制在 3072 MiB 配额下对照，原始库 32 通过、7 失败、1 跳过，实施库 37 通过、2 失败、1 跳过。两个剩余失败均为原始库亦失败的 Graph admission 用例，fork 跳过由子进程 CUDA 初始化失败触发。

在同一实现库与 3072 MiB 配额下复查普通和 `_ptsz` 两路。原 [P] 的同一 exec 跨 stream 提交触发驱动 OOM 后，Graph 池仍保留约 1952 MiB。随后 [O]、[Q]、[V]、[W]、[Y]、[Z] 的前置条件受到影响，其中 [Y] 因余量不足停在测试准备阶段。调整 [P] 最后一段，用更小的独立 exec，并填充至配额余量只能容纳一份，同时给驱动保留分配两份的物理空间。前几段继续使用原大小。原测试两路均退出 1，调整后两路均退出 0。[V]、[W]、[Z] 的拒绝和 [Y] 的 70 次成功及第 71 次拒绝均实际执行。[H] 与 [Z] 的双卡分支仍待验证，[I] 仍受驱动同时可创建的 alloc-node 图数量限制。

测试入口 `run_tests_with_env.sh` 接受显式 `CUDA_MEM_LIMIT`，默认仍为 4096 MiB。在 4 GiB 卡上做此项额度对照时使用 `CUDA_MEM_LIMIT=3072m`，为驱动物理分配保留空间。最终 C/C++ 全套 39 通过、0 失败，CUDA fork 仍因子进程初始化错误跳过，Python 框架用例未运行。4096 MiB 下该卡仍会出现 Graph 和物理分配用例失败。

### 单卡同容器与远程会话的多进程显存记账（2026-12-26）

GTX 1050 Ti、驱动 580.196.07、CUDA 12.9。串行运行 `library/test/probes/run_session_probes.sh`，关闭 vmem 跟踪，保留原生对照、预加载和预期 FATAL 的独立日志。首次运行的 worker rendezvous 写错 `A.extra` 标志且缺少 `both.held`，两路 worker 超时；该轮不能用于判定共享配额或隔离，四个 FATAL 负例和已注册 PID 对照仍通过。修正后使用独立临时目录，并在独立会话用例中保证两边直到各自采样和拒绝完成才释放。

| 场景 | 原生对照 | 预加载结果 |
| --- | --- | --- |
| 同一远程会话，1024 MiB | 两个 320 MiB 块和 A 的额外 512 MiB 首次申请均成功 | A、B 同时持有 320 MiB 时各见 292 MiB 余量。A 的 512 MiB 申请返回 OOM 2，`dptr` 和余量不变；A 释放首块恢复至 612 MiB，B 仍持有首块时 A 重试成功 |
| 两个独立远程会话，各 512 MiB | 两边各两次 320 MiB 申请均成功 | 两边同时持有 320 MiB 时各见 146 MiB 余量；第二次 320 MiB 申请均返回 OOM 2，`dptr` 和余量不变；各自释放后恢复至 466 MiB，重试成功 |
| 同一 Podman 容器，cgroup v2，1024 MiB | 两个 320 MiB 块和 A 的额外 512 MiB 首次申请均成功 | 两个 worker 在 `cuInit` 前均与 runner 同组；提供只读 host procfs，明细日志确认 cgroup 归属，两个进程的配额结果同共享会话（292 → 292 → 612 MiB） |

远程用例在 GPU 服务端的私有挂载命名空间运行；真实 provider 在 `cuInit` 前登记两个 PID，`stop()` 后列表为空。远程模式缺少 session path、缺少可读配额、缺少 `pids.config`、空 `pids.config` 四路分别在对应 FATAL 行记录原因并退出 1；在相同的 512 MiB 配额配置中登记当前活跃进程后，查询成功并报告 466/512 MiB。此轮覆盖单卡服务端 CUDA 和本地容器的配额路径；lupine RPC、集群注入和双卡隔离另行验收。结果未显示需要增加同步或账本机制。

### Async pool 复用及 CUDA 物理分配补测（2026-12-26）

GTX 1050 Ti、驱动 580.196.07、CUDA 12.9。在私有挂载命名空间串行运行原生/预加载对照，预加载额度 1024 MiB，SESSION 模式登记探针 PID，关闭 vmem 跟踪。以下是单卡测量，未修改库行为。

- 普通 async pool（与 Graph 池分开）：默认池 `cuMemAllocAsync` 和显式设备池 `cuMemAllocFromPoolAsync` 均设 512 MiB release threshold，保留 880 MiB 普通分配；申请并异步释放 64 MiB 后同步，此时 `USED_MEM_CURRENT=0`，`RESERVED_MEM_CURRENT=RESERVED_MEM_HIGH=64 MiB`。原生再次申请 64 MiB 成功，`USED_MEM_CURRENT` 增至 64 MiB，reserved、高水位和物理 free 不变，证明复用了已有 backing。预加载余量为 34 MiB，两路重申请均返回 OOM 2，输出指针、余量及池统计不变。`cuMemPoolTrimTo(pool, 0)` 后 reserved 降至 0，高水位仍为 64 MiB，余量恢复到 98 MiB，重试成功；最终清理恢复基线。候选准入需验证 backing 不能复用时的拒绝、并发/跨 stream 依赖、capture 和 `_ptsz`，空闲计数本身不能保证任意申请能复用。
- 129×8192×4 layered float array 与四级 mipmap 的实际驻留分别为 18/24 MiB，原生和预加载充足时均成功、销毁恢复。紧配额剩 16 MiB 时两路均返回 OOM 2、空句柄且余量不变；相同填充的原生对照均成功。sparse/deferred 属性均返回 1；创建对应普通 array 与四级 mipmap 原生/预加载均成功，创建时增长 0，进一步用 1024×1024 float 创建、8 MiB `cuMemCreate` tile pool、`cuMemMapArrayAsync` 映射/解映射：sparse 单 tile、deferred 全数组均成功，映射未增加驻留，清理恢复。紧配额余 4 MiB 时 array 创建仍成功且零增长，tile pool 返回 OOM 2、句柄为空、余量不变；原生同填充仍可完成映射。deferred 报告 4 MiB backing、64 KiB 对齐。
- VMM 最小和推荐粒度均为 2 MiB；原生/预加载的粒度 ±1 字节返回 `CUDA_ERROR_INVALID_VALUE`（1）、无句柄或增长；2 MiB 合法请求增长正好 2 MiB、释放完全恢复。16 MiB 配额余量内 2 MiB 成功，20 MiB 返回 OOM 2、输出和余量不变；同填充原生两者均成功。CUDA 13.4 头文件将 localized device/domain 编码放在 `CUmemLocation` 的 union 内，location type 为 6；当前驱动对 locality-domain count（属性 149）两路均返回 1（INVALID_VALUE）。location type 6 的粒度查询两路均返回 2 MiB，但 `cuMemCreate` 两路均返回 1、空句柄；正向准入待支持驱动与设备。
- Green context 原生和预加载充足额度均成功，`cuGreenCtxCreate` 增长 50 MiB，销毁完全恢复。预加载仅余 16 MiB 时仍成功并使余量归零，原生同填充亦成功；独立缺口待评估。验收应确认拒绝的返回码、句柄、current context 和余量，释放填充后重试成功，撤销失败时保留调用者可清理的句柄。

### Green context 单卡准入与回滚（2026-12-26）

`cuGreenCtxCreate` 在 `dev` 指定的设备上增长，创建不会切换 current context；`cuGreenCtxDestroy` 释放 green context 对该设备 primary context 的引用。复用 context/module 的驱动增长检查：按 `dev` 采样，通过设备额度锁复查增长，离开该锁后销毁。仅销毁成功才清空输出并返回 OOM；驱动原始错误原样传回，销毁失败保留原成功结果及可清理句柄。销毁转发不引入账本。桩分别覆盖驱动错误、拒绝回滚和销毁失败后调用者清理。

`probe_green_ctx_quota` 在 GTX 1050 Ti / 580.196.07 / CUDA 12.9 上按直接调用、五参及四参 `cuGetProcAddress` 各跑原生、旧库和修复库，共 9 路实际执行。原生同量填充后创建增长 50 MiB；旧库 1024 MiB 配额下仅余 16 MiB 仍成功、余量归零。修复库三条入口均为 OOM 2、空句柄、current 保持、余量仍为 16 MiB；释放填充后重试成功，增长 50 MiB，销毁后恢复。跨设备归属留最终双卡窗口。

### 普通 async pool 复用与回滚对照（2026-12-26）

`probe_async_pool_quota{,_ptsz}` 覆盖默认/显式设备池与普通/`_ptsz` 四组；每组 8 路原生和 7 路预加载，共 60 路执行并满足对照断言。预加载使用 1024 MiB 配额，保留 64 MiB pool backing 时余量为 34 MiB。关闭 opportunistic 和 internal dependency reuse，保留显式事件依赖 reuse；host callback 阻塞生产 stream，前后均查询为未完成。

| 场景 | 原生 | 当前库 |
| --- | --- | --- |
| 已完成 free、同 stream 排在 free 之后、跨 stream 显式等待 free 事件 | 复用，reserved/high/headroom 不变 | OOM 2，指针与 backing/余量保持：误拒 |
| 仍持有活跃块、独立 stream 未等事件 | 另增 64 MiB backing | OOM 2，指针与 backing/余量保持：正确拒绝 |
| 两线程从同一池同时申请 | 两个不同指针，共新增 64 MiB backing | 两路 OOM 2，均未改写指针，池未增长 |
| Capture | 生成 alloc/free 两节点，无普通池增长 | 拒绝且 capture 可结束，图中零节点 |
| 阻塞 stream 上 enqueue alloc → async free → trim | `used` 已回 0，但仍新增并保留 64 MiB backing；解除阻塞、同步并再次 trim 后才恢复 | 原生专用对照 |

独立 stream 和显式等待用例在提交前同为 reserved 64 MiB、used 0，实际增长却不同；不能用两者的差值准入。即使串行化两个 hook 调用，普通池属性也不提供可锁定的复用承诺；先提交再异步 free/trim 的候选在阻塞 stream 上无法及时还回 backing，同步则会等待调用者的工作。保留现有生产边界，后续候选须证明每次实际增长的准入、流顺序及清理契约，再改实现。预加载各路清理和 trim 后均可重试并恢复余量。

另以临时显式池副本在创建时设 `CUmemPoolProps.maxSize=64 MiB`。两版 ABI 的池计数均显示：空闲/同流/显式事件等待可复用，活跃和独立流由驱动拒绝，两线程恰一成功，失败输出被驱动置零；capture 仍生成两个节点。首轮按预加载语义断言失败指针保持，并要求原生全卡余量逐字节恢复，因驱动输出和设备余量波动未通过。按原生输出重跑的 14 路中，13 路通过，普通入口竞争组仅全卡余量快照相差 2 MiB，池计数与竞争结果符合预期；单独再跑竞争组，每个 ABI 3 轮均通过。这个上限只能在创建显式池时设定，不能对既有池或默认池临时设定，不能作为通用修复。

### 显式 setter 等待与 Graph stack 恢复（2026-12-26）

在增长桩中分别阻塞首次 `cuCtxSetLimit` 和超限恢复调用。旧库首次调用时另一 context 可分配，恢复调用则占着设备额度锁；桩模拟同时释放无关显存后，即使额度足够，另一 context 的分配仍等恢复退出。同 context 竞争另有可重复反例：Graph 读取原 stack 32 KiB，显式 setter 成功设为 16 KiB，Graph 扩栈超限回滚时把成功的设置覆盖成 32 KiB。修复前 1245 项检查有 4 项失败。

显式 setter 与已识别的同设备 Graph stack 检查共用进程内每设备 mutex，覆盖读取、驱动调用和回滚；两者均先取该 mutex，再取设备额度锁（包括 WithParams upload 准入）。显式 setter 仅在增长复查期间持设备额度锁，初次调用和恢复均在锁外；恢复失败仍保留驱动原成功结果。桩中两次等待期间另一 context 均能分配；Graph 回滚完成后 setter 生效，最终为 16 KiB。Graph 驱动调用期间仍沿用既有设备额度锁。此轮不处理普通 launch 首次隐式扩栈，也不改变跨设备 Graph 待验范围。

真机以 3072 MiB、30% SM、vmem 开启重跑：同 context 的 blocker 让首次 setter 等约 800 ms，另一 context 的 1 MiB 分配约 0.4 ms。`test_ctx_module_limit` 56 检查、Graph admission 普通/`_ptsz`（含 WithParams+UPLOAD 拒绝与重试）、capture running、conditional `ifelse` 紧配额和同卡双 context `cond-cross` 均通过。两条 conditional 探针确认 OOM、exec 空、输出为零、拒绝时 stack/余量不变和重试输出正确；`ifelse` 恢复原 stack/余量，`cond-cross` 探针在重试后只显式恢复调用方 stack，另一 context 保留成功实例化后的 stack，随清理销毁。Graph admission 双设备和驱动容量受限的 300 活图分项跳过（实际 252）；首轮漏设 SM 限额的 GAP 分项跳过，补设后执行。超限恢复等待和同 context setter/Graph 的受控交错由桩验证。

修复后 `test_driver_growth_limit` 在 Release 和 ASan/UBSan 下各 1247 项通过；日志中的锁超时及不可用为故障注入。WSL 未安装 CUDA SDK，ABI 分类在 GPU 节点使用 CUDA 头文件验证；CUDA hook 一致性、会话路径及导出检查通过。

WSL 无 GPU 全量测试在 Release 和 ASan/UBSan 下各通过 39 项，无跳过。首轮脚本在进入 ASan/UBSan 后触发 220 秒外层超时，延长时限后两套完整重跑通过。

### 单卡收尾回归与双卡入口

从 `344c7272` 的 Git 归档在单卡节点重建，私有挂载命名空间内串行运行 Release、GPU ASan/UBSan。首次构建因 CUDA 12.9 头文件上既有四项 struct-layout 尺寸差异停止；按仓库规则用 `VGPU_RUN_HOOK_CHECKS=OFF` 重建。配额 3072 MiB，SM 30%，vmem 开启。Release runner 退出 1：39 个 C/C++ 进程通过、CUDA fork 跳过；三个 Python 脚本因框架导入失败跳过，TensorFlow 2 脚本退出 0 但没有 GPU 执行证据，legacy TensorFlow 入口失败。GPU sanitizer 按匹配的 `CC=cc` 装入 ASan runtime，7 个 Driver API 进程通过，含 Graph admission 两种 ABI、async accounting 两种 ABI、VMM、pool trim 和 capture running。此处 GPU 结果与 WSL 无 GPU 39/39 和定向桩 1247/1247 分开计数。

双卡入口和必查标记见 [探针矩阵](../library/test/probes/README.md#dual-gpu-acceptance)。报告分列 UUID/配额逆序、跨进程设备锁、显式池/VMM、Graph launch/upload、conditional、CUDA library split、green context、SM 与账本；退出 77 或缺少实际双设备分支标记仍属于未验收。普通首次 launch 隐式扩栈、async pool 误拒继续保留原复现。locality-domain 正向验证等待能成功查询属性 149 并支持位置类型 `0x6` 的驱动及设备。

独立 Python GPU 校验：用缓存 CUDA 镜像的 cuDNN 9 库补齐依赖后，PyTorch 2.5.1+cu124 与 TensorFlow 2.21.0 在原生和预加载两路均在 GPU 0 上计算并回读 `16777216`。此结果与 Release runner 的 Python 导入或 legacy TF 结果分开。CuPy wheel 下载未完成；MXNet cu112 原生导入缺 `libnvrtc.so.11.2`，两者没有预加载通过记录。

CUDA fork：原生与预加载的已初始化父进程对照均为子进程 `cudaDeviceReset` 返回 3、退出 77，父进程前后均可执行 CUDA、读回 42。未初始化父进程的 child-first 和已初始化父进程的 fork+exec 对照均在两种模式读回 42、退出 0。原 `test_fork_inherit` 仍因该驱动的初始化前置条件跳过。

双卡探针在单卡节点只执行跳过守卫：UUID/锁、green context、conditional、CUDA library split、显式池/VMM、SM 均退出 77。

双卡入口 SM 解析回归（无 GPU）：按 `probe_launch_device` 的实际输出格式读取第 10 列（第 9 列为 current ordinal 0），分别记录两份日志的样本数与速率。正序和逆序均通过 100.5 → 12.4 launches/s 样例；100.5 → 100.5、缺 control 行（空文件）及缺 limited 行均判为未通过。`bash -n` 通过，真机速率待双卡节点。

CUDA library 双卡验收：`split` 保留 EAGER/LAZY × 内存/文件 × 原生/预加载执行对照，两卡均须读回 73、卸载后恢复各自余量。原生对照需在 peer 实测超过 64 MiB 增长才可解释 `split-tight`：EAGER 对应 ordinal 0 current 时的 load；LAZY 对应已在 peer 学习增长后，在该卡的新 context 取函数。紧配额预期 OOM、空句柄、两卡余量和 caller 不变，释放后重试并复查卸载。源码审查发现 EAGER load 的增长准入只在单可见卡启用；这是一条待原生+预加载对照的独立候选路径，尚无双卡实测缺陷结论。LAZY 的新 context 对照与首个 materialization 的已知边界分别记录。

双进程配额争用另设探针：同 cgroup v2 的父进程在 ordinal 0 留 64 MiB，独立 exec 的 worker 在同卡申请 96 MiB 必须 OOM 且指针/余量不变。父进程在 filler 仍有效时于 ordinal 1 分配并读回 42，释放后 worker 重试成功，两卡余量须恢复。此用例和跨进程 OFD 锁、跨设备 async 账本分别验收。

入口审核和实测：每个进程清理旧缓存配置，避免 100/100 对照把 10/100 覆盖掉。入口先保存物理卡 UUID、驱动和显存，再按正序/逆序保存每项日志和汇总。Graph 和 async ledger 的 `--dual` 只执行目标双设备分项；退出 77 或缺少实际分支标记时不计通过。用模拟进程验证双序正确通过时退出 0，逆序等速、缺速率行或退出 77 时均退出 1。

CUDA 12.9 构建、`bash -n` 和 `git diff --check` 通过。单卡 GTX 1050 Ti（580.196.07）串行复测：矩阵的不存在第二 UUID 对照退出 1；映射/锁、双进程争用、pool/VMM、library split 及 EAGER/LAZY 紧配额、green、conditional、SM、Graph/ledger 两种 ABI 的 `--dual` 均退出 77。单卡 EAGER `quota`、LAZY `lazy-quota`、Graph/ledger 两种 ABI 的常规入口均退出 0，无双卡通过标记。首次手工运行缺被测 `.so`，不计入回归结果；重建 preload 后重跑。真实双卡仍未执行。

CUDA 13 显式 context ABI（GTX 1050 Ti，580.196.07，CUDA 13.0 头文件）：`test_getproc_routing --context-abi` 使用真实驱动作为两个 resolver 的对照。旧版在 `cuCtxSynchronize` 基础名请求 13000 时把驱动的 `_v2` 指针替换成旧 wrapper，两个查询入口均失败。修订后按驱动指针匹配显式 ABI，未知指针保留驱动结果；无 current context 时，显式查询及同步成功，旧 ABI 保持驱动返回 201。请求 `_v2` 字符串和不可用版本时保留驱动的状态与空指针。`cuCtxCreate` 3020、`cuMemAdvise` 8000 的两个旧 ABI 查询和实际调用通过。`test_graph_mem_admission{,_ptsz} --explicit-sync` 先令目标 Graph 有事件记录，再在另一 context current 时同步目标；旧版后续发射误拒为 OOM 2，修订版两种 ABI 均成功，调用者的 current 不变。

显式 context 驱动桩覆盖缺少符号、参数透传、无 current context 及驱动错误，`test_driver_growth_limit` 1252/1252。CUDA hook 一致性与全部 20 对 ABI 导出检查通过。日志目录 `/var/tmp/vgpu-ctx13.BogBlG`。

VMM import 单卡对照（GTX 1050 Ti、580.196.07、CUDA 12.9、768 MiB、cgroup v2）：同一 4 MiB backing 用原 handle 和导入 handle 各映射一次；释放原 handle、关闭 fd 并只解映射第一半后，第二半仍读回 73。解映射第二半后，单独存活的 import handle 仍精确占 4 MiB。紧配额 `cuMemCreate` 返回 OOM 2、余量不变，释放 import 后恢复到基线，同请求重试成功。原有 orphan 对照均通过，无需调整生产记账。日志 `/var/tmp/vgpu-ctx13.BogBlG/vmm-import.log`。

Device malloc heap 单卡确认缺口（GTX 1050 Ti、580.196.07、CUDA 12.9）：设置 512 MiB heap 后 NVML 进程驻留仍为 48 MiB；加载带 device `malloc` 的 cubin 后为 56 MiB，取函数不再增长。首次 kernel 实际分配并释放 4 MiB，NVML 驻留增加 514 MiB 到 570 MiB；同步后读回 73，卸载 module 不释放 heap，销毁 context 后归零。原生和 3072 MiB preload、512 MiB preload 三组在 EAGER/LAZY 下均执行成功；512 MiB preload 组报告余量 0 且实际驻留越限 58 MiB。CUDA 13.0 公开函数属性没有指示 kernel 会执行 device malloc 的属性。需另行设计只在真正需要 heap 时生效的准入；不能用 setter 预扣代替。对照源码及六组日志在 `/var/tmp/vgpu-ctx13.BogBlG/heap-*`。

入仓探针 `probe_device_malloc_heap` 将 `used`、`unused` 两个 kernel 放入同一个 cubin。EAGER/LAZY × 原生/3072/512 MiB 共 12 组都读回 73 并在销毁后归零。512 MiB 预加载时，调用 `malloc` 的分支再次达到 570 MiB；同 cubin 中未调用 `malloc` 的分支维持 56 MiB，剩余 473,481,216 字节。以 module 文件是否含 `malloc` 作统一预扣也会误拒该对照。现有公开入口没有可靠的 launch 前判断或 launch 后撤销，暂未改变生产准入。日志 `/var/tmp/vgpu-ctx13.BogBlG/single-matrix.TuOPo3/heap-*.log`。

复跑 12 组结果一致（`single-matrix.wVLuJ8/heap-*.log`）。额外原生 EAGER/LAZY 对照（`heap-boundary.ByG94N`）中，显式 `cuFuncLoad` 后两分支均为 58,720,256 字节；使用分支 launch 后已达 597,688,320 字节并写出 73，降回 8 MiB heap 返回 `CUDA_ERROR_INVALID_VALUE` (1) 且未释放驻留。未使用分支降额成功，驻留不变。CUDA 公开函数属性描述寄存器、线程、栈上/共享资源等，不提供实际 heap 使用标志；load 状态仅表示函数是否已加载。setter/模块预扣误拒合法调用，静态符号扫描不能判断运行时路径，试跑会执行用户代码；强制同步、事后拒绝或销毁 context 也无法撤销输出并保留既有工作、capture 及并发语义。没有可验证的小改法，生产逻辑不变，提交前拒绝、无输出/残留与释放后重试仍未验收。

真实 lupine RPC：配对的 `v2.2.2-cuda-12.9.1` 静态 client/server 在单卡 Podman 节点实跑。客户端没有 GPU 设备或真驱动，只链接 shim，并为两个会话各注入 `LUPINE_SESSION` 和 `LUPINE_WORKLOAD_ID`；服务端使用 host PID、预加载库及 checkpoint provider。主机构建的库要求高于 glibc 2.28，改用该基线重建；托管 CUDA/NVML 的 CDI 目录加入服务端 `LD_LIBRARY_PATH` 后，512/768 MiB 会话均初始化成功，在恰余 64 MiB 时拒绝 96 MiB 请求（OOM 2，空指针、余量不变），释放填充后重试、读回 42 并恢复余量。服务端子进程 PID 在会话中可见，正常断连后删除。无配额会话在 provider 被拒，客户端 `cuInit` 返回 46；普通退出复跑触发客户端清理超时。最终独立探针在负例记录 `cuInit` 后直接退出，有效会话仍走正常退出，整套退出 0。此结果为真实 transport 的验收，与本地 provider 对照及待测的 Kubernetes 注入分开。

### 单卡完整回归（2026-12-26）

在同一 GPU 上以 3072 MiB 显存额度、30% SM 限额并开启 vmem，使用私有挂载命名空间与 Release 库运行 `library/test/run_tests_with_env.sh`。逐项日志中 39 个 C/C++ 测试报告 PASS；`test_fork_inherit` 的子进程在 `cudaDeviceReset` 返回 3（初始化失败），以 77 跳过，仍需支持 fork+CUDA 的环境。单卡 PASS 不覆盖双设备分支。

Python 两个 PyTorch 用例和 MXNet 因框架导入失败而跳过；独立导入对照分别缺 `libcudnn.so.9` 和 `libnvrtc.so.11.2`。TensorFlow 2.21.0 的 `limit_tensorflow2.py` 退出 0，但设备枚举为空，不能计为 GPU 验收；旧版 `limit_tensorflow.py` 因缺 `tf.Session` 在到达限额检查前退出 1。整套 runner 退出 1，逐项计数为 40 PASS、1 FAIL、4 SKIP（runner 的 `total=42` 未计入 3 个导入阶段跳过）。

### 双卡前的单卡与模拟对照（2026-12-26）

追加单卡全套回归使用当前生产源码（`e121d63a` 至探针提交无生产差异），GTX 1050 Ti / 580.196.07 / CUDA 12.9，私有配置与 `/tmp`、3072 MiB、30% 算力、vmem 开启。预加载 Release 库的测试程序 39 通过，1 跳过（`test_fork_inherit`：reset 3、父 0、子 77）；Python 不在本轮范围。GPU ASan/UBSan 的七个 driver API 进程全部通过，没有 sanitizer 报告。首轮用系统 `gcc` 11 预加载 `libasan.so.6`，而库由 `cc` 13 构建、依赖 `libasan.so.8`，两套 runtime 同时加载在 ASan 初始化时报 shadow 地址冲突。复跑指定 `CC=/usr/bin/cc`，只对被测进程预加载，与库依赖匹配。两套运行的双卡子项和 252/300 live graphs 的容量受限子项均跳过。日志根目录 `/var/tmp/vgpu-ctx13.BogBlG/extra-release.ynhSm2`，摘要 `release-summary.log`、`san-summary.log`、`san-direct-summary.log`、`san-matched-summary.log`，逐项日志在 `logs/`。

普通 `cuLaunchKernel` 首发扩栈只验证了一个候选：同 context 非 capture 路径读取 kernel local bytes 和现有 stack limit，检查空维度和 block 线程总数后复用 `cuCtxSetLimit`。GTX 1050 Ti / 580.196.07 / CUDA 12.9，EAGER/LAZY × standard/PTSZ 四组结果一致。原生、当前库和候选的正常 launch 均写入 1…128；3072 MiB 配额下剩 418955264 字节时，当前库 launch 成功且输出被写入、余量归零，候选返回 OOM 2、全部输出为零、余量与 1024 字节 stack 保持，释放填充后重试写入 1…128。零线程和超大 block 保持原生错误。

同一 PTX kernel 另用合法网格和 block 请求 1 GiB 动态共享内存。原生与当前库返回 `CUDA_ERROR_INVALID_VALUE`（1），stack 和余量均不变；候选在宽配额虽返回 1，却把 stack 从 1024 提至 65536 字节且减少余量 840957952 字节，在紧配额还把返回码改成 OOM 2。候选因此拒绝合入；未继续验证 capture、跨 context 或并发。临时构建与逐项日志：`/var/tmp/vgpu-ctx13.BogBlG/extra-stack.sxtFay`。

追加 locality 探针：统一入口按 UUID 串行检查显式/default/current 池及 Graph launch/upload，每项运行 standard/PTSZ。先跑原生 placement/readback，再验证紧额 OOM、未改变输出与余量、释放重试、非法域原生错误一致；Graph 分别在建节点和提交阶段检查 OOM，同一进程预期 slot 0 计数 1、2。成功重试检查 pointer domain 并读回 73；此处是 cold placement，跨域 backing 复用仍未验证。CUDA 13.4.2 两种 ABI 构建成功；GTX 1050 Ti 十个原生子项均在属性 149 返回 1、退出 77（`/var/tmp/vgpu-ctx13.BogBlG/extra-locality.tBMT89`），没有执行池或 Graph 分配。runner fixture 正例通过，拒绝非法域结果缺失/失配、缺 Graph 第二样本、错误 host slot、既有 Graph PTSZ/双序错误和无非零域证据；原生 upload 不支持时显示原返回码 801，紧额项受阻（`/var/tmp/vgpu-ctx13.BogBlG/mock-locality-pool-graph.1vMbbW`）。

最终回归：无 GPU 39/39、Vulkan mock 10/10，定向驱动桩 Release 与 ASan/UBSan 各 1294/1294（含无配额 legacy NVML count）；CUDA 13.4.2 严格 ABI 检查 87 家族通过。统一 runner fixture 接受原生与预加载错误一致，拒绝无效域错误缺失/失配、缺额度指标、Graph PTSZ 跳过、双卡矩阵失败及无多域正证据（`/var/tmp/vgpu-ctx13.BogBlG/mock-locality-errors.4MyABZ`）。

最终库在 GTX 1050 Ti / 580.196.07 / CUDA 12.9，以私有配置、3072 MiB 显存、30% 算力并启用 vmem，串行重跑 standard/PTSZ async 和 Graph、运行中 Graph capture、runtime capture 六个进程，均退出 0 并报告 PASS。async 跨线程结束、joined/unjoined/NULL 结束、多 context 和多线程 PTDS 已执行；Graph [W] 停驻线程与另一线程的拒绝已执行。双卡子项仍跳过；Graph 表扩容用例在 252/300 个原生 live graphs 达容量上限，未计通过。日志：`/var/tmp/vgpu-ctx13.BogBlG/predual-ptds.G63c3C`。两个独立 cgroup-v2/PID namespace 均在 local PID 1 上独立占用 384/512 MiB 并读回 42；实际 host PID 重用仍未验证。

后续 disposition：device malloc heap 首用越限列为已知缺陷暂缓；恢复时须证明提交前拒绝、输出与余量不变、释放后重试以及未用 heap、capture、并发语义。初始化后 CUDA fork 与远程 Kubernetes 注入为独立未验项，均不阻塞双卡。前者需要原生子进程能继续，再验证预加载读回、迭代、配额与清理；后者需要真实远程消费 Pod 在本地无 GPU/真驱动且经集群注入的条件下验证会话注册、配额拒绝、读回、断开/删除回收及缺配额拒连。本地 CDI、有效及缺配额 shim RPC、child-first 和 fork+exec 的实测结果仍有效。普通首发隐式扩栈和 async pool 复用误拒维持暂缓；GPU 迁移单独跟踪。

CUDA 13.4.2 布局检查匹配 62 个类型及 12 个类型的字段偏移；`CUmemLocation` 保持旧 `id` 的布局，localized 的设备和域分别位于独立字节。桩在当前设备与目标设备不同、域号为 1 时复现了 VMM、显式 pool standard/PTSZ、Graph alloc node 和 upload 共五处超限调用。修订后统一按 `localized.deviceId` 查设备配额；域能力查询不支持或域无效时，VMM 和 Graph node 仍由驱动返回错误；池仅在创建或查询成功后记录归属。Graph 仍沿用设备级 pool 统计；不同域间 pool 复用能力及实际 Graph 放置须靠支持硬件确认。真机统一入口比较原生与紧额度下的无效域返回码，并要求非零域放置和读回，GTX 1050 Ti 原生能力仍受阻。

- GTX 1050 Ti 保持驱动 580.196.07 和 CUDA 12.9。原生和预加载用同一笔 4097 MiB 请求，物理总量 4096 MiB，预加载配置额度 5120 MiB。两路都返回 OOM 2、空指针、余量不变，小申请读回 42；预加载仅报一次 `oom_driver_return host_device=0 total=1`。768 MiB 配额下申请 769 MiB 的独立对照归为 `oom_total_limit`。高于物理的配置下 `cuMemGetInfo` 总量受原生 CUDA 总量限制，NVML 仍报告配置额度；双卡 runner 同时核对两种视图。日志 `oom-recheck.RcfyA9`。
- 单卡 Vulkan-only 使用同一 GPU、同一层、同一 30% cap，各跑 10 秒。core-off 309.3 submits/s、无节流上报；core-on 94.7 submits/s、10 条 rate-limit 样本均落在 slot 0。重复使用 off 日志作为 on 或改查 slot 1 均失败（`vk-throttle.mwwHFW`）。双序模拟对照（`mock.xUgE8u`）全通过；重复/错分类/反序错 slot 的 OOM、SM 未降速/缺行/跳过/错 slot、混合 UUID 错配以及 Vulkan 零工作/速率相同/off 有节流/错 slot 均退出 1。真实双卡混合节流和反序 UUID 归属仍待硬件。
- 四个 Python GPU smoke 的原生和预加载校验和均为 `16777216`：PyTorch 2.5.1+cu124、TensorFlow 2.21.0、CuPy 13.6.0、MXNet 1.9.1。MXNet 使用 CUDA 11.8 wheel 的 NVRTC 11.2 和本地 `np.bool` 兼容包装。两个独立 cgroup v2/PID namespace 中的进程均为本地 PID 1，各以 512 MiB 配额占用 384 MiB 并读回 42；真实 host PID 重用没有实测。
- CUDA child-first 与 fork+exec 原生/预加载均读回 42。已初始化父进程 fork 的子进程在原生和预加载下均于 `cudaDeviceReset` 返回初始化错误 3，父进程退出 0、子进程退出 77；子进程继承后的 GPU 迭代和配额未执行。
- 无配额 lupine shim 复跑：同一 release、无本地 GPU/驱动的客户端 `cuInit=46`，服务端明确报告无可读会话配额并拒绝；带 `strace` 和不带 `strace` 均正常退出 0。同批有效 512 MiB 会话照常 OOM、重试读回 42、恢复余量并正常退出。日志 `rpc-exit.xfa1Xf`、`rpc-exit.QSBOEV`。集群远程注入未部署；本机 CDI 结果单独见 `docs/how_to_use_cdi_device_injection.md`。
- CUDA 13.4.2 头文件构建的查询探针在 580.196.07 上执行四次无 current 的显式 context 调用并通过（`abi134.log`）；standard/PTSZ 显式 Graph 同步在另一 context current 时也实测通过（`graph134-{standard,ptsz}-fixed.log`）。同头文件构建 locality-domain 探针，1050 Ti 原生 attribute 149 返回 1，不能作为正向证据。源码中的 `cuMemCreate` 仍只按 DEVICE 记账，类型 `0x6` 需待原生支持后确认；统一入口要求正向 placement/readback 和预加载拒绝，模拟对照中缺 OOM 指标、PTSZ 跳过、无可用 locality 或矩阵失败均退出 1（`mock-acceptance.XEgkYO`）。

### 单卡 GPU ASan/UBSan（2026-12-26）

使用 `-DVGPU_SANITIZE=ON` 构建库，按 `library/test/run_gpu_sanitize.sh` 的直接 Driver API 矩阵验证。首次手动命令漏装被测库，断言因 preload 前置条件不满足而跳过；随后默认 `gcc` 预加载 ASan 6，而 CMake 的 `cc` 构建依赖 ASan 8，诊断对照确认两个运行时同时加载并触发 shadow mapping 冲突，7 路均在启动时报错。重跑指定 `CC=cc`，仍用 3072 MiB、30% SM、开启 vmem，将 preload 放在 `timeout` 启动的测试进程上。`test_graph_mem_admission{,_ptsz}`、`test_alloc_async_accounting{,_ptsz}`、`test_vmm_accounting`、`test_graph_pool_trim`、`test_graph_capture_running` 均报告 PASS，runner 退出 0、无 ASan/UBSan 报告。此矩阵不覆盖双设备分支或 Python、CUDA runtime 的符号拦截。
### 双卡合并候选的预升级对照（2026-12-27）

基线 `fb762424981929ff46da63c62b970ff5e66a103e` 与实施分支 `956236b069c31f7e06b7b42d273d66f24b3c0ba1` 的真实两父合并点为 `fadff0951142d53f2f25f1d717ad0c83683b4e70`。以下为验收中间结果。节点有两张 RTX 3080（各 10240 MiB），实测使用已加载驱动 595.84、CUDA 13.4.92 编译器；3072/2560 MiB 配额跟随物理 UUID，正逆序只交换 CUDA ordinal。

| 用例 | 原生或 main | 候选 | 证据 |
| --- | --- | --- | --- |
| CUDA 13.4 全量编译 | `main` 生产库可构建；初始候选探针编译失败 | `b8c92c8c` 通过；ELF 同时引用旧及 `_v2` Graph 节点入口 | `candidate-original-full-build.log`、`candidate-fixed-build.log` |
| EAGER 内存/文件 × 正逆序 | 原生两卡均增长 128 MiB，卸载恢复；`main` 和修复前均错误放行、目标余量归零 | `38c45f47` 四组均 OOM `2`、新句柄为空，双卡余量恢复；OOM 只记目标 UUID 的 slot | `library-before-order*.log`、`pre-upgrade-rounded-{main,candidate}`、`pre-upgrade-fixed-candidate` |
| LAZY 已学成本 × 内存/文件 × 正逆序 | `main` 四组错误放行 | `38c45f47` 四组均 OOM `2`、函数句柄为空，目标余量不变，释放填充后重试读回 73 | 同上 |
| 跨卡 conditional 实例化 × 正逆序 | 原生长栈增长 748,683,264 字节、两卡读回；`main` 与修复前紧额错误放行 | 收紧目标卡至约 400 MiB，两组均 OOM `2`、exec 和输出为空、两卡 stack/余量恢复，重试两卡读回 1…128，OOM 仅记目标 slot | `graph-triage-run.log`、`graph-{native,main,candidate,graph-triage}.*` |
| Green context 三入口 × 正逆序 | 原生 6/6；`main` 六组紧额错误放行 | 候选 6/6：返回 OOM `2`、空句柄、16,293,888 字节余量不变、current 保持、重试成功并恢复 | 同上 |
| 原生 locality 与 Vulkan device group | 该驱动上 locality 属性返回 CUDA `1`，探针退出 `77`；Vulkan 返回两组单成员，均为实卡 UUID | 尚无非零 locality domain 或真实多成员组正向结果 | `strict-before-upgrade/`、`vk-native-groups-before.log` |

EAGER 修正按已映射的配额 slot 分别采样，逐卡加锁复查，解锁后仅卸载该次新建的库。原生返回失败直接保留，回滚失败时保留有效库句柄；已有 capture 跳过保持。紧额探针使用 `9eb548da` 接受填充分配取整后的真实正余量，典型为 66,625,536 字节，拒绝前后必须相同。无 GPU 驱动桩 1297 项通过。

复现入口：设 `CUDA_HOME=/usr/local/cuda-13.4`，以有权限建立私有挂载命名空间的用户运行 `bash library/test/probes/run_dual_gpu_acceptance.sh "$build" "$uuid_a" "$uuid_b"`。对照 `main` 用候选同一份 probe 二进制，仅换 `libvgpu-control.so`；逐行结果保存在 `VGPU_TEST_LOG_DIR`。

#### 候选 `2301d16f` 的单卡、兼容性和已知边界复测

下表测试源码为 `2301d16fa3ad4bc1559680964935a85b74d06810`。GTX 1050 Ti 保持 580.196.07 / CUDA 12.9；日志根目录 `/var/tmp/vgpu-final-2301d16f/run.heyMw8`。

| 项目 | 实际执行及结果 | 日志 |
| --- | --- | --- |
| C/CUDA Release | 39 通过，初始化后 fork 1 跳过；Python 单独运行 | `release-summary.log`、`case-logs/` |
| GPU ASan/UBSan | 3072 MiB，7/7；匹配 ASan runtime 仅预加载到被测进程 | `san-summary.log`、`case-logs/` |
| Python GPU | PyTorch、TensorFlow、CuPy、MXNet 原生及候选各 4/4，均同步读回 `16777216` | `python-cudnn/` |
| 普通首发扩栈 | EAGER/LAZY、standard/PTSZ：原生和宽额候选各 4/4，紧额 4/4 仍错误提交；未合入会改变原生错误的 setter 候选 | `known-boundaries/stack-*.log`、`launch-roomy/` |
| Device malloc heap | EAGER/LAZY 下，512 MiB 使用 heap 的两组读回 73 且 `exceeded=1`；同 cubin 未使用的两组、3072 MiB 对照及原生均读回 73、无越限 | `known-boundaries/heap-*.log` |
| 普通 async pool | 隐式 `cuMemAllocAsync`、显式 `cuMemAllocFromPoolAsync` 各用 standard/PTSZ：原生 28/28。在候选中 64 MiB backing 已保留、余量实测 35,176,448 字节；`idle/same/wait` 原生复用而候选返回 OOM；`live/independent/race` 返回 OOM 且输出及池统计未改变；capture 原生 2 节点、候选 0 节点。旧探针要求恰好 34 MiB，不能按其候选退出码给增长对照分类 | `known-boundaries/`、`known-boundaries-1024/` |
| 本地 Kubernetes CDI | 候选 Rocky 8 构建实际注入；单卡 768 MiB、769 MiB 请求返回 OOM `2`、余量不变、读回 42；删除 Pod 后约 125 秒内回收，已还原节点原库 | `local-cdi-exact.zEYe69/` |
| Shim RPC | 匹配的 lupine 12.9.1 client/server，客户端无 `/dev/nvidiactl`、只加载 shim；512/768 MiB 隔离、OOM `2`、余量不变、重试 42，缺配额 `cuInit=46`；Rocky 8 候选满足 glibc 2.28。Ubuntu 构建不能加载到此服务端镜像 | `rpc.yH9A9N/`、`rpc.pHJmjb/server.log` |
| 远程 Kubernetes | 现有集群无远程 consumer/server 注入，未执行真实远程消费 Pod 断言 | 单独于本地 CDI 和 shim RPC |

Pascal 节点复现脚本：`run.heyMw8/{run.sh,san-run.sh,python.sh}`、`rocky.QZpdyr/rpc.sh`、`reproduce/vgpu-cdi-exact-deployed.sh`、`reproduce/vgpu-pool-rounded.sh`（均位于 `/var/tmp/vgpu-final-2301d16f/`）。每个脚本使用独立会话或私有挂载；CDI 脚本以 GPU/Pod 空闲检查保护已部署库并在退出时还原。

精确候选 WSL Go `45` 包通过、`28` 包无测试、`5` 测试跳过（`/var/tmp/vgpu-exact-2301d16f.7m7hZX/go-test.log`）。无 GPU Release 39/39、Vulkan mock 10/10；无 GPU sanitizer 39/39、Vulkan mock 9 通过、1 跳过（sanitized 库不导出 `dlsym`），WSL 日志 `/var/tmp/vgpu-exact-cpu-2301d16f.0Bb81l/`。CUDA 13.4.92 构建与 `make -C library check` 通过，含 87 个 ABI 家族、结构布局及会话路径；导出/依赖检查与 ShellCheck 也通过。双卡节点日志根目录 `/var/tmp/vgpu-final-node.KU4YJL`，构建与检查为 `final-2301d16f-{build,static,exports}.log`。`main` 的库不导出候选的 `cuCtxSynchronize_v2`、`cuGreenCtxCreate`、`cuLibraryLoadData`；使用同一探针可验证驱动回落结果，不能据此声称旧库已覆盖这些入口。

同一精确候选在 595.84 上完成两种 UUID 顺序：114 PASS、0 FAIL、0 SKIP，22 个原生 locality 行能力受阻、22 个对应 tight 行未执行，总退出 1。明细在双卡节点 `exact-2301d16f-before.en7mvl/{candidate-summary.log,comparison.jsonl,candidate-rows/}`；包括每个实际运行行的 exit code 与日志路径。原生 Vulkan 返回两组单成员，`multi_member_groups=0`、退出 77；CUDA/Vulkan 混合任务通过实际多设备分流断言。以上为预升级对照；R620 上的原生非零 locality 域和真正多成员 Vulkan device group 仍需分别结论。

补充对照（相同候选库，GTX 1050 Ti）：

- 普通 async pool 使用外置诊断探针（`pool-rounded.zP1RLS/{probe.c,artifacts.sha256,exit-codes.tsv}`），紧额前置条件为正余量且小于 64 MiB 请求，无需恰好等于 34 MiB。原生 28/28、宽额候选 28/28；紧额 `live/independent/race` 12/12 正确拒绝，指针、backing、余量不变，重试和清理恢复通过。紧额 `idle/same/wait/capture` 16/16 仍误拒；原生 capture 生成两个节点，候选紧额生成零节点。覆盖隐式/显式池和 standard/PTSZ。
- `library-and-fork/`：LAZY 内存和文件各执行原生、候选直调、候选 proc-address，6/6；child-first 和 fork+exec 原生及候选各 2/2，initialized-parent 两者均退出 77。`lazy-mixed.WAVvqh/` 的 global/param 与内存/文件交叉运行，原生、候选共 16/16；已驻留上下文复用无增长且读回 73，新上下文按已学习成本判定，卸载恢复。Managed 方向的 basic、cold-b、invalid、global 以及候选 tight 对照共 9/9。
- 用相同探针在冻结 `main`（`fb762424`）重跑：普通 launch 紧额 4/4 误放行、宽额 4/4 通过；heap 使用时 512 MiB 的 EAGER/LAZY 均越限，未使用和宽额无越限，均读回 73；普通 async pool 的 16 个紧额误拒、12 个正确拒绝及 28 个宽额对照和候选一致。`main` 的 initialized-parent 同样退出 77。记录在 Pascal 节点 `/var/tmp/vgpu-final-2301d16f/main-pascal.FcpNaO/`。
- 带显式流、另一同卡 context 当前、以及 `cuLaunchKernelEx` 的普通 launch 对照：EAGER/LAZY × standard/PTSZ，原生、`main`、候选各 12/12。无效 block 配置保留 `CUDA_ERROR_INVALID_VALUE`，无残留 stack 增长；正常提交读回 1…128，外来 current/stack 保持。见 `launch-preflight.UOjuxn/`。

#### 双 RTX 3080：R620 启动与原生拓扑能力

核验包的 SHA256 与签名 APT 索引一致后安装并重启；新 boot ID、`7.0.0-56-generic`、已加载的开源模块 `620.73.04` 及实际 `libcuda.so.1` / `libnvidia-ml.so.1` 均已核验。`cuInit` 成功，CUDA Driver API `13050`，NVML `13.620.73.04` 枚举两卡；探针以 CUDA Toolkit `13.4.92` 构建。安装、启动和环境日志分别见 `driver-install.log`、`r620-post-boot.bfC6EQ/run.log`、`exact-2301d16f-after.h86ocj/environment.log`。

- 原生两卡各报告 `domains=1`；域 0 的 128 MiB VMM 分配、映射及读回 73 实际执行，属性回报 `domain=-1`（默认域）。非零域请求返回 `801`、未产生句柄；因此正的非零域 placement 及 quota 断言仍缺前置能力。保留原始 `locality` 行与总矩阵的 `INCOMPLETE`。
- 原生 Vulkan `vkEnumeratePhysicalDeviceGroups` 成功，分别枚举两张 RTX 3080，但仍是两个单成员组，`multi_member_groups=0`，探针退出 77；日志 `exact-2301d16f-after.h86ocj/vulkan-groups.log`。
- 现有本地 Kubernetes 的两个无 GPU 节点是 KWOK 模拟节点，不能执行远程 consumer Pod。远程 Kubernetes 注入、会话生命周期和 GPU 读回仍待真节点，独立于 Pascal 上已实测的本地 CDI 和 shim RPC。
- 无 GPU 的 Release 和 ASan/UBSan 定向增长桩各通过 1297 个断言；同 context 的 setter 与 Graph 回滚同步对照确实执行。日志 `graph-stub-evidence.NYaikN/{release,sanitize}.log`。

#### R620 正逆序对照：执行断言和复现

配额与物理卡绑定：A `GPU-b2956256-4bc1-195b-5b68-eb11cacd6042` 为 3072 MiB，B `GPU-87197876-39e8-4017-058c-a3b2d1d200cc` 为 2560 MiB。正序为 A/B，逆序为 B/A。候选产物 SHA256 为 `522fcab1cf204a1f40f9d1716b435924b76adffcd6889af25a3d5561896bb5ff`；冻结 `main` 产物 SHA256 为 `7c561dd2c55d3c5b16203ccffacbc5ba98ec2c7fc72bd28d88a1f60b05ad3d7d`。

```bash
cd /var/tmp/vgpu-final-node.KU4YJL
bash exact-2301d16f-after.h86ocj/reproduce.sh
```

该复现入口用候选的同一份 CUDA 13.4 探针测试两份库，在私有挂载命名空间串行执行。适用的单独入口为 `CUDA_HOME=/usr/local/cuda-13.4 bash library/test/probes/run_dual_gpu_acceptance.sh "$build" "$uuid_a" "$uuid_b"`。两套原始汇总、各行退出码和完整日志目录均保留，`exact-2301d16f-after.h86ocj/per-item.md` 按行给出 GPU/顺序、`main`/候选结果、断言及证据链接。

| 用例 | 冻结 `main` | 候选 `2301d16f` |
| --- | --- | --- |
| CUDA 13 context ABI 与 Graph 显式同步 | 旧 context 查询探针两卡均执行 0 次显式调用；Graph 用例的显式同步返回成功，但随后因未清正确 context 的 reservation 而误报 OOM | 每卡执行 4 次显式调用，保留原生指针和不可用结果；两卡 × standard/PTSZ 的同步/随后准入 4/4 |
| 原生 locality 域 0 + VMM | 两卡原生均读回 73；紧额 128 MiB 分配错误成功，句柄非空、约 64 MiB 余量归零 | 两卡紧额 OOM `2`、空句柄、余量不变，重试及读回通过 |
| locality 默认、当前及显式 pool | 原生与紧额行可执行；不以 pool 行的通过推断 Graph/VMM 也覆盖 locality | 两卡 × 三种池 × standard/PTSZ，原生与紧额共 24/24，匹配原生非法域结果，拒绝、重试、回读及配额事件通过 |
| locality Graph launch/upload | 原生可执行；紧额错误返回成功并产生输出 | 两卡 × launch/upload × standard/PTSZ，原生与紧额共 16/16，保留非法域结果和正确 OOM 事件数 |
| 跨卡 conditional Graph | 595.84 同探针下 `main` 与修复前均错误准入 | R620 两个原生读回行和两个紧额行通过：只收紧目标卡，拒绝后无 exec、两卡 stack/余量不变且输出为零，释放后重试两卡读回 1…128 |
| EAGER/LAZY 对端驻留 | 595.84 的四个 EAGER、四个 LAZY 紧额行错误准入 | R620 原生和候选宽额观察 peer 增长；内存/文件 × 正逆序，紧额 EAGER 4/4 回滚并清空句柄，LAZY 4/4 已学习成本拒绝冷 context，重试读回 73 |
| Green context 直调/proc/proc-v1 | 595.84 紧额六组错误准入 | R620 原生、紧额各 6/6；紧额拒绝清空 handle、current 和余量保持，成功重试并恢复 |
| 进程/锁/内存/SM | 同一探针覆盖现有双卡行为 | 争用使同卡请求拒绝，另一卡仍读回 42，重试和两卡余量恢复；CUDA/NVML 总量、物理 slot OOM、两个 ABI 的 ledger/Graph ownership、限流 UUID 均通过 |
| Vulkan logical device / mixed | 有同探针对照 | 每种 CUDA 顺序、每个 Vulkan UUID 均执行 native/core-off/core-on；混合负载核验另一物理 UUID 有 CUDA kernel，限流仅出现在目标卡 |

已知共享缺口的发布范围仍需决定：普通首发扩栈越限、device malloc heap 首次使用越限、普通 async pool 复用与 capture 误拒；现有实测未证明这三个问题是相对冻结 `main` 的回归。正非零 locality、多成员 Vulkan 组、真实远程 Kubernetes 和真实 host PID 复用分别记录为能力/环境未覆盖。

R620 的补充控制必须按串行、空闲 GPU 解读。一次并行启动的补充批次同时留下了 GPU 进程，导致 session/Green/部分 tight 行不能作为结果；原始日志仍保留在 `r620-extra.IGPm8H/`、`graph-concurrent-r620.nYWPIo/` 和 `r620-tight-metrics.VPEQGu/`。其中 Graph setter 并发日志明确记录 `ret=0`、最终 limit `2048`、current context 保持，且成功控制行 `failed=0`；但同批次的另一行受余量污染，不纳入通过计数。

空闲、串行的 Graph 校准日志在 `/var/tmp/vgpu-final-node.KU4YJL/r620-serial-controls.Xt8L6E/graph/`：候选库的 standard/PTSZ、普通/foreign/mixed 小帧行均返回 0；冻结 `main` 的小帧紧额行错误建立 exec 并返回 1，而候选返回 OOM `2`、空 exec、余量保持。`main` 的大帧对照因其 64 KiB 原生增长已超过可用余量，不能替代小帧 admission 对照；它只证明本机原生的增长行为。候选的全矩阵主验收仍以 `exact-2301d16f-after.h86ocj/` 为准。

**收尾复核。** 对照 `per-item.jsonl`、原始汇总及行日志：`main` 的 126 个可比 PASS 在候选全部保持；另 30 个实际断言失败在候选通过，2 个旧版缺显式入口的用例在候选各执行了 4 次调用并通过。原始 `main` 汇总将这 32 行分成 16 个 `FAIL` 和 16 个逐行 `INCOMPLETE`；后 16 行中 14 个执行后失败、2 个缺旧入口。候选共 158 PASS，统一入口仍退出 1：两卡的非零 locality 请求均返回 801、无句柄，域 0 的 VMM、pool 和 Graph 均通过。比较分组如下，具体行名、两个进程退出码及链接见 `per-item.md`。

| 同一 R620 环境下的断言 | `main` → 候选 |
| --- | --- |
| 显式 context 查询（两卡） | 0 次调用，缺旧入口 → 每卡 4 次，保留原生路由结果 |
| Graph 显式同步（两卡 × standard/PTSZ） | 0/4，reservation 未按目标 context 清理 → 4/4 |
| 紧额 locality VMM / Graph launch、upload | 0/2、0/8，误准入并改变输出 → 2/2、8/8，OOM `2`、输出和余量保持，重试与回读通过 |
| 跨卡 conditional Graph（正逆序） | 0/2，紧额产生有效 exec → 2/2，OOM `2`、空 exec、两个输出不变、两卡余量恢复，重试读回 1…128 |
| EAGER / LAZY（内存、文件 × 正逆序） | 各 0/4，紧额返回有效句柄 → 各 4/4；EAGER 回滚整库，LAZY 拒绝冷 context 后重试读回 73 |
| Green context（正逆序 × direct/proc/proc-v1） | 0/6，旧版缺配额 hook → 6/6，紧额拒绝、保持 current 和余量，释放后重试恢复 |

空闲检查包围每组定向控制（以下目录均位于双卡节点 `/var/tmp/vgpu-final-node.KU4YJL/`）：

- **Vulkan memory** `r620-vulkan-readback.z0G6kE/`：固定物理 UUID A，运行前实际空闲 9884 MiB，配置 3072 MiB。native/off 各分配 13 × 256 MiB，在最后一个设备显存块写入并经 staging 完整读回 1024 个 `0x5a193c77`；on 成功 11 块、下一块超过配额时返回 `VK_ERROR_OUT_OF_DEVICE_MEMORY` (`-2`)、输出句柄仍空，最后一个成功块也完成同样读回。三路释放后 NVML 增量均为 0、进程退出码均为 0。
- **Graph setter/conditional** `r620-race-session.Lx2czQ/`：standard/PTSZ × 正逆序 4/4；ELF 核对 `cuGraphLaunch` / `cuGraphLaunch_ptsz`，conditional 节点使用同一 `cuGraphAddNode` 入口。并发 setter 返回 0、最终 limit 为 2048、current 保持；tight instantiate 返回 2 和空 exec，两个输出仍为零、两卡余量和 stack 保持（检查前先撤销测试 setter 的显式增长）。释放填充后，两卡均读回 1…128，最终两卡余量恢复。
- **Session** 同目录：1024 MiB 旧 fixture 在两路都无法容纳两个 216 MiB CUDA context 加两个 320 MiB 首次分配。重新校准共享 1536 MiB、独立各 640 MiB，保持原断言：共享只剩 464 MiB 时，512 MiB 拒绝且余量不变，释放 320 MiB 后重试成功；独立会话各剩 104 MiB、互不串账，各自 OOM/保持输出及余量/释放并重试。`main` 与候选均通过 PID 注册和清理、缺会话/缺配额/缺或空 PID 表拒绝、PID 查询和本地同 cgroup 共享行。
- **本地 PID namespace** 同目录：两库在原 fixture 的仅 cgroup 模式 `2` 下都未计入 peer；在 R620 开源模块上使用 cgroup + open-kernel 模式 `102` 后，两库的 `local-pidns-open` 行均退出 0，运行前后节点无计算进程。此项验证同 cgroup 内的共享计费；真实 host PID 重用仍未执行。

#### R620 生产 PID 归属核对（2026-12-27）

实测生产树为 `2301d16f`，冻结 `main` 为 `fb762424`，起点 `bbc659e8` 仅有文档差异。沿用 158 项主矩阵和三组空闲串行补测，统一入口仍退出 1。双卡机实际加载 NVIDIA 开源内核模块、CUDA 和 NVML `620.73.04`（内核 `7.0.0-56-generic`，`cgroup2fs`）。该节点没有 kubelet、CRI 运行时或已部署的 classic/DRA，故无实际生效的节点覆盖配置、feature gate 或 Pod 注入模式可观测。

| 路径 | 代码与已部署配置核对 |
| --- | --- |
| classic | `pkg/config/vgpu/vgpu_config.go:GetCompatibilityMode` 在 client gate 关闭时按主机 cgroup 版本选 `2`，节点 `openKernelModules=true` 时再按位加 `100` 得 `102`；`false` 时为 `2`。节点配置可覆盖 CLI。`pkg/deviceplugin/vgpu/vnum_plugin.go` 的 Allocate 写入模式 env，关闭 client gate 时挂 `.host_proc`，开启时用 registry（cgroup 位由 `200` 替代，open 开关为真时为 `236`）。现有集群仅在真实控制面节点运行 classic：cgroup v2/systemd，专有模块 `580.196.07`，CLI `--open-kernel-modules=true`，挂载的 NodeConfig 只含示例节点；启动日志确认 `DevicePluginClientMode=false`、`RemoteGPUSupport=false`。按候选代码这套配置生成 `102`，该镜像与 R620 实测库未做同一性认定。 |
| DRA | `pkg/kubeletplugin/vgpu.go:GetClaimCommonContainerEdits` 在 cgroup v2、client gate 关闭时生成 `102`；这里无条件加入 `100`，client gate 开启则为 `236`。`NRISupport` 改变 partition 的注入时机，不改变公共 CDI env 的模式；关闭 client gate 时公共 CDI 注入 `.host_proc`。`deploy/dra-local` 配置 client gate、NRI 均为 false，`VGPUSupport` 默认 true；当前集群无该插件、ResourceSlice 或 ResourceClaim。 |

C 侧 `library/src/cuda_hook.c:accumulate_used_memory` 在 cgroup 模式先核对 `.host_proc` 中的宿主 PID；开源位允许回退到容器本地 PID，核对 namespace/归属及 NVIDIA 设备 FD，受读权限限制时使用本地 cgroup 检查。串行手工对照 `r620-race-session.Lx2czQ/` 中，两库模式 `2` 都错误放行 512 MiB 并修改输出指针（探针退出 1）；模式 `102` 固定每进程填充 320 MiB、预算 1536 MiB，A 只剩 464 MiB，若去掉 B 的 320 MiB 则可容纳 512 MiB。实际返回 OOM `2`、保留指针与 464 MiB 余量，释放 A 的 320 MiB 后余量 784 MiB，重试成功（两库退出 0）。此对照为手工 PID namespace fixture；正常注入 Pod 的共享、只改变 peer 占用的准入对照及同卡跨 Pod 隔离尚未执行。缺少实际 R620 worker 和相应插件部署，未认定受支持配置存在生产错误。

部署只读证据在 `/var/tmp/vgpu-final-node.KU4YJL/r620-followup.h1FmCJ/{r620-deployment.log,pid-deployment-audit.json,source-shas.txt,hash-check.log}`；手工对照复现入口是同根目录 `r620-race-session.Lx2czQ/{pidns.sh,pidns-open.sh}`，各自传入该目录绝对路径并在私有 mount namespace 运行。

#### R620 Graph 同时存活 exec（2026-12-27）

固定第一张 RTX 3080，先原生后候选，standard/PTSZ 四行全部退出 0。用 `test_graph_mem_admission.c` 的 alloc/free-node helper 保持 300 个 1 MiB exec 同时存活，ELF 确认 `cuGraphLaunch`/`cuGraphLaunch_ptsz`。候选另创建 128 MiB exec，实际余量 66,625,536 B 时 launch 返回 OOM `2`，余量保持；第一个 exec 仍 launch/sync 成功。清理、trim 后回到 2,990,055,424 B，graph pool reserved 为 0。

这验证超过历史 256 项上限。当前 `g_graph_cost` 初始 4096 槽，slot table 超过 70% 才扩容。另用 2869 个为目标测原生上限，两种 ABI 均止于 619 live，第 620 个 alloc node 返回 `2`，当时物理余量仍为 10,130,554,880 B；探针正常清理并退出 0。该形态无法触发现有真实表 rehash，通用 `test_slot_table` 的无 GPU Release/ASan+UBSan 通过单列。

证据：`r620-followup.h1FmCJ/{graph.c,run.sh,capacity.sh,graph-*.log,elf-*.log,exit-codes.tsv,idle.tsv}`，在上述双卡节点目录下；`run.sh` 传入该归档目录绝对路径并用 `unshare --mount --propagation private` 启动，容量探针单独用 `bash capacity.sh <归档绝对路径>`。

#### R620 initialized-parent CUDA fork（2026-12-27）

原生 Runtime 探针在 fork 前完成分配、写入、读回和释放，读到 42。子进程 `cudaDeviceReset=3`（`cudaErrorInitializationError`），退出 77；父进程 waitpid 确认子退出 77，重新分配并读回 42，再传播 77。`r620-followup.h1FmCJ/{fork.cu,native-final.sh,fork-native-wait-status.log,exit-codes.tsv}` 保存显式退出状态；`bash native-final.sh <归档绝对路径>` 复现。驱动前置不成立，不执行该分支的两库子进程配额/迭代。精确候选已有 `post-r620-controls.MuYaNG/` 的 child-first、fork+exec 原生与 preload 四路退出 0；另有 `exact-cpu.WKy72E/` 的设备锁、vmem 并发及 Vulkan fork Release/ASan+UBSan 通过。

#### R620 原生能力复查与独立环境（2026-12-27）

- 两张卡各报告一个 locality domain；原生 `probe_locality_domain native` 的域 0 创建/映射成功并读回 73，查询结果 `-1` 表示默认域。正非零域返回 801、无句柄。该探针因成功验证限制而退出 0，统一矩阵仍退出 1。
- 限定 NVIDIA ICD 的 `vk-native-groups` 枚举成功，两个 RTX 3080 各成一个单成员组，`multi_member_groups=0`、退出 77。真实多成员提交仍缺设备。原始日志与命令见 `r620-followup.h1FmCJ/{locality-native-*.log,vulkan-native-nvidia.log,native-final.sh,commands.log,exit-codes.tsv}`。
- 当前可用集群没有远程 GPU server/consumer，也没有真实 CPU-only worker；现有 CDI/shim RPC 证据保持独立。现用双卡节点不用于强制 PID 回绕；未发现可用的隔离测试 VM。host PID 重用须额外证明相同 PID 的两个进程 starttime 不同后再核验归属。
- 三项共享缺陷继续独立记录：普通 launch 首次扩栈越限、device heap 首用越限各是隔离缺口；普通 async pool 复用/capture 则是误拒。以冻结 `main` 的 `main-pascal.FcpNaO/` 及候选 `run.heyMw8/pool-rounded.zP1RLS/` 原始红灯为准。

#### R620 kernel Graph cost 表实际扩容（2026-12-27）

纯 kernel 节点不受前述 alloc-node 上限约束。原生和候选的 CUDA Runtime standard/PTDS 构建均同时保留 3000 个 exec；候选另两行从校验后的同一库中只读观察 `g_graph_cost`，看到 8192 槽、3000 条记录，证明实际越过初始 4096 槽的扩容阈值。扩容后早期 exec 0 与新增 exec 2999 各同步执行 400 次，4096 个输出均为 73，销毁全部 exec，退出 0。原始源码、命令、日志、校验和在 `r620-graph-enable.npUS6d/{enable.cu,observe.cu,run.sh,observe.sh,cost-*.log,exit-codes.tsv,hash-check.log}`。

#### Vulkan 多成员组提交计费（2026-12-27）

`library/src/vulkan/layer.c` 的 `sm_attach_members` 按 Vulkan 成员顺序登记已附着的限流器；`vkQueueSubmit` 取 `VkDeviceGroupSubmitInfo` 中命令缓冲区 mask，缺省使用 member 0；`vkQueueSubmit2` / `vkQueueSubmit2KHR` 取命令缓冲区 mask，0 选全部成员。一次队列调用只给实际选中且已附着的成员各计费一次。单成员沿用原计价，无附着成员继续直通。提交只读已复制的 dispatch 记录及调用方参数，等待限流时不持有 registry 锁；不更改 API 参数、下层返回值和跨进程布局。

同一个 `test_vk_sm` mock 在 `2301d16f` 上 226 断言、16 失败、退出 1；修改后 Release 和 ASan+UBSan 均 226 断言、零失败、退出 0。覆盖成员 0/1、两者、未限额成员、缺省、批次去重和 KHR 别名。命令脚本 `vgpu-mask-mock.sh` 在 OpenCode 临时目录；WSL 原始证据 `/var/tmp/vgpu-vulkan-mask.9kDrMO/{*.build.log,*.log,*.exit,artifacts.sha256}`。R620 仅有单成员组，真实多成员组仍待具备原生能力的设备。

#### R620 数组后置准入（2026-12-27）

`probe_array_residency` 用 `-DTEST_DEVICE_ID=1` 编译。原生与精确候选 `2301d16f` 的 2D、3D API 和 8 层 mipmap 共六行退出 0。`129×16384` float 数组 payload 为 8,454,144 B，2D/3D 原生驻留 10,485,760 B，mipmap 12,582,912 B。候选在填充后的 10,002,432 B 余量下均返回 OOM 2、句柄为空、余量保持；释放填充后相同创建成功并可销毁。对应 `_cuArrayCreate` / `_cuArray3DCreate` → `array_create_finish`，以及 `cuMipmappedArrayCreate` 自身的后置复查。BC 的专项边界、驱动查询/回滚失败未由这六行覆盖。

证据 `/var/tmp/vgpu-final-node.KU4YJL/r620-api-followup.M6e7Jv/{nvml-run.sh,array-device1-*.log,commands.log,exit-codes.tsv,hash-check.log,idle.tsv}`；`nvml-run.sh <归档绝对路径>` 在私有 mount namespace 执行。

#### R620 NVML 会话受限可见性（2026-12-27）

精确候选 `2301d16f` 的 `library/src/nvml_hook.c:nvmlDeviceGetHandleByIndex_v2` 把会话可见索引映射到配置内目标。原生宿主索引 1 是第二张 RTX 3080，计数 2；显式会话仅放行这张卡，可见索引 0 读到同一 UUID、计数 1、配额 2,684,354,560 B，索引 1 返回 `NVML_ERROR_INVALID_ARGUMENT`（2）。登记当前 PID、在该卡分配 64 MiB 后，v1 和 v2 都读到 293,601,280 B，v2 reserved 为 0；释放回到 226,492,416 B。两行退出 0。先前 `nvml-visible-b` 仅设置 CUDA/manager 可见 env、未激活 NVML 会话门控，读到驱动的 10 GiB 并退出 1；保留为原生直通对照。尚未模拟宿主第 0 张卡在 NVML 句柄查询中返回权限错误。

证据同上目录：`nvml.c`、`nvml-run.sh`、`nvml-{native,session,visible}-b.log`、`exit-codes.tsv`。

#### R620 Graph 节点启停（2026-12-27）

精确候选 `2301d16f` 和原生的 Runtime standard/PTDS 各运行启用、禁用、重启用，每阶段同步启动 400 次并检查全部 4096 项输出；`GetEnabled` 返回 `1/0/1`，读回 `73/0/73`，四行退出 0。`cuGraphNodeSetEnabled` 直通驱动；`cuGraphLaunch` / `_ptsz` 在驱动调用前从 `g_graph_cost` 取实例化/更新时的成本，禁用节点不改变这一缓存。无 GPU 工作的禁用阶段，候选 standard/PTDS 分别耗时 0.206 s / 0.093 s，原生均约 0.002 s；启用阶段候选耗时波动较大，暂不以时间比设验收阈值。这组日志没有直接分离 token 等待和 GAP 等待，也未覆盖无效调用、clone 或 exec update；保留节点禁用计价作为独立问题。

证据 `r620-graph-enable.npUS6d/{enable.cu,run.sh,enable-*.log,commands.log,exit-codes.tsv,hash-check.log,idle.tsv}`。另一个 `graph-concurrent-r620.nYWPIo/` 对照候选 4/10、冻结 main 0/10；总脚本退出 0 并不代表逐行通过。`r620-tight-metrics.VPEQGu/` 也有 conditional、library、green 断言/指标不完整的行，两组均保留原始逐行状态，不替代已经校准的主矩阵和串行对照。

#### 导出追踪登记失败对照（2026-12-27）

在 `3da7e660` 的临时源码上为 `test_orphan_registry` 链接 `--wrap=realloc`，只在 `library/src/orphan.c:orphan_track` 首次增长元数据时返回 `ENOMEM`。观察未发布半条记录、未知对象导出保持原 fd、释放不留费用；重试登记后，释放产生 1 MiB 计费，关闭 fd 恢复零。以非特权用户跑完整 registry 夹具为 1302 断言、零失败、退出 0，包含 registry 不可访问及锁已被占用的共享登记降级场景。`cuMemCreate` 仅在限额下的 exportable allocation 调用此追踪，Vulkan 的对应入口为分配成功后的 `hooks_alloc.c`；普通分配不会进入这条路径。该桩不包含真 GPU 的导出/导入或双门控故障矩阵。

证据 WSL `/var/tmp/vgpu-orphan-fail.4eNGBY/{library/test/nogpu/test_orphan_registry.c,build.log,probe-unprivileged.log,probe-unprivileged.exit,artifacts.sha256}`；命令为 CMake Release 的 `test_orphan_registry` target，再用 `runuser -u nobody -- <build>/test_orphan_registry`。

#### 最终生产树 R620 主矩阵复跑（2026-12-27）

生产 SHA `3da7e660a0a98a99a25450dfdee4921e285f39ce`，预加载库 SHA256 `95f2a3ce3182e5fe903f2df47ecb9e26ac0c0ed1ed0626c88cca7aa1f3b33671`，冻结 main 库 `7c561dd2c55d3c5b16203ccffacbc5ba98ec2c7fc72bd28d88a1f60b05ad3d7d`；两份库重新校验通过。双 RTX 3080 / 620.73.04 / CUDA 13.4 主矩阵 **158 PASS、0 FAIL、0 SKIP**，与 `2301d16f` 原有逐项索引、顺序及判定一致。两份进程退出表 50+88 行均为 0，其余 PASS 为派生断言。总退出 **1**：两卡各仅报告一个 locality 域；域 0 创建及回读 73，正非零域返回 801/空句柄，共用的 positive-locality 能力要求仍未满足。首次尝试在创建日志根目录时失败，未运行测试；复跑前后无 CUDA compute 进程。

Vulkan 组 mask 同源 mock 226 断言：修复前 16 失败/退出 1，修复后 Release 与 ASan+UBSan 零失败。R620 构建的 Vulkan mocks Release 10/10，ASan+UBSan 9 PASS、1 个 dlsym 退出 77（sanitized 库不导出该符号）。主矩阵的正逆 CUDA 顺序、两个 Vulkan UUID、纯 Vulkan 与 CUDA/Vulkan 混合 SM 比较均通过。另做单成员显存读回：原生与关限额 3328 MiB；打开限额在 2816 MiB 后返回 `-2`；三路均读回 1024 字、释放后 NVML 增量归零、退出 0。真实多成员组仍待原生支持。

R620 原始归档 `/var/tmp/vgpu-final-node.KU4YJL/r620-3da7e660.nhbHH4/`：`source-sha.txt`、`source-archive.sha256`、`libraries.sha256`、`matrix-retry.sh`、`matrix-retry.commands.log`、`matrix.63dFnB/{matrix.log,rows/,exit-codes.tsv,idle.tsv,index-audit.log}`、`mock-exits.tsv`、`asan-exits.tsv`、`vulkan-readback/`。配对的冻结 main 和 `2301d16f` 原始索引仍在 `exact-2301d16f-after.h86ocj/`，此前三个串行补验继续单列。

#### PTDS legacy copy（2026-12-27）

R620 CUDA 13.4，原生以及 `3da7e660` 各退出 0。`cuMemcpy_ptds` 和 `cuMemcpyDtoD_v2_ptds` 各走直接链接、`dlsym`、四参 `cuGetProcAddress` 与五参 `cuGetProcAddress_v2` 四类入口；设置及读回显式用 `CU_STREAM_PER_THREAD`，每一条检查 1024 个值均为 73。候选日志确认两个 getproc ABI 均返回对应 hook，直接入口地址来自候选库。证据 `r620-copy-pool.wmdvWV/{copy.c,copy-*.log,elf.log,probe.sha256,hash-check.log,commands.log,exit-codes.tsv,idle.tsv}`。

#### 跨线程当前池切换与 mixed free（2026-12-27）

R620 原生/`3da7e660` × standard/PTSZ 四路退出 0。共享 context 上，一个线程切换当前池，另一个线程用 barrier 确认切换完成后提交分配；两池交替 8 次。每次 `cuDeviceGetMemPool` 及指针的 `CU_POINTER_ATTRIBUTE_MEMPOOL_HANDLE` 对应选中池，仅该池新增 32 MiB used，写入读回 73。前 7 次 async free 后 used 归零，保留 32 MiB backing；最后 async alloc / sync free 的 used 指标仍为 32 MiB，原生与候选一致，恢复原池并 trim 后两池 reserved 均为 0。另起普通分配，读回 73 后 async free 成功。此对照覆盖同步交接，切换与分配调用重叠时的归属以及紧额复用/捕获误拒仍待独立验证。

证据 `r620-pool-final.xwbzht/{switch.c,run.sh,switch-*.log,elf-*.log,probe.sha256,hash-check.log,commands.log,exit-codes.tsv,idle.tsv}`。前两版强制 mixed free 的 used 立即归零并重复使用该池，均被原生对照否决，保留在 `r620-copy-pool.wmdvWV/` 和 `r620-pool-calibrated.K8geen/`。原始 `test_alloc_pool_async` 两 ABI 的原生/预加载全为 77：原生跳过 UVA，预加载 A–E 断言通过但跳过未开 VMEMORY_NODE 的 teardown。

#### 已禁用 Graph kernel 的缓存计价（2026-12-27）

在 R620 `3da7e660` 上从已校验库的 ELF `g_graph_cost` 符号定位，以 exec 句柄只读观察缓存，运行期间不并发修改该 exec。standard/PTDS 两路中，节点按 `1/0/1` 启停，三阶段 4096 项读回 `73/0/73`，而缓存 token 始终为 **1,048,576**。每阶段传入未关联的 clone 节点执行 setter 均返回 1，随后原节点查询及执行符合预期；同形 clone 的 exec update 返回 0，成本维持原值。原生与候选共四行退出 0。前一版在 update 后直接用 clone 节点做 setter，原生与候选均返回 1；最终探针将该 update 移到启停检查之后。这是修复前的缓存对照；扣费诊断见下段，修复后的 update 与回放对照见「R620 Graph 禁用节点计费修复」。

证据 `r620-graph-tokens-final.dJv2uH/{tokens.cu,run.sh,tokens-*.log,probe.sha256,hash-check.log,commands.log,exit-codes.tsv,idle.tsv}`；早期 update 顺序的日志在 `r620-graph-tokens.BCZidF/`。

同源临时诊断库仅在 `rate_limiter` 的 CAS 成功后打印扣减量及计数前后值。两个 ABI 在启用、禁用、重启用各 400 次，每次实扣 1,048,576 token（每阶段 419,430,400），日志中前值减后值与扣减量一致，原生/诊断库四路退出 0。禁用阶段确有 token 扣减；此插桩不用于估计等待时长。证据 `r620-graph-rate-trace.d58Rdc/{library/src/cuda_hook.c,instrumented.sha256,debit-audit.log,tokens-*.log,exit-codes.tsv,idle.tsv}`。

#### BC1/BC7 mipmap 后置准入（2026-12-27）

R620 `4097×4096`、8 级、BC1/BC7、原生/`3da7e660` 在 ordinal 0 和 1 共八行退出 0。两格式的 base 估计为 8,396,800 / 16,793,600 B，原生实测驻留为 12,582,912 / 23,068,672 B。候选填充后的余量为 10,002,432 / 18,391,040 B，均在 base 与驻留之间；调用返回 OOM 2、空句柄，余量精确保持，释放 filler 后重试及清理恢复原值。OOM 指标分别落到实际设备 slot 0/1。

`3da7e660` 的 `test_driver_growth_limit` 在 Release 与 ASan+UBSan 各 1297 断言通过、退出 0；已有 array fixture 覆盖驱动直接返回错误、后置回滚恢复，以及回滚 destroy 失败时保留成功返回和活句柄。证据 `r620-bc-array.2bs0bE/`、`r620-bc-array-device1.cavdlT/` 的源码、运行命令、逐行日志/退出及哈希，和 `r620-3da7e660.nhbHH4/{cpu-build,asan-build}/driver-growth.{log,exit}`、`driver-growth.sha256`。

#### NVML 前序物理卡无权限（2026-12-27）

`3da7e660` 临时 NVML fixture：物理索引 0 返回 `NVML_ERROR_NO_PERMISSION`，索引 1 返回配置的 UUID。通过 `init_devices_mapping` 正常入口后两者都被枚举一次；会话数为 1，查询会话索引 0 只访问物理索引 1，索引 1 越界且输出句柄保持，123 MiB 用量归属正确。Release 8/8、退出 0；ASan+UBSan 8/8、退出 0，LSan 仅对 `read_version_from_proc` 报告的一次 240 B `getline` 泄漏使用具名抑制。初版直接调底层初始化，后续正常入口又初始化一次，导致请求计数断言失败；原始日志及未抑制的泄漏报告继续保留。证据 `r620-nvml-first-denied.ybdiYI/{reproduce.sh,retry.sh,final.sh,*.log,*.exit,*artifacts.sha256}`。该泄漏随后由独立提交 `b84425e5` 修复，未抑制的重试见审计后续。

#### BC1 mipmap 后置采样失败（2026-12-27）

`3da7e660` 临时增长 fixture：余量 10 MiB，新链增长 12 MiB。只在后置检查注入故障。健康对照与仅 graphics 列表失败（用量由 compute 返回）都 OOM 2、空句柄、回滚一次、恢复用量。compute 列表或获取设备句柄失败时得到成功及活句柄，真实用量 `LIMIT+2 MiB`，未触发回滚；夹具显式销毁后恢复。Release 与 ASan+UBSan 各 1325 断言、零失败，断言用于校验故障确实发生并且资源可清理；矩阵中的两个越限结果是 `3da7e660` 的产品缺陷；修复对照见审计后续。证据 `r620-array-query-fault.RSgkPp/{library/test/nogpu/test_driver_growth_limit.c,release.log,asan.log,*.exit,artifacts.sha256,source-check.log}`。

#### `84256775` 审计后续：dense mipmap、loader、PTDS 与池（2026-12-27）

- **Dense mipmap 后置采样（`8a6f39e1`）。** 不完整快照重试一次；即使快照仍不完整，有效的用量下界也可证明越限。用量仍不可验证且回滚成功时返回 `CUDA_ERROR_UNKNOWN`、清空句柄；若驱动拒绝回滚，保留原始成功返回和活句柄。驱动创建错误与无限额路径保持原语义。匹配的独立 fixture：`fb762424` 67 项/18 失败（未到达后置采样），`3da7e660` 和 `84256775` 各 69 项/11 失败，修复树 76 项/0 失败，退出码分别为 1/1/1/0。完整增长 fixture 在 `84256775` 为 1387 项/11 失败，修复树 Release、ASan/UBSan/未抑制 LSan 均为 1394 项/0 失败。证据（WSL）：`/var/tmp/vgpu-mipmap-compare.qnqywY/`、`/var/tmp/vgpu-admission.vH74fp/`。
- **R620 BC1/BC7。** 两个 ordinal × 两种格式：原生、`3da7e660` 和 `8a6f39e1` 各四行退出 0；冻结 `fb762424` 四行退出 3，紧额创建成功且留下活句柄。证据（R620）：`/var/tmp/vgpu-bc-8a6f39e1.D7NPnQ/`。
- **Loader（`b84425e5`）。** `read_version_from_proc` 独立释放 `getline` 缓冲区，保留解析及初始化。R620 首卡 `NVML_ERROR_NO_PERMISSION` fixture 的匹配重试显式取消 `LSAN_OPTIONS`：旧库报告 240 B 泄漏、退出 1；修复库仍解析 `620.73.04`、9 项断言通过、退出 0。证据（R620）：`/var/tmp/vgpu-getline.kMRdJ9/retry.*`。
- **精确 PTDS 入口。** 原生与 `3da7e660` 使用 `cuMemcpyAtoD_v2_ptds`、`cuMemcpyDtoA_v2_ptds`，覆盖直调、`dlsym` 及四参、五参 `cuGetProcAddress`。探针在两卡共 16 个进程行均退出 0；每行在另一阻塞流释放前读回 1024 字节的 73。证据（R620）：`/var/tmp/vgpu-ptds-array-copy.x93AHD/`。
- **`VMEMORY_NODE` 拆除。** `8a6f39e1` 通过独立的 standard 和 `--dual` 两行，退出 0；context 销毁、primary reset/release/detach、旧指针失效及最终账本清零均按各模式执行。私有挂载中的本地账本只用来测拆除，Pod 注入另验。证据（R620）：`/var/tmp/vgpu-vmem-teardown.oNg2YJ/`。
- **池切换重叠。** 128 轮标准原生/候选以及 PTSZ 原生分别实测 3/5/1 轮重叠，退出 0；PTSZ 候选读回、归属与 trim 断言通过，但测得 0 轮重叠、退出 1，尚未接受。证据（R620）：`/var/tmp/vgpu-pool-overlap.tWYvJ5/`。

#### R620 Graph 禁用节点计费修复（2026-12-27）

`4ba42c29` 在实例化及 update 维护 kernel 节点成本，成功的 `cuGraphNodeSetEnabled` 更新 exec 的缓存总量。回放不遍历图；零 token 时跳过限流及 GAP，但继续走 Graph 显存准入。update 保留实例化时的节点句柄；能与原图或 clone 对应的节点保留各自禁用状态及新成本。若多个节点不能可靠配对且仍有启用节点，保守地按新图全成本计价。已有逐节点 exec 参数 setter 的成本刷新边界见 `cuda_hook.c`。

R620 两个 ordinal × standard/PTSZ：旧 `3da7e660` 四行均在禁用后仍有 1,048,576 缓存 token、退出 6；修复库四行均退出 0。每行三段各 400 次回放，缓存成本 `1048576/0/1048576`，读回 `73/0/73`；无效 clone setter 返回 `CUDA_ERROR_INVALID_VALUE`、不改变状态，失败 update 保留禁用零成本，成功 clone update 后仍为零，原句柄重新启用后按新网格计 524,288 token、读回 `73/0`，destroy 后查不到对应缓存项。源、构建产物 SHA256、命令、日志、逐行退出见 R620 `/var/tmp/vgpu-r620-graph-final.gifNpt/`。同一源的 Release 与 WSL ASan/UBSan/未抑制 LSan 增长夹具各 1394 项、0 失败；干净导出的源码构建含 hook 一致性检查，R620 Vulkan mock 10/10。WSL 归档 `/var/tmp/vgpu-graph-clean.PmOQBA/`。

使用同一探针修正原生行的空 offset 环境变量后，两卡 × 两 ABI 原生四行均退出 0；首次未到达断言的退出 5 保留。池切换在同一最终生产库上以 2048 轮重试：standard 原生/预加载实测重叠 16/59 轮，PTSZ 原生/预加载 9/201 轮，四行全退出 0，读回 73、分配归属正确，两池均 trim 至零。证据 `/var/tmp/vgpu-r620-followup.jo3EL3/`。

最终生产库 `4ba42c291f56cc2485deaa170346e02060ebfc94`，R620 产物 SHA256 `dba22b949fdb57f20f1bbae2aa4f0b95ead7de55ad8f9cb38a2e310a88103e9b`。双卡正逆序矩阵 **158 PASS、0 FAIL、0 普通 SKIP**，138 个进程行全部退出 0；总退出 1 唯一原因是正非零 locality 缺原生能力。汇总、逐行命令和退出、物理卡以及归档校验见 `/var/tmp/vgpu-r620-graph-final.gifNpt/{matrix.log,matrix-exit.tsv,rows/,acceptance-index.tsv}`。R620 的 classic/DRA Pod 注入及隔离仍缺 kubelet/CRI（同目录 `prerequisites/r620-kubelet-cri.tsv`）；远程 CPU-only Pod 与真实 host PID 复用分别缺合适 worker 与隔离主机。原生 Vulkan 仍为两个单成员组。

同一源码的无 GPU sanitizer 套件 39/39；Vulkan mock 9 PASS、1 预期 SKIP（sanitized 库不导出 `dlsym`）；`/var/tmp/vgpu-graph-clean.PmOQBA/make-sanitize.log`。R620 的 hook 一致性、CUDA 13.4 布局、87 组版本化 ABI、导出及动态依赖检查通过（`abi-exports.log`），检查后重新校验库哈希与矩阵产物一致。

最终 Graph 插桩对照（两卡 × standard/PTSZ）四行退出 0。CAS 扣减次数为启用 400、禁用 **0**、重启用 400；第三段之后的新工作量追加一次 524,288 token 扣减。日志中第三段合计含该次额外回放，为 401 次、419,954,688 token。生产库的回放计时保留在 `*-fixed.log`，含 GPU 同步及限流等待；不作为独立 CPU 开销基准。两个线程各自使用独立的双 kernel graph/exec，clone update、启停和分段读回在原生与生产库、两卡及两 ABI 共八行退出 0。证据 `/var/tmp/vgpu-r620-graph-final.gifNpt/{trace/,concurrency/}`。

最终库单卡补测：分别只暴露两张卡之一，Graph admission standard/PTSZ、capture-running、runtime replay、Graph pool trim、async accounting standard/PTSZ、2D/3D array 共 18 个进程退出 0；需要双卡的子项由正逆序矩阵覆盖。独立 `VMEMORY_NODE` 拆除用最终库重跑 `test_alloc_pool_async{,_ptsz}` 普通及 `--dual`，四行退出 0 并报告 PASS。证据 `/var/tmp/vgpu-r620-single-final.3JH7Pq/`、`/var/tmp/vgpu-r620-vmem-final.F0H4T9/`。

#### R620 紧额 CUDA JIT 复验与外部前置（2026-12-27）

最终 Release `134cdd1a3550272cd285f0c13b1cb439b58612b421f6c440b5a402eae0eae538`、冻结 main 和原生驱动各执行 7 行：空闲目标余量 4/20/64 MiB、同卡增长（目标余量 20/32 MiB）、同卡释放（目标余量 4 MiB）及异卡增长（目标余量 20 MiB）。21 行探针均退出 0；19 次成功加载均 `read_status=0`、读回 73，Release 的空闲 4 MiB 和同卡增长 20 MiB 两行按预期返回 OOM（2）与空句柄。卸载后 NVML 余量恢复。peer 实际增长或释放 16 MiB；工作线程收到加载开始信号后等待约 0.5 秒，三方的 `peer-before`/`peer-after` 时间戳均落在 `load` 返回时间减去加载耗时确定的区间内，并在返回前完成。加载约 5.5–6.2 秒，与原生对照同量级，未发现候选独有的准入等待或整段 JIT 停顿。归档及产物 SHA256：`/var/tmp/vgpu-r620-c07d386d.m7QvVM/jit-tight-final.I9Im6A/`。

用 `probe_locality_domain native` 按 UUID 隔离复跑两张 RTX 3080。两行均退出 0：`domains=1`，域 0 原生分配 128 MiB 成功，指针报告默认域 `-1`、读回 73；非零域 1 返回 `801`，无句柄。新归档及 SHA256：`/var/tmp/vgpu-r620-c07d386d.m7QvVM/topology-native.wuuZg4/`。旧两条退出 2 是漏传 `native` 触发的参数错误，不是硬件结果。旧归档 `/var/tmp/vgpu-r620-c07d386d.m7QvVM/topology-current.1p7Aca/` 的原生 Vulkan 结果仍有效：NVIDIA ICD 枚举两个单成员组，`multi_member_groups=0`，探针退出 77，归档哈希校验通过。真正多 locality domain 和多成员 Vulkan 提交均等待原生能力。

Classic 同卡 SM 已通过真实 Pod 工作负载对照。复用 `graph-classic` 的 webhook、`vgpu-scheduler` 和 extender，4 个 Pod 分配同一节点与 UUID `GPU-b2956256-4bc1-195b-5b68-eb11cacd6042`：limited 为 `cores=10,memory=3072`，unlimited 为 `cores=0,memory=3072`。两类均自然注入 `NVIDIA_VISIBLE_DEVICES=void` 并确认 GPU 工作进程映射 `134cdd1a…`；10% 行有 `CUDA_CORE_LIMIT_0=10`。每类先单跑，再由同一启动信号放行两个并发 Pod，六对 4 秒窗口各重叠约 3.9–4.0 秒。24 个 GPU 回读与各窗预期值一致，四个容器均成功退出 0。归档逐窗吞吐、退出码、分配、注入和哈希后删除 Pod。

单跑中位数：10% 为 707、无限额为 7514 kernels/s；并发为 158 和 7150 kernels/s。并发 10% 的逐窗跨度为 63–828 kernels/s，表明同卡竞争下仍有节流且持续产生有效读回，不能把 10% 视作最低吞吐保证。证据 `/var/tmp/vgpu-r620-c07d386d.m7QvVM/sm-classic-workloads.PsmWhQ/`；旧调度合同归档 `sm-classic-final.WxBUdH/`，本次首次启动因旧诊断挂载遮住注入文件而在 CUDA 初始化前退出，证据 `sm-classic-workloads.FCQUAN/` 和 `classic-injection-restore.589z7Q/`。持续 NVML 失样下故障卡接近不限额仍按冻结 main 与候选共有的降级行为跟踪（见 `sm_delta_validation.md`），本轮健康采样的 Classic 对照不核销失样持续守额。

CPU-only worker 的 Kubernetes 前置已通过：隔离 guest 输出 `GPU_ABSENT_PASS`，以 `containerd://2.3.8-k3s1` 注册 `vgpu-cpu-acceptance`，节点 Ready、无 NVIDIA PCI 设备和本地 `nvidia.com/*` allocatable；该节点的普通 smoke Pod 检查无 `/dev/nvidiactl`，输出 `CPU_WORKER_POD_PASS` 并退出 0。首次 Pod 因 flannel 尚未写出 `/run/flannel/subnet.env` 失败，网络初始化后重跑成功。归档 `/var/tmp/vgpu-r620-c07d386d.m7QvVM/cpu-worker.PJEZRj/` 只覆盖 worker 前置；远程 GPU 自然注入、CUDA 读回、配额及会话回收需另有端到端证据。

#### 远程 GPU 发布制品核对（2026-12-27）

`deploy/classic-remote/` 和 `deploy/dra-remote/` 默认引用同一对 lupine `v2.2.2-cuda-13.3.1` 制品。R620 的 containerd 内容存储中，`linux/amd64` client manifest 为 `sha256:95d98b73fded2e74e3988954d857a9e3427eed18e183531e69b5e8aff0c405db`，server 为 `sha256:17ad8da42c5fb0202c105f51d7e527467dbadcc0e11d5baee0ba7d6d0072394a`。对 manifest 和所指向的 config 分别重算 SHA256；两者均为 CUDA `13.3.1`，lupine 源码修订同为 `0ff5a41a7003f90dc2710d70f26abc317749cc7a`。client 目标平台拉取退出 0；读取 server manifest 和 config 只核对镜像身份，不证明所有 layer 已拉取或已可启动。

从 `c07d386d` 归档构建的 `remote-agent`、`device-plugin`、`device-monitor`、`kubelet-plugin`、`device-scheduler`、`device-webhook` 在 R620 节点按构建端清单校验 SHA256，六项均通过。节点的精确 Release 库重新计算为 `134cdd1a3550272cd285f0c13b1cb439b58612b421f6c440b5a402eae0eae538`，ELF 符号版本要求至 `GLIBC_2.38`；server config 的构建底座为 Rocky Linux 8，仍须在容器内验证动态加载和实际进程映射。镜像 config、校验清单及拉取日志见 `/var/tmp/vgpu-r620-c07d386d.m7QvVM/remote-k8s-preflight.oGYxG4/`。

#### 默认 lupine 服务端镜像的加载边界（2026-12-27）

从上述 server manifest 的已校验 layer 提取 `lupine_driver_server`、Rocky 8.10 release 文件、glibc 2.28 加载器和 libc。服务端可执行文件 SHA256 为 `1fd26def995ef1b40688d0cd4173ad47d384b09e7df829619c612e52dec6cd51`。用镜像自身的加载器及 libc 对精确 Release 解析依赖，明确报告缺少 `GLIBC_2.33`、`GLIBC_2.34`、`GLIBC_2.38`；此加载器的 `--list` 虽退出 0，诊断已表明依赖不满足。这一结果证明默认镜像的 ABI 不适配该 R620 精确库，发生在 CUDA 或 Kubernetes 注入前。归档 `remote-k8s-preflight.oGYxG4/provider-layer-preflight.dXb8GI/` 包含 layer 与提取文件校验和及加载器输出。用同一文件在 Ubuntu 24.04 运行的 Kubernetes 试验按实验部署单独记录。

server 的常规 `linux/amd64` 重试退出 `124`，仅余 `sha256:744b4585033e33073763cb0e180cb508e7e4f1bb28b849f519dc2350f6e911ac` layer 未提交。按 manifest 的大小与 SHA256 验证从原 registry 取得的 layer 后导入内容缓存，同 tag 再拉取及解包退出 `0`。完整 Rocky OCI 镜像内复现上述三条 glibc 诊断；Ubuntu 24.04 容器内，glibc 2.39 可解析相同服务端二进制与精确库，`dlopen` 成功取到 provider 符号。归档同上，见 `server.retry.exit`、`server-layer-recovery.sha256.log`、`server.cache-retry.exit`、`provider-full-image.*/provider-vendor-image.log` 和 `provider-layer-preflight.dXb8GI/ubuntu-container-abi.log`。这项容器加载对照不包含 CUDA RPC。

Rocky 8.10/glibc 2.28 同源码重建 `c07d386d` Release，SHA256 `d4e91a28b3d50cbc5480a4f58aee67a61d1de33d1d0adc5d5ea471d479b9063b`。它不要求 `GLIBC_2.38`，但 `DT_NEEDED` 没有 `libdl.so.2`；对一个自身未链接 libdl 的空程序用 `LD_PRELOAD` 和 `LD_BIND_NOW=1` 加载，报 `undefined symbol: dlopen`，退出 `127`。`de15cc5a` 为生产目标增加 `${CMAKE_DL_LIBS}`，同 Rocky 8 工具链重建得 `73dc03664e12702b08f6f85551db109643ba53d9ea74bd5e40403513e01780d5`，出现 `NEEDED libdl.so.2`，同夹具退出 `0`。默认 lupine Rocky 镜像中的服务端自身链接 libdl；注入节点同一驱动文件后，上述两份 Rocky 重建均在服务端进程 maps 中可见、进程监听 14833，检查均退出 `0`。该结果只覆盖父进程加载，原 Ubuntu 构建 `134cdd1a…` 仍不兼容 Rocky，默认镜像的会话与 CUDA 远程路径须独立验收。归档 `rocky-build/` 和 `remote-k8s-preflight.oGYxG4/provider-full-image.JDGAK8/`。

链接修复在 Ubuntu/glibc 2.39 上通过 `make -C library test-nogpu test-vulkan WITH_CUDA_TOOLS=OFF CMAKE_EXTRA_ARGS=-DVGPU_RUN_HOOK_CHECKS=OFF`：40 个无 GPU 用例和 10 个模拟 Vulkan loader 用例全部通过。日志见 `rocky-build/ubuntu-make-tests.log`，复现入口见 `repro/r620-nogpu-fixed.sh`。

DRA Ubuntu 实验 `remote-k8s.XX0yOT/`：Claim 已分配 `vgpu-0`，关联 Pod UID 与 `reservedFor` 一致；Pod 在无 NVIDIA 设备的 CPU worker 上自然注入并映射指定 shim。CUDA 同步读回 73；1 GiB 配额下，持有 64 MiB 后再申请返回 2、输出指针仍为 0、输出仍为 73、余量保持；释放后重试成功并读回 91。客户端 UUID 与 NVML 记录的服务端会话进程所在卡一致。该进程同时映射 `/lab-provider/libvgpu-control.so` 和节点旧库，故批次在精确库哈希断言退出 1，不能把正向结果归因于单一制品。缺配额拒绝及会话目录回收未执行；保留 `first-error.log`、`provider-child.maps`、`provider-child.sha256`、`server-active-gpu.csv` 及工作负载日志。

Classic 默认 Rocky 首轮 `remote-k8s.3D6hGe/`：事件确认节点使用缓存的默认 Rocky 服务端镜像。GPU 服务端 DaemonSet 在 150 秒 rollout 窗口内未就绪，未提交消费 Pod。此轮证明了镜像进入容器创建阶段；CUDA RPC 和会话子进程装载验证仍待单库轮次。

DRA Ubuntu 单库轮次 `remote-k8s.BJ9VBx/`：Claim 分配 `vgpu-0`，其 `reservedFor` 与消费 Pod UID 一致；对应 ResourceSlice 的属性键为 `accessMode`，值为 `remote`。无本地 GPU 的 CPU worker 自然注入 shim；服务端 NVML PID 366146 位于该会话的 `pids.config`，且只映射 `/etc/vgpu-manager/driver/libvgpu-control.so.v1.0.0`，实载 SHA256 为 `134cdd1a3550272cd285f0c13b1cb439b58612b421f6c440b5a402eae0eae538`。1 GiB 配额下同步读回 73，紧额返回 OOM `2`，指针保持为零、输出保持 73；释放后同步读回 91，余量恢复至 845152256 字节。缺配额新连接返回 `cuInit=46`，服务端日志确认原因。Pod 退出 `0`；删除 Pod 和 Claim 后记录 `SESSION_RECLAIMED`。夹具最后汇总 `cat` 退出 `1`；清理删除了实验节点及命名空间、还原节点标签，但本地 Classic 插件的 90 秒恢复窗口超时。此轮的 CUDA RPC 证据属于 Ubuntu 精确库，不用于核销默认 Rocky 或最终 Release。

同轮清理前的 `components.final` 后来记录 GPU 服务端及 Classic server/consumer 插件分别为 `3/3`、`1/1`、`1/1`。这是超过原 rollout 窗口后的状态。单库复测沿用默认镜像，并给出 420 秒的夹具观测窗口。

Classic 默认 Rocky 单库轮次 `remote-k8s.raCzhp/` 已取得远程 CUDA 功能证据：服务端会话子进程只映射标准安装路径的库，实载 SHA256 `73dc03664e12702b08f6f85551db109643ba53d9ea74bd5e40403513e01780d5`。读回 73，紧额返回 2、指针为零、输出仍为 73；释放后读回 91、余量恢复至 845152256 字节。缺配额返回 46，删除 Pod 后记录 `SESSION_RECLAIMED`。此制品来自 `de15cc5a` 链接修复的 Rocky 构建，最终生产提交仍需复验。

NVML 失样候选的 Linux Go 回归：`pkg/device/manager`、`pkg/config/watcher` 和 `pkg/metrics/collector` 均通过 `go build`、`go vet` 和 `go test -v`。新用例 `TestWatcherSampleFailureExpiresOnlyAffectedCard` 覆盖查询失败使该卡时间戳归零、邻卡缓存保持、`NOT_FOUND` 与成功查询恢复推进时间戳；保留 `rocky-build/linux-watcher-go-verify.log`。该用例验证共享缓存写入与指标侧兼容，CUDA/Vulkan 逐窗限流另由真机对照验证。

前一失样候选 `sm-compare.WeeI5d/` 对两个 CUDA ordinal 顺序各执行不限额、10% 限额、持续失样、失样后恢复四种模式，冻结 main 和候选共 16 条，退出码全为 0，逐窗同步读回及 UUID 与物理槽校验通过。持续失样末两窗，故障卡在冻结 main 达不限额对照的 84.6%–100.8%，前一候选为 9.1%–9.6%；候选邻卡仍为正常限额对照的 100.9%–102.8%。故障解除后，候选末窗达到正常限额对照的 104.1%–107.2%。这些比例只适用于该负载、故障夹具和前一制品；`sm-compare.l961Zg/` 另测更新候选。

普通 launch 基线 `launch-stack.vC3Gq9/` 使用 `c07d386d` 的 R620 精确库。标准和 PTSZ × EAGER 和 LAZY 的四条紧额测试均退出 1：非法动态共享内存返回原生错误 1，栈、余量和输出保持；合法 launch 仍成功，栈从 1024 增至 65536、余量降至 0、读回 1–128。四条原生对照及四条无 filler 的配额对照均退出 0。这是旧库的失败基线，不能核销修复。

候选 `launch-stack.CabCbk/` 使用 SHA256 `4efda0d6932ad54a2965482733f61ce05f63af16c58896673bd91a72a95ab224`。标准、Ex 和显式异 context stream 的紧额首发均返回 OOM `2`，栈维持 1024、余量维持 418947072，输出仍为零；但释放 filler 后仍受 3 GiB 上限约束，重试未成功。Graph 紧额实例化同样提前 OOM，释放后重试仍失败。同机原生 cooperative launch 对超量动态共享内存返回 `CUDA_ERROR_COOPERATIVE_LAUNCH_TOO_LARGE`（720），不是该夹具原先统一期望的 1。该批次只证明相应的首次拒绝和原生错误，完整红绿复测改用可容纳扩栈的 9 GiB 上限并保留 400 MiB 紧额窗口。

R620 CUDA 头文件与库的 `CUlaunchConfig` 对照结果一致：结构大小 56 字节，`hStream`、`attrs`、`numAttrs` 偏移分别为 32、40、48。隔离构建分别启用 launch 和 NVML 改动，两个 `make test-nogpu test-vulkan` 均通过；launch 的并发 setter 和失败回滚用例在 `test_driver_growth_limit` 组实际执行。见 `rocky-build/ubuntu-launch-isolated.log` 和 `rocky-build/ubuntu-nvml-isolated.log`。

9 GiB 基线 `launch-stack.8Bl5lG/` 使用 `c07d386d` 精确库 `134cdd1a…`，40 条通过中包含 4 条 Graph 紧额用例；16 条普通 launch 紧额用例退出 1。逐行区分这个结果与 3 GiB 的成功越限反例：9 GiB 基线的合法首发已经返回 OOM `2`，输出为零且栈保持 1024，但显存余量改变。标准 EAGER 例从 418947072 变为 586719232 字节，释放后重试读回 1–128。原生非法动态共享内存错误仍为 cooperative `720`、其他已测入口 `1`。每个批次使用 `artifacts.sha256` 中对应的两个探针二进制，不能用其中一个批次的二进制哈希代替另一批次；旧 runner 被 SIGTERM 终止的 `143` 单列为中断。

#### 第 5 项发布合并依据（2026-12-27）

目标分支 `integration/library-main-acceptance`。冻结 main 为 `fb762424981929ff46da63c62b970ff5e66a103e`，与 `origin` 上的 main 和集成合并点 `fadff095` 的第一亲本一致。下表生产基线为 `c07d386dfb96e4ba73449d7ff3bb98b4a3ef806a`，后续登记 `test_device_config_env` 不改变该 Release。`de15cc5a` 的生产链接修复及 Rocky 重建按上面的独立证据验收；下表历史矩阵未在重建库上重跑。以下结果以实际入口及制品范围为准。

| 专项及入口 | 结果与归档 |
| --- | --- |
| R620 双卡正逆序独占矩阵 | 精确 Release，158 PASS、0 FAIL、1 INCOMPLETE；88/88 和 50/50 个进程退出 0。总入口退出 1 来自非零 locality。汇总、退出表及命令在 `/var/tmp/vgpu-r620-release-fe5e8108.apkD6L/`。 |
| R620 本地 Classic：webhook、`vgpu-scheduler`、extender | 精确 Release；同卡配额、释放重试和账本回收见 `/var/tmp/vgpu-classic-quota.otu04x/` 与 `classic-cleanup.zRYBgQ/`；10%/不限额单跑和并发四 Pod 均退出 0，24 窗读回通过，见 `sm-classic-workloads.PsmWhQ/`。 |
| R620 本地 DRA：ResourceClaim、CDI、Prepare/Unprepare | 精确 Release；两个同卡异额 claim 和 slot 0 对照的三 Pod 均通过 mixed Graph 紧额拒绝、哨兵和余量不变、释放重试；删除后回收见 `/var/tmp/vgpu-dra-quota.lZxAN1/` 与 `/var/tmp/vgpu-dra-slot0-final.zR2oH1/`。 |
| 紧额 JIT 探针与四框架 smoke | JIT 三方 21 行均退出 0，19 行成功读回 `73`、两行预期 OOM，见 `jit-tight-final.I9Im6A/`。框架 8 行均退出 0，设备回读 `16777216`；R620 精确 Release 仅 CuPy，另三框架为 GTX 1050 Ti 同生产源码重建，见 `framework-smoke.JSzgJR/` 与 `/var/tmp/vgpu-c07d386d-pascal-frameworks.2e3B7g/`。 |
| 原生硬件能力探针 | `probe_locality_domain native` 的两张卡各 `domains=1`，域 0 回读 `73`，域 1 返回 `801` 且无句柄；真实非零域放置需要原生多 locality domain。NVIDIA ICD 枚举为两个单成员组（退出 `77`），组内多成员提交需要原生多成员组。见 `topology-native.wuuZg4/` 与 `topology-current.1p7Aca/`。 |

表中相对归档名位于 `/var/tmp/vgpu-r620-c07d386d.m7QvVM/`。冻结 main 与候选仍有四项共有缺口：普通首发隐式扩栈在紧额下仍提交；首次使用 device malloc heap 仍可能越限；默认 async pool 的 idle 复用和 capture 分配误拒；持续 NVML SM 失样时故障卡会降级至接近不限额。前三项同机三方对照见 Pascal 节点 `/var/tmp/vgpu-pascal-release-fe5e8108.Rl2oCN/`，SM 失样对照见 `sm-compare.odElrC/` 与 `sm_delta_validation.md`。这些已知行为不计为通过，也无证据表明是相对冻结 main 的新增回归。

隔离 host PID 复用已完成真实 guest 验收：在同一 guest PID namespace 中两次取得 PID `29000`，`/proc/<pid>/stat` 的 starttime 分别为 `35913` 和 `35929`。旧进程退出并回绕同一 PID 后，库的 vmem 账本保留新进程对应槽位和 `641728512` 字节；新进程退出后再次回收为零。夹具输出 `PID_LEDGER_EXIT=0`，证据 `/var/tmp/vgpu-r620-c07d386d.m7QvVM/pid-ledger-vm.ySbJr9/`。guest 使用 TCG 启动较慢，但没有改变该进程身份复用结论。

四框架按生产源码 `c07d386d` 分两套环境完成 GPU smoke。CuPy 13.6.0 CUDA 12.1 变体在 R620 使用精确 Release `134cdd1a…`，原生和预加载均退出 0、读回 `16777216`，预加载进程确认映射该库。归档 `/var/tmp/vgpu-r620-c07d386d.m7QvVM/framework-smoke.JSzgJR/`，产物哈希已校验。

PyTorch 2.5.1+cu124、TensorFlow 2.21.0、MXNet 1.9.1 复用 GTX 1050 Ti 上已有的依赖，以 `c07d386dfb96e4ba73449d7ff3bb98b4a3ef806a` 的 Git 归档在 580.196.07 / CUDA 12.9 环境重建 Release 库，SHA256 `351f7a98137588ecc6afc58e4a716d393d410787f16617313b1178e0cba8d57e`。三框架各自的原生和预加载共六行均退出 0，设备 ordinal 0、UUID `GPU-49aa2e6a-33f3-99dd-e08b-ea4beb0e0d28`，同步主机读回均为 `16777216`；原生行无 vGPU 库映射，预加载行确认映射上述重建文件。退出表、库与源码归档哈希、设备身份及日志哈希在 `/var/tmp/vgpu-c07d386d-pascal-frameworks.2e3B7g/`。这六行核销同生产源码的框架 smoke；R620 精确 `134cdd1a…` 上仍只有 CuPy 的框架结果，此前另三个框架的安装或下载超时保留为环境记录。


#### 最终本地 GPU 合并候选（2026-12-27）

本轮发布验收覆盖本地 GPU 和本地 Kubernetes Classic/DRA；CPU-only
远程 GPU 不在本轮验收范围。之前的 Rocky Classic `remote-k8s.raCzhp/`
已记录整轮退出 0、缺配额拒绝和会话回收，使用的是更早的 `de15cc5a`
Rocky 制品。DRA Ubuntu 单库证据及默认 Rocky DRA 未完成状态仍保留。

生产源码 `9debe3f6ee80a1ae7f3ebe8f9526c9e61803716c`，R620 Release
库 SHA256 `3522d01b3ca5e010b1f92d294619bc567b2520391aba31eaffc931fec935f8d0`。
冻结 main 为 `fb762424981929ff46da63c62b970ff5e66a103e`。归档
`/var/tmp/vgpu-r620-c07d386d.m7QvVM/final-release.W8gdl9/` 包含源码与
产物清单、静态检查、显存探针逐进程日志及退出码。

- 隐式栈增长。保留原生参数错误，在目标 stream 的 context 中进行额度
  检查。已够用的栈不持 context-limit 锁穿过提交。捕获门在调用 native
  launch 前释放；若并发 capture 已开始，以 capture 安全为先，在日志中
  记录无法立即恢复的栈。拒绝后的栈回滚若失败，返回恢复错误并保留日志；
  该分支不调用 native launch。带 attributes 的 Ex、无法读取函数属性、
  已有 capture 等条件沿用驱动路径。
- 真机用 9 GiB 配额、6144 MiB 紧额窗口区分物理和虚拟显存。两个 ABI ×
  EAGER/LAZY × 常规/Ex/cooperative/异 context stream 共 16 个逐项对照。
  旧库 `c07d386d` 成功提交且栈增长，探针 16 个退出 1；精确 Release
  16 个退出 0，紧额返回 2，保持原栈、输出及余量，释放填充后回读 1–128。
  400 MiB 批次的原生物理 OOM 不能替代这组红绿。详见
  `stack-old/exits.tsv`、`stack-fixed/exits.tsv` 及对应逐行日志。
- NVML 查询错误与有效零、无新样本分开处理。共享桶在错误时保留最近
  补给，冷启动补给只偿还欠额；Go watcher 仅使失败槽的采样时间戳
  过期，保持现有共享内存布局。最新故障注入构建正逆序 CUDA 16/16，
  CUDA/Vulkan 短错、冷启动、持续错补充 12/12。CUDA 故障卡末窗为
  不限额的 9.4%–12.7%，冻结 main 为 98.3%–100.4%；健康卡为正常
  限额对照的 96.3%–102.3%，恢复末窗为 94.7%–102.8%。Vulkan
  持续提交，故障时忙碌率仍会偏离设定值。故障证据使用诊断制品，见
  `sm-compare.l961Zg/` 及 `sm-compare.eoIked/`。

- R620 单卡 Release 运行 40 项，39 通过、0 失败、1 跳过。跳过项
  为初始化后 CUDA fork，严格入口因此返回 1。无 GPU Release 和
  ASan/UBSan 各通过 40 项，模拟 Vulkan 分别为 10 通过与 9 通过、
  1 跳过。sanitized 库按构建约定不导出 `dlsym`。CUDA 13.4 布局、
  87 个版本化 ABI 家族、hook 一致性、会话路径、导出和依赖检查通过。
  Go 设备管理、采样配置和指标收集包通过 build、vet 和 test。

- R620 双卡正逆序为 158 PASS、0 FAIL、0 普通 SKIP、1 INCOMPLETE。
  88 条主矩阵与 50 条补充的进程退出码均为 0。冻结 main 上已有的
  126 项通过记录均能逐项匹配本次通过记录。统一入口返回 1，唯一原因
  是两张 RTX 3080 只支持 locality domain 0，原生非零域请求返回 801。
  Vulkan 单成员组与 CUDA/Vulkan 混合提交均验证。实测拓扑未提供多成员
  Vulkan device group。Classic/DRA 真 Pod 和四框架证据对应此前的
  `c07d386d` 源码及相应制品，本轮重新验证范围为运行库。
- 同一源码的 R620 GPU ASan/UBSan 定向套件 7/7、退出 0，覆盖两版
  Graph 与 async ledger、VMM accounting、Graph pool trim 与 capture。
  诊断库 SHA256
  `9ae17e058667df02cd20bddcf733ac9bd4f0fa9c14b4c360fadf4b220a170d19`。
  GPU runner 按约定关闭驱动退出时的 LSan，配套无 GPU 测试使用其构建默认值。
- 尚存已知边界为默认 async pool 复用/capture 误拒、device malloc heap
  首用增长，以及持续采样异常时 Vulkan 的忙碌率偏差。非零 locality、
  多成员 Vulkan 组和初始化后 CUDA fork 另需匹配的硬件或驱动。


#### CUDA launch capture 锁顺序复验（2026-12-27）

扩栈后的显存复查可能进入 Graph 池 trim，再获取 capture 门的读锁。
候选修复将显存复查移出该门，保留 context-limit 锁直至驱动提交返回，
避免另一个线程在准备与提交之间降低栈限制。额度拒绝后若驱动无法恢复
旧栈，记录恢复错误并返回 OOM，kernel 不提交。若 capture 已同时开始，
保留 capture 并记录回滚受阻，实测常规紧额路径能恢复原栈。

同一桩在 70902d26 复现恢复返回码和并发降栈断言失败，并由 5 秒看门狗
终止 capture 宣告用例（退出 142）。599707f1 的增长桩 1472 个断言
全过，Release 无 GPU 40/40，Vulkan mock 10/10。R620 的精确 Release
库 SHA256 为
`4605bced1065475a949f3afb8deeba696ca22573e79a59ec1b944db27a5a7217`。
同夹具旧库紧额 16 条预期失败，修复 16 条通过。另有 48 条原生和两库
宽额对照通过。每行循环 1000 次提交，16 个配对的修复库减旧库耗时
中位数为 +0.19 µs/次。计时区间为主机端的 1000 次提交，批尾同步在计时区间外。归档 `final-release.1GTWqL/`。

精确库 R620 单卡 Release 39 通过、0 失败、1 跳过（已初始化父进程的
CUDA fork）。双卡正逆序 158 通过、0 失败；138 个执行进程均退出 0。
两张卡各只有一个 locality domain，非零域为原生能力阻塞。GPU
ASan/UBSan 7/7；无 GPU ASan/UBSan 40/40，Vulkan mock 9 通过、1 项
按构建合同跳过。R620 上 CuPy 原生与预加载 GPU 校验通过；PyTorch、
TensorFlow、MXNet 在 GTX 1050 Ti 上按同一源码重建，原生与预加载
共六行全部读回 16777216。R620 的三个独立虚拟环境未安装对应模块，
其导入失败的六行另存。

Go watcher → C 联测使用真实 watcher 写入函数和共享格式，通过 Go 夹具
向物理槽 1 注入采样错误，槽 0 连续更新。精确 C 库在 CUDA 可见顺序正向和
逆向均只对槽 1 记录 watcher_expired 和 nvml_fallback，两卡读回通过。
日志、Go 夹具源码和制品清单见 `watcher-bridge.OkHALD/`（首次汇总器
用 awk 内置名作变量，退出 2。改正后的两行整轮退出均为 0）。

纯 Vulkan 原生、正常采样、冷启动失样和持续失样四行均读回 256 个
校验值，已核验限流指标和故障注入命中。正常与持续失样的探针忙碌率
分别为 33.3% 和 33.5%，原生为 91.9%，25% 配置在该探针上仍有偏差。
故障诊断库从同一份生产源码仅叠加 NVML 查询故障注入，输入制品与
对应补丁哈希一并归档。日志 `vk-readback.ZAsloM/`。

同一制品的本地 Classic/DRA 部署复跑未闭环。首次均在 DaemonSet
rollout 窗口超时，runc 曾报告递归绑定 cgroup 的 ENOSPC。延长部署
窗口后控制面能够创建验收 Pod，Classic holder 和 DRA small 仍未在
各自等待窗口进入 Ready。当前分支的 Pod 预算、隔离和释放证据仍引用
较早的 c07d386d 实测。此次重新验证的范围为运行库、采样桥接、Vulkan
读回及四框架。CPU-only 远程 GPU 维持本轮范围外。

回收前从已就绪的 DRA large Pod 单独验证自然注入。库哈希为
4605bced1065475a949f3afb8deeba696ca22573e79a59ec1b944db27a5a7217，
稀疏槽 1 的 CUDA UUID、3 GiB 额度匹配，混合 Graph 紧额拒绝、释放
重试读回 73、销毁与 trim 归零均通过。该单 Pod 结果不包含同卡跨
claim 安全隔离或 Pod 删除回收。见 `dra-large-partial-check.log`。

### 普通 launch 扩栈拒绝后的延迟恢复

扩栈后的显存检查在 capture 门外执行。若另一线程已成功开始 capture，
紧额度拒绝仍返回 OOM，但 stack setter 无法在这时恢复旧栈。库在尝试
扩栈前预留进程内 context 记录。未完成恢复时，受影响 context 的普通
launch 继续拒绝，其他 context 可照常执行。capture 结束后的重试在原有
设备限额 mutex 下恢复旧栈，再按常规增长路径检查预算。显式降低到原
上限或更低仍可执行，后续 launch 确认已恢复后清理记录。销毁 context、
回收 primary context 和 fork 子进程初始化也会清除对应状态。

`test_driver_growth_limit` 让另一线程在 Graph pool 检查期间成功打开
capture，分别验证首次 OOM、打开期间重试、同卡不同 context、结束后
紧额重试和释放填充后的成功提交。同一测试用旧源码得到 2 个预期失败，
两次紧额重试都进入驱动。修复后 Release 和 ASan/UBSan 各通过 1,528 个断言。

前述 R620 真机证据属于此次追加修复前的生产源码；本次交错由驱动桩
定向验证。本地 Classic/DRA 的精确制品双 Pod 复跑已由发布范围决策豁免，
前文保留各制品对应的部署证据。

### 待恢复栈与显式流 capture

CUDA 550 上，对正在 capture 的显式流调用 `cuStreamGetCtx` 会使
capture 失效。进程中存在待恢复栈时，普通 kernel launch 通过
capture 门保护状态与归属查询，避免并发的 capture 开始插入两次查询之间。
对于 capture 中的显式流，使用 capture 开始前记录的流 context。
若已知流 context 尚有待恢复栈，则返回 OOM，恢复留给 capture 结束后的重试。
capture 启动期间，普通显式流也可能暂时无法安全查询归属。无归属记录时，
调用线程的 current context 无法确定流归属。只要还有待恢复记录，
该次 launch 保守返回 OOM，调用方可在流归属可确认时重试。
归属已知且没有待恢复栈的流继续交给驱动。

`test_driver_growth_limit` 注入 CUDA 550 的查询失败与 capture 失效行为。
显式流归属和 current context 分别在两个 context 间组合，覆盖普通及
PTSZ 入口。旧源码 10 个断言失败（8 个 launch、2 个结束 capture）。
修复后，待恢复 context 返回 OOM 且无驱动提交，另一 context 正常捕获，
两次结束均返回原 graph。默认流、紧额复查与释放后的重试也保留。
Release 和 ASan/UBSan 各通过 1,593 个断言及 40 项无 GPU 测试。
Vulkan mock 在 Release 通过 10 项，ASan/UBSan 通过 9 项，
`test_vk_dlsym` 按构建约定跳过。

另外将 capture 线程暂停在驱动 begin 内，验证此时通过另一个 context
提交普通显式流的情况。上一版的普通和 PTSZ 入口均提交成功，
修复后均返回 OOM 且无提交，暂停的 capture 可以正常完成。
结束后，普通流紧额重试仍拒绝，释放填充后重试成功。
同一夹具在上一版复现 4 个失败，修复版 Release 和 ASan/UBSan
均通过 1,611 个断言。
这些交错由驱动桩验证，R620 实测归档对应本节追加修复之前的源码。

### Rocky Linux 8 测试链接验证

在 glibc 2.28 的 Rocky Linux 8 容器中，原 CMake 配置构建 `test_driver_growth_limit`
时出现 pthread 和 dl 符号未定义。把该目标加入 GPU-less 测试的公共链接列表后，
Release 链接命令含 `-pthread` 和 `-ldl`，单独运行该目标通过 1,611 项断言。
同一容器使用 Python 3.12 执行 `make -C library test-nogpu test-vulkan WITH_CUDA_TOOLS=OFF`，
40 项无 GPU 测试和 10 项 Vulkan mock 测试全部通过。


### Release 分配冒烟测试的边界覆盖（2026-12-28）

在 WSL Ubuntu 24.04 以 GCC 编译实际的 test_alloc.c，用 CUDA/NVML 桩记录请求和释放。基线 c81192c8 的 -O2 -DNDEBUG 构建执行 0 笔边界请求、10 笔超大请求，仍打印边界用例成功并退出 0。修订版的 Release、Debug 和 ASan/UBSan 构建各通过以下五组对照。

| 场景 | 边界请求 | 超大请求 | 释放调用 | 退出码 |
|---|---:|---:|---:|---:|
| 所有分配成功 | 90，逐笔核对大小和顺序 | 10 | 100 | 0 |
| 第二笔边界请求返回 OOM | 2 | 0 | 1 | 2 |
| 超大请求中五笔返回预期 OOM | 90 | 10 | 95 | 0 |
| 第三笔超大请求返回参数错误 | 90 | 3 | 92 | 1 |
| 超大块释放返回错误 | 90 | 10 | 100 | 1 |

失败的子测试不打印成功。桩拒绝未分配或重复释放的指针，修订版未触发该检查。此处验证的是 Release 测试控制流和错误传播。GPU 配额行为沿用独立的真机测试。
## 显式 device malloc heap 的 64 字节对照

2026-12-28，探针基线为 `eea1ffb8`。GTX 1050 Ti，驱动 580.196.07，CUDA 12.9，使用历史归档的预加载库（SHA256 `0776240f170413a494457795f7ccbe7b618a6a984c3efa32bd80e361a9607afc`）。运行脚本和逐项日志在 `/var/tmp/vgpu-heap-validation.4LyCnf/`。每条用例使用新进程，EAGER 和 LAZY 各四条。

两种加载模式下，heap 从默认 8 MiB 调到 512 MiB，回读等于请求值，setter 前后均为 48 MiB。加载和取函数后为 56 MiB。原生和 512 MiB 预加载的 `used64` 在 launch 返回后首个 NVML 样本均为 570 MiB，随后同步及卸载后相同。预加载的 `unused` 一直保持 56 MiB。全部读回 73，销毁 context 后均归零。原生 `within`、预加载未使用 `within` 和预加载使用 `over` 均退出 0；预加载使用 `within` 均退出 1。首个 launch 后样本无法区分驱动提交时分配和 kernel 执行时分配。

同一 GPU、驱动和归档库继续跑三组，每组 EAGER/LAZY 各四条。普通提交开启同值 setter，Graph 分别开启和关闭同值 setter。沿用上述脚本，设置 `VGPU_PROBE_HEAP_SAME_LIMIT=1` 和/或 `VGPU_PROBE_HEAP_GRAPH=1`。三组原始日志依次在 `/var/tmp/vgpu-heap-signal.RC8DGR/`、`/var/tmp/vgpu-heap-graph.MvvHMH/`、`/var/tmp/vgpu-heap-graph-control.Owtkba/`。每组读回和退出码均与上述对照一致。

普通提交的 `used64` 在 launch 前同值 setter 返回 `CUDA_SUCCESS`，launch 返回后和同步后返回 `CUDA_ERROR_INVALID_VALUE`。Graph 的 `used64` 在结束 capture 后为 56 MiB，同值 setter 成功；`cuGraphInstantiateWithFlags` 返回后已达到 570 MiB，同值 setter 开始返回 `CUDA_ERROR_INVALID_VALUE`。随后 upload 和 launch 的样本均保持 570 MiB。关闭同值 setter 后仍在实例化阶段增长。两条路径的 `unused` 均维持 56 MiB，同值 setter 持续成功。

显式预留需要覆盖首次可能驻留的 Graph 实例化入口。此夹具的首次可见增量为 514 MiB，高于 heap limit 本身的 512 MiB，也高于从默认值计算的 504 MiB 增量。现有样本只给出整个进程的差值，无法把额外 2 MiB 单独归因于 heap，也无法确定跨尺寸或驱动的上界。同值 setter 的结果仍需与同一配额视图的采样时序和多 context 归属分开验证。

### 多尺寸和双 context 对照

同一 GTX 1050 Ti、580.196.07、CUDA 12.9 和上述归档库，空闲物理显存 4024 MiB。每条运行使用新进程。80 条尺寸对照覆盖 EAGER/LAZY、普通提交/Graph、使用/未使用。首次驻留采样点为直接 launch 返回后，或 Graph instantiate 返回后。十种输入的 NVML 增量在两种加载方式和两条提交路径上一致。未使用分支均为零。

| 请求字节数 | 生效 MiB | 首次驻留增量 MiB |
| --- | ---: | ---: |
| 不调用初始 setter | 8 | 10 |
| 1048577 | 4 | 6 |
| 8388608 | 8 | 10 |
| 8388609 | 8.0625 | 10 |
| 33554432 | 32 | 34 |
| 67108865 | 64.0625 | 66 |
| 134217728 | 128 | 130 |
| 268435457 | 256.0625 | 258 |
| 536870912 | 512 | 514 |
| 1073741824 | 1024 | 1026 |

本矩阵的经验包络为生效尺寸加 2 MiB。默认 heap 在首次使用前也没有驻留，因此从 8 MiB baseline 只计显式增量，会低于此设备实测的完整 backing 增长。样本不能确定驱动舍入或额外开销的通用上界。

16 条双 context 对照覆盖 EAGER/LAZY、普通提交/Graph、使用/未使用、原生/1536 MiB 预加载。创建 peer 并分配 64 MiB 后，PID 实占增加 110 MiB，目标的同值 setter 仍成功。目标使用 512 MiB heap 后，目标返回 `CUDA_ERROR_INVALID_VALUE`，peer 仍返回成功。销毁 peer 使 PID 实占下降 110 MiB，目标的返回码不变。紧接首次驻留操作的 NVML 查询已见目标增加 514 MiB，随后的 `cuMemGetInfo` 余量也减少 514 MiB。未使用分支两项都没有变化。该对照把普通分配的 PID 增长与目标 context 状态区分开，但两个读取是顺序调用，未验证并发场景下的原子交接。

首轮日志和脚本在 `/var/tmp/vgpu-heap-size-peer.bHJEZw/`。新增断言验证首次驻留增量与余量变化、peer 增长时目标仍可设置、peer 销毁后目标状态保持，复跑日志在 `/var/tmp/vgpu-heap-assertions.vO56PY/`。

新增断言后 96 条全部通过；另复跑 8 条紧额基线。512 MiB 预加载的 `used64 within` 在 EAGER/LAZY 均退出 1，反向的 `used64 over`、未使用与原生对照均退出 0。日志在 `/var/tmp/vgpu-heap-old-red.fY2F7d/`。尚无生产候选库可执行新绿。候选必须在 setter 拒绝时保持原 limit 和余量，释放 filler 后允许在同一 context 重试，并在直接 launch 和 Graph instantiate 的首次实占已纳入配额时冲销对应预留。

### 同额双进程的首次驻留交接

同一 GPU、驱动、CUDA 和归档库，物理可用 4024 MiB，共用 1536 MiB 私有配置，未启用超卖。使用 `check_device_malloc_heap_shared.py`，一个进程停留在未使用 heap 的 context 中，通过 `cuMemGetInfo` 观察同一额度，另一个按 setter 前、setter 后、首次可驻留操作前后四个检查点暂停。每个检查点都断言两个进程读到相同余量、观察进程的 NVML 实占不变。还断言目标退出后恢复到第二个进程加入前的余量。

EAGER/LAZY × 普通提交/Graph × 使用/未使用共 8 条旧库基线通过。setter 的预留变化为 0，使用分支在普通 launch 或 `cuGraphInstantiateWithFlags` 后的 514 MiB 实占增长在两份余量中均只体现一次；未使用分支没有对应增长。日志和脚本位于 `/var/tmp/vgpu-heap-shared.gn5mtd/`。

同额双进程再跑 48 条使用分支，覆盖两种加载模式和两条路径。请求值为 1048577、8388608、8388609、33554432、67108865 字节，以及 127、128、129、511、512、513、1024 MiB。全部位于驱动回读加 2 MiB 的经验上界内。将上界改为回读加 1 MiB，512 MiB 用例退出 1，报告首次增长 538968064 字节超过 537919488 字节。将预期 setter 预留改为 538968064 字节，旧库也退出 1，因为实际为 0。日志和脚本位于 `/var/tmp/vgpu-heap-shared-sizes.6uEqc2/`。

未来候选的同一夹具要求首次使用前的余量持续包含预留，首次驻留时的净扣减等于实占增长减去已消费的预留，未使用时预留持续到目标退出。现有旧库没有预留，当前只验证观测路径和旧红。两个进程交错读取稳定检查点，尚未覆盖从驱动返回到共享状态发布之间的并发准入，也未覆盖实际 NVML 失样。此结果支持同机、非超卖、两种已测路径的预算假设，不能直接推广到其他驱动或 Graph 入口。

### 首次驻留边界的交错显存申请

仍用同一 GTX 1050 Ti、580.196.07、CUDA 12.9、1536 MiB 共享额度和归档预加载库。调用双进程控制器并传入 `--reservation-bytes 0 --interleave-backing-bytes 538968064`。EAGER/LAZY × 普通 launch/Graph instantiate 各重复三次，共 12 例通过。日志与运行脚本在 `/var/tmp/vgpu-heap-interleave.tbrR02/`。

控制器让目标停在首次可能驻留的调用前，观察进程申请预期驻留后余量加 32 MiB，旧库允许并释放。目标随后停在调用返回处，Graph 路径此时尚未 upload，观察进程重试同一尺寸，断言返回 `CUDA_ERROR_OUT_OF_MEMORY`。将申请尺寸降到预期驻留后余量减 32 MiB，断言成功。每次操作还检查观察进程实占和余量恢复。实测驻留增量 514 MiB，两个路径的放行、拒绝和恢复一致。

候选库的预留参数应让大请求在首次驻留前也得到拒绝，驻留后的大请求仍须拒绝，小请求须获准。这里暂停在公开 API 返回后，不能截获候选库内部的结算窗口。候选需要专用的同步点，在驱动返回后、预留冲销发布前控制另一进程开始准入，再验证其实际看到的是完整旧预算或完整新预算。如果准入受锁阻塞，测试应在提交状态后等请求返回。

### 独立测试候选与退账窗口

实验分支在归档库上叠加 `heap_handoff_candidate.c`。它使用独立文件锁和单条预留，固定该卡 512 MiB 请求对应的 514 MiB 首次增长。驱动操作返回且归档库余量已反映增长时，候选仍持锁，且共享记录尚保留预留。观察进程的分配先用非阻塞锁尝试确认竞争，再等待锁。控制器在收到竞争标记后验证尚无结果，然后允许目标发布冲销。双方验证首次驻留净扣减、释放后的余量以及最终恢复。这个锁和预留记录独立于生产共享账本。

同一 GTX 1050 Ti、580.196.07、CUDA 12.9、1536 MiB 私有共享额度下，EAGER/LAZY × 普通 launch/Graph instantiate × 大/小排队申请共 8 条通过。候选在使用前拒绝大请求；暂停窗口内两种请求均实际竞争锁且不返回；发布后大请求 OOM、小请求成功。目标从预留到驻留的配额余量净变化为 0，退出后余量恢复。Graph 的检查点始终在 upload 前。

另用新建的 768 MiB 配置做同夹具旧红新绿。320 MiB filler 持有时，归档库在 EAGER/LAZY、普通/Graph 的四条用例都让 setter 成功，断言在提交 kernel 前即失败。四条候选用例均在 setter 返回 OOM，limit、实占和余量保持；释放 filler 后在同一 context 设定成功，执行并读回 73，未越限。日志和脚本在 `/var/tmp/vgpu-heap-candidate-accept.WFp6vq/`。一次复跑发现旧配置被复用，随后清除夹具私有配置，在切换配额后重新验证。

测试候选证明锁内发布对参与此锁的两个夹具进程可行。锁目前跨驱动调用和采样，若直接移植会串行化其他进程的显存准入，也需要复核与 capture、Graph 和 context 锁的顺序。严格的生产预算仍需要在真实共享账本中覆盖全部准入和余量消费者、 context 生命周期、失样和并发归属，并验证支持范围内的 backing 上界。

### Context 销毁和首次驻留失样

同一设备和归档库复跑 1536 MiB 共享额度下的 8 条排队对照、768 MiB 的 4 条旧红与 4 条候选新绿，均符合预期。新增 8 条生命周期对照，覆盖 EAGER/LAZY × 普通/Graph × 未使用/首次驻留采样失效。运行脚本和日志在 `/var/tmp/vgpu-heap-lifecycle.H9XfJf/`。

未使用分支持有预留直到目标 context 销毁成功。样本失效通过测试 interposer 跳过驱动返回后的采样来注入；此时底层归档库的 NVML 视图仍能看到驻留，控制器断言预留没有被提前冲销，且原本在确认驻留后能够容纳的小请求此时仍被拒绝。在目标进程尚未退出、但 context 已成功销毁的检查点，观察进程断言余量完全恢复。保留预留能防止把尚未证明已纳入配额的增长提前退账，但当另一份采样已经包含真实 backing 时，会暂时双扣。当前失样夹具只验证了清理恢复。

生产接入核对：`load_limited_memory_view` 能取得内部的 `MEMORY_SAMPLE_INCOMPLETE`，常规 `cuMemGetInfo` 以 `verify=0` 使用它，调用方无法从返回的余量判断样本是否完整。已有 NVML 和 Vulkan 消费者直接取各自视图，其中 Vulkan 分配的设备锁失败目前允许继续。测试 interposer 用的独立锁不能约束这些调用方。真实接入需要让参与同一额度的消费者在交接期间统一等待，明确处理锁失败与样本失效，并用完整样本和可靠归属确认冲销。通过此检查前不将测试候选的 PID 差值和锁协议移入生产。

### 共享预算采样与恢复复查

后续改动让 CUDA 常规显存准入及余量、NVML 限额视图和 Vulkan 显存准入及 budget 视图使用同一设备锁等待与完整性采样。丢失一次进程枚举时重新采样一次，完整结果替换此前的部分结果。属于配额域的未知用量也会使样本不完整。锁失败或重试后仍不完整时，常规 CUDA/Vulkan 分配拒绝，CUDA/NVML 余量为零，Vulkan 的报告维持扩展要求的非零下限。无 GPU 断言覆盖锁失败时不继续准入、NVML/CUDA 失样和恢复视图，以及 Vulkan 分配和 report 行为。旧的原生采样接口仍可用于既有诊断和未迁移调用者。

GTX 1050 Ti 节点从工作树构建实际库，使用 CUDA 12.9 做针对性构建时关闭整套 hook 检查，因为已有 subset 布局检查在此 Toolkit 上报告四项结构大小差异。共享预算库叠加独立 heap 测试 interposer 后，1536 MiB 额度内 8 条排队用例通过，768 MiB 紧额度中单用共享预算库的 4 条旧行为断言报红，叠加 interposer 的对应 4 条为绿。构建和桩日志在 `/var/tmp/vgpu-shared-budget.zasPjh/`，交错及紧额度日志在 `/var/tmp/vgpu-budget-real.ys7Rvd/`。

首次驻留采样失效由 interposer 注入。普通 launch 和 Graph instantiate 在 EAGER/LAZY 下各跑一条：恢复前大、小申请均拒绝；目标请求重试后，观察方的余量增加恰好 514 MiB，大申请仍拒绝、小申请成功；第二次重试余量不变。四条都通过，日志在 `/var/tmp/vgpu-budget-recovery.Fwu41S/`。该验证使用已知单归属夹具，尚未把 heap 预留或冲销写进生产共享账本。

514 MiB 是此设备上观察到的 `597688320 - 58720256 = 538968064` 字节 PID 增量。可用相同方式动态量出隔离场景中已经发生的增长，并用完整样本复查。它不能在首次驻留前给出承诺需要的上界，也不能在其他分配和释放同时发生时独立识别目标 context 的贡献。测试不能证明额外 2 MiB 在其他驱动上普遍成立，预算计算继续区分驱动回读、已知支持范围的上界、实际观测。

### 进程增量无法归因到 CUDA context

GTX 1050 Ti、580.196.07、CUDA 12.9，使用原生驱动和构建自共享预算改动的 1536 MiB 非超卖预加载库（SHA256 `8b2785cca78dd0656d5be8040c9c103ad451c975dbbfe015e65e940dcacf2ae3`）。目标普通 launch 或 Graph instantiate 返回后，采样之前切换到同 PID 的 peer context，由 peer 分配或释放普通显存。Graph 的切换发生在 upload 前。该交错刻意固定顺序，只改变两次观测间的显存活动。

EAGER/LAZY × 普通/Graph × 原生/预加载 × peer 分配/释放 × 目标使用/未使用，32 条 64 MiB 干扰对照通过。目标使用时，PID 增量和配额余量减少为 578 或 450 MiB；未使用时为 64 或 −64 MiB。再跑 16 条匹配大小的对照：

| 目标行为 | Peer 操作 | PID 增量及配额余量减少 | 目标同值 setter |
| --- | --- | ---: | --- |
| 未触发 backing | 分配 514 MiB | 514 MiB | `CUDA_SUCCESS` |
| 触发 backing | 释放 514 MiB | 0 MiB | `CUDA_ERROR_INVALID_VALUE` |

两条提交路径都检查了目标和 peer 的返回码以及 CUDA 读回。日志和脚本在 `/var/tmp/vgpu-heap-ownership-match.2CtAnQ/`。同值 setter 在该驱动上仍可区分所查询 context 的状态，NVML 与配额视图则无法区分相互抵消的变化。两项同时观测也不能从单个净增量推出目标 backing 的字节数。生产预留冲销必须依赖可归因的驻留观测，或者明确限定能隔离其他显存变化的采样区间。

同机再补 152 条原生尺寸边界用例，使用 LAZY 和普通 launch/Graph instantiate。取 19 个奇数 MiB 尺寸（5–1023 MiB），各测 `−1`、`0`、`+1`、`+65535` 字节偏移。最大首次驻留增量比驱动生效值高 1 MiB；此前覆盖偶数尺寸和默认配置的矩阵仍有 2 MiB 的实测值。日志在 `/var/tmp/vgpu-heap-budget-borders.NASNp5/`。生效值加 2 MiB 仍覆盖本平台已采到的矩阵，作为夹具约束；离散测试不能把包络扩展为任意驱动、任意 heap 尺寸或多 context 下的生产上界。

### 隔离采样窗口和 context 级事件

仍用 GTX 1050 Ti、580.196.07、CUDA 12.9。将 peer 普通分配或释放安排在目标采样窗口之后。窗口起点为普通 `cuLaunchKernel` 前或 capture 结束、`cuGraphInstantiateWithFlags(flags=0)` 前。退出对应调用后检查 NVML PID 样本和 `cuMemGetInfo`，最多轮询 250 ms。切换到有不同 `cuCtxGetId` 的 peer 再读余量，确认它看到同一份预算，并验证两边的同值 setter 结果。然后才执行 peer 的分配或释放并复查合成增量。

48 条对照全部在第一次窗口采样达到预期：覆盖 EAGER/LAZY、原生及 1536 MiB 非超卖预加载、普通/Graph、使用/未使用、64 MiB 干扰与 514 MiB 匹配反例。窗口内使用分支的 PID 增量和 quota 余量减少均为 514 MiB，未使用均为零；两个 context 读到相同余量。日志在 `/var/tmp/vgpu-heap-context-window.BQ6Pk3/`。窗口由探针控制顺序获得，生产预算锁只能约束接入它的调用，不能据此证明驱动内部或其他没有拿锁的路径也静止。

使用节点上已有的 CUPTI 12 库和配套头文件，以 `MEMORY2` 记录测试 context ID 与内存操作。LAZY × 普通/Graph × 原生/1536 MiB × 使用/未使用共 8 条通过，未报告丢失记录。普通 64 MiB 分配和释放有活动记录，但从首次操作到同步及销毁都没有报告能够解释 514 MiB backing 的内存事件。日志在 `/var/tmp/vgpu-heap-cupti.PUQBzY/`。此结果只约束该平台的 CUPTI 活动种类，不能把 context ID 或 CUPTI 当成生产冲销依据。

目前能确认的范围是该驱动及设备、显式生效 512 MiB、上述两种入口和探针预先保证无其他显存变化的阶段。其他尺寸的经验包络仍只有 PID 级数据。没有覆盖 Runtime、其他 Graph 实例化入口或其他驱动的 context 归属和冲销。因此真实 heap 账本与生产旧红新绿没有推进。

### 生产共享设备锁的隔离边界

源码核对：有限额的普通 CUDA `cuMemAlloc` 和 Vulkan `vkAllocateMemory` 设备本地新分配在共享设备锁内准入并调用驱动。CUDA async 分配也在准入和提交时持锁，但该锁本身不等待已提交的 stream 工作完成。CUDA/NVML/Vulkan 的限额视图在读取时等同一把锁。CUDA `cuMemFree` 走驱动释放并清理本地记录，Vulkan `vkFreeMemory` 调用下一层释放，它们都没有按共享设备锁包围释放。context 销毁也直接调用驱动；context 创建、部分 module 加载和 limit 上调使用 driver-growth 事后复查，设备锁没有覆盖相应的驱动调用。这些路径不能仅凭已有共享设备锁视为已隔离。除下述 CUDA 普通分配和释放，其余为源码核对。

同一 GTX 1050 Ti、580.196.07、CUDA 12.9、1536 MiB 非超卖私有额度，使用真实构建的共享预算库（SHA256 `8b2785cca78dd0656d5be8040c9c103ad451c975dbbfe015e65e940dcacf2ae3`）。目标首次可能驻留操作返回后，主线程在生产库使用的 `/tmp/.vgpu_lock/vgpu_0.lock` 上持有同一 OFD 写锁。另一线程进入同 PID 的 peer context，并通过管道确认准备开始分配或释放。主线程在持锁期间用原始 NVML 进程样本观测实际占用，释放锁后检查线程结果与占用变化。Graph 仍在 upload 前执行检查。

16 条对照覆盖 EAGER/LAZY、普通 launch/Graph instantiate、使用/未使用、peer alloc/free。8 条 `cuMemAlloc` 在 200 ms 持锁窗口都没有返回，PID 实占未变化；解锁后分配成功，实占才增加。8 条 `cuMemFree` 在锁仍持有时已完成，PID 实占当时已下降。日志在 `/var/tmp/vgpu-heap-real-lock.4thFPa/`。

另跑 4 条匹配大小的使用分支。peer 在持锁期间释放 514 MiB，四条都把目标首次驻留的 514 MiB 增量抵消为零，PID 净增量与配额余量净变化均为零，目标同值 setter 仍确认了状态变化。日志在 `/var/tmp/vgpu-heap-real-lock-matched.RLV36v/`。生产锁阻塞分配的事实不足以建立隔离采样窗口；直接将同 PID 实占差值用作退账会漏掉真实 backing。当前没有接入真实 heap 账本，也没有该账本的新一轮交错、失样或旧红新绿结果。

### 同步普通释放的最小测试候选

在同一设备、驱动、toolkit 和 1536 MiB 共享额度下，用独立 interposer 包装 `cuMemFree_v2`。它等待生产设备锁文件上的同一个 OFD 锁，然后沿正常 vGPU 释放路径调用驱动，保留其返回值。该代码只用于测试，锁文件由私有单卡夹具注入。采样线程在普通 launch 或 Graph instantiate 返回后持锁，再让同 PID 的 peer 线程请求等量释放。

EAGER/LAZY × 普通 launch/Graph instantiate 各三种，共 12 条通过，日志在 `/var/tmp/vgpu-heap-free-lock.t4zYOm/`。四条旧行为对照在锁内释放 514 MiB，与目标增长抵消。四条候选对照在 200 ms 持锁阶段未返回，PID 实占保持首次驻留后的 1184890880 字节；解锁后在有界等待内完成，降为 645922816 字节。另四条在加载候选时直接销毁 peer context，仍于锁内完成，PID 实占下降 560 MiB（含 peer context 自身）。所有用例都有有效释放或销毁、无效指针返回原生 `CUDA_ERROR_INVALID_VALUE` 的检查，目标读回 73，未越额。

另在真实 vGPU Vulkan 层已生效（device-local heap 报告 1536 MiB）的单卡夹具中，分配 64 MiB 后持有同一设备锁，直接调用 `vkFreeMemory`。返回后仍持锁时，原始 NVML graphics PID 实占已从 71503872 字节恢复到基线 4395008 字节。Vulkan loader 1.3.275，设备 API 1.4.312，脚本在 `/var/tmp/vgpu-heap-vulkan-free.2016gM/`。

普通 free 候选在该窗口能保留目标 backing 的准确样本，解除等待后释放语义正常。它没有拦截销毁或 Vulkan 释放，且只在公开首次调用返回之后持锁，不证明可以把同一锁嵌套到现有 Graph hook 的驱动调用外。只改普通 free 仍不足以建立生产隔离窗口。未接入共享 heap 账本，未启动该账本的失样及旧红新绿。

### 扩展释放同步候选与 Graph 再入锁

同一 GTX 1050 Ti、580.196.07、CUDA 12.9、1536 MiB 私有额度。CUDA 的独立测试 interposer 为 `cuMemFree_v2` 及显式启用的 `cuCtxDestroy_v2` 复用真实 OFD 锁，再进入现有释放或销毁实现。16 条对照覆盖 EAGER/LAZY、普通 launch/Graph instantiate、普通释放/context 销毁、未加锁/候选加锁。未加锁的 8 条在持锁期结束前完成；候选 8 条在 200 ms 观察窗均等待，解锁后在有界时间内回收，普通释放回收 514 MiB，context 销毁回收 560 MiB。目标的驻留样本在候选持锁窗口不被抵消，最终均读回 73 且未越限。普通错误指针和空 context 仍返回 `CUDA_ERROR_INVALID_VALUE`。日志 `/var/tmp/vgpu-heap-sync-release.xYZlgW/`。销毁候选只针对单卡普通 context，未验证跨卡非当前 context、primary release/reset 或错误回滚。

Vulkan 用 `VGPU_TEST_HEAP_VULKAN_FREE_LOCK` 单独编译真实隐式层。只在该测试构建中，对单成员设备的非空句柄，在已有查找释放函数之后、导出账目更新和实际释放之前取得设备锁。原库与候选分别测 64 和 514 MiB。原库在锁内完成释放，候选在锁内保持全部实占、解锁后降回基线；持锁调用空句柄均立即返回。候选库 SHA256 `00c066c2d928f431777da266c7b8a918106b34e0a8f341a204e04d68da2dc20c`。四条日志在 `/var/tmp/vgpu-release-vk-validate.5qAce8/`。不涉及设备组或导入、导出内存。

在同目录做反向锁顺序检查，主线程额外打开同一锁文件持有 OFD 写锁，再调用实际 vGPU hook。普通 `cuLaunchKernel` 在此夹具约 0.159 ms 返回成功；`cuGraphInstantiateWithFlags(flags=0)` 在 `graph_stack_begin` 再次尝试拿同设备锁，日志显示锁超时，约 10.002 s 后仍返回成功。这说明不能用第二份外层 OFD 锁包住现有 Graph 入口。要扩展采样区间需在已有锁拥有者内采样并发布，或明确传递同一个已持锁 token。三个释放点在调用返回之后的测试窗口已经可隔离，但完整的生产驻留事务还缺这段锁顺序整合，因此没有接真实 heap 账本。

### 复用实际锁 token 的测试发布窗口

单独构建 `VGPU_TEST_HEAP_TOKEN` 版本，在实际 `cuGraphInstantiateWithFlags(flags=0)` hook 的 `graph_stack_begin` 和 `graph_stack_finish` 之间，用 `check.lock` 包住驱动调用、前后完整样本和夹具记录发布。普通 `cuLaunchKernel` 在 stack 准备之后取得设备锁，驱动调用后在 token 释放前发布。两者都直接读取已有的共享预算样本，不调用会再次获取锁的公开余量入口。默认构建不包含该夹具。

GTX 1050 Ti、580.196.07、CUDA 12.9、1536 MiB 非超卖配置，测试库 SHA256 `0755ca1d66e28df702498f884819ce3dd88bcc5c3f76d35da2548d058df76b2a`。EAGER/LAZY × 普通/Graph × 两次重复共 8 条通过。每次以 514 MiB 夹具预留开始，锁内完整样本确认真实驻留增加 514 MiB；回调在发布前触发同 PID peer 的等量 `cuMemFree`。它在 200 ms 的断言窗口无返回，实占保持 1184890880 字节。发布将夹具文件置零，正常解锁后 peer 释放使实占降为 645922816 字节。无再入超时，目标均读回 73。脚本和日志在 `/var/tmp/vgpu-heap-real-token.SWmMAm/`。

该结果验证了采样与发布的具体锁位置，并覆盖测试 interposer 中串行化的 peer 普通释放。夹具记录没有写入真实 heap 账本或参与准入；真实接入仍需确定驱动适用范围、首次驻留上界及 context 归属，并覆盖未参与该窗口的活动。生产账本的双进程交错、失样恢复和旧红新绿未在本轮执行。

### 启用实际共享账本的窄范围实验

`VGPU_EXPERIMENTAL_HEAP_LEDGER` 编译和同名环境开关共同启用。共享记录和真实设备锁同目录，按配额域及物理设备槽位区分。每个设备只允许一个未冲销的预留，以 PID 与 driver context ID 确认属主。GTX 1050 Ti、580.196.07、CUDA 12.9 测试配置下，限额开启且未超卖，显式上调到 512 MiB 时占 514 MiB。应用保持一个进程一个 CUDA context、相同 UID 和共享锁目录。首次驻留走普通默认流 `cuLaunchKernel` 或 `cuGraphInstantiateWithFlags(flags=0)`，其前后没有进程内其他显存变化。

设备锁覆盖账本转换。共享预算入口把已预留量计入余量与准入。首次可能驻留时，记录先进入待确认状态；取得完整样本、确认当前 context 同值 setter 的状态变化并核对属主 PID 实占增量后，在同一 token 内冲销 514 MiB。样本不完整或不相符时，待确认状态使该额度暂不可用于新分配，而不是放行或报告双扣后的差额。正常 `cuCtxSynchronize` 后可用完整样本重试；重复重试不再增加余量。普通 context 销毁成功后删除其未冲销记录。选择的 514 MiB 仅为该已测请求和环境的实验预算。

实验库 SHA256 `d0637bc36adb6adfa3774dee5df39f231bbbf5b0a9f92334366e27eca1fed01b`。仅预加载实际修改后的库，不叠加旧测试 interposer。1536 MiB 双进程同额下 16 条通过，涵盖 8 条在发布前排队、4 条失样恢复、4 条预留未消费即销毁。发布后大请求正确拒绝、小请求成功，余量只扣一次；失样时余量为零并拒绝两种申请，同 context 重试后恢复到实占对应值，第二次重试不变。未使用预留在目标进程仍存活、context 销毁后即恢复。

768 MiB 加 320 MiB filler 的四组合旧红新绿通过。旧库在过额设定时返回成功，候选返回 OOM 且保持原值、实占、余量。释放 filler 后同 context 重试成功，普通/Graph 读回 73，未越限。驻留后同值 setter 保留原生 `CUDA_ERROR_INVALID_VALUE`。EAGER/LAZY 均覆盖。脚本和日志 `/var/tmp/vgpu-heap-ledger.iBdE8S/`（最终运行 `final-check.sh`）。

这不是默认支持范围。其他驱动和显式大尺寸、同 PID 多 context 并行、CUDA/Vulkan 混合活动、跨 UID 或 namespace、异常退出遗留、primary reset、未覆盖入口和文件 I/O 故障均未验证。尤其未确认当其他未被锁约束的操作也改变同一 PID 实占时，可以用采样差值冲销。生产部署前须建立适用范围内的归属和恢复合同，不能只凭实验开关扩大范围。

### 多 context、异常退出及跨进程 CUDA/Vulkan

实验记录改为 `heap-reservation-v2-<slot>`，按配额域下的设备和 context 独立记账，最多 32 个待结算项。属主使用 PID namespace、PID、`/proc/<pid>/stat` 启动 tick 和 CUDA context ID。账本读取时，在同一个设备锁下回收已确认不存在、已退出或 PID 已复用的记录；无法确认存活状态时保留。缺少 procfs 条目需要再确认 `ESRCH`。v1 实验文件没有在线迁移，测试使用私有锁目录。诚实范围仍是单可见 GTX 1050 Ti、580.196.07、CUDA 12.9、非超卖、每 heap 明确设为 512 MiB 以及原有两个提交入口。

实验分支下的普通 CUDA `cuMemFree` 与普通 context 销毁改用同一个设备锁。销毁前取得 context ID，成功后只删除其记录；单卡下也覆盖销毁非当前 context。失样未确认时，同 PID 的后续普通 launch 或 Graph 实例化拒绝继续采样，普通释放或 peer 销毁会使先前失样对应的 PID 基线失效。该状态保守关闭预算，直到所涉 context 退出，避免用不再可归因的采样冲销。

同一实验库 SHA256 `6dd363260ac20bbee1a25e1cd40235fb25e0fff419255a4bc96c8c5a4ade0424`，GTX 1050 Ti 节点。1536 MiB 配置下，8 条同 PID 并发中，两个 context 分别预留 514 MiB，两线程从 barrier 提交。仅使用一个或两个均使用时，真实增长分别为 514 或 1028 MiB，替换对应预留后共享余量不变。反序销毁逐个恢复正确的余量，覆盖另一个 context 当前及无当前 context。另 4 条注入失样用例验证 peer 销毁后无法错误冲销，目标销毁后恢复。

8 条异常退出用例涵盖预留态及 backing 已驻留、结算仍待确认两阶段，均以 `SIGKILL` 结束属主。在剩余进程重新观察及申请时，余量恢复，申请成功。原 16 条双进程交错、失样恢复和未使用回收复跑通过；768 MiB 紧额仍为 4 条旧红和 4 条新绿。普通 launch/Graph 实例化以及 EAGER/LAZY 均覆盖。

4 条独立 Vulkan 进程对照通过。Vulkan 在 CUDA 预留可见时按同一预算拒绝大分配；CUDA 正处在发布窗口时，Vulkan 释放自己的 16 MiB。CUDA 属主 PID 样本保持可归因，发布后余量只增加独立释放的 16 MiB，大请求仍拒绝，小请求成功。日志与运行脚本在 `/var/tmp/vgpu-heap-ledger-multi.vFS4iZ/`。支持证据覆盖上述 CUDA 多 context 入口、同 UID/PID namespace 的异常退出回收以及不同 PID 的 Vulkan 活动；同 PID CUDA/Vulkan 混合、异步释放、primary reset、其他驱动/尺寸/API、跨 namespace 和存储故障仍未验证。默认构建继续关闭实验。

### 同 PID Vulkan、异步释放和 primary reset

实验账本 v3 在单成员 Vulkan 设备上让普通非空 `vkFreeMemory` 复用共享设备锁。锁覆盖释放及相关本地状态的更新。void 释放入口若无法获取锁，仍调用原有释放，并使重叠的同 PID 样本失效；当前未注入该锁失败。primary reset 和最后一次 release 使用 primary context 锁再取设备锁，只有原生操作成功且实际 reset 或最后引用释放时，才清除对应 context 的预留。

GTX 1050 Ti、驱动 580.196.07、CUDA 12.9；1536 MiB 同额、非超卖。实验库 SHA256 `0338718f9924a417f46162592ff9c8ff8faf649f9f66fef42875c8162b71a34d`，原始脚本和日志在 `/var/tmp/vgpu-heap-expanded-life.iomdXw/`。

- **同 PID CUDA/Vulkan 8 条。** 普通 launch 和 Graph 实例化各在 EAGER、LAZY 下跑正常及失样。正常样本中，同 PID 的 514 MiB Vulkan free 在发布前等待，发布后回收，余量只增加 Vulkan 释放的 514 MiB。失样时，随后等量 Vulkan 释放会污染原 PID 差值；重试保持额度不可用，直至 CUDA context 销毁。不同 PID 的 Vulkan 队列对照另 4 条通过。
- **Primary reset 12 条。** 预留未使用、已驻留、首次驻留失样三种状态，在两种加载方式和两条入口上验证。释放额外的非最后引用时，余量及驻留不变。reset 清除 primary 的预留或驻留，保留同 PID 另一普通 context 的独立预留；后者销毁后余量回到初值。
- **异步 4 条。** 本卡支持 CUDA 内存池。用流中被阻塞的 host callback 固定顺序，确认 `cuMemFreeAsync` 返回时，排在它之后的完成 event 仍为 `CUDA_ERROR_NOT_READY`。因此同步预算锁无法覆盖延迟执行的物理变化。实验库保持原异步释放返回和执行，另将该进程标为不能继续安全归因；普通 launch 与 Graph instantiate 后续均拒绝触发新的待预留 backing。正常 drain、trim 和销毁后无残留预留。该结果是保守拒绝验证，不是异步释放可精确冲销的证据。

复跑双进程交错、失样恢复和未消费清理共 16 条，768 MiB 的 4 条旧红和 4 条新绿均符合预期。现有同 PID 并发及失样清理、SIGKILL 回收也复跑通过。已验证范围增加同 PID 普通 Vulkan 释放及单卡 primary reset，仍限已测驱动和 512 MiB 显式 heap。CUDA 异步释放不能与该实验中的待结算 heap 一起用于精确限额。其他环节如设备组、导入/导出、其他驱动和入口、跨 PID namespace 仍未覆盖。

### 非 capture 的异步释放完成跟踪

同一 GTX 1050 Ti、580.196.07、CUDA 12.9 和 1536 MiB 非超卖额度。显式非默认 stream 属于当前 context、无 capture 交叠时，实验库在设备锁内登记成功提交的 `cuMemFreeAsync`，首用或失样复查前使用非阻塞 `cuStreamQuery`。查询受 capture 门保护，不插入 event，不调用同步函数。返回完成可证明同一 stream 先前提交的释放已执行；能否返还设备额度仍由实际 NVML 记账决定。活动 capture、无法确认归属的 stream、默认流或在未确认完成前销毁的 stream 不用于精确冲销。提前销毁 stream 的已登记记录由属主 context 清理。该阶段仍限单卡、显式 512 MiB heap、普通默认流 launch 或 flags=0 的 Graph 实例化。

四条 EAGER/LAZY × 普通/Graph 对照在 peer stream 上用阻塞的 host callback 固定释放顺序。随后由应用记录的 event 显示未完成，实验库的 stream 查询也显示 pending；此时 PID 实占与余量都未变化，目标 backing 准入得到 OOM。解除 callback 后只轮询 event，没有强制同步。event 完成后，实占仍为 224395264 字节，余量仍为 842579968 字节，应用调用 pool trim 在该夹具也没有降低实占。目标随后重试成功，514 MiB backing 替换预留，余量仍相同。销毁 peer 后，余量随真实实占下降准确恢复；销毁目标后回到基线。流完成后可重试准入，配额余量仅按实际实占变化更新。

四条 capture 对照验证了 global capture 中原生异步分配和释放仍形成恰好的两个节点，图可以实例化并执行。实验没有注入内部 event 或查询被捕获的 stream，也没有借该图的释放结果冲销 heap。context 销毁后，可用额度已经准确反映驱动留存的 64 MiB Graph pool，不存在遗留预留；夹具显式执行 Graph memory trim 后恢复初始实占和余量。未覆盖 capture 释放完成后的自动冲销、应用未销毁的已退休 stream、隐式流及异设备 stream。

日志在 `/var/tmp/vgpu-heap-async-fence.DlD6Nh/`。实验库 SHA256 `cc9ec82eee8999051cb5f059baf87f533bd717ceb532cef3dd8423e7e7513ca3`。同 PID Vulkan 正常及失样、跨 PID Vulkan、primary reset、同 PID 双 context、SIGKILL、16 条原双进程交错与失样、以及 4 条旧红和 4 条新绿均复跑。默认构建不包含实验账本，CUDA 和 Vulkan 三组回归通过。

### 隐式流、异 context 流与提前销毁流

同一设备上的显式流按流的实际 context ID 登记，调用线程当前的 context 可以不同。仍存活的显式流以非阻塞查询确认完成。legacy、PTDS 和已经销毁的流以应用成功调用属主 context 的 `cuCtxSynchronize` 为完成依据。同步开始前记录提交序号，保留同期新提交的记录。其他 context 的同步不能清除这些记录。实验库自身不执行同步，也不在 capture 中插入 event 或节点。

四类新用例均在回调阻塞时验证释放提交已返回、额度与 NVML 实占未变、目标 heap 首用被拒绝。专用应用 event 证明释放已过执行点。对需要属主同步的用例，测试先同步错误的 context 并再次验证拒绝，再同步属主。提前销毁流的驱动存储可能在两次独立采样之间回收，探针等待配额和 NVML 差值一致。后续还断言 pool trim 按实际下降字节恢复额度、目标 heap 进入实占时只结算一次，以及销毁后回到初始额度。例如普通 launch 的 EAGER 用例中，提前销毁流后回收 32 MiB，随后 trim 再返还 64 MiB。异 context 流的对应对照中，event 完成和 trim 均未降低实占，额度也没有增加。capture 对照保留原有的 alloc/free 两个节点。

四类新用例覆盖 EAGER/LAZY、普通 launch 和 Graph 实例化，共 16 条。上一实验库 `c2c30b43` 的 16 条都在释放完成后仍无法恢复 heap 首用，候选全部通过。这 16 条连同同进程清理、CUDA/Vulkan、异步释放及 capture 等对照共 68 条。另复跑 16 条双进程交错和失样，以及 768 MiB 紧额的 4 条旧红及 4 条新绿。归档为 `/var/tmp/vgpu-heap-stream-owner.J3Zc0W/`。

适用范围仍为单张可见 GTX 1050 Ti、驱动 580.196.07、CUDA 12.9、非超卖、显式 512 MiB heap、普通默认流 `cuLaunchKernel` 或 `cuGraphInstantiateWithFlags(flags=0)`。没有属主 `cuCtxSynchronize` 的隐式流和已销毁流继续保守阻止该进程的待结算 heap 首用。capture 中的异步释放继续按未知处理。其他硬件、heap 尺寸、跨设备异步流和其他同步入口没有完成同等验证，实验构建仍需显式启用。

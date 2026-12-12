# 孤儿导出显存记账设计（CUDA + Vulkan）

> **状态**：设计稿，待 S0 真机 spike 验证后定稿；未开发。
> **来源**：Vulkan 显存限额设计 `how_to_develop_vulkan_implicit_layer.md` 的决策 D-8（V0 发现 A）。D-8 已决策：先做本方案（A），再做监控指标（B，§9）。
> **目标读者**：实施者与审计者。实施规则同 Vulkan 文档 §8（一阶段一分支、红测试先提交、汇报按其附录 B）。
> **原则**：以最小成本堵住漏洞。能交给内核和 NVML 判断的，不自己维护状态。

---

## 1. 问题

显存限额按"容器（会话）内所有进程的 NVML 显存用量之和"检查。V0 实测（RTX 3080，驱动 595.84）发现一个不记在任何进程名下的状态：

```
分配可导出显存 → 导出成 fd → 释放内存对象（vkFreeMemory / cuMemRelease），保留 fd
```

此时显存仍被驱动占用（设备总用量上涨），但不在任何进程的 `usedGpuMemory` 里。即使别的进程导入这个 fd 并在使用，只要任何一份 fd 还开着，它仍不记在任何进程名下（S0 实测）；最后一份 fd 关闭后才记到导入方名下，没有导入方时才真正释放。

**后果**：
- 反复"分配、导出、释放"每次都能通过限额检查，最后再导入使用，实际占用可以超过限额。V0 在当前 main 的 CUDA 路径上实测：限额 1 GiB，申请了 8 块 256 MiB 共 2 GiB，全部成功。
- 应用 bug（导入并释放后忘了关导出的 fd）会让显存在限额之外持续泄漏，挤占同卡的其他 Pod。

S0 实测更正了 V0 的结论（Vulkan 与 CUDA 四种组合结果相同）。NVML 的归属规则是：

- 原分配进程还持有内存对象（含仍映射着）时，记在它名下，导入方不记；
- 原分配进程释放后，**只要任何一份导出 fd 还开着**，这块显存就不记在任何进程名下，即使别的进程已经导入并在使用；
- 最后一份 fd 关闭后，才记到仍持有导入对象的进程名下。

所以要补的窗口是"原分配方已释放、任何一份 fd 仍存活"。这恰好就是本方案的判据：由原分配方所在的容器（会话）付费，直到最后一份 fd 关闭（"分配者付费"）。V0 看起来导入后立即记账，是因为那组场景里导入把唯一的 fd 关掉了。

## 2. 目标与非目标

**目标**
- O-1：处于孤儿状态（只剩导出 fd）的显存计入持有 fd 的容器（会话）的用量，限额检查和用量报告（`cuMemGetInfo`、`nvmlDeviceGetMemoryInfo`、Vulkan 预算）都能看到。
- O-2：CUDA 与 Vulkan 共用同一套机制。
- O-3：没有导出行为的工作负载零开销（不多一次系统调用）。
- O-4：遵守库的全部硬约束：不加构造函数、不新增导出符号、共享文件经 `session_path()` 派生、fork 安全、不依赖 kcmp 等在 k8s 默认 seccomp 下被禁的系统调用。

**非目标**
- 导出方进程退出后，fd 仍留在别的进程里且未导入的情况（§7 残余 R-1）。
- 非 fd 形式的导出句柄（CUDA fabric 句柄、Win32 句柄）。
- 恶意租户的通用防护：静态链接程序、直接调驱动 ioctl 的程序本来就能绕过全部钩子，本方案只堵"经由正常 API 就能做到"的这条路。

## 3. 设计

### 3.1 两个关键想法

**想法一：让内核当账本。**

每个进程第一次导出时惰性创建一个 epoll 实例。每个导出的 fd 用 `EPOLL_CTL_ADD` 注册进去，注册数据（64 位）编码这块内存的信息。epoll 注册的生命周期属于**文件本身**：只有文件的最后一个引用关闭时内核才删除它（`__fput` → `eventpoll_release`）。应用 dup、dup2 换号、通过 `SCM_RIGHTS` 传给同机其他进程，注册都还在；最后一个 fd 关掉，注册自动消失。

- "fd 是否还活着"由内核回答，读 `/proc/<pid>/fdinfo/<epfd>` 就能拿到当前全部注册。
- 不需要 kcmp（被 k8s 默认 seccomp 禁用）、不需要扫 `/proc/self/fd`（有 dup2 竞态）、不需要回收钩子和后台清理线程。
- 同容器的**任何**进程都能直接读到真相（同 uid 可读 fdinfo），不依赖导出方进程配合，避免了"已关闭的 fd 迟迟不被回收导致误 OOM"的问题。
- epoll 注册不持有文件引用，不改变应用的内存生命周期。

**想法二：用设备的"未归属显存"给孤儿计费封顶。**

```
orphan_charge(dev) = min( Σ 已释放且 fd 仍活着的孤儿组大小 , unattributed(dev) )
unattributed(dev)  = NVML 设备已用量（优先 nvmlDeviceGetMemoryInfo_v2 的 used，不含 reserved）− Σ 该卡上所有进程的 usedGpuMemory（按 PID 去重）
```

- 内存对象释放后如果还被映射着（CUDA VMM 的常规写法是映射后立即 `cuMemRelease`），它仍记在分配进程名下，不在 `unattributed` 里，封顶会把这部分重复计费压掉（S0-4 实测增量为 0）。已被别的进程导入、fd 仍开着的内存**确实**在 `unattributed` 里，由分配方付费，不算重复。
- 所以**不需要跟踪 CUDA 的映射、retain 引用计数**，也不需要知道导入方是谁。这是方案里省下的最大一块。
- 代价：`unattributed` 还包含驱动开销和其他 Pod 的孤儿，在"标记为孤儿、实际仍被映射"时可能多计至多这么多。方向是多计，不会让限额失守。

### 3.2 数据编码（epoll 注册数据，64 位）

| 位 | 字段 | 说明 |
|---|---|---|
| 63 | `magic` | 固定为 1，与哨兵区分 |
| 58–62 | `host_index` | 0–31 |
| 32–57 | `pages` | 大小，单位 1 MiB，向上取整（26 位，上限 64 TiB） |
| 0–31 | `group` | 本进程内的内存组号，同一块内存多次导出共用一个组号，计费时按组去重。0 保留给哨兵 |

哨兵：每个 epoll 实例同时注册一个私有 eventfd，数据为 `group=0` 加进程特征值。检查方读 fdinfo 时必须看到哨兵，才承认这是对应进程的那个 epoll 实例（防止应用关掉了我们的 epfd、这个号又被别的 epoll 占用）。

### 3.3 共享登记表（会话路径）

新增一个小文件，经 `session_path()` 新增 `SESSION_ORPHAN_FILE` 派生，**放在 `vmem_node` 所在的同一个目录**（`SESSION_VMEM_DIR`），格式参照 `vmem_node`（固定头部 + 版本号）。

**作用域就是记账作用域**：这个目录和 vgpu.config、锁目录一样，按记账单位私有——经典设备插件每个容器一个（`<pod-uid>_<容器名>/vmem_node`），DRA 的 CDI 模式每个分区一个（webhook 禁止并发容器共享同一 vGPU request，分区里至多是先后运行的一个 init 容器和一个 app 容器），DRA 的 NRI 模式每个容器一个，SESSION 模式每个会话一个。挂到宿主机上只是为了让外部组件（指标采集）能读到，不是跨容器共享。所以登记表里的每个槽天然属于本记账单位，**检查时不需要、也不应该再做 NVML 宿主机 pid 的归属判断**。

**pid 用 `getpid()`（本 PID 命名空间里的号）**，存活判断用 `kill(pid, 0)`，这与 `vmem_node` 现有做法完全一致（`rm_vmem_node_by_non_existent_device_pid` + `pid_exist`）。读 fdinfo 用的也是本命名空间的 `/proc/<pid>`，号码对得上；NVML 的宿主机 pid 在这里完全不参与。SESSION 模式下 lupine-server 带 `hostPID: true`，`getpid()` 本身就是宿主机 pid，同样成立。

```
header: magic, layout_version, region_size, slot_count, active_slots, high_water
slot[N]（N = 1024 = MAX_PIDS，固定大小；文件 288 KiB，稀疏，只占写过的页）:
  pid, epfd, sentinel_data,
  released[64] : 已释放内存对象的组号（环形，含 overflow 标志）
```

- 进程第一次导出时占一个空槽（或 pid 已死的槽，优先低号），写入 pid、epfd、哨兵数据，并把 `high_water`（用过的最高槽号 + 1）
  只增不减地推高；检查方只复制、只遍历 `[0, high_water)`，所以它只随历史上的最大并发增长。
- 槽位数与库认定的单容器进程上限一致（第五轮 Q-28：原 64 个槽，在一个容器同时有 64 个以上活着且导出过的进程时会满，例如 Ray
  或大量 worker）。不像进程内哈希表那样满了扩容：登记表是多个进程共享映射的文件，结构本身就是 ABI，扩容要 ftruncate 并让每个
  已映射的进程（包括锁外只读的检查方）重新映射，否则读越界；库里的共享区一律固定容量（`vmem_node` 320 KiB、`MAX_PIDS`）。
- 布局版本号写进文件名（`orphan_registry.v2.config`）：将来升版时新旧版本各用各的文件，同一容器里混跑两个版本的库不会让导出全部失败（L-3）。
- **释放**（`vkFreeMemory` / `cuMemRelease`）一个导出过的内存时，把它的组号写进本进程槽的 `released[]`。数组满了置 overflow，此时检查方把该进程所有活注册都当孤儿（多计，安全）。
- 进程在自己的钩子里顺便压缩 `released[]`：注册已消失的组号可以移除。不做也只是浪费槽位，不影响正确性。
- `active_slots == 0` 时检查路径直接跳过，满足 O-3。
- **检查方没有副作用**：只有导出方（第一次导出时）创建目录和登记表文件。检查方只读打开、不带 `O_CREAT`、不 `mkdir`、不 `ftruncate`；文件不存在就当作没有孤儿。映射成功后缓存映射，之后零系统调用；文件尚不存在时每次查询只多一次 `open`（相对 NVML 进程枚举可忽略），且不会因为创建失败而反复重试写操作（O1 审计要求）。多个检查方可以并行建立映射（Q-17）。建立映射的只读 fd 与同进程登记表文件锁互斥，防止关闭这个 fd 释放其他线程持有的 POSIX 记录锁。
- 登记表文件锁的等待有上限（约 100 ms），防止某个持锁进程被暂停后拖住整个容器的分配：读方超时后不加锁读（多读少读都只影响一次判定），写方超时放弃本次登记：属于基础设施故障，导出放行（第五轮 Q-28，见 R-2）。

### 3.4 检查方计算（接入点）

接在 `get_used_gpu_memory_by_device()` 末尾（它是限额检查和所有用量报告的共同来源）：

```
if 登记表 active_slots == 0: 返回（零开销）
对每个槽：kill(pid, 0) 判定已死 → 跳过（槽可回收）
  槽内没有已释放的组（released_count = 0 且未 overflow）→ 跳过，不读 fdinfo（不可能有孤儿）
  读 /proc/<pid>/fdinfo/<epfd> → 必须含哨兵，否则跳过并记一次 WARNING
  live = 所有注册中 magic=1 且 host_index 匹配的 (group, pages)
  孤儿 = live 中 group ∈ released[]（overflow 时 = 全部 live），按 group 去重求和
Σ孤儿 → orphan_bytes
unattributed = 设备已用量 − 本次已枚举到的全部进程用量之和
    设备已用量优先取原始 nvmlDeviceGetMemoryInfo_v2 的 used（S0：无孤儿时底噪 13～64 MB）；
    驱动没有 _v2 才退回 v1 的 used（含 reserved，S0 底噪 395～446 MB，其中 reserved 382 MB），封顶变松但仍受"已释放组大小"约束
used += min(orphan_bytes, unattributed)
```

- 没有已释放组的槽不读 fdinfo（第五轮整体审查 L-8）：只要容器里有进程导出过（例如 NCCL 的多卡通信缓冲区），
  `active_slots` 就不会回到 0，之前每次用量查询都要逐个读这些进程的 fdinfo，而它们在释放之前不可能贡献孤儿。
- 不做进程归属判断：槽所在目录已经限定了记账单位（见 §3.3）。哨兵的作用是确认"读到的 epoll 确实是登记进程的那个"，同时兜住 pid 号被别的进程复用、或读到了另一个 PID 命名空间里同号进程的情况：哨兵不匹配就跳过该槽。
- 枚举全部进程用量在现有函数里已经做了，求和几乎免费；`nvmlDeviceGetMemoryInfo` 原始调用只在有孤儿登记时才发生。
- fdinfo 读不了（EACCES 等）时：本槽按 overflow 处理会多计，但我们读不到 live 集合也就算不出量。所以策略是**本槽跳过并记 ERROR 一次**，作为残余 R-3 写进文档，S0 实测：同 uid 和 root 可读；其他 uid、或导出方进程被设为不可 dump 时 `Permission denied`。容器内的验证留到 Vulkan V6。

### 3.5 钩子

| API | 动作 |
|---|---|
| `cuMemCreate`（已拦截） | 只在 `prop->requestedHandleTypes` 含 `POSIX_FILE_DESCRIPTOR`、且该卡设了显存限额时，记录 handle → (size, host_index)。不可导出的分配、没有限额的卡上的分配不记（第五轮整体审查 L-1：没有限额就没有孤儿能绕过的东西，这些导出也就不必依赖登记表、不会因登记失败被拒） |
| `cuMemExportToShareableHandle`（新拦截） | 转发成功、类型是 POSIX fd 时：分配组号（同一 handle 复用），`EPOLL_CTL_ADD` 注册返回的 fd。fd 本身注册失败时**拒绝导出**（R-2 ①）：关掉驱动刚返回的 fd，调用方拿到 -1 和 `CUDA_ERROR_OPERATING_SYSTEM`，记 ERROR；登记表一侧的故障放行（R-2 ②，第五轮 Q-28）。没被跟踪的 handle（导入的、库加载前建的）照常导出 |
| `cuMemRelease`（新拦截） | **先标记、再转发**：若 handle 导出过，把组号写入 `released[]`、删除 handle 记录，然后才调驱动（第三轮 A4）。反过来的顺序在两步之间留了一个窗口：NVML 已不再把这块记在进程名下，登记表也还没把它算作孤儿，同容器另一线程或进程的分配在这时判定会少算这一块。先标记时，这块在短时间内既记在进程名下、又算作孤儿，多出的部分被 `unattributed` 封顶，方向安全。驱动返回失败时不撤销标记，理由相同 |
| `vkAllocateMemory`（Vulkan 层，V4） | `pNext` 含 `VkExportMemoryAllocateInfo`、且该卡设了显存限额时，记录 memory → (size, host_index)（没有限额的卡不记，同 `cuMemCreate`，第五轮 L-1） |
| `vkGetMemoryFdKHR`（Vulkan 层，新拦截） | OPAQUE_FD / DMA_BUF：同 `cuMemExportToShareableHandle` |
| `vkFreeMemory`（Vulkan 层，V4 已有） | 同 `cuMemRelease`：先标记、再转发（`vkFreeMemory` 没有返回值） |
| `cuIpcGetMemHandle` / `cuIpcOpenMemHandle` | 不处理：旧式 IPC 句柄是数据而不是 fd 引用，导出方释放后内存即释放，不会形成孤儿（S0 确认） |

新增 CUDA 钩子按 AGENTS.md §4.3 同步 6 处，覆盖表必须登记，否则经 `cuGetProcAddress` 拿到的是直通实现。

**为什么在注册时就写入大小，而不是释放时再 MOD**：释放时应用可能已经把 fd 换了号（dup2 后关闭原号），`EPOLL_CTL_MOD` 需要原号仍指向同一文件才能找到注册，会失败。所以注册数据一次写全，"是否已释放"放在登记表里。

### 3.6 fork 与线程

- 子进程继承了父进程 epfd 这个号，但不能把它当成自己的实例使用：在 atfork 子进程回调里把本进程的 epfd 和槽位清空（不 close 继承来的号，交给应用；也不碰父进程的槽）。子进程导出时会重新创建自己的实例和槽。
- 本进程的 handle 表、组号计数器用一把互斥量保护，atfork 子进程里重新初始化。
- 登记表写入用与 `vmem_node` 相同的文件锁，并经 `session_path()` 派生锁路径。

## 4. 与外部同类实现的对比（为什么更省）

| 方面 | 计数器模型的做法 | 本方案 |
|---|---|---|
| 跟踪范围 | 每一块分配的全部持有者（对象、导入、导出 fd） | 只跟踪"导出过的内存"和它们的 fd |
| fd 存活判断 | kcmp → `F_DUPFD_QUERY` → 状态标志试探 → 扫 `/proc/self/fd`，并有 dup2 竞态；后来改 epoll | 只用 epoll，内核自动删除注册 |
| 跨进程回收 | 依赖导出方进程再次进入钩子，否则一直多计 | 任何进程直接读内核状态，没有"回收"这个动作 |
| CUDA 映射引用 | 需要跟踪 | 用"未归属显存"封顶，不需要 |
| 导入 | 需要证明"是同一次导出"才能共用计费 | 不处理：分配方释放后、fd 关闭前由分配方付费；之后 NVML 自动记到导入方名下 |

## 5. 硬约束核对

| 约束 | 本方案 |
|---|---|
| 不加构造函数 | 全部惰性：第一次导出时才创建 epoll 和槽位 |
| 不新增导出符号 | 新钩子都是 `cu*`，被版本脚本通配覆盖；Vulkan 侧都是层内 static 函数 |
| 共享文件走 `session_path()` | 新增 `SESSION_ORPHAN_FILE`，`check-session-paths` 校验 |
| 不用被禁系统调用 | 只用 epoll、eventfd、读 `/proc`，都在 Docker/k8s 默认 seccomp 白名单内 |
| lupine `restore()` 前不初始化 | 只在导出钩子里初始化 |
| 无导出时零开销 | 检查路径先看 `active_slots` |
| fd 资源 | 每个导出过的进程多占 2 个 fd（epoll + eventfd） |

## 6. 阶段

### S0 真机 spike —— 分支 `spike/orphan-export-epoll`

在 V0 的宿主机上，扩展现有探针（`library/test/vulkan/probes/`），不碰库代码。逐项验证并把数据写进本文档 §10：

| 编号 | 验证项 | 通过标准 |
|---|---|---|
| S0-1 | NVIDIA 导出 fd 能否注册进 epoll：Vulkan OPAQUE_FD、Vulkan DMA_BUF、CUDA POSIX fd 各测 | `EPOLL_CTL_ADD` 成功 |
| S0-2 | 注册存活语义：dup 后关原号、dup2 换号、`SCM_RIGHTS` 传给另一进程后本进程关闭，注册都还在；最后一个引用关闭后消失；Vulkan 导入（驱动接管 fd）、`cuImportExternalMemory`、`cuMemImportFromShareableHandle` 之后各自的情况 | 与 §3.1 描述一致；记录各种导入是否会关闭 fd |
| S0-3 | 另一进程（同 uid）能读 `/proc/<pid>/fdinfo/<epfd>`，字段格式稳定，能解析出 data | 可读、可解析 |
| S0-4 | `unattributed` 的数值行为：无孤儿时的基线（驱动开销）；造 1 GiB 孤儿后增加量；CUDA 映射后立即 release（未孤儿）时 `unattributed` 不增加 | 孤儿使 `unattributed` 增加约等于孤儿大小；映射中的内存不进入 `unattributed` |
| S0-5 | 读一个 epfd 的 fdinfo 的耗时（注册数 1 / 16 / 256） | 记录 |
| S0-6 | 旧式 IPC（`cuIpcGetMemHandle`）：导出方 `cuMemFree` 后、导入方未打开 / 已打开时，设备总用量的变化 | 确认不会形成孤儿 |

**判定**：S0-1～S0-4 全部通过才进入 O1；任何一项不通过，带数据回来重新设计。

### O1 核心模块 —— 分支 `feat/orphan-export-core`

- `library/src/orphan.c` + `library/include/orphan.h`：epoll/哨兵惰性创建、注册数据编解码（纯函数）、登记表（会话路径、文件锁、槽位分配与死进程复用、`released[]` 环形与 overflow）、fdinfo 解析（纯函数）、检查方汇总。
- 接入 `get_used_gpu_memory_by_device()`：§3.4 的计算，`active_slots == 0` 快速返回。
- 红测试（nogpu）：
  - 编解码边界（大小取整、host_index 32、组号 0 保留）；
  - fdinfo 解析（多行、缺哨兵、格式异常）；
  - 槽位分配与死进程复用；
  - overflow；
  - 按组去重；
  - `min(orphan, unattributed)` 封顶；
  - 无登记时不读任何文件；
  - fork 后子进程不使用父实例；
  - 用真实 eventfd/pipe 代替导出 fd，测"dup2 换号 / 传给子进程 / 最后关闭"后注册存活语义。
- 验收：`make -C library check`（含 cppcheck）、`check-session-paths`、`test-nogpu`、`test-sanitize`、`check-exports` 全部通过并给出用例数。

### O2 CUDA 钩子 —— 分支 `feat/orphan-export-cuda`

- 拦截 `cuMemExportToShareableHandle`、`cuMemRelease`，`cuMemCreate` 记录可导出 handle；按 6 处同步要求登记。
- 真机验收：
  - 用 V0 的 `CU-ORPHAN` 复现程序，1 GiB 限额下第 4 块被拒（与"保留句柄"的对照组结果一致）；
  - 关闭孤儿 fd 后额度恢复；
  - 映射后立即 release 的常规 VMM 写法不误报 OOM（`unattributed` 封顶生效）；
  - 同容器两进程，fd 经 `SCM_RIGHTS` 传递后的计费正确。
- 回归：CUDA GPU 测试套件、SESSION 回归。

### O3 Vulkan 钩子 —— 并入 Vulkan V4 之后的独立小分支 `feat/orphan-export-vulkan`

- 依赖 Vulkan 层 V4。拦截 `vkGetMemoryFdKHR`，`vkAllocateMemory` / `vkFreeMemory` 增加对可导出内存的记录。
- 真机验收：V0 发现 A 的 Vulkan 复现程序在限额下被拒；Vulkan 导出 → CUDA 导入的互操作不误报 OOM。

## 7. 残余边界（写进用户文档）

| 编号 | 情况 | 结果 |
|---|---|---|
| R-1 | 原分配进程退出，而某份导出 fd 仍开着（在任何进程里，**不论是否已导入并在使用**） | 分配方的 epoll 随进程消失，这块显存不再计费，直到最后一份 fd 关闭后 NVML 才记到导入方名下。典型触发：生产者进程分配、导出、把 fd 交给消费者后退出，消费者用 `cuMemImportFromShareableHandle` 导入（该调用不关闭 fd）却一直不关 fd。能补救的做法是导入方也注册自己的 fd，但会带来跨租户的多计问题，本期不做；由方案 B 的指标兜底发现，视数据再决定 |
| R-2 | 导出的 fd 不能被监视 | **第五轮 Q-28 改判（修正第四轮 Q-15）**：分两类。① **fd 本身注册进 epoll 失败**（对象可追踪，但这个 fd 被 epoll 拒收）：拒绝这次导出，关掉刚导出的 fd，返回导出失败（CUDA `CUDA_ERROR_OPERATING_SYSTEM`，Vulkan `VK_ERROR_OUT_OF_HOST_MEMORY`），记 ERROR。② **基础设施故障**（登记表建不起来或映射不了、登记表锁被他人持有超过约 100 ms、1024 个槽都被活进程占着、epoll 实例建不起来）：**放行**，导出照常成功，这块内存不受保护；每种原因每个进程只记一次 ERROR，次数计数（`orphan_unwatched_count`）。理由：限额的定位是防应用无意超用，不值得为此让训练任务卡死——第五轮故障注入实测，按 Q-15 拒绝时 PyTorch 跨进程共享直接报错、对端挂起。导入的对象、库加载前就创建的对象（`-ENOENT`）照常放行 |
| R-3 | 检查方读不了导出方的 fdinfo（同一记账单位内的进程以不同 uid 运行，或导出方进程被设为不可 dump） | 跳过该进程，记 ERROR 一次 |
| R-4 | 已释放的内存仍被分配方映射着，同时被标记为孤儿 | `unattributed` 封顶，至多多计设备底噪（v2 约 13～64 MB）加其他 Pod 的孤儿量 |
| R-5 | fd 被传给其他容器（Pod）的进程 | 仍计在导出方的容器（会话）头上，直到最后一个引用关闭 |
| R-6 | 应用关掉了我们的 epoll fd（或其号被占用而哨兵不匹配） | 新建实例，旧注册随之失效，此前登记的孤儿不再计费；属于应用主动破坏，记 WARNING |
| R-7 | 应用对同一句柄调过 `cuMemRetainAllocationHandle`（给句柄加引用），之后调 `cuMemRelease` 的次数多于一次 | 第一次 `cuMemRelease` 就被当作释放，这块内存从此按孤儿计费，而它其实还由剩余的引用持有、仍记在进程名下。多计的部分被 `unattributed` 封顶，影响只是底噪。不跟踪引用计数：要准确就得再拦截 `cuMemRetainAllocationHandle`，为这个少见用法付出的代价不值 |
| R-8 | Vulkan 设备组（`VkDeviceGroupDeviceCreateInfo` 跨多张卡）上分配的可导出内存，释放后变成孤儿 | 孤儿只记到设备组列表里的第一个成员（`VkDeviceGroupDeviceCreateInfo::pPhysicalDevices[0]`，不一定是调用 `vkCreateDevice` 的那张物理卡）上（第五轮整体审查 L-7 更正措辞）；分配时的限额检查覆盖所有成员，但孤儿阶段其他成员卡上的那份不计。上游给每个成员都记账。设备组跨卡在容器里很少见（第四轮 Q-12，只登记） |

## 8. 风险

| 风险 | 缓解 |
|---|---|
| 某种 NVIDIA 导出 fd 不支持 poll，无法注册进 epoll | S0-1 门槛 |
| 某种导入会让驱动在内部持有文件引用，导致注册在导入后仍不消失 | S0-2 记录；若发生，导入后的内存已记在导入方名下，`unattributed` 封顶压掉重复 |
| `unattributed` 基线（驱动开销）随驱动版本变化 | 只用于封顶，不单独计费，不需要校准 |
| fdinfo 格式变化 | 解析只依赖 `tfd:` / `data:` 两个字段，自 3.x 内核起稳定；解析失败按 R-3 处理 |

## 9. 方案 B（之后做）

device-monitor 增加每卡指标 `unattributed_memory_bytes`（设备总用量 − 所有进程用量之和），以及按 Pod 汇总的孤儿计费字节数。用于发现本方案覆盖不到的情况（R-1、非 fd 句柄）和驱动开销异常。单独设计。

## 10. 测试数据记录区

### 2026-12-04　S0 真机 spike（宿主机）

**判定**：S0-1～S0-4 按 §6 的通过标准**全部通过**；S0-5 记录；S0-6 确认旧式 IPC 不产生孤儿。
但 S0-4 补测出一条与 §1 前提不符的记账规律（下文发现 A），**建议在进入 O1 之前先评审**。

**环境**：RTX 3080（10240 MiB），驱动 595.84（开源内核模块），Ubuntu 24.04.3，内核 7.0.0-28-generic，QEMU 虚拟机，
非容器；`kernel.yama.ptrace_scope=1`；Vulkan loader 1.3.275，CUDA 驱动 API 13.2（头文件 13.0）；背景只有 Xorg。

**方法**：`library/test/vulkan/probes/orphan_probe.c`，`./run_s0.sh <输出目录>` 编译并跑完整套（需要 root：S0-3 创建并
删除两个临时用户）。“设备总用量”默认指原始 `nvmlDeviceGetMemoryInfo.used`（v1）；“进程用量”按 PID 合并 compute 和
graphics 两个列表，与 `get_used_gpu_memory_by_device` 的去重方式一致。跨进程场景由一个只用 NVML 的观察进程驱动。

**S0-1　导出 fd 能否注册进 epoll：通过**

```
RESULT S0-1 control eventfd add=ok
RESULT S0-1 control regular_file add=Operation not permitted        （对照：不支持 poll 的文件会被拒）
RESULT S0-1 vk_opaque_fd fd=open->/dev/nvidiactl EPOLL_CTL_ADD=ok in_fdinfo=1
RESULT S0-1 vk_dma_buf fd=open->/dmabuf: EPOLL_CTL_ADD=ok in_fdinfo=1
RESULT S0-1 cuda_posix_fd fd=open->/dev/nvidiactl EPOLL_CTL_ADD=ok in_fdinfo=1
```

**S0-2　注册存活语义：通过，与 §3.1 一致**

三种 fd 各用 256 MiB 的孤儿测，结果完全相同（`registered` 是 fdinfo 里还有没有这条注册；设备总用量在
663617536 基线与 932052992 之间跟着变）：

| 步骤 | 注册 | 显存 |
|---|---|---|
| 对照：只有一个 fd，注册后关闭 | 在 → 消失 | 占用 → 释放 |
| `dup` 后关原号 | 在 | 占用 |
| 再关 dup 出的号 | 消失 | 释放 |
| `dup2` 到 700、关原号、原号被 `/dev/null` 占用（`old=87 new=87`） | 在 | 占用 |
| 关 700 | 消失 | 释放 |
| `SCM_RIGHTS` 传给另一进程后本进程关闭 | 在 | 占用 |
| 接收方关闭 | 消失 | 释放 |

各种导入对 fd 的处置：

| 导入 | 导入后 fd | 导入后注册 | 释放导入对象后 |
|---|---|---|---|
| Vulkan opaque fd → `vkAllocateMemory` | **被驱动关闭** | 消失 | 显存释放 |
| Vulkan dma-buf → `vkAllocateMemory` | 被关闭 | 消失 | 释放 |
| CUDA POSIX fd → `vkAllocateMemory` | 被关闭 | 消失 | 释放 |
| Vulkan opaque fd → `cuImportExternalMemory` | 被关闭 | 消失 | 释放 |
| CUDA POSIX fd → `cuMemImportFromShareableHandle` | **仍打开**（归调用方） | 在；调用方 `close` 后消失 | 释放 |

**S0-3　另一进程读 fdinfo：通过**

属主进程建 epoll，注册三种导出 fd（按 §3.2 的位布局）和一个哨兵 eventfd。

| 读者 | 属主 | 结果 |
|---|---|---|
| 同 uid（非 root） | 非 root | 可读、可解析；隔 1 s 重读一致 |
| 另一个非 root uid | 非 root | `Permission denied` |
| root | 非 root | 可读 |
| 同 uid（非 root） | 非 root 且 `PR_SET_DUMPABLE=0` | **`Permission denied`** |
| root | 非 root 且不可 dump | 可读 |
| root | root | 可读 |

```
tfd:       59 events:       18 data:             1000  pos:0 ino:318 sdev:7          （S0-1 的原始行）
PARSED tfd=33 data=0x8000004000000001 magic=1 host_index=0 pages=64 group=1          （S0-3 解析结果）
```

**行的顺序不固定**（不同次读取、不同进程顺序不同），解析不能依赖顺序。`ptrace_scope=1` 不妨碍同 uid 读取。
属主不可 dump（换过凭据的进程、主动 `prctl` 的运行时）或检查方与属主不同 uid（且不是 root）时落到 R-3。

**S0-4　未归属显存：通过**

单位字节；增量相对“两个工作进程就绪、没有孤儿”的基线。v2 是 `nvmlDeviceGetMemoryInfo_v2.used`（不含 reserved）。

| 状态 | 未归属（v1） | v1 增量 | 未归属（v2） |
|---|---|---|---|
| 空闲（只有 Xorg） | 395026432 | — | 13148160 |
| 两个进程各有 Vulkan 设备 + CUDA 上下文（基线，隔 1 s 共 6 次完全相同） | 445816832 | 0 | 63938560 |
| Vulkan 1 GiB 存活 | 447913984 | +2097152 | 66035712 |
| Vulkan 1 GiB 孤儿 | 1519558656 | **+1073741824** | 1137680384 |
| 全部释放 | 445816832 | 0 | 63938560 |
| CUDA 1 GiB 映射中 | 445816832 | 0 | 63938560 |
| 映射后立即 `cuMemRelease`（映射仍可读写） | 445816832 | **0** | 63938560 |
| 同上且导出 fd 仍打开、映射仍在 | 445816832 | **0** | 63938560 |
| 随后解除映射（只剩 fd） | 1519558656 | +1073741824 | 1137680384 |
| 关闭 fd | 445816832 | 0 | 63938560 |

v1 的基线里有 381878272 字节是 v2 单列的 reserved。按 §3.4 用 v1 做封顶时，这张卡上封顶值的“底噪”约 400～450 MB
（R-4 的多计上限随之很大）；用 v2 的 `used` 则是 13～64 MB。**这里只记录，没有改设计。**

**发现 A：重新记账发生在“最后一个导出 fd 关闭”时，而不是导入时**

`s4x`，512 MiB；增量单位 MiB，相对双方就绪时。四种组合（Vulkan/CUDA 导出 × Vulkan/CUDA 导入）结果相同：

| 顺序 | 步骤 | A | B | 未归属 |
|---|---|---|---|---|
| A 先释放对象，B 再导入 | A 释放对象 | 0 | 0 | 512 |
| | **B 导入（成功）** | 0 | **0** | **512** |
| | 所有导出 fd 关闭 | 0 | 512 | 0 |
| B 先导入，A 再释放对象 | B 导入 | 512 | 0 | 1 |
| | **A 释放对象** | 0 | **0** | **512** |
| | 所有导出 fd 关闭 | 0 | 512 | 0 |
| 同一进程先释放再导入自己的 fd | 导入后 | 0 | — | **512** |
| | fd 关闭后 | 512 | — | 0 |

```
RESULT S0-4X scene=vk->vk,free_then_import step=B_imported A_delta_MiB=0 B_delta_MiB=0 unattributed_delta_MiB=513
RESULT S0-4X scene=vk->vk,free_then_import step=all_exported_fds_closed A_delta_MiB=0 B_delta_MiB=512 unattributed_delta_MiB=1
```

规律：原分配进程还持有内存对象或映射时记在它名下；它全部放掉之后，**只要还有任何一个导出 fd（同一文件的任何拷贝）
打开着，这块显存就不记在任何进程名下，即使已经被别的进程导入并在使用**；最后一个拷贝关闭后才记到仍持有它的进程上。

影响：

- §1 “导入这个 fd 后才重新记到导入进程名下”、§1 末段和 §3.1 “只要还有任何进程持有内存对象……恰好记一次”**不成立**。
- Vulkan 设计文档 §9.4 里 V0 的 G0-5 结论（“只要还有一个进程持有内存对象……恰好记一次”“原分配方释放后转到导入
  方”）同样不成立：那组场景里没有留下任何 fd 拷贝（Vulkan 导入关掉了唯一的一份），所以看起来像是导入时转移。
- §3.4 的判据“已释放且 fd 仍活着”与这个规律吻合：原分配进程还活着时，它的 epoll 注册活着的时间正好等于这块
  显存无人记账的时间，导入方不需要跟踪。
- **R-1 比 §7 写的大**：导出方进程退出后，只要还有一份 fd 拷贝开着，显存无人记账，**与是否已被导入无关**：

```
RESULT S0-4X scene=vk->vk,exporter_exits_importer_keeps_fd step=A_exited_fd_copy_open A_delta_MiB=-226 B_delta_MiB=0 unattributed_delta_MiB=489
RESULT S0-4X scene=vk->vk,exporter_exits_importer_keeps_fd step=fd_copy_closed A_delta_MiB=-226 B_delta_MiB=512 unattributed_delta_MiB=-22
```

  （489 = 512 减去 A 的上下文等开销一起消失的约 23 MiB。CUDA 的同一场景数字相同。fd 拷贝由观察进程代持，代表导入方
  留下的那一份：同一个文件。）`cuMemImportFromShareableHandle` 不关 fd，不主动 `close` 的应用会自然进入这个状态。

**S0-5　读 fdinfo 的耗时**（另一进程，2000 次；含 `open` + 读完 + 解析 + `close`，µs）

| 注册数（含哨兵） | P50 同 uid / root | P99 同 uid / root |
|---|---|---|
| 2 | 15.8 / 15.2 | 49.1 / 49.4 |
| 17 | 28.2 / 28.9 | 110.2 / 103.7 |
| 257 | 490.4 / 490.3 | 868.1 / 740.4 |

**S0-6　旧式 CUDA IPC：不产生孤儿**（512 MiB）

| 情况 | 结果 |
|---|---|
| 取了句柄、没人打开，导出方 `cuMemFree` | 设备总用量回到基线 |
| 之后再 `cuIpcOpenMemHandle` | 失败，`CUresult=1` |
| 导入方已打开，导出方 `cuMemFree`（成功） | 设备总用量不变，**记账立即转到导入方** |
| 导入方 `cuIpcCloseMemHandle` | 回到基线 |

**其他记录**：非 root 且不在 `render` 组的进程拿不到 `VK_EXT_external_memory_dma_buf`（它依赖
`/dev/dri/renderD*` 的访问权限）：同一台机器上 root 有这个扩展，临时用户（uid 1001）没有，直接请求时
`vkCreateDevice` 返回 -7。因此 S0-3 非 root 属主只注册了 opaque fd 和 CUDA fd（及哨兵）。

**未覆盖**：容器内（含不同 uid 的 sidecar、PID 命名空间）、多卡、MIG、闭源内核模块、其他内核与驱动版本。

### O1 核心模块（分支 `feat/orphan-export-core`，从 `main` `ca5a465` 拉出）

**实现**：`library/src/orphan.c` + `library/include/orphan.h`；接入点是 `cuda_hook.c` 的
`get_used_gpu_memory_by_device()` 末尾（`charge_orphaned_exports`）。登记表
`SESSION_ORPHAN_FILE` = `SESSION_VMEM_DIR` 下的 `orphan_registry.config`。本阶段没有任何 CUDA / Vulkan 钩子，
也就没有任何进程会导出登记：线上行为只是每个查询过显存的进程多一个登记表文件和一次映射。

**实现中定下、设计没有写明的点**

- 导出进程发现自己的 epoll 被应用关掉（读自身 fdinfo 找不到哨兵）时新建一个实例，原实例里的登记丢失。
- `released[]` 按数组使用：满了先按本实例仍存活的组压缩，压不掉才置 `overflow`；之后在**注册时**发现实例里已经
  没有任何活登记就整槽清零（只在释放时清不掉：触发清理的那次释放之前总有一个新注册）。
- 登记表的文件锁在持有者里一律在进程内互斥量之下使用（同时至多一个锁 fd），抢锁有上限（约 100 ms）；读方抢不到
  时不加锁读并记 WARNING，写方抢不到时放弃本次登记（R-2）。fork 子进程只 `close` 继承来的锁 fd，不解锁。
- 读不到设备已用量（`_v2` 和 v1 都失败）时按全部孤儿量计费（只会多计）。

**红测试**（实现之前，两个提交）：第一版接口与 3 个测试文件全部失败；按 §3.3、§3.4 的更正去掉归属回调、把登记表
放进 vmem 目录后，作为第二个红提交，仍全部失败。

**实现中测试抓到的问题**

- 用加了锁的 fd 做 `mmap`，`close` 之后 OFD 锁不释放（映射持有同一个打开文件描述），所有后续登记报
  `Device or resource busy`。改为解锁时显式 `F_UNLCK`。
- `overflow` 置位后清不掉（见上）。
- 测试里用编译期拼接断言本地回退路径，被 `check-session-paths` 拦下；断言移到 `test_session_paths.c`。

**结果**（开发容器 16 核，gcc，cppcheck 2.13.0）

| 命令 | 结果 |
|---|---|
| `make check` | 通过：hook 一致性、session 路径、`cppcheck`（22 个文件，含 `orphan.c`）；两项依赖 `<cuda.h>` 的检查 SKIP |
| `check-session-paths` | PASS |
| `test-nogpu`（默认超时） | **25 PASS / 0 SKIP / 0 FAIL**（原有 22 + `test_orphan_codec` 29 项、`test_orphan_registry` 612 项、`test_orphan_accounting` 17 项检查） |
| `test-sanitize` | `TEST_TIMEOUT=900`：**25 PASS / 0 SKIP / 0 FAIL**，无 sanitizer 报告。默认超时在这台容器上对两项 delta 仿真不够（`main` 同样，见 Vulkan 文档 §9.4 V1 补证），未再用默认超时跑本分支的 sanitizer |
| `check-exports` | PASS |
| 测试机（CUDA 13.0）`check-abi-signatures`、`check-hook-consistency`、`check-no-constructors` | PASS |
| 测试机 `check-struct-layout` | 4 项预期失败（工具链比子集旧），与本分支无关 |

`test_orphan_registry` 里“属主不可 dump”一例需要非 root 运行：开发容器上执行了；测试机以 root 运行时跳过该检查。

**硬约束**

```
nm -D defined: main=944 o1=944  (identical)                       L-1
NEEDED（main 与本分支）libc.so.6 ld-linux-x86-64.so.2；.init_array 同为 8 字节
[PASS] no constructor/destructor attributes                       L-2
[PASS] session path routing                                       L-6
```

L-7（fork）：`test_orphan_registry` 里子进程在父进程已有实例后登记，拿到自己的槽和实例、父进程槽逐字节不变。

**O-3 零开销**（测试机 `strace`）：首次查询建目录、建并映射登记表；之后在两个标记之间连续 1000 次
`orphan_registry_active()` + `orphan_released_bytes()`，**0 个系统调用**，`fdinfo` 读取 0 次。

**变异对照**（测试机；未改与还原后三个测试全过）

| 破坏 | 变红的检查 |
|---|---|
| 不检查哨兵 | charged from an epoll without the sentinel |
| 所有登记都算已释放 | an export whose object is alive is no orphan |
| 不按组去重 | two exports of one object |
| 不按未归属显存封顶 | not capped by unattributed |
| 解锁只靠 `close` | register … -16（`EBUSY`） |
| 注册时不清空的 `overflow` | overflow stuck after everything closed |
| fork 子进程不重置 `epfd`、槽、哨兵 | the child reused the parent's epoll |
| 只用 v1 `nvmlDeviceGetMemoryInfo` | v2 preferred |
| 不回收死进程的槽 | the dead process's slot was not reused |

（只删 `epfd` 和槽两行、保留哨兵清零的变异不会变红：子进程仍会因哨兵不匹配而新建实例。）

**未覆盖**：任何真机导出路径（O2、O3 之后）、容器内、SESSION 端到端。

**另记**：仓库 `include/nvml-subset.h` 里 `nvmlMemory_v2_t` 的注释称 `used` 包含 `reserved`，与 S0 在 595.84 上
的实测相反（v1 `used` = v2 `used` + `reserved`）。按本方案优先取 v2；若某驱动的 v2 `used` 确实含 reserved，只是
上限变松。注释未改。

### O1 修正：检查方无副作用（同一分支追加）

问题（O1 审计）：检查路径 `orphan_registry_active()`（由 `get_used_gpu_memory_by_device` 调用）会 `mkdir` 目录、
`O_CREAT` 建文件、`ftruncate`，在只读目录或无写权限时每次查询都重试这些写操作；上面 O1 数据里"首次查询建目录、建并映射
登记表"描述的就是这个旧行为。按 §3.3 修正：

- 检查方只读打开登记表（`O_RDONLY`、`PROT_READ`），不建目录、不建文件、不截断；文件不存在或尚未初始化完（大小不足、
  `magic == 0`）就当作没有孤儿，**不缓存**"不存在"；头部不匹配（别的布局或无关文件）记 WARNING 一次、不映射。
- 映射成功后缓存只读映射；本进程之后成为导出方时另建可写映射，两个映射都保留到进程结束（不 `munmap`，避免与无锁读者竞争）。
- 读方的文件读锁改用 `O_RDONLY` 打开，没有写权限也能加读锁。
- R-6：导出方发现自己的 epoll 已不是自己的而新建实例时，记 WARNING（之前只有检查方记）。
- 等锁上限维持原实现：200 次 × 0.5 ms ≈ 100 ms；读方超时不加锁读并记 WARNING，写方超时放弃本次登记并记 WARNING（R-2）。

**测试方法**：新增 `test_orphan_checker`（独立进程，保证此前没有任何映射），五个场景：

1. 删掉 vmem 目录后连续查询：目录仍不存在；
2. 目录在、文件不在：目录条目数和 mtime 不变、登记表不存在、`fdinfo` 读取 0 次；
3. 之后由子进程导出并释放：父进程下次查询能看到（`active == 1`，计 1 MiB）；
4. 登记表 0444、目录 0555 时，新 fork 的检查进程仍能计到孤儿（以 root 运行时跳过：root 不受权限位限制）；
5. 同尺寸的无关文件（全 0xFF）：不被当作登记表。

**结果**

| 项目 | 修正前 | 修正后 |
|---|---|---|
| `test_orphan_checker`（开发容器，非 root） | 40 项检查 3 项失败：检查方建了目录、建了文件，只读检查方计 0 | 43 项全过 |
| 测试机（root）四个孤儿测试 | — | codec 28、registry 612、checker 34（只读场景按设计跳过）、accounting 17，全过 |

**检查方系统调用**（测试机 `strace`，两次 `getppid()` 之间连续 1000 次 `orphan_registry_active()`）：

| 状态 | 系统调用 |
|---|---|
| 登记表不存在 | 1000 次 `openat`（均为 `ENOENT`）+ 2 次 `futex`（首次调用的 `pthread_once`）；无任何写操作 |
| 登记表已映射 | 0 |

提交前检查（开发容器）：`check` 通过（cppcheck 实际分析了 `orphan.c`）；`test-nogpu` 26 通过；`check-exports`、
`check-session-paths` 通过；`test-sanitize TEST_TIMEOUT=900` 26 通过、无 sanitizer 报告。

**变异对照**（开发容器；未改与还原后全过）

| 破坏 | 变红的检查 |
|---|---|
| 检查方用 `O_RDWR \| O_CREAT` 打开 | the checker left 1 entries / created the registry / a read-only checker did not count |
| 缓存"不存在" | a registry created later is not seen |
| 检查方不校验头部 | a foreign file was read as a registry |
| 读锁仍用 `O_RDWR` 打开 | **不变红**：只读检查方拿不到锁时按设计不加锁读，计数相同，区别只在多一条 WARNING |

### O2 CUDA 钩子（分支 `feat/orphan-export-cuda`，从 O1 修正后的头拉出）

**实现**

- 孤儿模块新增"本进程可导出对象表"（`orphan_track` / `orphan_track_exported` / `orphan_track_released`），按 API 种类 +
  句柄值作键，CUDA 与 O3 的 Vulkan 共用。组号在对象第一次导出时分配，同一对象的多次导出共用一个组号（只计一次）。
  - 表为空时释放路径无锁、无系统调用（原子读计数）。
  - fork 子进程清空该表（父进程的对象不归子进程释放）。
- `cuMemCreate`（已有钩子）：转发成功、`host_index >= 0` 且 `requestedHandleTypes` 含 `POSIX_FILE_DESCRIPTOR` 时登记。
- `cuMemExportToShareableHandle`（新钩子）：先转发；成功且类型为 POSIX fd 时注册返回的 fd。注册结果不影响返回值（R-2；第四轮已改为注册失败即拒绝导出，见 R-2 与第四轮记录）。
- `cuMemRelease`（新钩子）：先转发；成功后报告释放。
- 6 处同步：
  - 1、2 两处（真符号表 `cuda_library_entry[]` 和枚举）原本就有这两个名字。
  - 3（覆盖表 `cuda_hooks_entry[]`）手工新增两行：
    ```
    {.name = "cuMemExportToShareableHandle", .fn_ptr = cuMemExportToShareableHandle},
    {.name = "cuMemRelease", .fn_ptr = cuMemRelease},
    ```
  - 4：两个直通实现从 `cuda_originals.c` 移到 `cuda_hook.c`。
  - 5：导出脚本按 `cu[A-Z]*` 通配，不用改。
  - 6：两者都不是版本化家族，`check-abi-signatures` 需要真实 `<cuda.h>`，等测试机。
  - `check-hook-consistency`：608 / 608 / 82 hook entries（原 80）/ 608 wrappers，0 警告。

**单测**（`test_orphan_registry` 新增两组，开发容器）：

- 两次导出只计一次，且要等释放后才计。
- API 种类不混淆。
- 未导出就释放不计、导出未登记的对象返回 `-ENOENT`。
- 100 个对象一半释放计 50 MiB。
- fork 子进程从空表开始。
- 第二个导出的 fd 先关、第一个导出的 fd 仍在时继续计费。这条是写变异时发现原用例测不出“每次导出一个组号”后补的。

红测试提交时这些检查失败；修复后 840 项全过。

**变异对照**（开发容器）

| 破坏 | 变红的检查 |
|---|---|
| 每次导出新分组号 | one fd left keeps the orphan（调整关闭顺序之后才变红） |
| 释放后不删记录 | the record outlived the release |
| 不区分种类 | kinds mixed up |
| fork 不清表 | the child inherited the parent's objects |
| 释放不报告 | two exports of one object: 0 MiB |

**提交前检查**（开发容器）：

- `check` 通过（cppcheck 分析了 `orphan.c`、`cuda_hook.c`、`cuda_originals.c`）。
- `test-nogpu` 26 通过。另外有一次整轮出现一个 `rc=1`，那次日志只保留了计数，没能定位到用例；之后单独重跑多轮都全过，见下文“偶发失败”。
- `check-exports`、`check-session-paths` 通过。
- `test-sanitize TEST_TIMEOUT=900`：26 通过，无 sanitizer 报告。

**真机验收：未执行（测试机不可用，待补跑）。** 已写好 GPU 测试 `library/test/test_orphan_export.c`，由 `make -C library test` 在预加载库的环境下运行，覆盖 O2 的 4 项验收：

- [A] 孤儿与“保留句柄”的对照组在同一轮被拒；
- [B] 关闭 fd 后额度恢复；
- [C] 导出、映射后再释放只计一次；
- [D] 经 `SCM_RIGHTS` 传给另一进程后，持有期间计费。

补跑时要做：

- 先在红测试提交 `1a1033e` 上跑一次，确认测试会失败；
- 再在 `14f3bb3` 上跑；
- 然后跑 `check-abi-signatures`、`make -C library test`、`test-gpu-sanitize`、`test-probes` 和 SESSION 回归。

**偶发失败**：开发容器上 `test-nogpu` 整轮共出现过两次 `rc=1`：一次在 O2 修复后，一次在 O3 红测试阶段，两次都是与其他构建或测试并行、机器负载高的时候。两次都没有保留完整日志，所以不知道是哪个用例。之后单独整轮重跑 4 次都是 26/26 通过；孤儿相关的 4 个测试循环 5 次也全过。暂按“高负载下的偶发失败、用例未定位”登记，下次复现时保留完整日志再定位。另一类已知失败是负载高时 delta 仿真测试超时（`rc=124`），那是 main 上的既有问题。

### O3 Vulkan 钩子（分支 `feat/orphan-export-vulkan`）

**集成基**：从 Vulkan V4 头 `9bcb8f8` 拉出，第一个提交 `7ae9b3b` 以 `--no-ff` 合并 `feat/orphan-export-cuda`（`14f3bb3`）。
唯一的冲突是两边都往 `vgpu-control` 的源文件列表里追加了文件，属机械冲突，两边都保留。合并后 `check` 通过，Vulkan 单测 9 项全过。

**实现**（复用 O2 的可导出对象表，种类为 `ORPHAN_KIND_VULKAN`）

- `vkAllocateMemory`（V4 已有钩子）：
  - 驱动分配成功后，满足以下条件时登记：创建设备是本容器的卡（`host_index >= 0`），并且 `VkExportMemoryAllocateInfo.handleTypes` 含 OPAQUE_FD 或 DMA_BUF。
  - 被拒、驱动失败、主机内存类型、未受管设备、层被关闭时都不登记。
- `vkGetMemoryFdKHR`（新钩子）：先转发；成功且类型为 OPAQUE_FD 或 DMA_BUF 时，按内存对象注册返回的 fd。
- `vkFreeMemory`（新钩子）：先转发，再报告释放。（第三轮 A4 改为先报告、再转发，见下文“第三轮”。）
- 设备登记新增下一层的 `vkFreeMemory`、`vkGetMemoryFdKHR`。
- 下一层没有 `vkGetMemoryFdKHR` 时（设备没开 `VK_KHR_external_memory_fd`），GDPA 对它返回 NULL，不能让应用以为扩展可用。

**单测**（`test_vk_alloc`，201 项检查）：上述各条都有用例。红测试提交时 11 项失败，修复后全过。

**变异对照**（5 种，全部变红）

| 破坏 | 变红的检查 |
|---|---|
| 所有显存分配都登记 | plain allocation tracked |
| 被拒、驱动失败的分配也登记 | refused allocation tracked |
| 失败的导出也注册 | failed export watched |
| 释放不报告 | release not reported |
| GDPA 总是提供 `vkGetMemoryFdKHR` | vkGetMemoryFdKHR offered on a device without the extension |

**提交前检查**（开发容器）：

| 检查 | 结果 |
|---|---|
| `check` | 通过 |
| `test-nogpu` | 26 通过 |
| `check-exports` | 开关 ON / OFF 都通过，`NEEDED` 不变 |
| `check-session-paths` | 通过 |
| `test-sanitize TEST_TIMEOUT=900` | 34 通过 / 1 跳过，无 sanitizer 报告 |

**真机验收：未执行（测试机不可用，待补跑）。** 脚本 `library/test/vulkan/e2e/run_orphan_vulkan.sh` 已写好，覆盖三项：

1. 1 GiB 限额下，V0 的 Vulkan 孤儿复现与“保留内存”的对照组在同一轮被拒；不设限额时不被拒；
2. 关闭 fd 后能再次分配；
3. Vulkan 导出、CUDA 导入不误报 OOM。

**已知边界**：Vulkan 的 `VkDeviceMemory` 是非分发句柄，只保证在同一设备内唯一，这里按句柄值作键、没有带上设备。若同一进程里两个设备返回相同的句柄值，登记会互相覆盖。NVIDIA 驱动的句柄是指针值，实际不会重复，但没有实测验证。

### 第三轮（2026-12-05）：先标记再释放、换卡复核、O2 真机补跑

**A4 先标记、再交给驱动**（本分支追加）：`cuMemRelease` 原来先调驱动、再 `orphan_track_released`。两步之间，被释放的显存已不记在进程名下，
又还没算作孤儿，同容器另一线程或进程的分配在这时判定会少算这一块。现在改为先标记再调驱动，驱动失败也不撤销标记（理由见 §3.5）。
`cuMemRetainAllocationHandle` 造成的提前计费登记为 R-7。
- O3 分支先 `merge --no-ff feat/orphan-export-cuda`（文档冲突只因两边都在 O1 一节后追加了数据，按 O2、O3、第三轮的顺序保留两边），
  再对 `vkFreeMemory` 做同样的修改。红测试：桩的 `orphan_track_released` 带回调，`test_vk_alloc` 记下报告释放时驱动已 free 的次数，
  必须为 0；修复前为 1（`release reported after the driver freed the memory (1 frees before)`），修复后 202 项全过。

- 红测试 `test_orphan_release_order`（无 GPU）：把库的全部源码链进测试，把 `cuda_library_entry` 里 `cuMemRelease` 的入口换成桩，
  桩被调用时检查孤儿状态（这时对象应已不在跟踪表里，字节已计入孤儿）；驱动成功和失败两种情况各测一次，共 20 项检查。
  修复前失败：`driver succeeds: still tracked (1) when the driver released it`；修复后 20 项全过。

**换卡复核**：测试机重置后换成 RTX 2080 Ti（11 GiB）/ 595.84（开源内核模块），Ubuntu 24.04.3，内核 7.0.0-28-generic，QEMU 虚拟机。
`run_s0.sh` 整套重跑（rc=0）：S0-1～S0-3 与 3080 逐项相同。S0-4（2080 Ti / 595.84，单位字节）：

| 状态 | 未归属（v1） | v1 增量 | 未归属（v2） |
|---|---|---|---|
| 空闲 | 469671936 | — | 4694016 |
| 基线（两个工作进程就绪，6 次相同） | 473833472 | 0 | 8855552 |
| Vulkan 1 GiB 存活 | 475930624 | +2097152 | 10952704 |
| Vulkan 1 GiB 孤儿 | 1547575296 | **+1073741824** | 1082597376 |
| CUDA 1 GiB 映射后立即 `cuMemRelease`（映射仍可读写） | 473833472 | **0** | 8855552 |
| CUDA 1 GiB 孤儿（解除映射，只剩 fd） | 1547575296 | +1073741824 | 1082597376 |
| 关闭 fd | 473833472 | 0 | 8855552 |

结论与 3080 一致。底噪不同：v2 reserved 在 2080 Ti 上为 464977920（3080 为 381878272）；v1 底噪约 474 MB（3080 约 446 MB），
v2 底噪约 9 MB（3080 约 64 MB）。发现 A（最后一个导出 fd 关闭时才重新记账）同样成立。S0-5（2080 Ti）：每次读 fdinfo 的 p50，
2 / 17 / 257 条注册时分别为 14.7 / 28.5 / 481.6 µs。

**O2 真机：红测试提交上的结果**（2080 Ti / 595.84，`1a1033e`，宿主机）。运行环境：会话目录 + `MANAGER_COMPATIBILITY_MODE=0` +
`NVIDIA_VISIBLE_DEVICES=<该卡 UUID>` + `CUDA_MEM_LIMIT=4096m` + `LD_PRELOAD`。只设 `CUDA_MEM_LIMIT` 而没有会话配置时，
库会以 `cuda device 0 cannot find the corresponding host device` 退出，测试根本没开始，那次结果不算。

```
each block 982 MiB, free view 3936 MiB
[A] control (handles kept) refused at round 5; orphans (only fds kept) refused at round 11   FAIL
[B] a block fits: with the fds no, after closing them yes (free view 3936 MiB)
[C] mapped, exported and released: the free view dropped by 982 MiB for a 982 MiB block
[D] exporter alive, fd held here: free view 3936 -> 3780 MiB; fd closed: 3780 MiB   FAIL
```

[A] 与 [D] 失败，符合预期（还没有钩子）。[C] 检查的是“不多计”，没有钩子时本来就成立。[B] 在红提交上“通过”不是记账生效：
[A] 攒下的 10 个孤儿（约 9.6 GiB）几乎占满了 11 GiB 的物理卡，持有 fd 时是驱动自己分不出来。所以 [B] 只有在 [A] 按限额
提前被拒时才有区分力，绿色结果要连同 [A] 一起看。

**孤儿开销补测：没有登记表时检查方的额外开销**（2080 Ti 测试机，宿主机）。方法：会话目录为空（没有任何导出），在一个小程序里循环调用
`orphan_registry_active()`（`get_used_gpu_memory_by_device` 每次记账都会先调它）N=100000 次，计每次的耗时；先单线程，再 8 线程同时调。
这个程序链接的是库里与驱动无关的源码（`session.c`、`config_io.c`、`util.c`、`lock.c`、`metrics.c`、`orphan.c`），不在仓库里。
每次调用都会在模块互斥锁内 `open()` 一次登记表路径，得到 ENOENT（“不存在”不缓存，见 O1 修正）。

| 条件 | 均值 | p50 | p99 |
|---|---|---|---|
| 单线程（3 轮） | 2.3 µs | 2.2 µs | 2.5～3.3 µs |
| 8 线程同时（3 轮） | 32～34 µs | 8.6～8.8 µs | 270～298 µs |
| 对照：同机 NVML 进程列表查询（G0-7，卡上 1 个进程） | 77 µs | 56 µs | 187 µs |
| 对照：`nvmlDeviceGetMemoryInfo` | 16 µs | 12 µs | 46 µs |

单线程下，额外开销约为一次进程列表查询的 4%，远小于 NVML 查询。8 个线程同时查时，互斥锁把 `open()` 串行化了，
均值升到约 33 µs，不再“远小于”。已登记待拍板（Q-17），本轮不改代码。可选的改法：`open` 和 `fstat` 放到锁外；或对“不存在”做短时缓存。
实际场景中，CUDA 分配本来就在设备锁下串行判定，这部分开销会被设备锁掩盖。

**O2 真机：A4 之后的 O2 头**（2080 Ti / 595.84，`66f6fb2`，宿主机，运行环境同上）：

```
each block 982 MiB, free view 3936 MiB
[A] control (handles kept) refused at round 5; orphans (only fds kept) refused at round 5
[B] a block fits: with the fds no, after closing them yes (free view 3936 MiB)
[C] mapped, exported and released: the free view dropped by 989 MiB for a 982 MiB block
[D] exporter alive, fd held here: free view 3936 -> 2798 MiB; fd closed: 3780 MiB (block 982 MiB)
Result: PASS
```

4 项全过：[A] 孤儿与保留句柄的对照组在同一轮（第 5 轮）被拒，红提交上是第 11 轮；[D] 另一进程导出后传过来的 fd 被持有期间，
可用视图少了 1138 MiB（一块 982 MiB 加上导出方进程自身的上下文 156 MiB），关闭 fd 后回到 3780 MiB（剩下的 156 MiB 就是仍在运行的导出方的上下文）；[C] 只计一次（多出的 7 MiB 是映射本身的开销）。

**回归**（同一台机器、同一提交）：

| 检查 | 结果 |
|---|---|
| `check-abi-signatures`（真实 `cuda.h`，CUDA 13.0） | 通过：85 个版本化家族，0 冲突，0 未分类 |
| `make -C library test` | 61 通过、0 失败；5 个 Python 框架用例跳过（机器上没有 torch / tensorflow / mxnet） |
| `test-gpu-sanitize` | 7 个用例全部通过，无 sanitizer 报告 |
| `test-probes` | 通过：表回收、fork、限流、捕获期查询、SESSION 记账下的隐式内存池回收 |
| 以会话路径环境跑 `make test` | 5 个异步分配/捕获记账用例失败。用 `main` 在同样环境下做对照，同样的用例失败（逐个单独跑：两边都是 3 个失败、2 个通过）。原因是这个环境没有用 `vgpu-session-config` 写会话配额，测试进程也没有登记进 `pids.config`，不是有效的 SESSION 记账配置，不算回归；有效的 SESSION 记账回归是上面 `test-probes` 里的那一项 |

**O3 真机：A4 之后的 O3 头**（2080 Ti / 595.84，`8119709`，宿主机，`run_orphan_vulkan.sh`，rc=0）：

| # | 验收项 | 结果 |
|---|---|---|
| 1 | 1 GiB 限额，每轮 256 MiB：Vulkan 分配、导出、释放、只留 fd，直到被拒；对照组保留内存对象 | 孤儿在第 4 轮被拒（前 3 轮 768 MiB 成功）；对照组分到 3 块后被拒，同一轮。不设限额时 12 轮都不被拒（`refused_at_round=0`） |
| 2 | 关闭孤儿 fd 后再分配 | 成功 |
| 3 | Vulkan 导出、CUDA 导入（1 GiB 限额，512 MiB） | `cuImportExternalMemory` 成功，没有误报 OOM |

同一批运行里，在加了直接打开驱动修补的分支上（O3 之上）又跑了一遍同一脚本，结果相同。

### 第四轮：Q-17 检查方在锁外查找登记表（同一分支追加）

问题（第三轮补测，Q-17）：还没有任何导出时，每次检查都 `open` 一次登记表（得到 `ENOENT`），而这次 `open` 在模块互斥锁里。
单线程只有约 2.3 µs，但 8 个线程同时查时被锁串行化，平均 30 µs 以上、p99 约 300 µs。

**改法**（审计采纳第一种）：只读打开、`fstat`、`mmap` 和表头校验抽成 `registry_map_readonly()`，在锁外执行；锁内只做发布：
如果别的线程已经发布了映射（或本进程已成为导出方），就 `munmap` 自己这份，用已发布的那份。仍然**不缓存**"不存在"。
被丢弃的映射从未发布过，没有别的读者，所以可以 `munmap`；已发布的映射照旧保留到进程结束。`map_failed_once()` 现在也会在锁外
调用，标志位改为原子交换。

**测试方法**：新增 `test_orphan_checker_lock`。测试程序里定义 `open`/`open64`，覆盖链接进来的库源码的调用：主线程打开登记表时，
另起一个线程做同样的查询，限时 1 s 等它返回。两个场景：

1. 登记表不存在：第二个查询不能被挡住，答 0；
2. 登记表已由子进程创建：两个线程同时映射，都答 1；之后的查询不再 `open`（用已发布的映射），孤儿字节数正确。

| 构建 | 结果 |
|---|---|
| 红（修改前，`2d0de45`） | 19 项检查 3 项失败：a second checker waited while the first was in open()（两个场景）、the second checker answered -1 |
| 绿（修改后） | 19 项全过，连跑 3 次 |

后续在 `test_orphan_checker_lock` 强制 POSIX 回退并暂停已取得文件写锁的线程，同时启动首次建立映射的检查方。基线 `3cb560b` 上，检查方能关闭 fd，另一进程随即能取得写锁。修复版在关闭写锁 fd 之后才允许检查方打开文件。强制回退场景通过 19 项，原有并行映射场景和同进程检查共通过 21 项，两组均通过 ASan/UBSan。

**8 线程基准**（RTX 2080 Ti 测试机，8 核；登记表不存在；每线程 N=100000；改前 = `7b5a947`，改后 = 本次修改；两者交替各跑 3 轮。
基准源码同第三轮补测）：

| 轮 | 改前 单线程 avg / p99 | 改前 8 线程 avg / p50 / p99 | 改后 单线程 avg / p99 | 改后 8 线程 avg / p50 / p99 |
|---|---|---|---|---|
| 1 | 2.52 / 4.22 µs | 30.44 / 7.38 / 287.85 µs | 2.27 / 2.42 µs | 7.47 / 6.62 / 20.22 µs |
| 2 | 2.28 / 2.45 µs | 31.42 / 8.45 / 285.00 µs | 2.33 / 2.51 µs | 3.94 / 3.40 / 9.98 µs |
| 3 | 2.29 / 2.43 µs | 31.83 / 8.74 / 347.05 µs | 2.26 / 2.36 µs | 4.21 / 3.65 / 10.49 µs |

结论：单线程不变；8 线程平均降到原来的约 1/4～1/8，p99 从约 300 µs 降到 10～20 µs，又回到"远小于一次 NVML 进程查询（p50 约 56 µs）"。
max 两边都在毫秒级，是线程调度造成的，与锁无关。开发容器上（16 核，同时有构建在跑）的参考值方向相同：8 线程 p99 833 → 33 µs。

### 第四轮：Q-15 导出注册失败即拒绝（CUDA 侧，同一分支追加）

改法见 R-2 与 §3.5：新增 `orphan_export_refused()`（CUDA 和 Vulkan 钩子共用），可追踪对象的导出 fd 注册失败时记 ERROR、关掉
这个 fd，钩子返回 `CUDA_ERROR_OPERATING_SYSTEM`、把调用方拿到的句柄置 -1；未跟踪的对象（导入的、库加载前建的）不受影响。

**测试方法**：新增 `test_orphan_export_refusal`（链接全库，驱动的导出入口打桩为返回一个 eventfd）。让注册失败的办法是在
登记表文件的位置先建一个同名目录：root 下也必然失败。四个场景：注册失败时导出被拒、fd 已关、调用方拿到 -1、对象仍被跟踪；
未跟踪对象照常导出；登记表正常后导出成功并已登记；其他句柄类型不碰。

| 构建 | 结果 |
|---|---|
| 红（`aad8aa6`） | 18 项检查 3 项失败：an unwatched export returned 0 / the unwatched fd was left open / the caller got fd 3 |
| 绿（`c8403c4`） | 18 项全过 |

提交前检查（开发容器）：`check`（cppcheck 实际运行）、`check-exports`、`test-nogpu`、`test-sanitize TEST_TIMEOUT=900` 全过，
无 sanitizer 报告。

**真机复跑**（RTX 2080 Ti / 595.84，宿主机，`ce51d06`）：`test_orphan_export` 的 [A]～[D] 全过；`check-abi-signatures` 85 个
版本化家族 0 矛盾；`make test` 63 通过、0 失败、5 跳过（mxnet / torch / tensorflow 未安装），其中孤儿相关的 8 个用例
（含新增的 `test_orphan_checker_lock`、`test_orphan_export_refusal`）全过。

### 第四轮：Q-15 Vulkan 侧与 O3 复跑（同一分支追加）

`vkGetMemoryFdKHR` 改走 `orphan_export_refused()`：可追踪内存导出的 fd 注册失败时，fd 由跟踪模块关掉，调用方拿到 -1 和
`VK_ERROR_OUT_OF_HOST_MEMORY`（上游 Vulkan 层用的同一个错误码）。

| 构建 | `test_vk_alloc` |
|---|---|
| 红（`499fd1d`，桩让 `orphan_export_refused` 回答“拒绝”） | 206 项 2 项失败：an unwatched export returned 0 / the caller got fd 77 |
| 绿（`09a711a`） | 206 项全过 |

同时 merge 了 V4 的第四轮改动（Q-9 预算、Q-10 虚拟总额、Q-11、P0 libcuda 缺失不退出），合并后 `test_vk_alloc` 244 项、
孤儿与新增的 `test_cuda_absent`、`test_nspid_parse` 全过；提交前检查全过。

**真机**（RTX 2080 Ti / 595.84，O3 `3019a05`）：`run_orphan_vulkan.sh` 3 项 rc=0——孤儿与对照组同在第 4 轮被拒（对照 3 块），
不限额时不拒；关闭 fd 后分配恢复；CUDA 导入 Vulkan 导出的 OPAQUE_FD 成功。注册失败的拒绝路径真机上无法稳定制造（要让登记表
不可用），由单测覆盖。

### 第五轮：整体审查修复与 Q-28（失败语义、1024 槽、高水位、版本进文件名）

**整体审查修复**：
- L-2：认领不到槽时，新建的 epoll 与哨兵 eventfd 现在会关掉。此前每次被拒的登记泄漏 2 个 fd；红测试中 5 次泄漏 10 个。
- L-8：没有释放过组的槽不读 `/proc` fdinfo。
- L-1：只在设了显存限额的卡上跟踪可导出分配（CUDA 与 Vulkan 两侧）。

**Q-28 的失败语义**：
- 基础设施故障一律放行，导出照常成功，每种原因每个进程记一次 ERROR，并且计数（`orphan_unwatched_count`）。共五种原因：登记表建不起来或映射不了、登记表锁被他人持有超过约 100 ms、1024 个槽都被活进程占着、epoll 实例建不起来、内核 epoll 监视上限或内存不足（`EPOLL_CTL_ADD` 返回 ENOSPC 或 ENOMEM，`fs.epoll.max_user_watches` 按 uid 共享）。
- 只有 fd 本身被 epoll 拒收（例如 EPERM，不可轮询；或 EBADF）才拒绝导出。
- 第二次补充审查后又改了几处：
  - 打不开锁文件记为“登记表不可用”，不再记为“锁被占”；
  - 检查方拿到读锁后再读高水位；
  - 导出路径的映射失败只记一条 ERROR，不再先打一条 WARNING。

**槽位与布局**：
- 槽位 1024 个，等于 `MAX_PIDS`。文件 288 KiB，是稀疏文件。
- 表头的 `high_water` 只增不减；认领时优先复用低号的空槽或死进程的槽；检查方只复制、只遍历 `[0, high_water)`。
- 布局版本 2，写进文件名：`orphan_registry.v2.config`。

**单测**（无 GPU）：
- `test_orphan_registry` 共 1069 项（以开发容器为准，root 运行时跳过一项）。覆盖：
  - 200 个导出进程分批启动，全部登记；高水位等于最高的在用槽号；死进程的槽被复用，高水位不变；后 50 个进程（全在原 64 槽之外）的孤儿全部计入；
  - 槽满、锁被别的进程占住、登记表建不起来、登记表打不开四种情况都放行，按原因计数，只记一条 ERROR；
  - epoll 错误码分类；fd 被 epoll 拒收仍返回负值。
- `test_orphan_export_refusal` 共 34 项：登记表坏掉时 CUDA 导出成功、fd 还开着、ERROR 只有一条；驱动桩返回普通文件 fd 时导出被拒、fd 被关。

**8 线程检查方基准**（测试机 CPU；每个导出进程都释放过一个组，所以它的槽一定会被读）：

| 导出进程数 | 改动前（64 槽）平均 / p99 µs | 改动后平均 / p99 µs |
|---|---|---|
| 0（没有登记表，对照第四轮 Q-17 的 4～7 µs） | 6.11 / 17.39 | 7.80 / 22.19 |
| 4 | 143.8 / 394.6 | 134.2 / 364.9 |
| 60 | 1155.4 / 1716.9 | 1129.8 / 1350.1 |
| 200 | 只有 63 个能登记 | 3859.0 / 6398.8，200 个全部登记 |

并发少时没有变慢。200 个都释放过组的活槽，每次查询约 3.9 ms，主要花在逐个读 fdinfo 上，与槽数成正比。

**真机故障注入**：数据在 Vulkan 设计文档 §9.4 的第五轮一节。槽满、锁超时两种情况从“PyTorch 报错并挂起”变为 10/10 正确；混用 root 与非 root 从来不会触发。

**S0 探针并入本分支后复跑**：`orphan_probe.c`、`run_s0.sh` 原先只在 spike 分支上，现已合入本分支（上面“方法”一段引用的就是这两个文件）。
在合入后的提交上，于双卡 RTX 2080 Ti / 595.84 宿主机的第一张卡上整套重跑 `run_s0.sh`（rc=0）。
与同一台机器上用 spike 分支跑的那次逐行比对：除 fd 号、PID、uid、fdinfo 条目的先后顺序外，所有 RESULT / VERDICT 行都相同。

- S0-1 PASS。
- S0-2：dup、dup2、SCM_RIGHTS、编号复用的每一步，注册数与设备用量的变化都和上次一样。
- S0-3：同 uid、root 能读；非 dumpable 时同 uid 被拒、root 能读；不同 uid 被拒。
- S0-4 的字节数与上表完全相同：Vulkan / CUDA 孤儿 1 GiB 都是 v1、v2 增量 +1073741824；关掉 fd 后回到 0；v2 空闲时 9371648。
- S0-5：每次读取的 p50，2 次注册约 15 µs，17 次约 28 µs，257 次约 488 µs，与上次相同。
- S0-6：导出方释放后再打开，返回 1（CUDA_ERROR_INVALID_VALUE）；其余三步都返回 0。

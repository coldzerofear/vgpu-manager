# lupine 环境变量参考（供 vgpu-manager 远程 GPU 设计使用）

> 来源：GitHub 仓库 `coldzerofear/lupine`（我们的 fork，上游 `lupinemachines/lupine`） 源码逐处核对（含 README 已记录与代码内未记录项）。
> 用途：为 vgpu-manager 的远程 GPU 注入层、lupine-server 部署、测试与排查提供权威配置语义。
> 关联：设计文档 `docs/remote_gpu_pool_research_design.md`（§2.2 lupine 概览、§6.2.1 会话判别、§7 版本分发）。

---

## 0. 约定

- **作用域**：`client`=lupine CUDA/NVML shim（客户端进程）；`server`=`lupine_driver_server`；
  `python`=`python/lupine` 包；`deploy`=镜像/脚本的部署约定（shim 进程不读取）。
- **默认值**以代码实测为准（不只看 README）。
- 以 `LUPINE_` 开头的**编译期宏**（`LUPINE_CUDA_VERSION`、`LUPINE_RPC_*`、`LUPINE_ROUTE_*`、`LUPINE_LOG_*`
  等）**不是环境变量**，见 §4。

---

## 1. 连接与会话

### `LUPINE_SERVER`
| | |
|---|---|
| 作用域 | client（CUDA shim `client.cpp:8215` 与 NVML shim `nvml_client.cpp:104`） |
| 默认 | 无（未设置则连接失败） |
| 语义 | 逗号分隔的 `host[:port]` 端点列表（最多 16 个）。可选 `https://`（TLS，经终止代理，默认端口 443）
  或 `http://`（默认端口 14833）。设备按 server 顺序平铺成虚拟序号。连接在**首次 CUDA/NVML 初始化时**建立，
  进程内后续改动不生效。 |

**对设计的意义**：注入层（device-plugin/DRA Allocate）必须给远程 pod 设置 `LUPINE_SERVER=<gpu-node>:14833`；
多节点资源池时可用逗号列表。

### `LUPINE_PORT`
| | |
|---|---|
| 作用域 | server（`server.cpp:545`） |
| 默认 | `14833` |
| 语义 | server 监听端口。值须为 1–65535（非法直接退出，防 atoi 回退到 0）。绑定 `INADDR_ANY`。 |

### `LUPINE_SESSION`（lupine ≤ v2.1 的客户端读取）
| | |
|---|---|
| 作用域 | client（`h2.cpp:711`）→ server（`h2.cpp:525, 850-857`） |
| 默认 | 无（连接不携带会话头） |
| 语义 | 稳定的连接标识。客户端作为 HTTP/2 请求头 `x-lupine-session` 发送；server 每连接解析进各自 transport 的
  `session_id`，子进程经 `rpc_http2_session_id(&conn)` 读取。**目前 lupine 仅用于 checkpoint 恢复**
  （`server.cpp:421-429`），不参与任何记账/过滤。 |
| 版本 | lupine v2.2 起（上游 #1182）客户端**不再读取**本变量，改读 `LUPINE_WORKLOAD_ID`（见下）。 |

**对设计的意义（核心）**：这是方案 C 的**容器判别基础**——注入层给容器所有进程设同一会话令牌，
server 子进程据此派生 `VGPU_CONFIG_PATH`（设计 §6.2.1）。**session id 客户端可控，必须消毒 + 控制面签发令牌 + fail-closed。**

**vgpu-manager 的做法**：同一个会话令牌**同时注入 `LUPINE_SESSION` 和 `LUPINE_WORKLOAD_ID`**（device-plugin
Allocate、DRA CDI、DRA NRI 三条路径一致），两个变量都长期保留：旧 shim 读前者，新 shim 读后者。会话目录仍以令牌命名，
agent SessionStore、监控采集、library 的 C 逻辑都不变。

### `LUPINE_WORKLOAD_ID`（lupine ≥ v2.2 的客户端读取）
| | |
|---|---|
| 作用域 | client（`transport.cpp:798-804`）→ server（请求头 `x-lupine-workload-id`，`h2.cpp:548`）；另被监控读取（`monitor_client.cpp:114`） |
| 默认 | 未设置时回退为本机 `/proc/sys/kernel/random/boot_id`（同机所有进程、所有容器共用同一个值） |
| 语义 | 连接的工作负载标识。客户端作为请求头 `x-lupine-workload-id` 发送；server 把它作为 checkpoint provider 的
  `restore(connection_id)` 参数（即 `library/src/checkpoint_provider.c` 收到的会话 id）；**同时**作为 `/metrics` 的
  `client_id` 标签值（未设置时 `client_id` 是进程号）。经隧道连接时也写进 CONNECT 请求头（`transport.cpp:350-352`）。
  须为合法 UTF-8、≤ 256 字节、无控制字符和首尾空格，非法值被忽略。 |

**对设计的意义**：远程 pod 若**只有** `LUPINE_SESSION`（例如 v2.2 之前创建的 pod 换上了新 shim），新 shim 会发出 boot_id。
provider 的 `restore()` 先幂等建出以 boot_id 命名的会话目录，再因目录里没有配额（`apply_visible_devices()` 读不到
`vgpu.config`）拒绝连接（fail-closed）。这个空目录没有 owner 标记，agent 的周期 GC 会把它当作不完整会话删掉，但客户端
每次重连都会再建出来。因此必须注入本变量；取值与 `LUPINE_SESSION` 相同（见上）。

### `LUPINE_CHECKPOINT_LIBRARY`
| | |
|---|---|
| 作用域 | server（`server_checkpoint.cpp:80`） |
| 默认 | `liblupinecr.so.0` → `liblupinecr.so`（找不到则 checkpoint 禁用，server 正常排空退出） |
| 语义 | 覆盖 checkpoint provider 库路径。provider 是实现 `lupine_checkpoint_provider_v1`（`checkpoint_provider.h`，
  符号 `lupinecr_get_lupine_provider_v1`）的外部插件，lupine 仅 `dlopen` 它（`server_checkpoint.cpp:78-126`）。 |
| 制品 | **lupine 仓库不构建、不发布 `liblupinecr` 编译制品**（CI workflow 均无此产出；`CMakeLists.txt:251-257`
  只把 `test/test_checkpoint_provider.c` 编成测试用的 no-op provider）。需要 checkpoint 能力的部署方须**自研/自建**
  provider 并放到 `LD_LIBRARY_PATH` 或经本变量指定。 |

---

## 2. 路由与本地 GPU

> **2026-12 更正**：从上游 #721（提交 `0895213`，lupine v2.1.0 起）客户端不再读取 `LUPINE_DISABLE_LOCAL`，设置它**不再生效**。真正防止本地路由的是：远程 Pod 注入 `NVIDIA_VISIBLE_DEVICES=void`（容器运行时不注入真驱动），且业务镜像里不能自带真 `libcuda.so.1`——lupine 客户端只按能否 dlopen 到真 libcuda 判断有没有本地 GPU（`lupine_local_cuda_available`）。
> 同样，`LUPINE_DRIVER_VERSION_OVERRIDE` 从上游 #685（提交 `0d343ce`，lupine v2.0.0 起）不再生效。下面两节保留为历史记录。

### `LUPINE_DISABLE_LOCAL`（已过时：v2.1.0 起不再生效）
| | |
|---|---|
| 作用域 | client（`client.cpp:651`） |
| 默认 | 未设置 = 启用本地 GPU（若检测到真 libcuda 则加入设备表，且排在远程之前） |
| 语义 | 置为任意非 `0`/`false`/`no` 值即**禁用本地 GPU 探测**，设备表只含远程设备。 |
| 语义细节 | 由 `lupine_env_enabled` 判定（`client.cpp:641-645`）。 |

**对设计的意义（历史，已过时）**：~~所有远程验收/生产客户端必须设 `LUPINE_DISABLE_LOCAL=1`~~。否则同机/有 GPU 的客户端
会把设备 0 路由到本地（`routing.cpp:226-244`），CUDA 调用根本不经过 server（设计 §4.3.2 实测教训）。本地路由这个
风险本身仍然存在，但现在要靠"客户端拿不到真 libcuda"来避免，见本节开头的更正。

### `LUPINE_REAL_LIBCUDA`
| | |
|---|---|
| 作用域 | client（`client.cpp:654`） |
| 默认 | 依次尝试 `/usr/lib/x86_64-linux-gnu/libcuda.so.1`、aarch64 变体、`/usr/lib64/libcuda.so.1`、
  `/usr/lib/wsl/lib/libcuda.so.1` |
| 语义 | 覆盖"本地真 libcuda"路径，供 lupine-client 探测本地 GPU / 本地路由用。vgpu-manager 纯远程场景通常不设。 |

### `LUPINE_DRIVER_VERSION_OVERRIDE`（已过时：v2.0.0 起不再生效）
| | |
|---|---|
| 作用域 | client（codegen `gen_client.cpp:97, 112`） |
| 默认 | 无（返回 server 真驱动版本） |
| 语义 | 若设置，`cuDriverGetVersion` 返回 `atoi(value)`，覆盖 server 驱动版本。用于蒙混 cudart 的最小驱动版本校验。 |
| 风险 | 伪造版本可能让 cudart 走不存在的 API 路径，慎用。 |

---

## 3. 符号面 / 日志 / 统计 / Python

### 符号面（默认值以代码为准）

| 变量 | 默认 | 语义 | 位置 |
|---|---|---|---|
| `LUPINE_STUB_MISSING` | **启用**（未设置即启用；设 `0` 才禁用） | `dlsym` 遇到未知 `cu*` 时返回生成的报错 stub 而非 NULL | `client.cpp:160-166` |
| `LUPINE_STUB_PRIVATE_EXPORTS` | 禁用（需显式设非 `0`） | 启用 stub 私有导出仿真 | `client.cpp:2608-2614` |
| `LUPINE_REMOTE_PRIVATE_EXPORTS` | **启用**（设 `0` 才禁用） | 启用远程私有导出表 | `client.cpp:2616-2622` |
| `LUPINE_PRIVATE_EXPORT_TABLES` | 无 | 逗号分隔 `uuid:tableid`，配置私有导出表映射 | `client.cpp:2860-2874` |

> 这组变量面向 `cuGetExportTable` 等私有/调试面，vgpu-manager 场景保持默认即可。

### 日志 / 调试

| 变量 | 默认 | 语义 | 位置 |
|---|---|---|---|
| `LUPINE_LOG_LEVEL` | `debug` | `none`/`0`、`error`/`1`、`debug`/`2`；控制 `LUPINE_LOG_ERROR/DEBUG`（stderr） | `lupine_log.h:22` |
| `LUPINE_TRACE` | 关 | `0`/空=关；`1`=stdout；`2`=stderr；其他非空=文件路径（追加）。**client/server 共用**；`LUPINE_SERVER_TRACE` 已废弃 | `lupine_log.h:44` |
| `LUPINE_DEBUG` | 关 | 启用 HTTP/2 层调试；trace 开启时自动启用 | `h2.cpp:430-435` |

### 统计

| 变量 | 默认 | 语义 | 位置 |
|---|---|---|---|
| `LUPINE_RPC_STATS` | 无 | 设置后把每 RPC op 的 `op<TAB>count<TAB>wait_ns` dump 到该文件 | `rpc.cpp:362-380` |

### Python 适配器（可选）

| 变量 | 默认 | 语义 | 位置 |
|---|---|---|---|
| `LUPINE_LIBCUDA` | 仓库内 `../build/libcuda.so.1` | `lupine.connect()` 用 `ctypes.CDLL` 提前加载的 shim 路径 | `python/lupine/__init__.py:95` |
| `LUPINE_LIB` | `/opt/lupine/lib/libcuda.so.1`（镜像内） | **部署约定**，供镜像/test 脚本引用 shim 路径；C shim 进程本身不读取 | `Dockerfile:118-119`、`local.sh:220` 等 |

---

## 4. 易混淆项：编译期宏 ≠ 环境变量

以下以 `LUPINE_` 开头但**不是环境变量**，勿在部署时设置：

- `LUPINE_CUDA_VERSION`（编译期注入的 CUDA 版本，作为 `x-lupine-cuda-version` 响应头发给客户端）
- `LUPINE_RPC_*`（RPC op id，CRC32 哈希）
- `LUPINE_ROUTE_LOCAL/REMOTE/INVALID/UNKNOWN_DEVICE`（路由枚举）
- `LUPINE_LOG_LEVEL_NONE/ERROR/DEBUG`、`LUPINE_LOG_AT` 等（日志枚举/宏）
- `LUPINE_COMPRESS_BLOCK_BYTES`、`LUPINE_EVENT_QUERY_BATCH_MAX`、`LUPINE_DEVICE_SNAPSHOT_NAME_BYTES` 等（常量）

---

## 5. 对 vgpu-manager 远程 GPU 设计的使用矩阵

| 设计环节 | 需要设置/依赖的变量 | 说明 |
|---|---|---|
| 客户端注入（DRA/device-plugin Allocate） | `LUPINE_SERVER`、`LUPINE_SESSION` + `LUPINE_WORKLOAD_ID`（同值）、`NVIDIA_VISIBLE_DEVICES=void`；另外仍注入 `LUPINE_DISABLE_LOCAL=1`（v2.1.0 起已不生效，代码里带 TODO 待删） | 连哪、是谁（新旧 shim 各读一个）；强制远程靠 `void` 与镜像不带真 libcuda（§2） |
| 容器判别（方案 C §6.2.1） | `LUPINE_WORKLOAD_ID`（v2.2+）/ `LUPINE_SESSION`（≤ v2.1） | server 子进程据其派生 `VGPU_CONFIG_PATH`；消毒+令牌+fail-closed |
| server 部署（GPU 节点） | `LUPINE_PORT` | 默认 14833，节点网络放行 |
| 验收测试（§4.3.2） | ~~`LUPINE_DISABLE_LOCAL=1`~~（已不生效） | 用拿不到真 libcuda 的客户端（无 GPU，或 `NVIDIA_VISIBLE_DEVICES=void` 且镜像不带真 libcuda），否则远程路径不执行 |
| cudart 版本校验兜底 | ~~`LUPINE_DRIVER_VERSION_OVERRIDE`~~（v2.0.0 起已不生效） | 依赖 server 驱动版本 ≥ pod cudart（§7.2） |
| 排查/性能 | `LUPINE_TRACE=2`、`LUPINE_LOG_LEVEL=debug`、`LUPINE_RPC_STATS=<file>` | 追踪链路、RPC 耗时 |
| 混合本地+远程 | `LUPINE_REAL_LIBCUDA`（客户端能加载到真 libcuda 即启用本地） | 设备表本地在前、远程在后 |
| server 侧会话校验（**必需**） | `LUPINE_CHECKPOINT_LIBRARY` | vgpu-manager 通过它加载内置在 `libvgpu-control.so` 里的 checkpoint provider：`restore()` 校验会话并为连接设置会话配置，会话配额不存在就拒绝连接（fail-closed）。两份 server yaml 都设为 `$(CONTAINER_MANAGER_DIR)/driver/libvgpu-control.so`（`CONTAINER_MANAGER_DIR=/etc/vgpu-manager`），并用同一个路径做 `LD_PRELOAD`。不设的话 provider 不会运行，连接拿不到会话配置；server 设了 `VGPU_REMOTE_MODE=1`，库在远程模式下没有会话即 fail-closed，远程 GPU 不可用（原写法"checkpoint 不用、vgpu-manager 不依赖 checkpoint"已过时） |

> 注：会话令牌（`LUPINE_SESSION`/`LUPINE_WORKLOAD_ID` 的值）在我们设计中应由**控制面签发不可预测令牌**（设计 §6.2.1），
> 而非裸 pod UID，因为 lupine 对 session id 完全不做校验。v2.2 起令牌会出现在 `/metrics` 上，见 §6.4。

---

## 6. lupine v2.2 适配与运维须知

lupine v2.2.1 有两处上游变更影响 vgpu-manager：#1182（客户端改读 `LUPINE_WORKLOAD_ID`，见 §1）与 #1187
（lupine-server 不再内嵌、下发客户端 bundle，`/.well-known/lupine/client/v1/<platform>` 与
`LUPINE_CLIENT_ETAG`/`LUPINE_CLIENT_PLATFORM` 的 426 构建校验一并删除）。vgpu-manager 已删除整条 bundle 链路
（agent 的 `FetchClientBundle`、插件侧下载/安装/etag 比对、`--ignore-client-shim-etag` 参数）。

### 6.1 client 制品：init 容器预置是必需的

- client shim 只能由消费节点（DRA 模式下 GPU 节点本机消费也算）上的 **init 容器预置**到
  `<manager-dir>/driver/<CUDA 版本>/`；插件不再下载。没有满足条件的版本目录时，NodePrepare / Allocate 失败并由 kubelet 重试。
- classic 模式的合并部署（GPU 节点的 server 设备插件同时开 `--remote-consumer`）也一样需要这些 init 容器，但
  `vgpu-manager-deviceplugin-server.yaml` 里没有，必须手动加：见 `deploy/classic-remote/README.md` 的"合并部署"一段。
- 选版规则不变（`StageClientArtifact`，取不超过上限的最高版本目录），两种模式的上限来源不同：
  - DRA：**≤ min(节点驱动 CUDA 上限, server 构建 CUDA 版本)**，两者都取自 ResourceSlice 的设备属性；
  - classic consumer：**≤ agent 报告的 server CUDA 版本**（节点 endpoints 注解里的 `serverCudaVersion`），不另看驱动上限。
- **client 与 server 镜像必须来自同一个 lupine release。** 426 校验已经没有了，版本不一致不会在建连时被拒绝，
  只会表现为运行时错误（未知 RPC、协议解析失败等）。升级时两边一起换 tag。
- **部署用固定 release tag**：`lupine-{client,server}-static:v<release>-cuda-<版本>`（当前 `v2.2.2`），由 fork 发布
  GitHub Release 时生成，之后不再变。不带 release 前缀的 `cuda-<版本>` 是浮动 tag，fork 的 main 每推送一次就被覆盖
  （例如 fork 同步上游后，旧部署一重启就会拉到不兼容的新协议），不要用于正式环境。
- **init 容器的配置**：仓库里的 yaml 默认只有一个 init 容器 `shim-install`，装 13.3.1，与默认的 server 镜像一致。
  - 换版本：同时改镜像 tag 和 env `ARTIFACT_VERSION`（= 版本目录名，与镜像 tag 里的 CUDA 版本一致）。
  - 追加版本：复制整个 init 容器，改成唯一的容器名（k8s 要求，如 `shim-install-12-9`）、镜像 tag 和 `ARTIFACT_VERSION`；
    脚本保持逐字相同。删掉某个版本的 init 容器时按 §6.3 手动删掉节点上对应的目录。
  - env `ARTIFACT_SRC` 是制品在镜像里的目录（默认 `/artifacts`）。制品镜像换了目录布局时只改它，不用改脚本。
  - **server 用 12.9.1 / 11.8.0 镜像（老驱动）时，必须有不高于它的 client 版本**：只装 13.3.1 时选不到任何版本，
    Allocate / NodePrepare 失败。做法是把 client 换成同版本，或追加对应版本。
- **init 容器的行为（2026-12 起）**：脚本对镜像里的 `$ARTIFACT_SRC` 与节点上的 `<manager-dir>/driver/<ARTIFACT_VERSION>/`
  各算一份清单（所有文件的相对路径 + sha256，符号链接记 `readlink` 目标，按 `LC_ALL=C` 排序；只用 sha256，
  不比较权限；排除插件自己写的 `remote-ld.so.preload` 与 `remote-ld.so.preload.tmp`，这个文件名必须与
  `consts.go` 的 `RemoteLdPreload` 同步），再比较两份清单的 sha256：
  - **一致**：什么都不做直接退出。重启 DaemonSet 不再原地重写同名 `.so`（运行中的 pod 已把它们 mmap 进内存，
    原地重写可能导致 SIGBUS）。
  - **不一致或目标目录不存在**：复制到 `.install-<版本>-<时间戳>/` 并重新算清单校验 → 目标目录存在则改名为
    `.stale-<版本>-<时间戳>/`（**不删除、不原地覆盖**：运行中 pod 的 bind mount 跟随 inode，改名后仍挂着原内容）→
    把新目录改名为目标目录。新 release 已经不带的旧 shim 因此不会留在版本目录里（插件按前缀 glob 生成 preload
    列表，留下就会被一起预加载）。
  - `set -eu`，任何一步失败（源不可读、复制失败、校验不一致、`.stale` 名字已被占用、`ARTIFACT_VERSION` 或 `ARTIFACT_SRC` 未设或为空）
    都以非 0 退出，目标目录保持原样，残留的 `.install-*` 由 EXIT trap 删除；init 容器失败后由 kubelet 重启重试。
  - 脚本里的 `$(...)` 都是 shell 命令替换。k8s 只会把 `$(合法环境变量名)` 当作变量引用替换，这些括号里都含空格或
    引号，不会被改写，所以没有用 `$$(` 转义（验证见 §6.1.1）。
- **替换版本目录之后**：
  - **正在运行的容器**继续用旧内容：它挂载的是旧目录的 inode，旧目录改名成 `.stale-*` 后仍在，内容不变。
  - **重启的容器**（包括同一 pod 里后启动的容器）按路径重新挂载，拿到的是**新内容**。已 prepare 的 claim 的 CDI spec、
    kubelet 缓存的 Allocate 结果都写着版本目录下的路径，不会重新选版。新目录里没有 `remote-ld.so.preload`，
    由插件启动时重新生成：DRA inject 驱动在注册到 kubelet 之前、设备插件 consumer 角色在插件构建时（早于注册），
    对每个可选的版本目录调用一次 `RefreshLdPreloadFiles`，内容没变就不重写。失败分两类：
    - 某个目录**缺必需的 shim**（`libcuda.so*`/`libnvidia-ml.so*`）：只打 Warning、继续处理其他目录，不影响启动
      （这是制品本身的固定属性，那个版本被选中时 prepare 自然报错）；
    - **环境故障**：artifacts 目录读不了或不存在（init 容器一定会先建好它，不存在说明部署有问题），或者 preload 文件
      写入、改名失败：插件**启动失败**（DRA inject 驱动与 consumer 设备插件都以非 0 退出），由 k8s 退避重试。
      排查时看插件日志里的 `refresh client artifact preload lists` / `refresh the preload list of client artifact`。
      **任何一个**版本目录写不进 preload，整个插件进程都会启动失败，哪怕这个版本永远不会被选中；classic 合并部署
      （`--remote-server --remote-consumer` 同一进程）时 server 角色也会一起停。这是有意为之：写入失败是环境故障
      （权限、只读挂载、磁盘满），启动时暴露出来，比带着隐患注册后让容器在重启时才失败要好。
    init 容器总是在插件之前运行，所以每次替换都能补上。
  - 所以重启后的老 pod 容器会以新 client 连原来的 server：**client release 必须和 server 一起换**，
    这也是 §6.3 要求先删掉所有远程 pod 的原因之一。
- **已知边界**：
  - 新 release 如果不再带 `nvidia-smi`，老 pod 里重启的容器会因为 `nvidia-smi` 的挂载源不存在而起不来
    （CreateContainerError），只能删掉 pod 重建。
  - 清单比对不包括文件权限：新 release 只改了权限、内容不变时，节点上的文件不会更新。这是有意的取舍。
  - **一个节点只能部署一种模式**：classic consumer（`vgpu-manager-deviceplugin-consumer.yaml`）与 DRA inject
    （`vgpu-manager-dra-remote-inject.yaml`）共用节点上同一个 artifacts 目录（`<manager-dir>/driver/`）。如果同一节点两种都部署，
    一边的 init 容器替换了版本目录后，另一边正在运行的插件不会重新刷新 preload 列表（只在自己启动时刷新），那一边已有 pod 的容器重启后会因为挂载的 `remote-ld.so.preload` 不存在而起不来（CreateContainerError）。两个 DaemonSet 的 nodeSelector 不要同时命中同一个节点。

#### 6.1.1 init 容器脚本测试记录（2026-12-02）

- **环境**：本机没有容器运行时，从 Docker Hub registry 直接下载 `busybox:stable-glibc`（amd64 manifest
  `sha256:b7f3d86d…e29f`，单层，层 sha256 与 digest 核对一致），解出 BusyBox v1.36.1；与 `lupine-client-static`
  的基础镜像相同。测试时 `PATH` 只含该镜像 `/bin` 下的 applet，用 `env -i PATH=<rootfs>/bin ARTIFACT_VERSION=13.3.1
  <rootfs>/bin/sh -c "<脚本>"` 运行，和 init 容器的 `sh -c` 一致。非 root（uid 1000）运行，权限类故障才能复现。
- **与实际镜像的对应关系**（2026-12-02 核对）：部署里用的 `ghcr.io/coldzerofear/lupine-client-static:cuda-13.3.1` 与
  `cuda-12.9.1`（amd64）的第一层都是 `sha256:034d6572…c50e8`，与上面测试用的 `busybox:stable-glibc` 层逐字节相同，
  里面同样是 BusyBox v1.36.1，`mv --help` 列出 `-T`。所以测试跑的就是这两个镜像里的 busybox。新增的 client 镜像 tag 如果
  基于更老的 busybox，要先确认 `mv -T` 可用，否则 init 容器第一次替换目录时会因为不认识参数而失败。
- **方法**：脚本原文只改 `src=/artifacts`、`root=/target` 两行指向每个场景独立的沙箱目录（测试驱动会断言 diff 恰好
  这两行）；源目录放 `libcuda.so.1`、`libnvidia-ml.so.1`、`.loadtest-passed` 和符号链接 `libcuda.so -> libcuda.so.1`。
- **结果**：第一轮（2026-12-02，脚本用普通 `mv`）14 项全部通过。同日脚本里的三处 `mv` 改为 `mv -T` 后重跑，并新增场景 j，15 项全部通过；对照组把 `-T` 去掉，只有 j 失败（新目录被挪进了重新出现的目标目录里），说明 j 能测出 `-T` 的作用。

| 场景 | 操作 | 结果 |
|---|---|---|
| a 首次安装 | 目标目录不存在 | rc=0，`installed`；内容与符号链接正确，无 `.stale-*`/`.install-*` 残留 |
| b 内容相同重跑 | 直接重跑 | rc=0，`unchanged`；目录 inode 不变，无 `.stale-*` |
| c 只多 preload 文件 | 目标里加 `remote-ld.so.preload` 和 `.tmp` | rc=0，`unchanged`；inode 不变，preload 文件保留 |
| d 文件内容变化 | 改源 `libcuda.so.1`；先用一个 fd 打开旧文件模拟运行中 pod | rc=0，`installed`；旧目录（原 inode）改名为 `.stale-13.3.1-<ts>`，内容仍是旧版，已打开的 fd 读到旧内容；新目录是新内容且没有 preload 文件 |
| e 目标多出旧 shim | 目标里加源没有的 `libcublas.so.12` | rc=0，替换；新目录里没有该文件，1 个 `.stale-*` |
| f 符号链接指向变化 | 源 `libcuda.so` 改指 `libnvidia-ml.so.1` | rc=0，替换；新目录链接指向新目标 |
| g1 源目录不可读 | `chmod 000` 源目录（同时源内容已变） | rc=1，`cannot read client artifact`；目标 inode/内容不变，无残留 |
| g2 源里单个文件不可读 | `chmod 000` 一个源文件（`find` 成功、算哈希失败） | rc=1；目标不变，无残留 |
| g3 源不可读且目标为空目录 | 防"两边都算出空清单"误判一致 | rc=1，没有输出 `unchanged` |
| g4 目标根目录只读 | `chmod 555` 目标根目录 | rc=1（mkdir `.install-*` 失败）；目标不变 |
| g5 复制到一半失败 | 注入假 `cp`：只复制一个文件后 exit 1 | rc=1；目标不变，半成品 `.install-*` 被 EXIT trap 删除 |
| g6 复制"成功"但内容不对 | 注入假 `cp`：复制后篡改一个文件 | rc=1，`does not match the source`；目标不变，无残留 |
| h 同一秒内第二次替换 | 预先占用 `.stale-13.3.1-<当前秒>` | rc=1，`already exists, retry later`；目标不变，没有被 `mv` 挪进已有目录里 |
| i 未设 `ARTIFACT_VERSION` | `env -i` 不传该变量 | rc=2；不写任何文件 |
| j 最后一次改名前目标目录又出现了 | 注入假 `mv`：旧目录挪成 `.stale` 之后，模拟另一个实例抢先建好目标目录 | rc=1，`mv -T` 拒绝改名（`File exists`）；目标目录里没有嵌套的 `.install-*`，半成品被 EXIT trap 删除 |

- **`set -e` 下 `[ -e ] && mv` 的行为**（同一 busybox 实测）：`&&` 左边为假时不会触发 `set -e`，脚本继续执行；但如果
  它是脚本最后一条命令，整个脚本以 1 退出。参考写法里它后面还有命令所以不出错，但容易被后续修改踩到，已改成 `if`。
- **参考脚本另外改了几处**：
  - 清单不再放在管道里算。`find`/`sha256sum` 的失败在管道中间会被吞掉，源不可读时可能算出空清单，
    和空目标目录"一致"（g3）。
  - 复制后重新算清单校验（g6）。
  - `.stale-*` 名字已存在时失败（h）：否则 `mv` 会把目录挪进去而不是改名。
  - 第二个 `mv` 失败时把 `.stale` 挪回原位。
  - 三处 `mv` 都用 `-T`（busybox 支持，见 `mv --help`）：目标已经是目录时拒绝，而不是把源挪进去（j）。
- **k8s `$(...)` 展开**：用 k8s v1.37.2 kubelet 自己的 `ExpandContainerCommandAndArgs` 展开 4 个 init 容器的
  args（env 含 `ARTIFACT_VERSION` 和一个 service link 变量），结果与原文逐字相同。另外记录了展开时实际查询的
  9 个"变量名"（如 `date +%s`、`manifest "$src"`），全部含空格或引号，不可能是合法的环境变量名。
- **YAML 校验**：两个 yaml 用 `k8s.io/apimachinery` 的 YAML 解码器按 `apps/v1 DaemonSet` 解析通过；4 个 init 容器的
  脚本逐字相同，且与测试的脚本文件逐字相同；`ARTIFACT_VERSION` 与镜像 tag 一致。

**复测（2026-12-02，`ARTIFACT_SRC` 改造后）**：脚本只改了一行，`src=/artifacts` 改为 `src="${ARTIFACT_SRC:?ARTIFACT_SRC must be set}"`；
init 容器只留一个 `shim-install`（13.3.1），并新增 env `ARTIFACT_SRC=/artifacts`。

- **环境与方法**：这次没能下载 `busybox:stable-glibc`（环境策略禁止拉取外部镜像），改用本机 `dash`。
  `${VAR:?msg}` 是 POSIX 语法，busybox ash 与 dash 行为相同；其余逻辑未改，上一轮的 busybox 结论仍然有效。
  - 从 yaml 里提取出的两份脚本逐字相同。测试时只把 `root=/target` 一行改成指向沙箱目录（diff 恰好这一行）。
  - 用 `env -i PATH=/usr/bin:/bin ARTIFACT_VERSION=… ARTIFACT_SRC=… dash run.sh` 运行。
  - fork v2.2.2 的 Dockerfile 里，`client-static` 阶段把制品放在 `/artifacts/`，与默认值一致。
- **结果**：
  - a 首次安装、b 内容相同重跑（目录 inode 不变）、c 只多 preload 文件、d 文件内容变化（旧目录改名为 `.stale-*`，新目录是新内容）、
    i 未设 `ARTIFACT_VERSION`（rc=2）、g1 源目录不存在（rc=1，目标不变）：都与上一轮一致。
  - 新增 k：未设 `ARTIFACT_SRC`，或设为空字符串，rc=2，报 `ARTIFACT_SRC must be set`，不写任何文件。
  - 新增 l：`ARTIFACT_SRC` 指向另一个目录（模拟换了目录布局的制品镜像）时按该目录安装。第一次运行与 d 落在同一秒，
    触发了 h 的保护（rc=1，`already exists, retry later`，目标不变）；把上次的 `.stale-*` 挪开后重跑，rc=0，内容来自新目录。
- **k8s 展开**：没有重跑 kubelet 的 `ExpandContainerCommandAndArgs`（本机模块缓存没有 k8s v1.37.2）。改为按同一规则静态检查：
  - 脚本里没有 `$$`，所以不会被折叠；
  - 9 处 `$(...)` 都含空格或引号，没有一处是合法的变量名；
  - 新加的 `${ARTIFACT_SRC:?…}` 是 `${` 形式，k8s 只展开 `$(…)`，不会碰它。
- **YAML**：用 js-yaml 解析两个文件，DaemonSet 都只有一个 init 容器 `shim-install`；镜像都是 `v2.2.2-cuda-13.3.1`；
  env 都是 `ARTIFACT_VERSION=13.3.1`、`ARTIFACT_SRC=/artifacts`。

### 6.2 遗留文件的手动清理

旧版本的 bundle 下载，以及 init 容器替换版本目录（§6.1），会在节点 artifacts 目录（默认 `/etc/vgpu-manager/driver/`）
留下以下内容，没有任何程序会自动清理：

| 遗留物 | 来源 | 是否影响选版 | 处理 |
|---|---|---|---|
| `.stale-<版本>-<时间戳>/` | 旧版 bundle 替换版本目录时挪开保留；**init 容器替换版本目录时产生**（§6.1）。都是给仍在使用的 pod 留的。每换一次 client release，每个版本都会多留一份完整的 shim 拷贝，**磁盘占用会持续增长** | 否（名字不是版本号） | 用下方脚本确认没有进程再挂载后删除 |
| 没有对应 init 容器的 `<版本>/` 目录 | 删掉了某个版本的 init 容器，但节点上的目录还在（init 容器只管理自己的 `ARTIFACT_VERSION` 目录，不会删别的） | **是**：仍会被选中，旧 release 的 client 会悄悄连上新 server（426 校验已删除，不会在建连时被拒） | 删 init 容器时手动删掉对应目录 |
| `.install-<版本>-*/` | 旧版 bundle 安装中途进程退出留下的临时目录；**init 容器替换版本目录时产生**（正常结束和脚本内失败都会删掉，只有被强杀时才会留下） | 否 | 直接删除 |
| `.bundle-*.zip` | 下载中途进程退出留下的临时文件 | 否 | 直接删除 |
| 版本目录里的 `.etag` 文件 | 标记该目录是 bundle 安装的 | 文件本身否 | **见下方警告，不能只删文件** |

> **警告：带 `.etag` 的版本目录必须整个删除。** 这类目录是旧版自动下载装的，以 server 的完整 CUDA 版本命名
> （例如 `13.3.73/`），内容是**旧 server 内嵌的 client**。它的版本号通常高于 init 容器预置的目录（例如 `13.3.1/`），
> 若参与选版会压过后者；server 升到 v2.2.x 后这份 client 与新 server 协议不兼容。
> 插件现在会**跳过**带 `.etag` 的版本目录（不参与选版），并对每个这样的目录在每个插件进程里打一次 Warning
> （含该目录在插件容器内和节点上的完整路径）；如果节点上只剩这类目录，NodePrepare / Allocate 按"没有可用版本"失败，
> 错误信息里会列出被跳过的目录。这只是兼容升级用的保护（代码里带 TODO，所有节点清理完后会删除），**仍要求手动删除**。
> init 容器只管理自己预置的版本目录，不会替换它。
> 版本目录里的 `.etag` 无法 stat（权限、I/O 错误等，"文件不存在"以外的错误）时，插件同样跳过这个目录并在告警里写明原因：
> 无法确认来源的目录宁可不选，也不挂进容器。

检查与清理：在每个消费节点上执行（DRA 模式下也包括 GPU 节点）。前提是本节点已经没有远程 pod，按 §6.3 的升级顺序
执行时自然满足。

```bash
DIR=/etc/vgpu-manager/driver           # 以部署里 manager 目录下的 driver/ 为准
# 列出遗留物
ls -d "$DIR"/.stale-* "$DIR"/.install-* "$DIR"/.bundle-*.zip 2>/dev/null
ls "$DIR"/*/.etag 2>/dev/null          # 每一行对应一个由 bundle 安装的版本目录
# 清理
rm -rf "$DIR"/.stale-* "$DIR"/.install-* "$DIR"/.bundle-*.zip
for f in "$DIR"/*/.etag; do [ -e "$f" ] && rm -rf "$(dirname "$f")"; done
```

删除 bundle 安装的版本目录后，确保 init 容器预置了覆盖所需 CUDA 上限的版本（必要时重启 DaemonSet 让 init 容器重跑）。

**孤儿版本目录与 `.stale-*` 的核对**（在节点上以 root 执行，root 才能读到所有进程的 `mountinfo`）。`WANT` 填该节点上
DaemonSet 的 init 容器配置的版本，用下面的 kubectl 命令取。`<ds>` 是该节点上带 client shim init 容器（`shim-install`）的那个 DaemonSet：
classic 消费节点为 `vgpu-manager-remote-consumer-plugin`，DRA 为 `vgpu-manager-dra-remote-inject`；classic 合并部署
（server 设备插件同时开 `--remote-consumer`，init 容器手动加在 server 设备插件里，见 `deploy/classic-remote/README.md`）
为 `vgpu-manager-remote-server-plugin`（以 `vgpu-manager-deviceplugin-server.yaml` 里的实际名字为准）：

```bash
kubectl -n kube-system get ds <ds> -o jsonpath='{range .spec.template.spec.initContainers[*]}{.env[?(@.name=="ARTIFACT_VERSION")].value}{"\n"}{end}'
```

```sh
DIR=/etc/vgpu-manager/driver
WANT="13.3.1 12.9.1"                   # 上面 kubectl 的输出，空格分隔
# 1) 每个版本目录都要有对应的 init 容器
for d in "$DIR"/[0-9]*/; do
  [ -d "$d" ] || continue
  v=$(basename "$d")
  case " $WANT " in
    *" $v "*) echo "ok:      $d" ;;
    *)        echo "ORPHAN:  $d (no init container for $v; delete it by hand)" ;;
  esac
done
# 2) .stale-* 的磁盘占用，以及是否还有进程挂着它
du -sh "$DIR"/.stale-* 2>/dev/null
for d in "$DIR"/.stale-*/; do
  [ -d "$d" ] || continue
  n=$(basename "$d")
  if grep -qsF -e "/$n " -e "/$n/" /proc/[0-9]*/mountinfo; then
    echo "in use:  $d"
  else
    echo "unused:  $d (safe to delete)"
  fi
done
```

- 判断"是否还被挂载"的依据（2026-12-02 实测）：bind mount 的源目录被 `mv` 改名后，`/proc/<pid>/mountinfo` 第 4 列
  （mount root）会**跟着变成新名字**，例如 `…/driver/13.3.1` 变成 `…/driver/.stale-13.3.1-1700000000`，单文件挂载的
  `remote-ld.so.preload` 也一样（`…/.stale-13.3.1-1700000000/remote-ld.so.preload`），透过旧挂载读到的仍是旧内容。
  所以按 stale 目录名在所有进程的 `mountinfo` 里查即可。mount root 是相对于所在文件系统根的路径，`/etc` 单独挂载时
  前缀会不同，所以脚本只按目录名匹配；`-e "/$n " -e "/$n/"` 精确匹配目录名，避免 `.stale-13.3.1-1700000000` 误中
  `.stale-13.3.1-17000000001` 这类前缀相同的名字。
- 实测方法：在开发容器里用 `unshare -rm`（用户命名空间，不需要 root）构造挂载：把 `13.3.1/` 和它下面的 preload 文件
  bind mount 到别处，再 `mv` 成 `.stale-13.3.1-1700000000` 并新建 `13.3.1/`；另放一个没人挂载的 `.stale-12.9.1-…` 和一个
  前缀相同的诱饵目录。结果：命名空间内脚本报 `13.3.1-1700000000` 为 in use、其余 unused；命名空间退出（没有进程持有挂载）
  后三个都是 unused；`12.4.1/`（不在 `WANT` 里）报 ORPHAN。同一脚本在 busybox v1.36.1 的 `sh` 下输出相同。kubectl 的
  jsonpath 表达式用 client-go 的 `jsonpath` 包在两个部署 yaml 上验证，输出 `13.3.1`、`12.9.1`；没有在真实集群上执行过。
- 只看进程：如果某个 pod 的容器正处在重启间隙，它此刻不持有挂载，会被报成 unused。删掉也安全：容器重启时是按路径
  重新挂载，拿到的是 `<版本>/` 的新内容（见 §6.1），本来就不会再用 `.stale-*`。

### 6.3 升级须知：server 升到 v2.2.x 时所有远程 pod 必须重建

- 新旧 lupine 协议不兼容；且升级前创建的 pod 只注入了 `LUPINE_SESSION`，换上新 shim 后读不到 `LUPINE_WORKLOAD_ID`，
  会发 boot_id 而被 fail-closed 拒绝（见 §1）。
- 顺序：停掉/删除所有远程 pod → 同 release 升级 server 镜像与 client 制品镜像、升级 vgpu-manager → 按 §6.2 清理节点 →
  重建远程 pod。
- 另一个原因：init 容器替换版本目录后，老 pod 里重启的容器会按路径拿到新 release 的 client（见 §6.1"替换版本目录之后"），
  而它连的可能还是旧 server。先删 pod 再换镜像就不会出现新旧混用。
- 换 client release（init 容器镜像 tag）后，init 容器发现内容不一致会自动替换对应的版本目录（旧目录改名为
  `.stale-*`），**不需要手动删除 init 预置的目录**。需要手动删除的只有 §6.2 里旧版 bundle 留下的带 `.etag` 的目录，
  以及确认无人使用后的 `.stale-*`。
- **删掉某个版本的 init 容器时，必须手动删掉节点上对应的 `<版本>/` 目录**。init 容器不会删除别的版本目录，留下的目录
  仍会被选中，旧 release 的 client 会悄悄连上新 server。
- **升级后核对**：每个消费节点上，每个 `<版本>/` 目录都要有对应的 init 容器（用 §6.2 的核对脚本，ORPHAN 一行都不能有），
  顺带看一眼 `.stale-*` 的磁盘占用。
- `--ignore-client-shim-etag` 参数（两个插件）与 `IGNORE_CLIENT_SHIM_ETAG` 环境变量已直接删除，没有弃用期：命令行里仍传
  该参数会让插件因未知参数启动失败（有意为之，升级前从 DaemonSet 的 args 里删掉）；环境变量则只是不再被读取。
- 旧版 NRI 模式留在 claim 上的 `claim-prepare` 令牌注解不需要处理：它只用于下载授权，从未物化会话，随 NodeUnprepare
  与其他会话注解一起清理。旧节点注解里的 `bundleEtag` 字段会被忽略。

### 6.4 已知安全风险（有意接受）

- lupine 把 `LUPINE_WORKLOAD_ID` 同时作为 `/metrics`（与数据面同在 14833 端口，**无鉴权**）的 `client_id` 标签。
  vgpu-manager 注入的值就是会话令牌，因此**令牌会被公开**：能访问该端口的人都能读到同一台 server 上所有会话的令牌。
- 后果：同一台 server 上的租户可以冒用别人的会话——白用对方的 GPU 和配额、污染对方的记账；但**读不到**对方的数据
  （每条连接是独立子进程、独立 CUDA 上下文）。
- 这是权衡后**有意接受**的风险，代码中不做缓解。
- 待办：收紧 14833 端口的 NetworkPolicy（目前对消费方放行整个端口，`/metrics` 与数据面无法按路径区分）。

### 6.5 每次同步上游 lupine 的检查项

`workload_id` 在我们的部署里就是会话令牌。每次同步 lupine，都要检查它有没有被暴露到新的地方，至少包括：

- 日志（server/client 的 `LUPINE_LOG_*`、`LUPINE_TRACE` 输出）；
- CONNECT 隧道请求头（v2.2.1 已经会写入 `x-lupine-workload-id`，`transport.cpp:350-352`，经代理时代理可见）；
- tracing / 新增的监控指标或标签、状态接口；
- 其他新增的 HTTP 端点或响应头。

发现新的暴露面时，更新本节与 §6.4 的风险描述。

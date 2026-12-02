# deploy/classic-remote：远程 GPU（调度器扩展器 + 设备插件）直铺部署

与 `deploy/classic-local/` 同风格的直接 `kubectl apply` 部署集，跑的是**经典路径**
（scheduler-extender + device-plugin）的远程 vGPU：Pod 在没有 GPU 的消费节点上运行，
CUDA 调用经 lupine 数据面落到 GPU 服务器节点的卡上。集群**不需要 DRA**（`resource.k8s.io`），
1.28 这样的老集群也能用；需要 DRA 版本的同一能力见 `deploy/dra-remote/`。

设计与实现细节见 `docs/deviceplugin_remote_gpu_integration_analysis.md`（§16 为准）。

## 组件与拓扑

| 文件 | 组件 | 部署位置 | 作用 |
|---|---|---|---|
| `vgpu-manager-scheduler.yaml` | kube-scheduler + device-scheduler 扩展器 | 控制面 | 远程 Pod 在**服务器节点**上完成筛选/分配，`predicate-node` = 服务器节点，再把结果映射回消费节点 |
| `vgpu-manager-remote-gpu-server.yaml` | remote-agent + lupine-server + device-monitor（一个 DaemonSet 三容器） | GPU 节点（`vgpu-manager=remote-server`） | 会话物化/回收 + EnsureSession gRPC(:14834)、远程 GPU 数据面(:14833)、指标(:3456，远程容器按会话 PID 归账) |
| `vgpu-manager-deviceplugin-server.yaml` | device-plugin `--remote-server` | GPU 节点（同上标签） | 发布节点设备注册、`remote-server` 角色标签与 `remote-endpoints` 注解、注册 `vgpu-number`；**拒绝一切 Allocate**（本地 Pod 不该来这里） |
| `vgpu-manager-deviceplugin-consumer.yaml` | device-plugin `--remote-consumer` | 消费节点（`vgpu-manager=remote-consumer`） | 注册 `vgpu-number` 槽位、发布 `remote-consumer` 标签；Allocate 时建会话、备客户端 shim、注入环境与挂载 |
| `vgpu-manager-remote-gpu-server-networkpolicy.yaml` | NetworkPolicy（可选） | GPU 节点的服务端 Pod | 只在 `hostNetwork: false` **且**命名空间有 default-deny 时才需要，见"按域名寻址"末尾 |
| `vgpu-manager-webhook.yaml` | device-webhook | 控制面 | 校验 `vgpu-access-mode` 注解与远程 Pod 的 DNS 策略；按节点名给 DaemonSet Pod 生成稳定 hostname（`/pods/hostname`，见"按域名寻址"）。需 cert-manager |

一个进程同时承担两种角色也是支持的：GPU 节点想顺带消费自己的卡，就给同一个 DaemonSet 加上
`--remote-server --remote-consumer`（此时 `vgpu-number` 数量取 `max(本地槽位, --remote-consumer-number)`），
分成两个进程也可以（例如用两个 DaemonSet、不同的 nodeSelector 管理）：kubelet 对同名扩展资源只保留最后注册的那个
插件，所以服务者进程探测到本节点有活着的消费者进程时会把 `vgpu-number` 让给它，只继续发布设备与角色信息；
两个进程各自只维护自己的标签与注解，互不清理。推荐的仍然是一个进程两个开关。

**合并部署（同一个 DaemonSet 开 `--remote-consumer`）必须手动加 client shim 的 init 容器。** lupine v2.2 起 server 不再下发
client bundle，init 容器是 client shim 的唯一来源，而 `vgpu-manager-deviceplugin-server.yaml` 里没有它们。不加的话，
consumer 角色启动时会因为 artifacts 目录（`/etc/vgpu-manager/driver/`）不存在而失败；目录碰巧已存在（例如
`vgpu-manager-remote-gpu-server.yaml` 的 `init-install` 先建好了）时，启动能过，但每次 Allocate 都选不到 shim 而失败。
在 `vgpu-manager-deviceplugin-server.yaml` 的 DaemonSet 里补上（本仓库的 yaml 没有改，需要部署时自己加）：

1. **`initContainers`**：从 `vgpu-manager-deviceplugin-consumer.yaml` 原样复制 `shim-install` init 容器（以及你追加的其他版本），以及它上面的
   说明注释。**脚本必须与 consumer yaml 里的逐字相同**（本仓库两份脚本逐字相同，`docs/lupine_env_reference.md` §6.1.1 的测试测的就是这一份）；
   每个 init 容器只改 env `ARTIFACT_VERSION` 和镜像 tag，两者要对应（`lupine-client-static:v2.2.2-cuda-13.3.1` ↔ `ARTIFACT_VERSION=13.3.1`），
   镜像与 server 镜像同一个 lupine release。
2. **`volumes`**：加上 init 容器用的 `client-artifacts` 卷（`hostPath: /etc/vgpu-manager/driver`，`type: DirectoryOrCreate`）。
   kubelet 会在 init 容器运行前建好这个目录，也就不会出现上面"目录不存在"的启动失败。init 容器把它挂在 `/target`，
   `mountPropagation: Bidirectional`（需要 privileged，照抄 consumer yaml 里 init 容器的 `securityContext` 即可）。
3. **主容器参数**：加 `--remote-consumer`；`--remote-consumer-number` 可选（不写用默认值，`vgpu-number` 取
   `max(本地槽位, --remote-consumer-number)`）。

已经满足、不用改的：主容器的 `manager-root` 卷（`/etc/vgpu-manager`，`DirectoryOrCreate`）及其挂载、
`HOST_MANAGER_DIR=/etc/vgpu-manager`（必须与 `manager-root` 的 hostPath 一致）、`RemoteGPUSupport` 门控、privileged；
ClusterRole 里已有 consumer 角色 Allocate 需要的权限（nodes get/patch、pods list/patch）。
只有再开 `AllocationFailureReschedule` 门控时，才需要把 consumer yaml ClusterRole 里多出的权限一起并进来
（pods create/delete、pods/status update/patch、pods/eviction create、events create/patch/update，供 reschedule 控制器使用）。
`vgpu-manager-remote-gpu-server.yaml` 的 `init-install` 也往 `/etc/vgpu-manager/driver/` 写 `libvgpu-control.so` 等文件，
它只增量复制自己的文件，不会碰版本目录，两者可以共存。

### 节点标签：运维打的 vs 插件发布的

| 标签 | 谁写 | 用途 |
|---|---|---|
| `vgpu-manager=remote-server` / `vgpu-manager=remote-consumer` | **运维手动打** | 本目录各 DaemonSet 的 `nodeSelector` |
| `nvidia.com/remote-server=true` | 服务者插件发布、退出时删；本地插件会清掉残留 | 调度器识别 GPU 服务器；同时让本地 Pod 避开该节点 |
| `nvidia.com/remote-consumer=true` | 消费者插件发布、退出时删；本地插件会清掉残留 | 调度器识别可运行远程 Pod 的节点（还要求 `vgpu-number` 可分配 > 0） |
| `vgpu-manager.io/node-hostname=true`（Pod 模板标签） | **运维在清单里打开**（默认注释） | 让 webhook 按节点名生成 `spec.hostname` 并注入 `HOSTNAME`，见"按域名寻址" |
| `nvidia.com/remote-endpoints`（注解） | 服务者插件发布、每 5s 刷新、退出时删；本地插件会清掉残留 | agent / lupine-server 地址与服务器 CUDA 版本；服务不可用时发布 `{}`，调度器随即跳过该节点 |

**不要**把 `nvidia.com/remote-*` 当 DaemonSet 的 `nodeSelector`：它们由插件自己发布，插件没起来时并不存在。

## 部署步骤

```bash
# 1. 打标签
kubectl label node <gpu-node>      vgpu-manager=remote-server
kubectl label node <consumer-node> vgpu-manager=remote-consumer
# GPU 节点也想跑远程 Pod（自产自销）时：不要打上面的 consumer 标签，而是给服务者 DaemonSet
# 同时加 --remote-consumer（见上文"一个进程两种角色"）

# 2. 按下表改完参数后 apply
kubectl apply -f vgpu-manager-scheduler.yaml          # 已部署 classic-local 的调度器则跳过
kubectl apply -f vgpu-manager-remote-gpu-server.yaml
kubectl apply -f vgpu-manager-deviceplugin-server.yaml
kubectl apply -f vgpu-manager-deviceplugin-consumer.yaml
kubectl apply -f vgpu-manager-remote-gpu-server-networkpolicy.yaml   # 仅 hostNetwork=false + default-deny 命名空间需要
kubectl apply -f vgpu-manager-webhook.yaml            # 需 cert-manager。即使已装过 classic-local 的那份也要用本文件：
                                                      # 它多了 /pods/hostname 入口与 Pod 校验入口（classic-local 只有变更入口）

# 3. 校验
kubectl get node <gpu-node> -o jsonpath='{.metadata.labels.nvidia\.com/remote-server}{"\n"}{.metadata.annotations.nvidia\.com/remote-endpoints}{"\n"}'
#   期望：true 与一段 JSON（serverEndpoint/agentEndpoint/serverCudaVersion）；
#   若是 {} 说明 agent 探不到 lupine-server，调度器会跳过这台服务器
kubectl get node <consumer-node> -o jsonpath='{.status.allocatable.nvidia\.com/vgpu-number}{"\n"}'
```

## 使用示例

远程 Pod = 普通 vGPU Pod + 一条访问模式注解；它调度到消费节点，卡来自某台服务器节点。

```yaml
apiVersion: v1
kind: Pod
metadata:
  name: remote-gpu-pod
  namespace: default
  annotations:
    nvidia.com/vgpu-access-mode: remote   # ← 唯一的远程开关（缺省 local）
    #nvidia.com/remote-selectors: "zone=a,gpu-model in (a100,h100)"   # 可选：限定可用的服务器节点（标签选择器语法）
spec:
  schedulerName: vgpu-scheduler
  terminationGracePeriodSeconds: 0
  containers:
    - name: default
      image: nvidia/cuda:12.4.1-devel-ubuntu20.04   # glibc 镜像；不要自带真 libcuda.so.1
      command: ["sleep", "9999999"]
      resources:
        limits:
          nvidia.com/vgpu-number: 1     # 远程卡数
          nvidia.com/vgpu-cores: 10     # 算力 %（消费节点不上报这两项，kubelet 准入时会丢掉，
          nvidia.com/vgpu-memory: 1024  #  扩展器仍按它们在服务器侧分配）
```

容器里 `nvidia-smi` 看到的是远程会话视图（新版 client 制品自带 `nvidia-smi`，插件会只读挂到
`/usr/bin/nvidia-smi`）；`LUPINE_SERVER` 与会话令牌由插件注入，不要自己写。令牌同值注入两个变量：
`LUPINE_SESSION`（lupine ≤ v2.1 的 shim 读）和 `LUPINE_WORKLOAD_ID`（lupine v2.2+ 的 shim 读）。

## 按域名寻址（集群禁止 hostNetwork 时）

默认形态是 `hostNetwork: true`：节点 IP 天生稳定，数据面也不经 CNI 封装。但如果集群策略
禁止 hostNetwork（PSS `baseline` 连 hostPort 一起禁），服务端 Pod 每次重建都会换 IP，而
**`LUPINE_SERVER` 是在 `Allocate` 时烧进容器环境的、容器重启不会重新注入**——于是所有连着
旧 IP 的远程容器都恢复不了，只能删 Pod 重新调度。

解决办法是给每个节点的服务端 Pod 一个稳定域名（headless Service + 按节点名生成的 hostname）：

```
<spec.hostname>.<headless svc>.<namespace>.svc.<cluster domain>
```

DaemonSet 自己做不到这件事：它只有一份 Pod 模板，而 `spec.hostname` 不支持字段引用。所以由
webhook 在准入时按目标节点名生成——依次从 `spec.nodeName`、`spec.affinity.nodeAffinity` 的
`matchFields[metadata.name]`（DaemonSet 控制器写的就是这个）、`spec.nodeSelector` 里取节点名。

**切换步骤**（都在 `vgpu-manager-remote-gpu-server.yaml` 里，按注释打开）：

1. 部署**本目录的** webhook（多了 `/pods/hostname` 入口；classic-local 那份没有，也没有校验入口）；
2. Pod 模板标签打开 `vgpu-manager.io/node-hostname: "true"`；
3. `hostNetwork: false`、`dnsPolicy: ClusterFirst`、`subdomain: vgpu-manager-remote-gpu-server-headless`；
4. remote-agent 打开 `POD_NAMESPACE` / `HEADLESS_SERVICE_NAME` / `CLUSTER_DOMAIN` /
   `ADVERTISE_SERVER_ENDPOINT` / `ADVERTISE_AGENT_ENDPOINT` 这一组环境变量。

几个要点：

- **节点名 → hostname 的转换**：节点名是 DNS *subdomain*（可带点、最长 253），而 `spec.hostname`
  必须是 DNS *label*（不带点、最长 63）。需要改写时（含大写、下划线、点、超长）会追加节点名的
  sha256 前 8 位，因为改写不是一对一的：没有这个后缀，`a.b` 与 `a-b` 会撞成同一个域名，
  客户端可能被解析到**另一台** GPU 服务器上。
- **`publishNotReadyAddresses: true`**（headless Service 上）：记录只要 Pod 有 IP 就存在。否则
  Pod 就绪与否（三个容器全 Ready 才算）会牵动 DNS，monitor 探针抖一下整台服务器就解析不出来，
  而重建期间的 NXDOMAIN 还会被 CoreDNS 否定缓存住（默认 30s）。服务端健康与否由
  `remote-endpoints` 注解（探测失败发 `{}`）告诉调度器，不靠 DNS 表达。
- **两个 ADVERTISE 都要开**：只开 server 那条时，agent 自己的 endpoint 仍是 Pod IP——设备插件
  每 5s 刷新注解，所以 Pod 重建后要等一轮才恢复，窗口内的 `Allocate` 会 EnsureSession 失败。
- **`failurePolicy: Fail`（`/pods/hostname` 入口）是刻意的**：`spec.hostname` 创建后不可改，
  webhook 缺席时创建出来的 Pod 是永久坏的；拒绝创建让 DaemonSet 控制器过几秒重试即可自愈。
  另一层保险：webhook 没生效时 `$(HOSTNAME)` 会原样保留，agent 解析 endpoint 失败直接退出，
  不会带着错地址上线。
- **消费侧必须能解析集群 DNS**：默认 `ClusterFirst` 即可；`hostNetwork: true` 的业务 Pod 必须写
  `dnsPolicy: ClusterFirstWithHostNet`。校验 webhook 会拒绝 `access-mode: remote` 且
  `dnsPolicy: Default`、或 `hostNetwork` + `ClusterFirst` 的 Pod；`dnsPolicy: None` 要求自带
  `dnsConfig.nameservers`（它是否解析集群域由运维负责）。
- **代价**：数据面改走 CNI，overlay 封装与 MTU 会吃掉一部分 H2D/D2H 带宽；能用 hostNetwork 时
  仍然推荐 hostNetwork。另外要放通消费 Pod → 服务端 Pod 的 14833/14834（NetworkPolicy）。
- headless Service 在 hostNetwork 模式下也可以照常部署：那时记录解析到节点 IP，同一套寻址的
  另一种落地，两种模式可以统一用域名下发。

### 网络策略（default-deny 命名空间才需要）

换到 Pod 网络之后，流量才受 NetworkPolicy 管（hostNetwork 的 Pod 不走 Pod 网络，策略对它不生效）。
`vgpu-manager-remote-gpu-server-networkpolicy.yaml` 给出服务端**入站**的最小集合：

| 端口 | 来源 | 说明 |
|---|---|---|
| 14833 | **所有命名空间的 Pod** | 远程 Pod 里的 client shim 直连数据面；远程负载是任意命名空间的业务 Pod，只在固定几个命名空间跑时可收紧 |
| 14834 | 消费者插件（按 app 标签，跨命名空间） | EnsureSession / ReleaseSessions |
| 3456 | 监控组件 | 注释掉的，按你的监控所在命名空间打开 |

注意三点：

- **没有 default-deny 时不要部署它**：没有任何策略选中服务端 Pod 时本来就是全通的，部署它是**收紧**
  而不是放行，先确认上面的入站集合对你的集群是完整的；
- **只声明了 Ingress**：出站要放行 API server（agent 与 monitor 的 informer）与 DNS，地址随集群而变，
  猜错会让 agent 静默失去 Pod/Node 事件；文件末尾给了出站模板，`ipBlock` 需要自己填（注意要填
  API server 的**端点地址**，不是 `kubernetes` 服务的 ClusterIP——策略在 DNAT 之前生效）；
- **kubelet 探针来自节点而不是 Pod**：NetworkPolicy 里只能用 `ipBlock` 表达。Calico / Cilium 默认放行
  host → 本机 Pod，通常不必加；部署后探针开始失败就把节点网段填进文件里注释好的那一条。
  消费侧插件若被改成 hostNetwork 部署，源地址同样是节点 IP，14834 也要这样放行。
- 策略由 CNI 执行，Flannel 这类不带策略插件的 CNI 会直接忽略（部署了也不会有任何效果）。

## 需要自行修改的部署参数

| 参数 | 位置 | 默认/占位值 | 说明 |
|---|---|---|---|
| **vgpu-manager 镜像** | 四个文件所有 `coldzerofear/vgpu-manager:latest` | latest | 换成内网 registry / 钉版本；GPU 服务器那份要求镜像内含 `remote-agent` 二进制 |
| **lupine-server 镜像** | `vgpu-manager-remote-gpu-server.yaml` → 容器 `lupine-server` | `ghcr.io/coldzerofear/lupine-server-static:v2.2.2-cuda-13.3.1` | 静态镜像只依赖 glibc：**镜像 CUDA 版本必须 ≤ 节点驱动支持的 CUDA**（13.3 需驱动 ≥ 580，老驱动换 12.9.1 / 11.8.0，client 制品跟着换）；tag 固定到 lupine release（`v<release>-cuda-<版本>`），不带 release 前缀的 `cuda-<版本>` 是随 fork main 变化的浮动 tag，不要用于正式环境 |
| **客户端 shim 制品** | **必需**：`vgpu-manager-deviceplugin-consumer.yaml` 的 initContainers 预置到节点 `<manager-dir>/driver/<CUDA 版本>/`；插件不再下载（lupine v2.2 起 server 不再内嵌/下发 client bundle），没有可用版本时 `Allocate` 失败（Pod 准入失败） | `ghcr.io/coldzerofear/lupine-client-static:v2.2.2-cuda-13.3.1` | **必须与 server 镜像同一 release**：426 构建校验已随上游删除，版本不一致只会表现为运行时错误；目录名必须是版本号（选择规则 = 取 ≤ 服务器 CUDA 版本的最高版本），由 init 容器的 env `ARTIFACT_VERSION` 指定；默认只有一个 init 容器 `shim-install`（13.3.1）；换版本 = 改镜像 tag 与 `ARTIFACT_VERSION`；追加版本 = 复制 init 容器、改成唯一的容器名（如 `shim-install-12-9`）、镜像 tag 与 `ARTIFACT_VERSION`，脚本逐字相同；制品在镜像里的目录由 env `ARTIFACT_SRC` 指定（默认 `/artifacts`）；**server 换成 12.9.1 / 11.8.0 镜像时必须有不高于它的 client 版本**，否则 Allocate 选不到 shim；init 容器内容一致时跳过、不一致时整体替换版本目录（见 `docs/lupine_env_reference.md` §6.1）；旧版自动下载留下的目录须手动清理，见 `docs/lupine_env_reference.md` §6.2 |
| **消费槽位数** | `vgpu-manager-deviceplugin-consumer.yaml` `--remote-consumer-number` | `1000` | 本节点同时能跑多少个远程 vGPU（上报为 `vgpu-number`）。纯 CPU 节点给足够大的虚数即可，真正的容量约束在服务器侧 |
| **切分参数** | `vgpu-manager-deviceplugin-server.yaml` `--device-split-count` / `--device-memory-scaling` / `--device-cores-scaling` + ConfigMap `nodeConfig.json` | 10 / 1 / 1 | 与本地路径含义相同，作用在服务器节点的卡上；ConfigMap 按节点名覆盖（示例里的 `gpu-node-a` 要改成真节点名） |
| **cgroup driver** | 两个设备插件的 `CGROUP_DRIVER` | `auto` | 探测顺序：kubelet 配置 → kubeadm flags → kubelet 进程 → cgroup 布局；探测失败会退出，此时显式写 `systemd` / `cgroupfs`（消费者 DaemonSet 也因此挂了 `kubelet-root` 与 `cgroup-root`，显式指定后可去掉） |
| **服务端端口** | `remote-gpu-server.yaml` 的 `LUPINE_PORT`（agent 与 lupine-server 两个容器各有一份，改端口两处一起改） | `14833` | agent 的 `REMOTE_SERVER_ENDPOINT` 与 `ADVERTISE_SERVER_ENDPOINT`、lupine-server 的监听端口都从它展开（`$(LUPINE_PORT)`）。对外地址由 agent 自动发现（探测地址是回环时，在本机地址里找一个 server 同样应答的，优先节点 InternalIP），经服务者插件发布成节点注解；`ADVERTISE_SERVER_ENDPOINT` 则跳过发现、直接发布运维指定的地址 |
| **agent 端口** | `remote-gpu-server.yaml` 的 `LISTEN_PORT`（`LISTEN_SERVER_ENDPOINT` 与 `ADVERTISE_AGENT_ENDPOINT` 都从它展开）；同节点的服务者插件走 `deviceplugin-server.yaml` 的 `--remote-agent-endpoint`（unix 套接字，与 `LISTEN_SERVER_ENDPOINT` 里的路径一致） | `14834` | 消费节点按注解里的 `agentEndpoint` 调 agent，不用配。unix 套接字只供同节点组件，不会被发布 |
| **会话归属** | `remote-gpu-server.yaml` `SESSION_OWNER` | `pod` | 经典路径 = `pod`；DRA 路径 = `claim`；`auto` = 两种都服务（DRA 与设备插件混布时用，集群没有 DRA API 时只打日志跳过 claim，并需要放开该文件 RBAC 里注释的 `resource.k8s.io` 权限） |
| **SM watcher** | `deviceplugin-server.yaml` 与 `remote-gpu-server.yaml`（agent、monitor）三处 `FEATURE_GATES` / `--feature-gates` | 均开启 | 联动开关：**设备插件是写方**（节点级 SM 采样写到 `/etc/vgpu-manager/watcher/sm_util.config`），agent 把会话标记为使用它，monitor 读它。关就三处一起关 |
| **monitor 端口** | `remote-gpu-server.yaml` `--server-bind-port` | `3456` | hostNetwork，与节点上其他进程冲突时改（Service targetPort 联动） |
| **稳定域名** | `vgpu-manager-remote-gpu-server.yaml` 的 node-hostname 标签 / `subdomain` / `ADVERTISE_*`（默认注释） | 关闭（用 hostNetwork） | 见上一节"按域名寻址"；`CLUSTER_DOMAIN` 按集群的 `--cluster-domain` 改 |
| **命名空间** | 全部文件 | `kube-system` | 整体替换时注意 webhook 证书 dnsNames 联动 |
| **资源域名** | 各组件 `--domain`（未设 = `nvidia.com`） | `nvidia.com` | 改它会同时改掉资源名与所有注解/标签前缀，所有组件必须一起改 |

## 端口一览（GPU 节点 hostNetwork）

| 端口 | 进程 | 用途 |
|---|---|---|
| 14833 | lupine-server | 远程 GPU 数据面（消费 Pod 的 `LUPINE_SERVER` 直连）；同端口也答 HTTP/1.x（版本探测、无鉴权的 `/metrics`，见"已知边界"） |
| 14834 | remote-agent | EnsureSession / ReleaseSessions gRPC（消费节点的设备插件在 `Allocate` 内同步调用） |
| 3456 | device-monitor | Prometheus 指标（`/metrics`，含 `container_vgpu_*` 远程归账；`/healthz`、`/readyz`） |

## 已知边界

- **一个节点只能部署一种远程注入模式**：classic consumer（`classic-remote/vgpu-manager-deviceplugin-consumer.yaml`）与
  DRA inject（`dra-remote/vgpu-manager-dra-remote-inject.yaml`）共用节点上同一个 artifacts 目录（`/etc/vgpu-manager/driver/`），
  两个 DaemonSet 的 nodeSelector 不要同时命中同一个节点。原因：一边的 init 容器替换了版本目录后，另一边正在运行的插件不会重新刷新 preload 列表（只在自己启动时刷新），那一边已有 pod 的容器重启后会因为挂载的 `remote-ld.so.preload` 不存在而起不来，只能删 pod 重建。
  详见 `docs/lupine_env_reference.md` §6.1。
- **本地插件与远程插件不能同节点共存**：两者都注册 `vgpu-number`。本地插件启动后会主动清掉节点上残留的
  `nvidia.com/remote-server`、`nvidia.com/remote-consumer` 标签与 `nvidia.com/remote-endpoints` 注解，所以把一台远程节点
  改回本地节点不需要手工清理。远程的两个角色之间则各管各的：同节点既服务又消费推荐一个进程两个开关，
  拆成两个进程时服务者会把 `vgpu-number` 让给消费者。
- **远程进程异常退出会留下自己的标签**（正常退出会删）：重启后照常接管；如果该节点就此不再承担这个角色，
  又没有改成本地节点，需要手工删掉，例如 `kubectl label node <node> nvidia.com/remote-consumer-`。
- **服务器节点不接本地 Pod**：调度器对本地 Pod 直接以 `NodeIsRemoteServer` 拒绝该节点（服务器的卡上
  记着别的节点 Pod 的用量，本地 NodeInfo 统计不到）。服务者插件的 `Allocate` 也会拒绝。
- **污点语义**：集群自己打的硬污点（cordon/drain、not-ready、unreachable、out-of-service、资源压力、
  云侧 shutdown，即 `node.kubernetes.io/*` 与 `node.cloudprovider.kubernetes.io/*` 的
  `NoSchedule`/`NoExecute`）未被 Pod 容忍时，该服务器不再接**新**会话，已有会话不受影响；
  运维为隔离打的业务污点（如 `nvidia.com/gpu=true:NoSchedule`）**不影响**远程服务——远程 Pod 本来
  就不在服务器上运行。
- **`vgpu-cores` / `vgpu-memory` 在消费节点不上报**：`RemoteGPUSupport` 与
  `GPUCoreResourcePlugin`/`GPUMemoryResourcePlugin` 互斥。Pod 照常可以写这两项：kube-scheduler 侧
  `ignoredByScheduler: true`，扩展器按它们在服务器侧分配，kubelet 准入时会把节点未上报的扩展资源丢掉。
- **client 制品只能预置**：节点上没有可用版本时 `Allocate` 直接失败，不会去下载；client 与 server 必须同一 release，
  见上方"客户端 shim 制品"一行。
- **升级到 lupine v2.2.x**：所有远程 Pod 必须重建（新旧协议不兼容，且旧 Pod 只有 `LUPINE_SESSION`），并手动清理节点上
  旧版自动下载留下的 `.stale-*`/`.install-*` 目录和带 `.etag` 的版本目录。步骤见 `docs/lupine_env_reference.md` §6.2/§6.3。
- **会话随 lupine-server 重启作废**：连接态不可恢复，应用层需自行重试/重启。因此设备插件与
  数据面刻意分成两个 DaemonSet——滚动升级设备插件不会打断在跑的会话。
- **消费镜像约束**：glibc-only（musl/alpine 不支持）；镜像不得自带真 `libcuda.so.1`。
- **monitor 只部署在 GPU 服务器节点**：远程容器的实时用量只能在持有会话的服务器上采集
  （容器级指标 `node=<服务器>`、`pod_node=<消费节点>`、`access_mode=remote`）。纯 CPU 消费节点
  没有 GPU，装了也起不来（NVML 初始化失败），也没有可采的东西。
- **hostPID / hostNetwork 是硬要求**（GPU 服务器那个 Pod）：SESSION 记账要求 `pids.config` 里的
  PID 与 NVML 返回的宿主 PID 对得上；endpoint 要是节点地址而不是 Pod IP。
- **remote-agent 的 gRPC(:14834) 以会话 token 为凭证**：token = `sha256(<podUID>_<容器名>)` 前 32 位，
  agent 会回查 Pod（仍在用本节点的卡、容器名在预分配里）才放行；它挡的是网络访问者，不是集群内
  有 Pod 读权限的人。更强的边界：让 agent 只监听 unix 套接字（则消费节点无法远程建会话，只适合
  自产自销的单节点形态），或等 TLS 方案。
- **明文传输**：会话令牌（`LUPINE_SESSION`/`LUPINE_WORKLOAD_ID`）与数据面都是明文，多租户/跨信任域前需要先落 TLS。
- **令牌出现在 lupine `/metrics`（有意接受的风险）**：lupine v2.2 把 `LUPINE_WORKLOAD_ID` 作为 14833 端口上无鉴权
  `/metrics` 的 `client_id` 标签，能访问该端口者可读到同一台服务器上所有会话的令牌，进而冒用别人的会话（白用 GPU
  和配额、污染记账），但读不到别人的数据。待办：收紧 14833 的 NetworkPolicy。详见 `docs/lupine_env_reference.md` §6.4。
- **会话目录固定在 `/etc/vgpu-manager/remote-sessions`**（agent / lupine-server / monitor 经
  manager-root hostPath 共享）；SM watcher 共享缓存靠 agent 启动时把 `<会话根>/watcher` 软链到
  `../watcher` 桥接，所以会话根必须直接位于 manager 目录下（默认布局即满足）。

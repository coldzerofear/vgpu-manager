# Vulkan 工作负载显存限额使用指南

本文说明如何让 Vulkan 应用（渲染、仿真、带 Vulkan 后端的推理框架等）申请的显存、占用的 SM 时间也受 vGPU 的显存限额和核心限额约束。

> 状态：`VulkanMemoryLimit`（显存）和 `VulkanCoreLimit`（算力，第 7 节）都是 Alpha 功能，默认关闭；第 9 节的集群验证完成之前保持 Alpha。部署注入（清单生成、挂载、环境变量）已有单元测试覆盖，
> 端到端行为**尚未在集群上验证**，上线前请先在测试节点按第 9 节检查。设计见
> [how_to_develop_vulkan_implicit_layer.md](./how_to_develop_vulkan_implicit_layer.md)。

## 1. 工作方式

不开这个功能时，vGPU 的显存限额只拦截 CUDA：Vulkan 应用经 NVIDIA Vulkan 驱动直接申请显存，不受限额约束，
能用满整张卡、挤占同卡的其他 Pod。

两个独立的特性门控：`VulkanMemoryLimit`（限 Vulkan 显存）和 `VulkanCoreLimit`（限 Vulkan 算力，第 7 节）。可以只开其中一个，也可以都开；两个都关时 Vulkan 应用不受任何影响。

对每个分配了 vGPU 的容器（`DISABLE_VGPU_CONTROL` 的容器除外），插件做下面几件事，**与门控开关无关**：

1. device-plugin（classic）或 kubelet-plugin（DRA）启动时，在宿主机管理目录下生成 Vulkan 隐式层清单
   `<管理目录>/vulkan/implicit_layer.d/vgpu_manager_implicit_layer.json`（总是生成）。清单里的库路径就是容器内预加载的
   `libvgpu-control.so` 的路径，所以 Vulkan loader 加载层时拿到的是已经预加载的同一份库。
2. 给容器只读挂载这**一个文件**到 `/etc/vulkan/implicit_layer.d/vgpu_manager_implicit_layer.json`
   （不覆盖该目录，镜像自带的其他层清单不受影响）。
3. 告诉库层要限什么：device-plugin 把 `vgpu.config` 的 `vulkan_memory_limit`、`vulkan_core_limit` 写成两个门控是否开启（1/0）；
   同时注入 `VGPU_VULKAN_MEMORY_LIMIT`、`VGPU_VULKAN_CORE_LIMIT`（开 1，关 0），作为没有 `vgpu.config` 时的回退（DRA 不挂载
   `vgpu.config`，库按这两个变量构建配置，与 `VMEMORY_NODE_ENABLED` 同一做法）。有 `vgpu.config` 时以文件为准。
4. **只有任一门控开启时**才注入下面两个变量让 loader 加载层；两个都关时不注入，loader 不加载层，Vulkan 应用零开销：

   | 环境变量 | 值 | 作用 |
   | --- | --- | --- |
   | `VGPU_VULKAN_ENABLE` | `1` | 清单的 `enable_environment`，loader 只在它为 1 时加载本层 |
   | `VK_LOADER_LAYERS_ENABLE` | `VK_LAYER_VGPU_MANAGER_vgpu` | 应用自己关闭隐式层（如设置 `VK_LOADER_LAYERS_DISABLE=~implicit~`）时，把本层强制开回来 |

5. **插件不注入 `VGPU_VULKAN_DISABLE`**。它是清单的 `disable_environment`，留给用户在 Pod 里自己设，按容器关闭（第 4 节）。

与不带这两个门控的版本相比，两个门控都关时容器多出：一个只读的清单挂载、`VGPU_VULKAN_MEMORY_LIMIT=0`、`VGPU_VULKAN_CORE_LIMIT=0`；层不会被加载。

3. 应用分配显存时，层按与 CUDA 物理分配相同的口径判定：本容器在该卡上的实际显存占用 + 虚拟显存用量 + 本次申请不超过
   容器的显存总额；另外，因为 Vulkan 没有统一内存可退，实际占用 + 本次申请还不能超过物理份额。超出就拒绝。

## 2. 启用

两个注册表都有名为 `VulkanMemoryLimit` 和 `VulkanCoreLimit` 的特性门控（互相独立，没有依赖），按部署方式选一个开启，见 [feature_gates.md](./feature_gates.md)。

classic（`charts/vgpu-manager`）：

```yaml
devicePlugin:
  devicePlugin:
    commands:
      featureGates:
        VulkanMemoryLimit: true   # 限 Vulkan 显存
        VulkanCoreLimit: true     # 限 Vulkan 算力（可选，见第 7 节）
```

DRA（`charts/vgpu-manager-dra-driver`）：

```yaml
kubeletPlugin:
  containers:
    plugin:
      featureGates:
        VulkanMemoryLimit: true
        VulkanCoreLimit: true
```

不用 Helm 时，device-plugin 加 `--feature-gates=VulkanMemoryLimit=true,VulkanCoreLimit=true`，kubelet-plugin 在 `FEATURE_GATES` 环境变量里加
同样的内容（按需只写一个）。

注意：

* 清单是总会生成的：插件启动时写不出清单（例如管理目录不可写）会**启动失败**，由 Kubernetes 退避重启，不会让容器去挂一个不存在的文件。
* 只对门控开启**之后**创建的容器生效；已运行的容器要重建。
* 以下组合会让插件**启动失败**并给出原因，而不是静默不生效：
  * DRA：开了 `VulkanMemoryLimit` 或 `VulkanCoreLimit` 却没开 `VGPUSupport`（`feature gate VulkanMemoryLimit requires VGPUSupport to also be enabled`，另一个同写法）；
  * DRA：`--plugin-mode=inject`（远程消费节点）开了其中任一个
    （`--plugin-mode=inject requires feature gate VulkanMemoryLimit to be disabled`，另一个同写法）；
  * classic：device-plugin 带 `--remote-server` 或 `--remote-consumer` 时开了其中任一个
    （`feature gate VulkanMemoryLimit cannot be used with --remote-server or --remote-consumer`，另一个同写法）。
* classic 下，节点上所有卡都处于 MIG 模式时不会建 `vgpu-number` 插件，也就不会注入本层；门控开着也不报错，这是已知行为
  （MIG 实例按整份分配，不走 vGPU 显存限额）。
* DRA 的 `--container-manager-dir` 改过时无需额外配置：清单按实际的容器内库路径生成。

## 3. 容器要求

* **镜像自带 Vulkan loader**（`libvulkan.so.1`）。本项目不注入 loader。
* **不需要 `compute` 能力**：`NVIDIA_DRIVER_CAPABILITIES=graphics,utility` 的容器里没有 `libcuda.so.1`，库在这种容器里
  只记一条 `can't find library libcuda...` 的 WARNING，Vulkan 限额和 NVML 工具（`nvidia-smi` 等）照常工作，CUDA 调用返回
  `CUDA_ERROR_NOT_FOUND`。实测：这种条件下限额判定与有 libcuda 时逐项一致。
* **驱动能力包含 `graphics`**：容器的 `NVIDIA_DRIVER_CAPABILITIES` 要包含 `graphics` 或设为 `all`，否则容器里没有
  NVIDIA Vulkan 驱动（ICD），应用看不到 NVIDIA 卡。常见的 CUDA 基础镜像默认是 `compute,utility`，**不含 graphics**。
  本项目不改写这个变量（它属于镜像和 Pod 的选择），需要在镜像或 Pod 里自行设置，例如：

  ```yaml
  env:
    - name: NVIDIA_DRIVER_CAPABILITIES
      value: "compute,utility,graphics"
  ```

  CDI 注入（DRA，以及 classic 的 `cdi-*` 设备列表策略）通常会带上 Vulkan 所需的驱动文件，这一点尚待集群确认（第 8 节）。
* 容器没有关闭 vGPU 控制。设置了 `DISABLE_VGPU_CONTROL` 的容器（classic）不预加载库，也不会注入 Vulkan 层。

## 4. 单个容器关闭

在该容器的环境变量里设置：

```yaml
env:
  - name: VGPU_VULKAN_DISABLE
    value: "1"
```

这是清单的 `disable_environment`，loader 见到它就不加载本层；层本身在实例创建时也会再检查一次（应对
`VK_LOADER_LAYERS_ENABLE` 强制启用的情况）。关闭后该容器的 Vulkan 显存和算力都不受限额约束（两个开关一起关，优先级高于它们），CUDA 限额不受影响。

插件**不会**注入 `VGPU_VULKAN_DISABLE`，所以不存在“插件注入值与 Pod 里同名变量互相覆盖”的问题：它与插件注入的 `VGPU_VULKAN_ENABLE` 是两个不同的变量，loader 的规则是 disable 优先于 enable。

## 5. 自己设置 `VK_LOADER_LAYERS_ENABLE` 的注意事项

插件会注入 `VK_LOADER_LAYERS_ENABLE=VK_LAYER_VGPU_MANAGER_vgpu`。Pod 里也设置了同名变量时，两种部署方式的结果相反：

> 以下两点是**根据源码推断**的结论，**尚待集群验证**（第 8 节）。

* **DRA（CDI 注入）：注入值覆盖 Pod 的值。** 注入的环境变量写在 CDI 规格里，容器运行时在生成容器规格时先放入 Pod 的环境变量，
  再应用 CDI 编辑；CDI 库按变量名替换已有项（`container-device-interface` 的 `internal/ociedit/spec_editor.go` 中 `addEnv`：
  同名就原位替换，没有才追加）。所以 Pod 里设置的值会被换成 `VK_LAYER_VGPU_MANAGER_vgpu`：用户通过这个变量强制开启的
  **其他层不再被强制开启**（没有被应用关闭的隐式层照常加载）。NRI 模式也一样：这两个变量随 claim 的 CDI 规格注入，不经 NRI。
  同理，在 Pod 里设 `VGPU_VULKAN_ENABLE=0` 也会被注入的 `1` 覆盖；DRA 下要关闭本层只能用第 4 节的 `VGPU_VULKAN_DISABLE=1`。
* **classic（device-plugin）：Pod 的值覆盖注入值。** kubelet 生成容器参数时，先放入设备插件 `Allocate` 返回的环境变量，
  再把 Pod spec 里的环境变量追加在后面；容器运行时处理同名变量时后出现的生效。所以 Pod 自己设置的值生效：值里没有列出本层时，
  本层**失去强制开启**（应用关闭隐式层时就不会加载本层，限额被绕过）。容器里设置 `VGPU_VULKAN_DISABLE=1` 会关掉本层；
  只设 `VGPU_VULKAN_ENABLE=0` **关不掉**：注入的 `VK_LOADER_LAYERS_ENABLE` 按名字强制开启本层，loader 不再看清单的
  `enable_environment`（实测，RTX 2080 Ti、loader 1.3.275：注入强制开启时 `VGPU_VULKAN_ENABLE=0` 下 2 GiB 限额照常在第 7 块拒绝，
  `VGPU_VULKAN_DISABLE=1` 下分到 16 块上限）。只有 Pod 同时覆盖了 `VK_LOADER_LAYERS_ENABLE`、且值里没有本层时，`VGPU_VULKAN_ENABLE=0` 才会生效。这与既有的 `DISABLE_VGPU_CONTROL` 容器环境变量是同一信任模型：能改 Pod spec 的人
  本来就能让自己的容器不受 vGPU 控制，本项目不对此做额外防护。

为避免本层被挤掉（classic），自己设置时请把本层名一并列入，用逗号分隔，例如：

```yaml
env:
  - name: VK_LOADER_LAYERS_ENABLE
    value: "VK_LAYER_VGPU_MANAGER_vgpu,VK_LAYER_KHRONOS_validation"
```

DRA 下这样写也无害，但其他层不会因此被强制开启（值会被覆盖）。

`VK_LOADER_LAYERS_ENABLE` 需要 Vulkan loader 1.3.234 及以上。更旧的 loader 不认识它：普通应用仍靠
`VGPU_VULKAN_ENABLE=1` 加载本层，但自行关闭隐式层的应用（如某些 DCC 软件）会绕过限额。

## 6. 行为与限制

* **超限返回 `VK_ERROR_OUT_OF_DEVICE_MEMORY`**：显存分配（`vkAllocateMemory`）超出限额时直接失败，应用按自己的 OOM
  处理逻辑应对（退出、降级纹理质量等）。主机内存类型的分配和导入外部内存不受影响。
* **显存超卖（oversold）时 Vulkan 与 CUDA 一样报总额**：Vulkan 报告的显存堆大小和预算按容器的显存总额计算，和 CUDA、NVML
  看到的一致；判定只检查总额（本容器用量 + 虚拟显存用量 + 本次 ≤ 总额），与 CUDA 里不能转到统一内存的接口（如 `cuMemCreate`）
  同一口径。超出物理显存份额的分配照常交给驱动，**卡上物理显存真正用满时由驱动返回 `VK_ERROR_OUT_OF_DEVICE_MEMORY`**：
  这是超卖的已知缺陷，最后申请的那个容器会 OOM，与 CUDA 的那一类接口相同。Vulkan 不能像 `cuMemAlloc` 那样把超出部分放到统一内存。
  虚拟显存用量里如果有已退出进程的残留记录，判定前会先清理一次；清理不掉的残留会让分配被多拒（main 上既有行为）。
* **显存预算（`VK_EXT_memory_budget`）按扩展规范报告**：`heapBudget` 压到"上限 − 本容器其他进程用量"以内，`heapUsage`
  保持驱动报告的本进程用量。引擎用 `heapBudget − heapUsage` 得到的可用量就是容器的剩余额度。
* **用量是整个容器合计**：同一容器内的 CUDA 和 Vulkan 进程共用同一份限额；驱动为 Vulkan 设备和分配记在进程名下的开销
  也会计入，限额要为此留出余量。
* **远程 GPU 模式不支持 Vulkan**：远程 GPU（lupine）只转发 CUDA，远程 Pod 里没有 NVIDIA Vulkan 驱动，也不会注入本层清单
  和环境变量。远程 Pod 里的 Vulkan 应用最多落到镜像自带的软件渲染器，不占用 GPU 显存。
* **有些应用会自己关掉隐式层**：例如 Blender 会在进程里设置 `VK_LOADER_LAYERS_DISABLE`。部署时注入的
  `VK_LOADER_LAYERS_ENABLE=VK_LAYER_VGPU_MANAGER_vgpu` 会把本层重新打开；如果 Pod 里覆盖了这个变量又没列出本层，
  这类应用就不受限额约束（见第 5 节）。实测：RTX 2080 Ti 上 Blender 4.5，不注入时在 512 MiB 限额下仍用到约 2 GiB。
* **限额要高于应用峰值并留出余量**：被拒绝后，应用能否继续运行取决于应用自身。实测 Blender 4.5（Vulkan 后端、EEVEE、
  默认场景）在 1.25 GiB 及以上的限额下能跑完，1 GiB 及以下会在分配失败后崩溃。
* **只开 `VulkanMemoryLimit` 时，Vulkan 本身不被限流**：层只限显存。容器的 SM 利用率按 NVML 统计，同一容器里 Vulkan 进程的占用也算在内，
  于是 CUDA 进程会替 Vulkan“买单”、被限流得更狠（早期实测，核心限额 50%：CUDA 单独 124.8 kernel/s，同容器同跑 Blender 降到 24.7；
  这组数据是在库路径指向旧构建的环境里测的，已作废，见设计文档 8.2 的更正）。要让 Vulkan 也受核心限额约束，开启 `VulkanCoreLimit`，见第 7 节。
* **OpenGL、EGL、OpenCL 不在限额范围内**：这些 API 的显存分配不受本层约束；但它们占用的显存会计入进程用量，
  之后的 CUDA / Vulkan 分配会因此更早被拒。

### 6.1 定位与不覆盖的情况

**Vulkan 显存限额防的是应用无意中超用显存，不能作为对抗恶意租户的隔离边界。** 本层能不能插进应用的 Vulkan 调用链，
由容器内的用户态 Vulkan loader 决定，而 loader 的行为由容器自己可控的环境变量和文件决定。已知的绕过方式如下，都已实测或核实：

| 方式 | 说明 |
| --- | --- |
| 环境开关 | 容器设 `VGPU_VULKAN_DISABLE=1`（设计上的单容器关闭方式，第 4 节）；classic 下 Pod 覆盖 `VK_LOADER_LAYERS_ENABLE` 而不列本层，同时由应用或环境设 `VK_LOADER_LAYERS_DISABLE`、或设 `VGPU_VULKAN_ENABLE=0`（第 5 节；不覆盖 `VK_LOADER_LAYERS_ENABLE` 时单设 `VGPU_VULKAN_ENABLE=0` 关不掉本层，实测） |
| 改写清单搜索路径 | 设 `VK_IMPLICIT_LAYER_PATH` 指向别的目录，loader 只在那里找隐式层清单，找不到本层。实测（RTX 2080 Ti）：loader 1.3.296 下 2 GiB 限额分到 4 GiB，同时注入 `VK_LOADER_LAYERS_ENABLE` 也一样（找不到清单就谈不上强制开启）；更旧的 loader 1.3.275 不认这个变量，不受影响 |
| 直接打开驱动 | 程序不经 loader，自己 `dlopen` NVIDIA 驱动并从 `vk_icdGetInstanceProcAddr`（或驱动导出的 `vkGetInstanceProcAddr` / `vkCreateInstance`）开始调用：进程里没有 loader，也就没有本层。实测 2 GiB 限额下可分到 4 GiB。对应修补已做完但未并入（设计文档 L-5） |
| 链接期直接链接驱动库 | 不经过 `dlsym` 直接调用驱动入口，同上 |
| 旧 loader | 1.3.234 之前的 loader 不认 `VK_LOADER_LAYERS_ENABLE`，自行关闭隐式层的应用会绕过（第 5 节） |

这些方式和 CUDA 侧的 `DISABLE_VGPU_CONTROL` 属于同一信任模型：能改 Pod spec 或镜像的人本来就能让自己的容器不受 vGPU 控制。
需要对抗恶意租户时，请用整卡、MIG 等硬件隔离手段。

## 7. 算力限流（`VulkanCoreLimit`，Alpha）

`VulkanCoreLimit` 让容器里 Vulkan 的提交也计入核心限额（令牌桶，与 CUDA 同一个桶）。它与 `VulkanMemoryLimit` 互相独立：可以只开它，也可以两个都开。
开启方式见第 2 节。

**开启条件**：库只有在 `vgpu.config` 的 `vulkan_core_limit` 为 1 且该卡配了核心限额时，才对该容器的 Vulkan 设备挂接算力限流、挂钩提交
（device-plugin 写进配置，DRA 经 `VGPU_VULKAN_CORE_LIMIT` 回退，见第 1 节）。字段为 0，或层因别的原因被加载而两个字段都为 0 时，
层只转发：Vulkan 的行为与没有这个门控时完全相同，提交路径零开销。

**按容器关闭**：不新增变量，沿用 `VGPU_VULKAN_DISABLE=1`（第 4 节）。它关掉整个层，显存和算力一起不限，优先级高于两个开关；
没有“只关算力、保留显存”的单独开关。要让某些节点或工作负载只限显存，就只开 `VulkanMemoryLimit`。

**依赖与拒绝启动的组合**：见第 2 节；`VulkanCoreLimit` 和 `VulkanMemoryLimit` 一样只在本地 vGPU 下生效。
**两个门控要和对应版本的库一起升级**：配置里这两个字段是新加的，旧版本插件写的配置里它们是 0（关）。

### 7.1 实测精度与限制（RTX 2080 Ti，详见设计文档第 8 节）

* **限额 50、80：读数误差 ≤ 0.8。**
* **GeForce 上限额低于约 40：读数偏高 8～15 点，但吞吐不超限。** 限额 20 时容器吞吐只有不限时的 9～13%。同卡有邻居容器时读数更高
  （实测 52～68），吞吐仍不超限（限额 20 → 吞吐不超过不限时的 12.8%，限额 30 → 不超过 30.9%）。**低限额下要看吞吐，不要看读数。**
* **帧节奏（交互应用）**：硬限 50 时交互应用帧率约减半；vkcube 实测帧间隔 p50 0.71 ms、p99 约 33 ms，偶发几百 ms 的掉帧
  （5 分钟内最大 904 ms 一次）；Blender 逐帧渲染时间 p99 由 0.22 s 升到 1.03 s。**对交互负载敏感的集群，建议只开 `VulkanMemoryLimit`。**
* **同进程 CUDA + Vulkan**：进程在最近 2 秒内在该卡上发过 CUDA launch 时，它在这张卡上的 Vulkan 提交**免扣**，由 CUDA 的扣费兜底
  （否则同一份占用会被两边各扣一次，提交线程会被卡住约 1 秒）。核心限额要按两者合计的占用来定。进程只加载了 CUDA 而没有发 launch，Vulkan 照常被扣。
* **依赖 `VK_NV_shader_sm_builtins`**：驱动不提供时层只打一条警告，该卡的 Vulkan 不限算力，显存限额不受影响。
* **只做过一次真机验证**：开关改走 `vgpu.config` 之后没有在真机上复测（测试机已回收），见第 9 节。
* **状态**：Alpha。第 9 节的集群验证清单完成之前保持 Alpha。

## 8. 排查

* **确认清单和环境变量已注入**：

  ```shell
  kubectl exec <pod> -c <container> -- cat /etc/vulkan/implicit_layer.d/vgpu_manager_implicit_layer.json
  kubectl exec <pod> -c <container> -- env | grep -E 'VGPU_VULKAN|VK_LOADER_LAYERS'
  ```

  清单里的 `library_path` 应与容器内 `/etc/ld.so.preload`（classic）或 `LD_PRELOAD`（DRA）列出的路径完全一致。
* **确认 loader 加载了本层**：设置 `VK_LOADER_DEBUG=layer` 后运行应用（或 `vulkaninfo`），loader 会打印层的发现和加载
  过程，其中应出现 `VK_LAYER_VGPU_MANAGER_vgpu`。
* **看层的判定日志**：库的日志级别由环境变量 `LOGGER_LEVEL` 控制（0 FATAL ～ 5 DETAIL，默认 2 WARNING）。设为 `4`
  可看到拒绝分配的记录，设为 `5` 可看到每次分配的判定。
* **应用看不到 NVIDIA 卡**：先查 `NVIDIA_DRIVER_CAPABILITIES` 是否包含 `graphics`，以及容器里是否有 NVIDIA 的 ICD 清单
  （常见位置 `/usr/share/vulkan/icd.d/nvidia_icd.json` 或 `/etc/vulkan/icd.d/nvidia_icd.json`）。
* **插件启动失败并提示清单写入错误**：检查宿主机管理目录（默认 `/etc/vgpu-manager`）是否挂载为可写。

## 9. 待集群验证事项

以下内容尚未在集群上验证，验证后补充本文：

* 门控开启的 Pod 内能看到清单文件和两个环境变量；`VK_LOADER_DEBUG=layer vulkaninfo` 显示本层被加载。
* CDI 模式下容器内存在 NVIDIA Vulkan ICD 文件。
* Pod 自己设置 `VK_LOADER_LAYERS_ENABLE`（以及 `VGPU_VULKAN_ENABLE`）时与注入值的合并结果：DRA 应为注入值生效，classic 应为
  Pod 的值生效（第 5 节，源码推断）。
* 容器内进程只映射了一份 `libvgpu-control.so`（`/proc/<pid>/maps`）。
* 两个门控的四种组合（都关、只开显存、只开算力、都开）各自的行为（开关改走 `vgpu.config`、门控互相独立之后没有真机复测）：都关时清单已挂载、层不被 loader 加载、
  Vulkan 应用零开销；只开显存时显存受限、算力不限；只开算力时算力受限（限额 ≥ 50 时读数落在限额附近）、显存不限；都开时两者都限；
  任一开启时 Pod 里设 `VGPU_VULKAN_DISABLE=1` 全不限；CUDA 的限额在各种组合下都不变。
* DRA 非 NRI 模式（没有 `vgpu.config`）下，库从 `VGPU_VULKAN_MEMORY_LIMIT` / `VGPU_VULKAN_CORE_LIMIT` 构建配置，行为与 classic 一致。

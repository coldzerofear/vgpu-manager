# Vulkan 工作负载显存限额使用指南

本文说明如何让 Vulkan 应用（渲染、仿真、带 Vulkan 后端的推理框架等）申请的显存也受 vGPU 显存限额约束。

> 状态：`VulkanMemoryLimit` 是 Alpha 功能，默认关闭。部署注入（清单生成、挂载、环境变量）已有单元测试覆盖，
> 端到端行为**尚未在集群上验证**，上线前请先在测试节点按第 8 节检查。设计见
> [how_to_develop_vulkan_implicit_layer.md](./how_to_develop_vulkan_implicit_layer.md)。

## 1. 工作方式

不开这个功能时，vGPU 的显存限额只拦截 CUDA：Vulkan 应用经 NVIDIA Vulkan 驱动直接申请显存，不受限额约束，
能用满整张卡、挤占同卡的其他 Pod。

开启后：

1. device-plugin（classic）或 kubelet-plugin（DRA）启动时，在宿主机管理目录下生成 Vulkan 隐式层清单
   `<管理目录>/vulkan/implicit_layer.d/vgpu_manager_implicit_layer.json`。清单里的库路径就是容器内预加载的
   `libvgpu-control.so` 的路径，所以 Vulkan loader 加载层时拿到的是已经预加载的同一份库。
2. 给分配了 vGPU 的容器只读挂载这**一个文件**到 `/etc/vulkan/implicit_layer.d/vgpu_manager_implicit_layer.json`
   （不覆盖该目录，镜像自带的其他层清单不受影响），并注入两个环境变量：

   | 环境变量 | 值 | 作用 |
   | --- | --- | --- |
   | `VGPU_VULKAN_ENABLE` | `1` | 清单的 `enable_environment`，loader 只在它为 1 时加载本层 |
   | `VK_LOADER_LAYERS_ENABLE` | `VK_LAYER_VGPU_MANAGER_vgpu` | 应用自己关闭隐式层（如设置 `VK_LOADER_LAYERS_DISABLE=~implicit~`）时，把本层强制开回来 |

3. 应用分配显存时，层按"本容器在该卡上的实际显存占用 + 本次申请 ≤ 限额"判定，超出就拒绝。

## 2. 启用

两个注册表都有名为 `VulkanMemoryLimit` 的特性门控，按部署方式选一个开启，见 [feature_gates.md](./feature_gates.md)。

classic（`charts/vgpu-manager`）：

```yaml
devicePlugin:
  devicePlugin:
    commands:
      featureGates:
        VulkanMemoryLimit: true
```

DRA（`charts/vgpu-manager-dra-driver`）：

```yaml
kubeletPlugin:
  containers:
    plugin:
      featureGates:
        VulkanMemoryLimit: true
```

不用 Helm 时，device-plugin 加 `--feature-gates=VulkanMemoryLimit=true`，kubelet-plugin 在 `FEATURE_GATES` 环境变量里加
`VulkanMemoryLimit=true`。

注意：

* 门控开启后，插件启动时写不出清单（例如管理目录不可写）会**启动失败**，由 Kubernetes 退避重启，不会静默退化为不限 Vulkan。
* 只对门控开启**之后**创建的容器生效；已运行的容器要重建。
* DRA 的 `--container-manager-dir` 改过时无需额外配置：清单按实际的容器内库路径生成。

## 3. 容器要求

* **镜像自带 Vulkan loader**（`libvulkan.so.1`）。本项目不注入 loader。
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
`VK_LOADER_LAYERS_ENABLE` 强制启用的情况）。关闭后该容器的 Vulkan 显存不受限额约束，CUDA 限额不受影响。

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
  本层**失去强制开启**（应用关闭隐式层时就不会加载本层，限额被绕过）。同样，容器里设置 `VGPU_VULKAN_ENABLE=0` 或
  `VGPU_VULKAN_DISABLE=1` 都会关掉本层。这与既有的 `DISABLE_VGPU_CONTROL` 容器环境变量是同一信任模型：能改 Pod spec 的人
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
* **显存超卖（oversold）只对 CUDA 生效**：Vulkan 侧看到的、受限的都是物理显存份额（物理限额），不会使用虚拟显存。
* **用量是整个容器合计**：同一容器内的 CUDA 和 Vulkan 进程共用同一份限额；驱动为 Vulkan 设备和分配记在进程名下的开销
  也会计入，限额要为此留出余量。
* **远程 GPU 模式不支持 Vulkan**：远程 GPU（lupine）只转发 CUDA，远程 Pod 里没有 NVIDIA Vulkan 驱动，也不会注入本层清单
  和环境变量。远程 Pod 里的 Vulkan 应用最多落到镜像自带的软件渲染器，不占用 GPU 显存。
* **有些应用会自己关掉隐式层**：例如 Blender 会在进程里设置 `VK_LOADER_LAYERS_DISABLE`。部署时注入的
  `VK_LOADER_LAYERS_ENABLE=VK_LAYER_VGPU_MANAGER_vgpu` 会把本层重新打开；如果 Pod 里覆盖了这个变量又没列出本层，
  这类应用就不受限额约束（见第 5 节）。实测：RTX 2080 Ti 上 Blender 4.5，不注入时在 512 MiB 限额下仍用到约 2 GiB。
* **限额要高于应用峰值并留出余量**：被拒绝后，应用能否继续运行取决于应用自身。实测 Blender 4.5（Vulkan 后端、EEVEE、
  默认场景）在 1.25 GiB 及以上的限额下能跑完，1 GiB 及以下会在分配失败后崩溃。
* **绕过 loader 直接打开驱动的程序同样受限**（需要 `fix/vulkan-direct-icd` 合入）：程序自己 `dlopen` NVIDIA 驱动并从
  `vk_icdGetInstanceProcAddr`（或驱动导出的 `vkGetInstanceProcAddr` / `vkCreateInstance`）开始调用时，预加载的库会把本层
  接在驱动上。在链接期就直接链接驱动库、完全不经过 `dlsym` 的程序不在覆盖范围内。
* **OpenGL、EGL、OpenCL 不在限额范围内**：这些 API 的显存分配不受本层约束；但它们占用的显存会计入进程用量，
  之后的 CUDA / Vulkan 分配会因此更早被拒。

## 7. 排查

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

## 8. 待集群验证事项

以下内容尚未在集群上验证，验证后补充本文：

* 门控开启的 Pod 内能看到清单文件和两个环境变量；`VK_LOADER_DEBUG=layer vulkaninfo` 显示本层被加载。
* CDI 模式下容器内存在 NVIDIA Vulkan ICD 文件。
* Pod 自己设置 `VK_LOADER_LAYERS_ENABLE`（以及 `VGPU_VULKAN_ENABLE`）时与注入值的合并结果：DRA 应为注入值生效，classic 应为
  Pod 的值生效（第 5 节，源码推断）。
* 容器内进程只映射了一份 `libvgpu-control.so`（`/proc/<pid>/maps`）。

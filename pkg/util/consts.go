/*
Copyright 2024-2026 coldzerofear

Licensed under the Apache License, Version 2.0 (the "License");
you may not use this file except in compliance with the License.
You may obtain a copy of the License at

    https://www.apache.org/licenses/LICENSE-2.0

Unless required by applicable law or agreed to in writing, software
distributed under the License is distributed on an "AS IS" BASIS,
WITHOUT WARRANTIES OR CONDITIONS OF ANY KIND, either express or implied.
See the License for the specific language governing permissions and
limitations under the License.
*/

package util

import (
	"strings"
	"sync"

	"github.com/containerd/nri/pkg/plugin"
	"k8s.io/klog/v2"
)

const (
	ComponentName                = "vgpu-manager"
	NvidiaDomain                 = "nvidia.com"
	NodeNvidiaDriverVersionLabel = NvidiaDomain + "/node-driver-version"
	NodeNvidiaCudaVersionLabel   = NvidiaDomain + "/node-cuda-version"
	NodeNvidiaCudaMajorLabel     = NvidiaDomain + "/node-cuda-major"
	NodeNvidiaCudaMinorLabel     = NvidiaDomain + "/node-cuda-minor"
	NvidiaNativeGPUResourceName  = NvidiaDomain + "/gpu"

	DRADriverName       = "manager.nvidia.com"
	GPUDeviceClassName  = "gpu-manager"
	VGPUDeviceClassName = "vgpu-manager"
	MIGDeviceClassName  = "mig-manager"
	VFIODeviceClassName = "vfio-manager"

	IgnoreWebhookAnnotation = "vgpu-manager.io/ignore-webhook"
	// NodeHostnameLabel ("true") opts a pod into having its hostname derived
	// from the node it is going to run on, so that a DaemonSet pod gets a
	// stable DNS name of its own through a headless service (see
	// pkg/webhook/pod/hostname).
	NodeHostnameLabel   = "vgpu-manager.io/node-hostname"
	DRAOriResAnnotation = "vgpu-manager.io/original-resources"
	DRAOwnerKeyLabel    = "vgpu-manager.io/owner-key"
	DRACreateTimeLabel  = "vgpu-manager.io/create-timestamp"

	SchedulerRoleLabel = "vgpu-manager.io/scheduler-role"
	// SchedulerRoleValueLeader is the label value used to identify the leader pod.
	SchedulerRoleValueLeader = "leader"
	// SchedulerRoleValueFollower is the label value used to identify the follower pod.
	SchedulerRoleValueFollower = "follower"

	KubeGroupNameAnnotation       = "scheduling.k8s.io/group-name"
	VolcanoGroupNameAnnotation    = "scheduling.volcano.sh/group-name"
	KoordinatorGangNameAnnotation = "gang.scheduling.koordinator.sh/name"
	CoschedulingPodGroupLabel     = "scheduling.x-k8s.io/pod-group"
	// Deprecated: kubernetes-sigs/scheduler-plugins/lightweight-coscheduling
	CoschedulingPodGroupNameLabel = "pod-group.scheduling.sigs.k8s.io/name"
	// RequiredNRIPluginsPodAnnotation Pod level NRI required verification plugin set
	RequiredNRIPluginsPodAnnotation = plugin.RequiredPluginsAnnotation + "/pod"
)

var (
	globalDomainName = NvidiaDomain
	initDomainOnce   sync.Once

	// VGPUComputePolicyAnnotation none / balance / fixed(default)
	VGPUComputePolicyAnnotation = globalDomainName + "/vgpu-compute-policy"

	MIGDeviceResourceNamePrefix = globalDomainName + "/mig-"
	VGPUNumberResourceName      = globalDomainName + "/vgpu-number"
	VGPUMemoryResourceName      = globalDomainName + "/vgpu-memory"
	VGPUCoreResourceName        = globalDomainName + "/vgpu-cores"

	// NodeDeviceHeartbeatAnnotation Node device heartbeat time
	// Deprecated
	NodeDeviceHeartbeatAnnotation = globalDomainName + "/node-device-heartbeat"
	NodeDeviceRegisterAnnotation  = globalDomainName + "/node-device-register"
	NodeDeviceTopologyAnnotation  = globalDomainName + "/node-device-topology"
	NodeConfigInfoAnnotation      = globalDomainName + "/node-config-info"
	// NodeGPUDomainAnnotation OPTIONALLY maps each GPU UUID to a globally-meaningful
	// sub-domain / rail key (JSON {"<uuid>":"<rail>", ...}). Supplied by the device
	// plugin (auto-discovered GPU→NIC→rail) or declared by an operator/network
	// component. When present and covering every GPU, cross-node sub-domain
	// alignment matches NVLink islands by their rail-set instead of by positional
	// ordinal — correct on heterogeneous layouts. Absent → positional-ordinal
	// fallback (unchanged homogeneous behaviour).
	NodeGPUDomainAnnotation = globalDomainName + "/node-gpu-domain"

	// Scheduling strategies at the node and device levels
	NodeSchedulerPolicyAnnotation       = globalDomainName + "/node-scheduler-policy"
	DeviceSchedulerPolicyAnnotation     = globalDomainName + "/device-scheduler-policy"
	MemorySchedulerPolicyAnnotation     = globalDomainName + "/memory-scheduler-policy"
	SchedulerStuckGracePeriodAnnotation = globalDomainName + "/stuck-grace-period"

	// DeviceTopologyModeAnnotation Specify device topology mode
	DeviceTopologyModeAnnotation = globalDomainName + "/device-topology-mode"

	// CrossPodTopologyAnnotation opts a pod into cross-pod topology affinity:
	// same-gang pods keep their GPUs in one NVLink connected component on a node
	// and align to the same component ordinal across nodes (cross-node sub-domain
	// / rail alignment). Boolean ("true"); absent/false = unchanged single-pod
	// behaviour. Only takes effect together with device-topology-mode: link.
	CrossPodTopologyAnnotation = globalDomainName + "/cross-pod-topology"

	// PodIncludeGPUUUIDAnnotation Specify the GPU UUID to be used
	PodIncludeGPUUUIDAnnotation = globalDomainName + "/include-gpu-uuid"
	// PodExcludeGPUUUIDAnnotation Specify the GPU UUID to be excluded
	PodExcludeGPUUUIDAnnotation = globalDomainName + "/exclude-gpu-uuid"

	// PodIncludeGpuTypeAnnotation Specify the GPU type to be used
	PodIncludeGpuTypeAnnotation = globalDomainName + "/include-gpu-type"
	// PodExcludeGpuTypeAnnotation Specify the GPU type to exclude
	PodExcludeGpuTypeAnnotation = globalDomainName + "/exclude-gpu-type"

	PodPredicateNodeAnnotation = globalDomainName + "/predicate-node"
	PodPredicateTimeAnnotation = globalDomainName + "/predicate-time"
	PodAssignedPhaseLabel      = globalDomainName + "/assigned-phase"
	PodMetricsNodeLabel        = globalDomainName + "/metrics-node"

	// PodVGPUPreAllocAnnotation Pre allocated device information by the scheduler.
	PodVGPUPreAllocAnnotation = globalDomainName + "/pre-allocated"
	// PodVGPURealAllocAnnotation Real device information allocated by device plugins.
	PodVGPURealAllocAnnotation = globalDomainName + "/real-allocated"
	// VGPUAccessModeAnnotation selects local (default) or remote vGPU devices for the pod.
	VGPUAccessModeAnnotation = globalDomainName + "/vgpu-access-mode"

	// NodeRemoteEndpointsAnnotation is published on a remote GPU server node
	// (JSON, see remotegpu.ServerEndpointInfo).
	NodeRemoteEndpointsAnnotation = globalDomainName + "/remote-endpoints"
	// NodeRemoteSelectorsAnnotation configure a remote node selector for pods in remote access mode.
	NodeRemoteSelectorsAnnotation = globalDomainName + "/remote-selectors"

	// NodeRemoteServerLabel ("true") marks a GPU node whose GPUs serve remote pods only.
	NodeRemoteServerLabel = globalDomainName + "/remote-server"
	// NodeRemoteConsumerLabel ("true") marks a node that runs remote vGPU pods.
	NodeRemoteConsumerLabel = globalDomainName + "/remote-consumer"
)

func initConstants() {
	VGPUComputePolicyAnnotation = globalDomainName + "/vgpu-compute-policy"
	MIGDeviceResourceNamePrefix = globalDomainName + "/mig-"
	VGPUNumberResourceName = globalDomainName + "/vgpu-number"
	VGPUMemoryResourceName = globalDomainName + "/vgpu-memory"
	VGPUCoreResourceName = globalDomainName + "/vgpu-cores"
	NodeDeviceHeartbeatAnnotation = globalDomainName + "/node-device-heartbeat"
	NodeDeviceRegisterAnnotation = globalDomainName + "/node-device-register"
	NodeDeviceTopologyAnnotation = globalDomainName + "/node-device-topology"
	NodeConfigInfoAnnotation = globalDomainName + "/node-config-info"
	NodeGPUDomainAnnotation = globalDomainName + "/node-gpu-domain"
	PodIncludeGpuTypeAnnotation = globalDomainName + "/include-gpu-type"
	PodExcludeGpuTypeAnnotation = globalDomainName + "/exclude-gpu-type"
	NodeSchedulerPolicyAnnotation = globalDomainName + "/node-scheduler-policy"
	DeviceSchedulerPolicyAnnotation = globalDomainName + "/device-scheduler-policy"
	MemorySchedulerPolicyAnnotation = globalDomainName + "/memory-scheduler-policy"
	SchedulerStuckGracePeriodAnnotation = globalDomainName + "/stuck-grace-period"
	DeviceTopologyModeAnnotation = globalDomainName + "/device-topology-mode"
	CrossPodTopologyAnnotation = globalDomainName + "/cross-pod-topology"
	PodIncludeGPUUUIDAnnotation = globalDomainName + "/include-gpu-uuid"
	PodExcludeGPUUUIDAnnotation = globalDomainName + "/exclude-gpu-uuid"
	PodPredicateNodeAnnotation = globalDomainName + "/predicate-node"
	PodPredicateTimeAnnotation = globalDomainName + "/predicate-time"
	PodAssignedPhaseLabel = globalDomainName + "/assigned-phase"
	PodMetricsNodeLabel = globalDomainName + "/metrics-node"
	PodVGPUPreAllocAnnotation = globalDomainName + "/pre-allocated"
	PodVGPURealAllocAnnotation = globalDomainName + "/real-allocated"
	VGPUAccessModeAnnotation = globalDomainName + "/vgpu-access-mode"
	NodeRemoteEndpointsAnnotation = globalDomainName + "/remote-endpoints"
	NodeRemoteSelectorsAnnotation = globalDomainName + "/remote-selectors"
	NodeRemoteServerLabel = globalDomainName + "/remote-server"
	NodeRemoteConsumerLabel = globalDomainName + "/remote-consumer"
}

func GetGlobalDomain() string {
	return globalDomainName
}

func MustInitGlobalDomain(domain string) {
	initDomainOnce.Do(func() {
		domain = strings.TrimSpace(domain)
		if domain == "" {
			klog.Fatalf("domain name cannot be empty")
		}
		if domain != globalDomainName {
			globalDomainName = domain
			initConstants()
		}
		klog.Infof("Successfully set the domain name to %q", domain)
	})
}

const (
	HundredCore = 100

	// MaxContainerLimit max container num
	MaxContainerLimit = 300000
	// PodAnnotationMaxLength pod annotation max data length 1MB
	PodAnnotationMaxLength = 1024 * 1024

	AllocateCheckErrMsg           = "Allocate check failed"
	PreStartContainerCheckErrMsg  = "PreStartContainer check failed"
	PreStartContainerCheckErrType = "PreStartContainerCheckErr"

	ManagerRootPath = "/etc/vgpu-manager"
	Config          = "config"
	Tools           = "tools"
	Checkpoints     = "checkpoints"
	Watcher         = "watcher"
	Registry        = "registry"
	Claims          = "claims"
	Driver          = "driver"
	SMUtilFile      = "sm_util.config"
	VMemNode        = "vmem_node"
	VMemNodeFile    = "vmem_node.config"
	// VGPUConfigFile is the per-container quota region the library reads.
	// Lives here because both the device-plugin container directory and the
	// remote session directory are built from it.
	VGPUConfigFile = "vgpu.config"
	// SMNode is the per-container shared region backing container-wide SM
	// (compute) isolation, named symmetrically with VMemNode: vmem_node holds
	// the cross-process state of memory isolation, sm_node that of compute
	// isolation. See docs/sm_multiproc_shared_bucket_design.md.
	SMNode     = "sm_node"
	SMNodeFile = "sm_node.config"

	RemoteSessionBasePath = "/etc/vgpu-manager/remote-sessions"
)

const (
	LdPreloadEnv     = "LD_PRELOAD"
	LdLibraryPathEnv = "LD_LIBRARY_PATH"
	// CUDA_MEM_LIMIT_<index> gpu memory limit
	CudaMemoryLimitEnv = "CUDA_MEM_LIMIT"
	// CUDA_MEM_RATIO_<index> gpu memory ratio
	CudaMemoryRatioEnv = "CUDA_MEM_RATIO"
	// CUDA_CORE_LIMIT_<index> gpu core limit
	CudaCoreLimitEnv = "CUDA_CORE_LIMIT"
	// CUDA_CORE_SOFT_LIMIT_<index> gpu core soft limit
	CudaSoftCoreLimitEnv = "CUDA_CORE_SOFT_LIMIT"
	// CUDA_CORE_SOFT_LIMIT_<index> gpu memory oversold switch
	CudaMemoryOversoldEnv = "CUDA_MEM_OVERSOLD"
	VMemoryNodeEnabled    = "VMEMORY_NODE_ENABLED"
	// VulkanMemoryLimitEnabled and VulkanCoreLimitEnabled are the fallback for
	// vgpu.config's vulkan_memory_limit / vulkan_core_limit, read by the library
	// when no config file is mounted (as VMEMORY_NODE_ENABLED is for vmem_node).
	VulkanMemoryLimitEnabled = "VGPU_VULKAN_MEMORY_LIMIT"
	VulkanCoreLimitEnabled   = "VGPU_VULKAN_CORE_LIMIT"
	// ManagerVisibleDevice Single GPU UUID visible to the container
	ManagerVisibleDevice = "MANAGER_VISIBLE_DEVICE"
	// ManagerVisibleDevices List of GPU UUIDs visible to container
	ManagerVisibleDevices = "MANAGER_VISIBLE_DEVICES"
	// ManagerCompatibilityMode Indicate the compatibility mode of the environment
	ManagerCompatibilityMode  = "MANAGER_COMPATIBILITY_MODE"
	ExternalSmWatcherEnabled  = "EXTERNAL_SM_WATCHER_ENABLED"
	ManagerClientRegisterUuid = "MANAGER_CLIENT_REGISTER_UUID"
	ManagerVGpuClaimUid       = "MANAGER_VGPU_CLAIM_UID"
	CudaSMSharedBucket        = "CUDA_SM_SHARED_BUCKET"
	CudaMemoryUVAAdvise       = "CUDA_MEM_UVA_ADVISE"
	RemoteSessionBasePathEnv  = "VGPU_CONFIG_SESSION_BASE"

	PodNameEnv      = "VGPU_POD_NAME"
	PodNamespaceEnv = "VGPU_POD_NAMESPACE"
	PodUIDEnv       = "VGPU_POD_UID"
	ContNameEnv     = "VGPU_CONTAINER_NAME"
	DisableVGPUEnv  = "DISABLE_VGPU_CONTROL"

	CudaDeviceOrder    = "CUDA_DEVICE_ORDER"
	CudaVisibleDevices = "CUDA_VISIBLE_DEVICES"
	// DeviceOrderFastestFirst According to the graphics card from fast to slow order.
	DeviceOrderFastestFirst = "FASTEST_FIRST"
	// DeviceOrderPciBusId According to the number of PCI bus from small to large, consistent with nvidia-smi.
	DeviceOrderPciBusId = "PCI_BUS_ID"
)

type ComputePolicy string

const (
	// NoneComputePolicy There are no computing power limitations, tasks compete for GPUs on their own.
	NoneComputePolicy ComputePolicy = "none"
	// BalanceComputePolicy Automatically balance GPU load, maximize GPU utilization,
	// allocate idle computing power to ongoing tasks,
	// and roll back excess computing power when new tasks require it.
	BalanceComputePolicy ComputePolicy = "balance"
	// FixedComputePolicy Run tasks with a fixed computing power quota,
	// and the utilization rate will not exceed the quota.
	// Default strategy
	FixedComputePolicy ComputePolicy = "fixed" // default
)

type SchedulerPolicy string

const (
	NonePolicy SchedulerPolicy = "none"
	// BinpackPolicy means the lower device memory remained after this allocation, the better
	BinpackPolicy SchedulerPolicy = "binpack"
	// SpreadPolicy means better put this task into an idle GPU card than a shared GPU card
	SpreadPolicy SchedulerPolicy = "spread"
)

type AssignedPhase string

const (
	AssignPhaseFiltering  AssignedPhase = "filtering"
	AssignPhaseAllocating AssignedPhase = "allocating"
	AssignPhaseSucceed    AssignedPhase = "succeed"
	AssignPhaseFailed     AssignedPhase = "failed"
)

type TopologyMode string

const (
	// NoneTopology Do not use any topology mode to allocate devices.
	NoneTopology TopologyMode = "none"
	// NUMATopology aligns the allocated devices according to numa nodes.
	// Best-effort: if no single NUMA node can hold the requested device count,
	// the allocator silently falls back to cross-NUMA allocation.
	NUMATopology TopologyMode = "numa"
	// NUMATopologyStrict same as NUMATopology but does NOT fall back. If no
	// single NUMA node can hold the request, the node is rejected and the pod
	// stays Unschedulable until either a satisfying node appears or the user
	// relaxes the constraint. Use this for latency-sensitive workloads that
	// would rather wait than be silently scheduled across NUMA boundaries.
	NUMATopologyStrict TopologyMode = "numa-strict"
	// LinkTopology find the best device set based on link topology.
	// Best-effort: if the link-topology allocator cannot find a satisfying
	// set, allocation falls back to non-topology-aware selection.
	LinkTopology TopologyMode = "link"
	// LinkTopologyStrict same as LinkTopology but does NOT fall back. The
	// node is rejected if a topology-satisfying set cannot be found. Use
	// this when NVLink-tier interconnect is a hard requirement (e.g. NCCL
	// performance contracts).
	LinkTopologyStrict TopologyMode = "link-strict"
	// PCIeTopology finds the best device set among GPUs that can reach each
	// other by peer-to-peer DMA without crossing a PCIe host bridge — the
	// link tier below NVLink (NVLink links count too, so a set can span CPU
	// sockets; it is not a NUMA guarantee). It is the useful topology on servers
	// with no NVLink at all, where `link` can only downgrade and `numa` is too
	// coarse to promise P2P. Best-effort: allocation falls back to
	// non-topology-aware selection when no such set exists.
	PCIeTopology TopologyMode = "pcie"
	// PCIeTopologyStrict same as PCIeTopology but does NOT fall back. The node
	// is rejected if no PCIe-switch-connected set can be found.
	PCIeTopologyStrict TopologyMode = "pcie-strict"
)

// DRA device attributes published by the kubelet plugin that other components
// build constraints from. Named here so the publisher and the consumers cannot
// drift apart.
const (
	// NVLinkDomainDeviceAttribute is equal for the GPUs of one NVLink-connected
	// component on one node, and never equal across nodes. Published only with
	// the kubelet plugin's TopologyDeviceAttributes feature gate.
	NVLinkDomainDeviceAttribute = "nvlinkDomain"
	// PCIeDomainDeviceAttribute is equal for the GPUs of one component on one
	// node connected by peer-to-peer DMA without crossing a PCIe host bridge
	// (NVLink links included). It is NOT the standard pcieRoot attribute, which
	// groups by root complex and so also pairs GPUs that have to cross the
	// bridge to talk.
	PCIeDomainDeviceAttribute = "pcieDomain"
	// CliqueDeviceAttribute is the NVLink fabric identity, published
	// alongside NVLinkDomainDeviceAttribute when the hardware reports one.
	CliqueDeviceAttribute = "clique"
)

// UsesLinkTiers reports whether the mode allocates through the link tier walk,
// as opposed to NUMA grouping or no topology at all. Both link and pcie do;
// they differ only in the loosest tier they accept. Callers use it to decide
// whether a node's tiered connectivity view has to be computed — which is not
// the same question as whether cross-pod NVLink alignment applies, that one
// being link-only.
func (m TopologyMode) UsesLinkTiers() bool {
	switch m.BaseTopology() {
	case LinkTopology, PCIeTopology:
		return true
	default:
		return false
	}
}

// IsStrictTopology reports whether the topology mode requires hard
// satisfaction (no silent fallback to non-topology allocation).
func (m TopologyMode) IsStrictTopology() bool {
	return m == NUMATopologyStrict || m == LinkTopologyStrict || m == PCIeTopologyStrict
}

// BaseTopology returns the underlying topology mode without the strict
// suffix. Useful when downstream logic only needs to switch on
// "numa vs link vs none" regardless of strictness.
func (m TopologyMode) BaseTopology() TopologyMode {
	switch m {
	case NUMATopology, NUMATopologyStrict:
		return NUMATopology
	case LinkTopology, LinkTopologyStrict:
		return LinkTopology
	case PCIeTopology, PCIeTopologyStrict:
		return PCIeTopology
	case NoneTopology, "":
		return NoneTopology
	default:
		return m
	}
}

// Constants representing the various MIG strategies
const (
	MigStrategyNone   = "none"
	MigStrategySingle = "single"
	MigStrategyMixed  = "mixed"
)

// Constants to represent the various device list strategies
const (
	DeviceListStrategyEnvvar         = "envvar"
	DeviceListStrategyVolumeMounts   = "volume-mounts"
	DeviceListStrategyCDIAnnotations = "cdi-annotations"
	DeviceListStrategyCDICRI         = "cdi-cri"
)

// Constants for Container Device Interface (CDI) device injection.
const (
	// CDIVendor is the vendor part of the CDI qualified device names generated
	// by the device plugin (e.g. "k8s.device-plugin.nvidia.com/gpu=<uuid>").
	// It must match the vendor used when generating the CDI specification.
	CDIVendor = "k8s.device-plugin.nvidia.com"
	// CDIClass is the CDI device class used for GPU (and MIG) devices.
	CDIClass = "gpu"
	// CDIRoot is the directory where generated CDI specification files are written.
	// It is expected to be mounted from the host (the standard CDI dynamic dir).
	CDIRoot = "/var/run/cdi"
	// CDIDeviceIDStrategy is the strategy used to name devices inside the
	// generated CDI specification. "uuid" keeps the qualified names aligned
	// with the device UUIDs allocated by the plugin.
	CDIDeviceIDStrategy = "uuid"
	// CDIDefaultAnnotationPrefix is the default prefix for CDI container
	// annotation keys (matches tags.cncf.io/container-device-interface).
	CDIDefaultAnnotationPrefix = "cdi.k8s.io/"
	// CDIDefaultHookPath is the fallback host path to the NVIDIA CDI hook binary
	// referenced from the generated CDI specification. The binary is bundled in
	// the image and installed to the host manager dir by the install init
	// container; the device plugin resolves the actual path from HOST_MANAGER_DIR.
	CDIDefaultHookPath = ManagerRootPath + "/nvidia-cdi-hook"
	// CDIDefaultDriverRoot is the default driver root used for CDI spec generation.
	CDIDefaultDriverRoot = "/"
)

type MemorySchedulerPolicy string

const (
	// VirtualMemoryPolicy means selecting nodes with GPU virtual memory enabled
	VirtualMemoryPolicy MemorySchedulerPolicy = "virtual"
	// PhysicalMemoryPolicy Means selecting nodes with GPU physical memory
	PhysicalMemoryPolicy MemorySchedulerPolicy = "physical"
)

func (p MemorySchedulerPolicy) String() string {
	return string(p)
}

// FeatureGates
const (
	// GPUCoreResourcePlugin reports virtual GPU core resources to kubelet
	// for node allocatable visibility only.
	GPUCoreResourcePlugin = "GPUCoreResourcePlugin"

	// GPUMemoryResourcePlugin reports virtual GPU memory resources to kubelet
	// for node allocatable visibility only.
	GPUMemoryResourcePlugin = "GPUMemoryResourcePlugin"

	// AllocationFailureReschedule enables rescheduling or recovery for pods
	// whose device allocation failed or whose assigned devices became abnormal.
	AllocationFailureReschedule = "AllocationFailureReschedule"

	// TopologyAwareGPUAllocation prefers better multi-GPU combinations based on topology.
	TopologyAwareGPUAllocation = "TopologyAwareGPUAllocation"

	// SharedSMUtilizationWatcher enables a shared watcher to monitor SM utilization
	// instead of starting one watcher per container.
	SharedSMUtilizationWatcher = "SharedSMUtilizationWatcher"

	// SerializedNodeBind serializes bind operations in the scheduler extender
	// to reduce allocation conflicts during concurrent pod creation.
	SerializedNodeBind = "SerializedNodeBind"

	// SerializedNodeFilter serializes filter operations in the scheduler extender
	// to avoid inconsistent resource views during concurrent scheduling.
	SerializedNodeFilter = "SerializedNodeFilter"

	// VirtualMemoryTracking tracks virtual device memory allocation through local records.
	VirtualMemoryTracking = "VirtualMemoryTracking"

	// DevicePluginClientMode enables Unix gRPC client mode for communication
	// between allocated containers and the device plugin.
	DevicePluginClientMode = "DevicePluginClientMode"

	// NRISupport enables the in-process NRI plugin path: per-container partition
	// directory mounts move from DRA Prepare/CDI to the NRI CreateContainer
	// hook. Requires VGPUSupport. When DevicePluginClientMode is also enabled,
	// the NRI cache is shared with the register server to drive its pod-uid
	// resolution path; NRISupport does not require DevicePluginClientMode.
	NRISupport = "NRISupport"

	// HonorPreAllocatedDeviceIDs makes preferred allocation follow
	// pre-allocated device IDs whenever possible.
	HonorPreAllocatedDeviceIDs = "HonorPreAllocatedDeviceIDs"

	// RemoteGPUSupport is the feature gate name shared by the kubelet-plugin
	// and the device-monitor registries.
	RemoteGPUSupport = "RemoteGPUSupport"

	// VulkanMemoryLimit makes the device plugin (classic) and the kubelet
	// plugin (DRA) generate the Vulkan implicit layer manifest and inject it,
	// with its environment, into vGPU containers, so the Vulkan loader loads
	// libvgpu-control.so as a layer that holds Vulkan device memory to the
	// container's limit. Registered in both gate registries.
	VulkanMemoryLimit = "VulkanMemoryLimit"

	// VulkanCoreLimit makes the Vulkan layer VulkanMemoryLimit injects also
	// limit SM time (the memory gate alone limits memory only). It needs
	// VulkanMemoryLimit, which injects the layer. Registered in both gate
	// registries.
	VulkanCoreLimit = "VulkanCoreLimit"
)

// CompatibilityMode Container environment compatibility mode type
type CompatibilityMode int32

const (
	// HostMode Indicates that the GPU tasks is running on the host.
	HostMode CompatibilityMode = 0
	// CGroupv1Mode Indicates that GPU tasks run within the container built by cgroup v1.
	CGroupv1Mode CompatibilityMode = 1
	// CGroupv2Mode Indicates that GPU tasks run within the container built by cgroup v2.
	CGroupv2Mode CompatibilityMode = 2
	// OpenKernelMode Indicates the open-source kernel currently used by the GPU driver.
	OpenKernelMode CompatibilityMode = 100
	// ClientRegMode Use client mode to register GPU tasks.
	ClientRegMode CompatibilityMode = 200
	// SessionMode Indicates remote-GPU session accounting on a lupine-server node:
	// the library aggregates by the session pids.config (library/include/hook.h,
	// SESSION_COMPATIBILITY_MODE). Requires the server pod to run with hostPID.
	SessionMode CompatibilityMode = 300
)

// vGPU access mode (remote GPU, design v2.x). Published on every device by
// the DRA driver as the `accessMode` attribute; requested per pod through
// VGPUAccessModeAnnotation (default local).
const (
	AccessModeLocal  = "local"
	AccessModeRemote = "remote"
	// AccessModeAttribute is the DRA device attribute name.
	AccessModeAttribute = "accessMode"
)

func RequiredNRIPluginsContainerAnnotation(container string) string {
	return plugin.RequiredPluginsAnnotation + "/container." + container
}

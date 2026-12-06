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

package options

import (
	"flag"
	"fmt"
	"os"
	"strconv"
	"strings"

	"github.com/coldzerofear/vgpu-manager/pkg/device/remotegpu"
	"github.com/coldzerofear/vgpu-manager/pkg/util"
	pkgversion "github.com/coldzerofear/vgpu-manager/pkg/version"
	"github.com/spf13/pflag"
	"k8s.io/apimachinery/pkg/util/runtime"
	"k8s.io/apiserver/pkg/util/compatibility"
	"k8s.io/component-base/featuregate"
	"k8s.io/klog/v2"
	pluginapi "k8s.io/kubelet/pkg/apis/deviceplugin/v1beta1"
)

type Options struct {
	KubeConfigFile string
	MasterURL      string
	QPS            float32
	Burst          int
	Timeout        uint

	Domain               string
	NodeName             string
	CGroupDriver         string
	DeviceListStrategy   []string
	DeviceSplitCount     int
	DeviceMemoryScaling  float64
	DeviceMemoryFactor   int
	DeviceMemoryOverride int
	DeviceCoresScaling   float64
	NodeConfigPath       string
	ExcludeDevices       string
	DevicePluginPath     string
	PprofBindPort        int
	GDSEnabled           bool
	MOFEDEnabled         bool
	GDRCopyEnabled       bool
	OpenKernelModules    bool
	MigStrategy          string
	ImexChannelIDs       []int
	ImexRequired         bool
	CDIAnnotationPrefix  string
	CDIRoot              string
	HostDriverRoot       string
	ContainerDriverRoot  string
	RemoteServer         bool
	RemoteConsumer       bool
	RemoteConsumerNum    int
	RemoteAgentEndpoint  string
	FeatureGate          featuregate.MutableFeatureGate
}

const (
	defaultQPS     = 20.0
	defaultBurst   = 30
	defaultTimeout = 0 // seconds, 0 means no timeout, follow the default behavior of kubernetes client.

	defaultDeviceListStrategy  = util.DeviceListStrategyEnvvar
	defaultDeviceSplitCount    = 10
	defaultDeviceMemoryFactor  = 1
	defaultDeviceMemoryScaling = 1.0
	defaultDeviceCoresScaling  = 1.0
	defaultPprofBindPort       = 0
	defaultMigStrategy         = util.MigStrategyNone
	// defaultRemoteConsumerVGPU is how many remote vGPUs one consumer node
	// runs at a time. It has no local GPUs to derive a number from, so this
	// is a plain concurrency cap.
	defaultRemoteConsumerVGPU = 1000

	defaultCDIAnnotationPrefix = util.CDIDefaultAnnotationPrefix
	defaultDriverRoot          = util.CDIDefaultDriverRoot

	Component = "devicePlugin"

	// GPUCoreResourcePlugin feature gate will report the virtual cores of the node device to kubelet.
	GPUCoreResourcePlugin featuregate.Feature = util.GPUCoreResourcePlugin
	// GPUMemoryResourcePlugin feature gate will report the virtual memory of the node device to kubelet.
	GPUMemoryResourcePlugin featuregate.Feature = util.GPUMemoryResourcePlugin
	// AllocationFailureReschedule feature gate will attempt to reschedule Pods that meet the criteria.
	AllocationFailureReschedule featuregate.Feature = util.AllocationFailureReschedule
	// TopologyAwareGPUAllocation feature gate will report gpu topology information to node.
	TopologyAwareGPUAllocation featuregate.Feature = util.TopologyAwareGPUAllocation
	// SharedSMUtilizationWatcher feature gate will initiate an independent utilization observation thread to share the results with the vGPU Pod node, reducing driver call consumption.
	SharedSMUtilizationWatcher featuregate.Feature = util.SharedSMUtilizationWatcher
	// VirtualMemoryTracking feature gate will track the allocation of virtual memory on devices and provide more precise virtual memory limitations.
	VirtualMemoryTracking featuregate.Feature = util.VirtualMemoryTracking
	// DevicePluginClientMode feature gate will vGPU container to communicate and register devices using Unix sockets and managers, providing stronger security.
	DevicePluginClientMode featuregate.Feature = util.DevicePluginClientMode
	// HonorPreAllocatedDeviceIDs makes preferred allocation follow pre-allocated device IDs whenever possible.
	HonorPreAllocatedDeviceIDs featuregate.Feature = util.HonorPreAllocatedDeviceIDs
	// RemoteGPUSupport feature gate allows this node to serve its GPUs to remote vGPU pods.
	RemoteGPUSupport featuregate.Feature = util.RemoteGPUSupport
	// VulkanMemoryLimit feature gate injects the Vulkan implicit layer into vGPU containers.
	VulkanMemoryLimit featuregate.Feature = util.VulkanMemoryLimit
	// VulkanCoreLimit feature gate makes the Vulkan layer limit SM time; independent of VulkanMemoryLimit.
	VulkanCoreLimit featuregate.Feature = util.VulkanCoreLimit
)

var (
	version             bool
	defaultFeatureGates = map[featuregate.Feature]featuregate.FeatureSpec{
		GPUCoreResourcePlugin:       {Default: false, PreRelease: featuregate.Alpha},
		GPUMemoryResourcePlugin:     {Default: false, PreRelease: featuregate.Alpha},
		AllocationFailureReschedule: {Default: false, PreRelease: featuregate.Alpha},
		TopologyAwareGPUAllocation:  {Default: false, PreRelease: featuregate.Alpha},
		SharedSMUtilizationWatcher:  {Default: false, PreRelease: featuregate.Alpha},
		VirtualMemoryTracking:       {Default: false, PreRelease: featuregate.Alpha},
		DevicePluginClientMode:      {Default: false, PreRelease: featuregate.Alpha},
		HonorPreAllocatedDeviceIDs:  {Default: false, PreRelease: featuregate.Alpha},
		RemoteGPUSupport:            {Default: false, PreRelease: featuregate.Alpha},
		VulkanMemoryLimit:           {Default: false, PreRelease: featuregate.Alpha},
		VulkanCoreLimit:             {Default: false, PreRelease: featuregate.Alpha},
	}
)

func NewOptions() *Options {
	featureGate := featuregate.NewFeatureGate()
	runtime.Must(featureGate.Add(defaultFeatureGates))
	runtime.Must(compatibility.DefaultComponentGlobalsRegistry.Register(
		Component,
		compatibility.DefaultBuildEffectiveVersion(),
		featureGate,
	))
	var imexChannelIDs []int
	for _, val := range strings.Split(os.Getenv("IMEX_CHANNEL_IDS"), ",") {
		if val = strings.TrimSpace(val); val == "" {
			continue
		}
		if atoi, err := strconv.Atoi(val); err == nil {
			imexChannelIDs = append(imexChannelIDs, atoi)
		}
	}
	agentEndpoint := util.GetEnvDefault("REMOTE_AGENT_ENDPOINT",
		fmt.Sprintf(":%d", remotegpu.DefaultAgentPort))
	return &Options{
		QPS:                  defaultQPS,
		Burst:                defaultBurst,
		Timeout:              defaultTimeout,
		Domain:               util.GetGlobalDomain(),
		NodeName:             os.Getenv("NODE_NAME"),
		CGroupDriver:         os.Getenv("CGROUP_DRIVER"),
		DeviceListStrategy:   []string{defaultDeviceListStrategy},
		DeviceSplitCount:     defaultDeviceSplitCount,
		DeviceCoresScaling:   defaultDeviceCoresScaling,
		DeviceMemoryScaling:  defaultDeviceMemoryScaling,
		DeviceMemoryFactor:   defaultDeviceMemoryFactor,
		DeviceMemoryOverride: util.GetEnvIntDefault("DEVICE_MEMORY_OVERRIDE", 0),
		DevicePluginPath:     pluginapi.DevicePluginPath,
		PprofBindPort:        defaultPprofBindPort,
		MigStrategy:          defaultMigStrategy,
		CDIRoot:              util.GetEnvDefault("CDI_ROOT", util.CDIRoot),
		CDIAnnotationPrefix:  defaultCDIAnnotationPrefix,
		FeatureGate:          featureGate,
		ImexChannelIDs:       imexChannelIDs,
		ImexRequired:         util.GetEnvEnabled("IMEX_REQUIRED"),
		GDSEnabled:           util.GetEnvEnabled("GDS_ENABLED"),
		MOFEDEnabled:         util.GetEnvEnabled("MOFED_ENABLED"),
		GDRCopyEnabled:       util.GetEnvEnabled("GDRCOPY_ENABLED"),
		HostDriverRoot:       util.GetEnvDefault("NVIDIA_DRIVER_ROOT", defaultDriverRoot),
		ContainerDriverRoot:  util.GetEnvDefault("DRIVER_ROOT_CTR_PATH", "/driver-root"),
		RemoteServer:         util.GetEnvEnabled("REMOTE_SERVER"),
		RemoteConsumer:       util.GetEnvEnabled("REMOTE_CONSUMER"),
		RemoteConsumerNum:    defaultRemoteConsumerVGPU,
		RemoteAgentEndpoint:  agentEndpoint,
	}
}

func (o *Options) InitFlags(fs *flag.FlagSet) {
	klog.InitFlags(fs)
	// Opt into the new klog behavior so that -stderrthreshold is honored even
	// when -logtostderr=true (the default).
	// Ref: kubernetes/klog#212, kubernetes/klog#432
	_ = fs.Set("legacy_stderr_threshold_behavior", "false")
	_ = fs.Set("stderrthreshold", "INFO")
	pflag.CommandLine.SortFlags = false
	pflag.StringVar(&o.KubeConfigFile, "kubeconfig", o.KubeConfigFile, "Path to a kubeconfig. Only required if out-of-cluster.")
	pflag.StringVar(&o.MasterURL, "master", o.MasterURL, "The address of the Kubernetes API server. Overrides any value in kubeconfig. Only required if out-of-cluster.")
	pflag.Float32Var(&o.QPS, "kube-api-qps", o.QPS, "QPS to use while talking with kubernetes apiserver.")
	pflag.IntVar(&o.Burst, "kube-api-burst", o.Burst, "Burst to use while talking with kubernetes apiserver.")
	pflag.UintVar(&o.Timeout, "kube-timeout", o.Timeout, "Timeout to use while talking with kube-apiserver.")
	pflag.StringVar(&o.Domain, "domain", o.Domain, "Set global domain name to replace all resource and annotation domains.")
	pflag.StringVar(&o.NodeName, "node-name", o.NodeName, "If non-empty, will use this string as identification instead of the actual node name.")
	pflag.StringVar(&o.CGroupDriver, "cgroup-driver", o.CGroupDriver, "Specify the cgroup driver used. (supported values: \"cgroupfs\" | \"system\")")
	pflag.StringSliceVar(&o.DeviceListStrategy, "device-list-strategy", o.DeviceListStrategy, "The desired strategy for passing the device list to the underlying runtime. Multiple comma-separated values may be combined. (supported values: \"envvar\" | \"volume-mounts\" | \"cdi-annotations\" | \"cdi-cri\")")
	pflag.IntVar(&o.DeviceSplitCount, "device-split-count", o.DeviceSplitCount, "The maximum number of vGPU that can be split per physical GPU.")
	pflag.Float64Var(&o.DeviceCoresScaling, "device-cores-scaling", o.DeviceCoresScaling, "The ratio for NVIDIA device cores scaling.")
	pflag.Float64Var(&o.DeviceMemoryScaling, "device-memory-scaling", o.DeviceMemoryScaling, "The ratio for NVIDIA device memory scaling.")
	pflag.IntVar(&o.DeviceMemoryFactor, "device-memory-factor", o.DeviceMemoryFactor, "The default gpu memory block size is 1MB.")
	pflag.IntVar(&o.DeviceMemoryOverride, "device-memory-override", o.DeviceMemoryOverride, "Memory size (MiB) to use for GPUs that cannot report one, i.e. unified-memory parts such as GB10 where NVML has no device memory to query. 0 disables it. (env: DEVICE_MEMORY_OVERRIDE)")
	pflag.StringVar(&o.NodeConfigPath, "node-config-path", o.NodeConfigPath, "Specify the node configuration path to apply differentiated configuration to the node.")
	pflag.StringVar(&o.ExcludeDevices, "exclude-devices", "", "Specify the GPU IDs that need to be excluded. (example: \"0,1,2\" | \"0-2\")")
	pflag.StringVar(&o.DevicePluginPath, "device-plugin-path", o.DevicePluginPath, "The path for kubelet receive device plugin registration.")
	pflag.IntVar(&o.PprofBindPort, "pprof-bind-port", o.PprofBindPort, "The port that the debugger listens. (default disable)")
	pflag.BoolVar(&o.GDSEnabled, "gds-enabled", o.GDSEnabled, "Ensure that containers that request NVIDIA GPU resources are started with GPUDirect Storage support.")
	pflag.BoolVar(&o.MOFEDEnabled, "mofed-enabled", o.MOFEDEnabled, "Ensure that containers that request NVIDIA GPU resources are started with MOFED support.")
	pflag.BoolVar(&o.GDRCopyEnabled, "gdrcopy-enabled", o.GDRCopyEnabled, "Ensure that containers that request NVIDIA GPU resources are started with GDRCopy support.")
	pflag.BoolVar(&o.OpenKernelModules, "open-kernel-modules", true, "If an open GPU kernel module or new version driver is installed, enable it to improve vGPU library compatibility.")
	pflag.StringVar(&o.MigStrategy, "mig-strategy", o.MigStrategy, "Strategy for starting MIG device plugin service. (supported values: \"none\" | \"single\" | \"mixed\")")
	pflag.IntSliceVar(&o.ImexChannelIDs, "imex-channel-ids", o.ImexChannelIDs, "A list of IMEX channels to inject.")
	pflag.BoolVar(&o.ImexRequired, "imex-required", o.ImexRequired, "The specified IMEX channels are required.")
	pflag.StringVar(&o.CDIRoot, "cdi-root", o.CDIRoot, "Absolute path to the directory where CDI files will be generated.")
	pflag.StringVar(&o.CDIAnnotationPrefix, "cdi-annotation-prefix", o.CDIAnnotationPrefix, "The prefix to use for CDI container annotation keys. (only used with the \"cdi-annotations\" strategy)")
	pflag.StringVar(&o.HostDriverRoot, "host-driver-root", o.HostDriverRoot, "The root path for the NVIDIA driver installation on the host. (typical values are '/' or '/run/nvidia/driver')")
	pflag.StringVar(&o.ContainerDriverRoot, "container-driver-root", o.ContainerDriverRoot, "The path where the NVIDIA driver root is mounted in the container; used for generating CDI specifications.")
	pflag.BoolVar(&o.RemoteServer, "remote-server", o.RemoteServer, "Serve this node's GPUs to remote vGPU pods on other nodes. (requires the RemoteGPUSupport feature gate)")
	pflag.BoolVar(&o.RemoteConsumer, "remote-consumer", o.RemoteConsumer, "Run remote vGPU pods on this node, whose GPUs are on remote servers. (requires the RemoteGPUSupport feature gate)")
	pflag.IntVar(&o.RemoteConsumerNum, "remote-consumer-number", o.RemoteConsumerNum, "How many remote vGPUs this consumer node runs at a time.")
	pflag.StringVar(&o.RemoteAgentEndpoint, "remote-agent-endpoint", o.RemoteAgentEndpoint, "The remote-agent on this node: grpc://host:port or unix:///path. An empty host means the node's InternalIP.")
	o.FeatureGate.AddFlag(pflag.CommandLine)
	pflag.BoolVar(&version, "version", false, "Print version information and quit.")
	pflag.CommandLine.AddGoFlagSet(fs)
}

func (o *Options) FlagParse() {
	pflag.Parse()
}

// Validate checks the option combinations the flags alone cannot express.
func (o *Options) Validate() error {
	if o.FeatureGate.Enabled(RemoteGPUSupport) {
		if o.FeatureGate.Enabled(GPUCoreResourcePlugin) {
			return fmt.Errorf("feature gate %s is currently mutually exclusive with %s", RemoteGPUSupport, GPUCoreResourcePlugin)
		}
		if o.FeatureGate.Enabled(GPUMemoryResourcePlugin) {
			return fmt.Errorf("feature gate %s is currently mutually exclusive with %s", RemoteGPUSupport, GPUMemoryResourcePlugin)
		}
		if o.FeatureGate.Enabled(DevicePluginClientMode) {
			return fmt.Errorf("feature gate %s is currently mutually exclusive with %s", RemoteGPUSupport, DevicePluginClientMode)
		}
		if o.FeatureGate.Enabled(HonorPreAllocatedDeviceIDs) {
			return fmt.Errorf("feature gate %s is currently mutually exclusive with %s", RemoteGPUSupport, HonorPreAllocatedDeviceIDs)
		}
		if !o.RemoteServer && !o.RemoteConsumer {
			return fmt.Errorf("invalid feature gate %s: --remote-server or --remote-consumer must be enabled", RemoteGPUSupport)
		}
	}
	if o.RemoteServer || o.RemoteConsumer {
		if !o.FeatureGate.Enabled(RemoteGPUSupport) {
			return fmt.Errorf("--remote-server and --remote-consumer require the %s feature gate", RemoteGPUSupport)
		}
		// A remote role builds no local vgpu-number plugin, and a remote
		// consumer container has no libvgpu-control.so: the Vulkan layer
		// would have nothing to act on.
		if o.FeatureGate.Enabled(VulkanMemoryLimit) {
			return fmt.Errorf("feature gate %s cannot be used with --remote-server or --remote-consumer", VulkanMemoryLimit)
		}
		if o.FeatureGate.Enabled(VulkanCoreLimit) {
			return fmt.Errorf("feature gate %s cannot be used with --remote-server or --remote-consumer", VulkanCoreLimit)
		}
		// Consumer no need to set up agent communication endpoints
		if o.RemoteServer {
			if _, err := remotegpu.ParseAgentEndpoint(o.RemoteAgentEndpoint); err != nil {
				return err
			}
		}
	}
	if o.RemoteServer && !o.RemoteConsumer {
		// No pod is admitted on a node that only serves its GPUs, so there is no
		// failed allocation here to reschedule; that happens on consumer nodes.
		if o.FeatureGate.Enabled(AllocationFailureReschedule) {
			return fmt.Errorf("feature gate %s has nothing to do with --remote-server alone: pods are admitted on consumer nodes, enable it there", AllocationFailureReschedule)
		}
	}
	if !o.RemoteServer && o.RemoteConsumer {
		// A node that only consumes remote GPUs has no GPUs to partition. The
		// plugin factory skips MIG for it either way; asking for a strategy
		// here is a configuration mistake worth saying so.
		if o.MigStrategy != util.MigStrategyNone {
			return fmt.Errorf("--mig-strategy=%s: a node with --remote-consumer alone has no GPUs to partition, use \"none\"", o.MigStrategy)
		}
	}
	if o.RemoteConsumer {
		if o.MigStrategy == util.MigStrategySingle {
			return fmt.Errorf("--remote-consumer=true and --mig-strategy=single, currently mutually exclusive")
		}
		if o.RemoteConsumerNum <= 0 {
			return fmt.Errorf("--remote-consumer-number must be greater than 0")
		}
	}
	return nil
}

func (o *Options) PrintAndExitIfRequested() {
	o.FlagParse()
	if version {
		fmt.Printf("%#v\n", pkgversion.Get())
		os.Exit(0)
	}
}

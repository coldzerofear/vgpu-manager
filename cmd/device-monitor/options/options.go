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
	"time"

	"github.com/coldzerofear/vgpu-manager/pkg/util"
	"k8s.io/apimachinery/pkg/util/runtime"
	"k8s.io/apiserver/pkg/util/compatibility"
	"k8s.io/component-base/featuregate"
	"k8s.io/klog/v2"

	pkgversion "github.com/coldzerofear/vgpu-manager/pkg/version"
	"github.com/spf13/pflag"
)

type Options struct {
	KubeConfigFile string
	MasterURL      string
	QPS            float32
	Burst          int

	Domain               string
	NodeName             string
	CGroupDriver         string
	NodeConfigPath       string
	ServerBindPort       int
	PprofBindPort        int
	EnableRBAC           bool
	EnableTls            bool
	TlsKeyFile           string
	TlsCertFile          string
	CertRefreshInterval  time.Duration
	MinScrapeInterval    time.Duration
	StuckGracePeriod     time.Duration
	ContainerDriverRoot  string
	DeviceMemoryOverride int
	EnableDRAMonitor     bool
	RemoteSessionBase    string
	FeatureGate          featuregate.MutableFeatureGate
}

const (
	defaultQPS                 = 20.0
	defaultBurst               = 30
	defaultServerBindPort      = 3456
	defaultPprofBindPort       = 0
	defaultCertRefreshInterval = 5 * time.Second
	defaultMinScrapeInterval   = time.Second
	defaultStuckGracePeriod    = 30 * time.Second

	Component = "deviceMonitor"
	// SharedSMUtilizationWatcher feature gate will obtain shared utilization data aggregation corresponding indicators from external observers.
	SharedSMUtilizationWatcher featuregate.Feature = util.SharedSMUtilizationWatcher
	// VirtualMemoryTracking feature gate will track the allocation of virtual memory on the device and provide more accurate virtual memory monitoring statistics.
	VirtualMemoryTracking featuregate.Feature = util.VirtualMemoryTracking
	// RemoteGPUSupport feature gate makes the DRA collector account for remote consumers of this node's devices (sessions instead of cgroups).
	RemoteGPUSupport featuregate.Feature = util.RemoteGPUSupport
)

var (
	version             bool
	defaultFeatureGates = map[featuregate.Feature]featuregate.FeatureSpec{
		SharedSMUtilizationWatcher: {Default: false, PreRelease: featuregate.Alpha},
		VirtualMemoryTracking:      {Default: false, PreRelease: featuregate.Alpha},
		RemoteGPUSupport:           {Default: false, PreRelease: featuregate.Alpha},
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
	remoteSessionBasePath := util.GetEnvDefault(
		util.RemoteSessionBasePathEnv,
		util.RemoteSessionBasePath,
	)
	return &Options{
		QPS:                  defaultQPS,
		Burst:                defaultBurst,
		Domain:               util.GetGlobalDomain(),
		NodeName:             os.Getenv("NODE_NAME"),
		CGroupDriver:         os.Getenv("CGROUP_DRIVER"),
		ServerBindPort:       defaultServerBindPort,
		PprofBindPort:        defaultPprofBindPort,
		CertRefreshInterval:  defaultCertRefreshInterval,
		MinScrapeInterval:    defaultMinScrapeInterval,
		DeviceMemoryOverride: util.GetEnvIntDefault("DEVICE_MEMORY_OVERRIDE", 0),
		StuckGracePeriod:     defaultStuckGracePeriod,
		RemoteSessionBase:    remoteSessionBasePath,
		ContainerDriverRoot:  util.GetEnvDefault("DRIVER_ROOT_CTR_PATH", "/driver-root"),
		FeatureGate:          featureGate,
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
	pflag.StringVar(&o.Domain, "domain", o.Domain, "Set global domain name to replace all resource and annotation domains.")
	pflag.StringVar(&o.NodeName, "node-name", o.NodeName, "If non-empty, will use this string as identification instead of the actual node name.")
	pflag.StringVar(&o.CGroupDriver, "cgroup-driver", o.CGroupDriver, "Specify the cgroup driver used. (supported values: \"cgroupfs\" | \"systemd\")")
	pflag.StringVar(&o.NodeConfigPath, "node-config-path", o.NodeConfigPath, "Specify the node configuration path to apply differentiated configuration to the node.")
	pflag.IntVar(&o.ServerBindPort, "server-bind-port", o.ServerBindPort, "The port on which the server listens.")
	pflag.IntVar(&o.PprofBindPort, "pprof-bind-port", o.PprofBindPort, "The port that the debugger listens. (default disable)")
	pflag.BoolVar(&o.EnableRBAC, "enable-rbac", false, "Enable RBAC authentication for metrics service.")
	pflag.BoolVar(&o.EnableTls, "enable-tls", false, "Open TLS encrypted communication for the server. (default: false)")
	pflag.StringVar(&o.TlsKeyFile, "tls-key-file", "", "Specify tls key file path. (required --enable-tls=true)")
	pflag.StringVar(&o.TlsCertFile, "tls-cert-file", "", "Specify tls cert file path. (required --enable-tls=true)")
	pflag.DurationVar(&o.CertRefreshInterval, "cert-refresh-interval", o.CertRefreshInterval, "Certificate refresh interval duration. (Certificate auto reload will be disabled in less than 1 second)")
	pflag.DurationVar(&o.MinScrapeInterval, "min-scrape-interval", o.MinScrapeInterval, "Minimum grasping interval duration. (must be greater than or equal to 1s)")
	pflag.DurationVar(&o.StuckGracePeriod, "stuck-grace-period", o.StuckGracePeriod, "Scheduling stuck grace period, filtering the maximum delay time to the binding stage. (must be greater than or equal to 1s)")
	pflag.StringVar(&o.ContainerDriverRoot, "container-driver-root", o.ContainerDriverRoot, "The path where the NVIDIA driver root is mounted in the container; used for generating CDI specifications.")
	pflag.IntVar(&o.DeviceMemoryOverride, "device-memory-override", o.DeviceMemoryOverride, "Memory size (MiB) to use for GPUs that cannot report one, i.e. unified-memory parts such as GB10 where NVML has no device memory to query. Must match the device plugin. 0 disables it. (env: DEVICE_MEMORY_OVERRIDE)")
	pflag.BoolVar(&o.EnableDRAMonitor, "enable-dra-monitor", false, "Enable monitoring metrics for DRA driver paths.")
	pflag.StringVar(&o.RemoteSessionBase, "remote-session-base", o.RemoteSessionBase, "Remote GPU session directory root shared with remote-agent/lupine-server (used when the RemoteGPUSupport feature gate is enabled).")
	o.FeatureGate.AddFlag(pflag.CommandLine)
	pflag.BoolVar(&version, "version", false, "Print version information and quit.")
	pflag.CommandLine.AddGoFlagSet(fs)
}

func (o *Options) FlagParse() {
	pflag.Parse()
}

func (o *Options) Validate() error {
	if o.StuckGracePeriod < time.Second {
		return fmt.Errorf("--stuck-grace-period should not be less than 1 second, current: %s", o.StuckGracePeriod.String())
	}
	if o.EnableTls && (len(o.TlsKeyFile) == 0 || len(o.TlsCertFile) == 0) {
		return fmt.Errorf("when --enable-tls=true, --tls-key-file and --tls-cert-file must be provided")
	}
	if o.FeatureGate.Enabled(util.RemoteGPUSupport) && o.RemoteSessionBase == "" {
		return fmt.Errorf("--remote-session-base is required when feature gate %s is enabled", util.RemoteGPUSupport)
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

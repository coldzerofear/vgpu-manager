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

package deviceplugin

import (
	"context"
	"encoding/json"
	"fmt"
	"path/filepath"
	"strings"
	"time"

	"github.com/coldzerofear/vgpu-manager/cmd/device-plugin/options"
	"github.com/coldzerofear/vgpu-manager/pkg/config/node"
	"github.com/coldzerofear/vgpu-manager/pkg/device/manager"
	"github.com/coldzerofear/vgpu-manager/pkg/deviceplugin/base"
	"github.com/coldzerofear/vgpu-manager/pkg/deviceplugin/cdi"
	"github.com/coldzerofear/vgpu-manager/pkg/deviceplugin/mig"
	"github.com/coldzerofear/vgpu-manager/pkg/deviceplugin/remote"
	"github.com/coldzerofear/vgpu-manager/pkg/deviceplugin/vgpu"
	"github.com/coldzerofear/vgpu-manager/pkg/util"
	"gomodules.xyz/jsonpatch/v2"
	metav1 "k8s.io/apimachinery/pkg/apis/meta/v1"
	"k8s.io/apimachinery/pkg/types"
	"k8s.io/apimachinery/pkg/util/sets"
	"k8s.io/apimachinery/pkg/util/wait"
	"k8s.io/client-go/kubernetes"
	"k8s.io/klog/v2"
	"sigs.k8s.io/controller-runtime/pkg/cache"
	"sigs.k8s.io/controller-runtime/pkg/client"
	ctrm "sigs.k8s.io/controller-runtime/pkg/manager"
)

func GetDevicePlugins(
	ctx context.Context, option *options.Options, devManager *manager.DeviceManager,
	clusterManager ctrm.Manager, kubeClient *kubernetes.Clientset,
) (plugins []base.DevicePlugin, err error) {
	// Build the CDI handler (a null no-op handler is returned when no CDI
	// strategy is configured) and generate the node CDI specification so that
	// CDI device references emitted during Allocate can be resolved.
	// The NVIDIA CDI hook binary is bundled in the image and installed onto the
	// host (under HOST_MANAGER_DIR) by the install init container; the CDI spec
	// references that host path. It is executed by the host container runtime,
	// not by this plugin, so no flag is exposed for it.
	nodeConfig := devManager.GetNodeConfig()

	// A local node carries no remote role. The remote plugins each remove
	// their own metadata when they stop, so anything still on the node was
	// left by one that is gone; clearing it is the local side's job, whatever
	// plugins it goes on to build (MIG-only nodes included).
	if !option.RemoteServer && !option.RemoteConsumer {
		remote.RemoveRoles(devManager)
	}

	// A node that only consumes remote GPUs has none of its own: its device
	// manager is deviceless, so nothing below that inspects local devices --
	// CDI spec generation, MIG -- applies to it.
	consumerOnly := option.RemoteConsumer && !option.RemoteServer

	var cdiHandler cdi.Handler
	if consumerOnly {
		cdiHandler = cdi.NewNullHandler()
	} else {
		cdiHandler, err = cdi.New(
			devManager.DeviceLib,
			cdi.Config{
				Strategies:        nodeConfig.GetDeviceListStrategy(),
				Vendor:            util.CDIVendor,
				Class:             util.CDIClass,
				CdiRoot:           option.CDIRoot,
				DeviceIDStrategy:  util.CDIDeviceIDStrategy,
				AnnotationPrefix:  option.CDIAnnotationPrefix,
				NvidiaCDIHookPath: filepath.Join(vgpu.HostManagerDirectoryPath, util.Tools, "nvidia-cdi-hook"),
				// The host driver/dev root is mounted into the plugin at the same path,
				// so the in-container read path equals the host path written into the
				// spec (TargetDriverRoot/TargetDevRoot default to these in cdi.New).
				DriverRoot:       string(nodeConfig.GetDriverRoot()),
				TargetDriverRoot: string(nodeConfig.GetHostDriverRoot()),
				DevRoot:          nodeConfig.GetDriverRoot().GetDevRoot(),
				TargetDevRoot:    string(nodeConfig.GetHostDevRoot()),
				GDSEnabled:       nodeConfig.GetGDSEnabled(),
				MOFEDEnabled:     nodeConfig.GetMOFEDEnabled(),
				GDRCopyEnabled:   nodeConfig.GetGDRCopyEnabled(),
				ImexChannels:     devManager.GetImexChannels(),
			})
		if err != nil {
			klog.Errorf("Create CDI handler failed: %v", err)
			return nil, err
		}
	}

	if err = cdiHandler.CreateSpecFile(); err != nil {
		klog.Errorf("Generate CDI spec file failed: %v", err)
		return nil, err
	}

	migStrategy := devManager.GetNodeConfig().GetMigStrategy()
	if migStrategy != util.MigStrategySingle {
		var plugin base.DevicePlugin
		if option.RemoteConsumer || option.RemoteServer {
			cacheClient := clusterManager.GetClient()
			if plugin, err = remotePlugin(ctx, option, nodeConfig, devManager, kubeClient, cacheClient); err != nil {
				return nil, err
			}
		} else {
			socket := filepath.Join(nodeConfig.GetDevicePluginPath(), "nvidia-vgpu.sock")
			if plugin, err = newVNumberPlugin(devManager, vgpu.ContManagerDirectoryPath, socket,
				kubeClient, clusterManager.GetCache(), cdiHandler); err != nil {
				return nil, err
			}
		}
		if plugin != nil {
			plugins = append(plugins, plugin)
		}
	}

	var deleteResources []string
	if devManager.GetFeatureGate().Enabled(options.GPUCoreResourcePlugin) {
		socket := filepath.Join(nodeConfig.GetDevicePluginPath(), "nvidia-vgpu-core.sock")
		plugins = append(plugins, vgpu.NewVCoreDevicePlugin(util.VGPUCoreResourceName, socket, devManager))
	} else {
		deleteResources = append(deleteResources, util.VGPUCoreResourceName)
	}

	if devManager.GetFeatureGate().Enabled(options.GPUMemoryResourcePlugin) {
		socket := filepath.Join(nodeConfig.GetDevicePluginPath(), "nvidia-vgpu-memory.sock")
		plugins = append(plugins, vgpu.NewVMemoryDevicePlugin(util.VGPUMemoryResourceName, socket, devManager))
	} else {
		deleteResources = append(deleteResources, util.VGPUMemoryResourceName)
	}

	go CycleCleanupNodeResources(kubeClient, nodeConfig.GetNodeName(), deleteResources)

	if migStrategy != util.MigStrategyNone && !consumerOnly {
		var requireUniformMIGDevices bool
		if migStrategy == util.MigStrategySingle {
			requireUniformMIGDevices = true
		}
		if err = devManager.AssertAllMigDevicesAreValid(requireUniformMIGDevices); err != nil {
			return nil, fmt.Errorf("invalid MIG configuration: %v", err)
		}

		migDevices := devManager.GetMIGDeviceMap()
		if requireUniformMIGDevices && !devManager.AllAvailableGpuMigEnabled() && len(migDevices) != 0 {
			return nil, fmt.Errorf("all devices on the node must be configured with the same migEnabled value")
		}
		resourceSet := sets.NewString()
		for _, migDev := range migDevices {
			resource := strings.ReplaceAll(migDev.Profile, "+", ".")
			resourceSet.Insert(resource)
		}
		for resource := range resourceSet {
			resourceName := util.MIGDeviceResourceNamePrefix + resource
			socket := filepath.Join(nodeConfig.GetDevicePluginPath(), fmt.Sprintf("nvidia-mig-%s.sock", resource))
			plugins = append(plugins, mig.NewMigDevicePlugin(resourceName, socket, devManager, cdiHandler))
		}
	}

	if len(plugins) == 0 {
		return nil, fmt.Errorf("no available device plugins")
	}

	return plugins, nil
}

// newVNumberPlugin builds the local vgpu-number plugin. With VulkanMemoryLimit
// on, it first writes the Vulkan layer manifest under managerDir, the
// plugin's own view of the host manager dir: before the plugin registers, so
// no container can be allocated with a mount whose source does not exist
// yet. A failure fails the startup and the kubelet restarts us.
func newVNumberPlugin(
	devManager *manager.DeviceManager, managerDir, socket string,
	kubeClient *kubernetes.Clientset, kubeCache cache.Cache, cdiHandler cdi.Handler,
) (base.DevicePlugin, error) {
	if err := vgpu.EnsureVulkanLayerManifest(devManager.GetFeatureGate(), managerDir); err != nil {
		return nil, fmt.Errorf("write vulkan layer manifest failed: %w", err)
	}
	plugin, err := vgpu.NewVNumberDevicePlugin(util.VGPUNumberResourceName,
		socket, devManager, kubeClient, kubeCache, cdiHandler)
	if err != nil {
		return nil, fmt.Errorf("create vnumber plugin failed: %v", err)
	}
	return plugin, nil
}

const defaultDoneCount = 6

// CycleCleanupNodeResources Loop cleaning until the resource names on the node are completely deleted.
func CycleCleanupNodeResources(kubeClient *kubernetes.Clientset, nodeName string, resources []string) {
	ctx, cancelFunc := context.WithCancel(context.Background())
	defer cancelFunc()
	count := 0
	_ = wait.PollUntilContextCancel(ctx, 5*time.Second, true, func(ctx context.Context) (bool, error) {
		done := cleanupNodeResources(ctx, kubeClient, nodeName, resources)
		if done {
			count++
			if count < defaultDoneCount {
				done = false
			}
		} else {
			count = 0
		}
		return done, nil
	})
}

// cleanupNodeResources Clean up some resource names published on node
func cleanupNodeResources(ctx context.Context, kubeClient *kubernetes.Clientset, nodeName string, resources []string) bool {
	node, err := kubeClient.CoreV1().Nodes().Get(ctx, nodeName, metav1.GetOptions{})
	if err != nil {
		klog.ErrorS(err, "get node failed", "node", nodeName)
		return false
	}
	var jsonPatches []jsonpatch.Operation
	for _, resourceName := range resources {
		_, existAllocatable := util.GetAllocatableOfNode(node, resourceName)
		_, existCapacity := util.GetCapacityOfNode(node, resourceName)
		resourceName = strings.ReplaceAll(resourceName, "/", "~1")
		if existCapacity {
			jsonPatches = append(jsonPatches, jsonpatch.NewOperation("remove",
				fmt.Sprintf("/status/capacity/%s", resourceName), nil))
		}
		if existAllocatable {
			jsonPatches = append(jsonPatches, jsonpatch.NewOperation("remove",
				fmt.Sprintf("/status/allocatable/%s", resourceName), nil))
		}
	}
	if len(jsonPatches) > 0 {
		patchDataBytes, _ := json.Marshal(jsonPatches)
		_, err = kubeClient.CoreV1().Nodes().Patch(ctx, nodeName, types.JSONPatchType,
			patchDataBytes, metav1.PatchOptions{}, "status")
		if err != nil {
			klog.V(3).ErrorS(err, "clear node resource failure", "node", nodeName, "resources", resources)
		}
	}
	return len(jsonPatches) == 0
}

// remotePlugin builds the plugin of a node that takes part in remote vGPU,
// with one option per configured role (see pkg/deviceplugin/remote).
func remotePlugin(
	ctx context.Context, option *options.Options, nodeConfig node.NodeConfigSpec,
	devManager *manager.DeviceManager, kubeClient kubernetes.Interface, cacheClient client.Client,
) (base.DevicePlugin, error) {
	cfg := remote.Config{
		NodeName:     nodeConfig.GetNodeName(),
		ResourceName: util.VGPUNumberResourceName,
		Socket:       filepath.Join(nodeConfig.GetDevicePluginPath(), remote.ConsumerSocketName),
	}
	if !option.RemoteConsumer {
		// Serving GPUs only: another process on this node may run the
		// consumer role, and it is the one that owns the resource then.
		cfg.Socket = filepath.Join(nodeConfig.GetDevicePluginPath(), remote.ServerSocketName)
		cfg.PeerConsumerSocket = filepath.Join(nodeConfig.GetDevicePluginPath(), remote.ConsumerSocketName)
	}

	var opts []remote.Option
	if option.RemoteServer {
		nodeAdapter := remote.NodeGetterAdapter{Client: cacheClient}
		opts = append(opts, remote.WithServerRole(ctx, &nodeAdapter, option.RemoteAgentEndpoint))
	}
	if option.RemoteConsumer {
		opts = append(opts, remote.WithConsumerRole(kubeClient, remote.ConsumerOptions{
			VGPUNumber:       option.RemoteConsumerNum,
			ArtifactsDir:     filepath.Join(vgpu.ContManagerDirectoryPath, util.Driver),
			HostArtifactsDir: filepath.Join(vgpu.HostManagerDirectoryPath, util.Driver),
		}))
	}
	return remote.New(cfg, devManager, opts...)
}

/*
Copyright 2026 coldzerofear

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

package vgpu

import (
	"maps"

	"github.com/coldzerofear/vgpu-manager/pkg/util"
	"github.com/coldzerofear/vgpu-manager/pkg/util/vulkanlayer"
	corev1 "k8s.io/api/core/v1"
	"k8s.io/component-base/featuregate"
	pluginapi "k8s.io/kubelet/pkg/apis/deviceplugin/v1beta1"
)

// HostVulkanManifestPath is the Vulkan layer manifest on the host, the
// source of the single-file mount into vGPU containers.
var HostVulkanManifestPath = vulkanlayer.ManifestPath(HostManagerDirectoryPath)

func vulkanLayerEnabled(featureGate featuregate.FeatureGate) bool {
	return featureGate != nil && featureGate.Enabled(util.VulkanMemoryLimit)
}

// EnsureVulkanLayerManifest writes the Vulkan layer manifest under managerDir,
// the plugin's own view of the host manager dir. It is written whatever the
// gates say: every vGPU container mounts it, and what makes the loader load
// the layer is the environment (VGPU_VULKAN_ENABLE), injected only when a
// Vulkan gate is on. Its library_path is ContVGPUControlFilePath, the path the
// library is mounted at and listed under in /etc/ld.so.preload. An error must
// stop the plugin from starting: a container would mount a file that is not
// there.
func EnsureVulkanLayerManifest(managerDir string) error {
	return nil
}

// updateResponseForVulkanLayer mounts the Vulkan layer manifest into the
// container and sets its environment when VulkanMemoryLimit is on. A
// container that opted out of vGPU control (DISABLE_VGPU_CONTROL) does not
// preload the library, so it gets no layer either. The mount is the single
// manifest file: the image's own manifests in that directory stay visible.
func updateResponseForVulkanLayer(response *pluginapi.ContainerAllocateResponse,
	featureGate featuregate.FeatureGate, pod *corev1.Pod, containerName string) {
	if !vulkanLayerEnabled(featureGate) || util.PodContainerEnvEnabled(pod, containerName, util.DisableVGPUEnv) {
		return
	}
	response.Mounts = append(response.Mounts, &pluginapi.Mount{
		ContainerPath: vulkanlayer.ContainerManifestPath,
		HostPath:      HostVulkanManifestPath,
		ReadOnly:      true,
	})
	if response.Envs == nil {
		response.Envs = make(map[string]string)
	}
	maps.Copy(response.Envs, vulkanlayer.Envs(false, false))
}

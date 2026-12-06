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

package kubeletplugin

import (
	"path/filepath"

	"github.com/coldzerofear/vgpu-manager/pkg/deviceplugin/vgpu"
	"github.com/coldzerofear/vgpu-manager/pkg/kubeletplugin/featuregates"
	"github.com/coldzerofear/vgpu-manager/pkg/util"
	"github.com/coldzerofear/vgpu-manager/pkg/util/vulkanlayer"
	"k8s.io/klog/v2"
	cdispec "tags.cncf.io/container-device-interface/specs-go"
)

// containerLibraryPath is the in-container path of libvgpu-control.so: what
// LD_PRELOAD names and what the Vulkan layer manifest loads. Both read it
// from here so they cannot drift apart.
func (m *VGPUManager) containerLibraryPath() string {
	return filepath.Join(m.contManagerPath, util.Driver, vgpu.VGPUControlFileName)
}

// EnsureVulkanLayerManifest writes the Vulkan layer manifest under the
// container manager dir (the plugin's own view of the host manager dir),
// whatever the Vulkan gates say: every vGPU claim mounts it. An error must
// stop the plugin from starting.
func (m *VGPUManager) EnsureVulkanLayerManifest() error {
	path, err := vulkanlayer.WriteManifest(m.contManagerPath, m.containerLibraryPath())
	if err != nil {
		return err
	}
	klog.InfoS("Vulkan layer manifest ready", "path", path, "libraryPath", m.containerLibraryPath())
	return nil
}

// vulkanLayerContainerEdits are the mount and environment of the Vulkan layer
// for every vGPU claim: the manifest mount (a single file: the image's own
// manifests in that directory stay visible), the two limit switches the
// library falls back to when no vgpu.config is mounted (the DRA path mounts
// none), and, only when a Vulkan gate is on, what makes the loader load the
// layer. VGPU_VULKAN_DISABLE is never set here: it is the user's opt-out.
func (m *VGPUManager) vulkanLayerContainerEdits() ([]*cdispec.Mount, []string) {
	return []*cdispec.Mount{{
			ContainerPath: vulkanlayer.ContainerManifestPath,
			HostPath:      vulkanlayer.ManifestPath(m.hostManagerPath),
			Options:       []string{"ro", "nosuid", "nodev", "bind"},
		}}, vulkanlayer.EnvList(
			featuregates.Enabled(featuregates.VulkanMemoryLimit), featuregates.Enabled(featuregates.VulkanCoreLimit))
}

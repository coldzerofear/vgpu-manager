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
// container manager dir (the plugin's own view of the host manager dir)
// when VulkanMemoryLimit is on. An error must stop the plugin from starting.
func (m *VGPUManager) EnsureVulkanLayerManifest() error {
	if !featuregates.Enabled(featuregates.VulkanMemoryLimit) {
		return nil
	}
	path, err := vulkanlayer.WriteManifest(m.contManagerPath, m.containerLibraryPath())
	if err != nil {
		return err
	}
	klog.InfoS("Vulkan layer manifest ready", "path", path, "libraryPath", m.containerLibraryPath())
	return nil
}

// vulkanLayerContainerEdits are the mount and environment that make the
// Vulkan loader load the layer, or nothing when VulkanMemoryLimit is off.
// The mount is the single manifest file: the image's own manifests in that
// directory stay visible.
func (m *VGPUManager) vulkanLayerContainerEdits() ([]*cdispec.Mount, []string) {
	if !featuregates.Enabled(featuregates.VulkanMemoryLimit) {
		return nil, nil
	}
	return []*cdispec.Mount{{
		ContainerPath: vulkanlayer.ContainerManifestPath,
		HostPath:      vulkanlayer.ManifestPath(m.hostManagerPath),
		Options:       []string{"ro", "nosuid", "nodev", "bind"},
	}}, vulkanlayer.EnvList(false, false)
}

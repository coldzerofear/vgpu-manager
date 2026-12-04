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

// Package vulkanlayer generates the Vulkan implicit layer manifest that makes
// the Vulkan loader load libvgpu-control.so as a layer, and names the mount
// and environment items both device plugins inject with it.
package vulkanlayer

const (
	// LayerName is the layer name the loader and VK_LOADER_LAYERS_ENABLE use.
	LayerName = "VK_LAYER_VGPU_MANAGER_vgpu"
	// ManifestFileName is the file name of the manifest, on the host and in
	// the container.
	ManifestFileName = "vgpu_manager_implicit_layer.json"
	// ManifestDir is where the manifest lives, relative to the manager dir.
	ManifestDir = "vulkan/implicit_layer.d"
	// ContainerManifestPath is where the manifest is mounted in a workload
	// container: one of the loader's system implicit layer directories.
	ContainerManifestPath = "/etc/vulkan/implicit_layer.d/" + ManifestFileName

	// EnableEnv is the manifest's enable_environment: the loader only loads
	// the layer when it is set to 1.
	EnableEnv = "VGPU_VULKAN_ENABLE"
	// DisableEnv is the manifest's disable_environment: set to 1 in a
	// container to opt that container out.
	DisableEnv = "VGPU_VULKAN_DISABLE"
	// LoaderLayersEnableEnv makes the loader enable the layer even when an
	// application disables implicit layers (VK_LOADER_LAYERS_DISABLE).
	LoaderLayersEnableEnv = "VK_LOADER_LAYERS_ENABLE"
)

// ManifestPath is the manifest path under managerDir.
func ManifestPath(managerDir string) string {
	return ""
}

// Envs are the environment variables injected next to the manifest mount.
func Envs() map[string]string {
	return nil
}

// EnvList is Envs as KEY=VALUE pairs in a fixed order, for CDI edits.
func EnvList() []string {
	return nil
}

// Manifest renders the manifest for the layer library at libraryPath.
func Manifest(libraryPath string) ([]byte, error) {
	return nil, nil
}

// WriteManifest writes the manifest under managerDir.
func WriteManifest(managerDir, libraryPath string) (string, error) {
	return "", nil
}

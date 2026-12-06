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

package deviceplugin

import (
	"encoding/json"
	"fmt"
	"os"
	"path/filepath"
	"testing"

	"github.com/coldzerofear/vgpu-manager/pkg/config/node"
	"github.com/coldzerofear/vgpu-manager/pkg/device/manager"
	"github.com/coldzerofear/vgpu-manager/pkg/deviceplugin/cdi"
	"github.com/coldzerofear/vgpu-manager/pkg/deviceplugin/vgpu"
	"github.com/coldzerofear/vgpu-manager/pkg/util"
	"github.com/coldzerofear/vgpu-manager/pkg/util/vulkanlayer"
	"github.com/stretchr/testify/assert"
	"github.com/stretchr/testify/require"
	"k8s.io/component-base/featuregate"
	"sigs.k8s.io/controller-runtime/pkg/cache/informertest"
)

func vulkanTestManager(t *testing.T, vulkan bool) *manager.DeviceManager {
	t.Helper()
	gate := featuregate.NewFeatureGate()
	require.NoError(t, gate.Add(map[featuregate.Feature]featuregate.FeatureSpec{
		util.VulkanMemoryLimit: {Default: false, PreRelease: featuregate.Alpha},
	}))
	if vulkan {
		require.NoError(t, gate.Set(util.VulkanMemoryLimit+"=true"))
	}
	nodeConfig, err := node.NewNodeConfig(node.WithNodeNameOption("gpu-node"))
	require.NoError(t, err)
	return manager.NewFakeDeviceManager(manager.WithNodeConfigSpec(nodeConfig), manager.WithFeatureGate(gate))
}

// The local vgpu-number plugin is only built once the Vulkan layer manifest
// its Allocate mounts is on disk (whatever the Vulkan gates say), and a manifest that cannot be written stops
// the startup instead of yielding a plugin.
func TestNewVNumberPluginWritesVulkanLayerManifest(t *testing.T) {
	newPlugin := func(t *testing.T, vulkan bool, managerDir string) error {
		t.Helper()
		plugin, err := newVNumberPlugin(vulkanTestManager(t, vulkan), managerDir,
			filepath.Join(t.TempDir(), "nvidia-vgpu.sock"), nil, &informertest.FakeInformers{}, cdi.NewNullHandler())
		if err == nil {
			assert.NotNil(t, plugin, "control: the plugin was built")
		} else {
			assert.Nil(t, plugin)
		}
		return err
	}

	for _, vulkan := range []bool{true, false} {
		t.Run(fmt.Sprintf("writes the manifest (memory gate %v)", vulkan), func(t *testing.T) {
			managerDir := t.TempDir()
			require.NoError(t, newPlugin(t, vulkan, managerDir))
			data, err := os.ReadFile(vulkanlayer.ManifestPath(managerDir))
			require.NoError(t, err, "the manifest must exist once the plugin is built, gate on or off")
			assert.Contains(t, string(data), vgpu.ContVGPUControlFilePath)
		})
	}

	t.Run("manifest content", func(t *testing.T) {
		managerDir := t.TempDir()
		require.NoError(t, newPlugin(t, true, managerDir))

		data, err := os.ReadFile(vulkanlayer.ManifestPath(managerDir))
		require.NoError(t, err, "the manifest must exist once the plugin is built")
		var manifest struct {
			Layer struct {
				LibraryPath string `json:"library_path"`
			} `json:"layer"`
		}
		require.NoError(t, json.Unmarshal(data, &manifest))
		assert.Equal(t, vgpu.ContVGPUControlFilePath, manifest.Layer.LibraryPath)
	})

	for _, vulkan := range []bool{true, false} {
		t.Run(fmt.Sprintf("unwritable target fails the startup (memory gate %v)", vulkan), func(t *testing.T) {
			notADir := filepath.Join(t.TempDir(), "file")
			require.NoError(t, os.WriteFile(notADir, nil, 0o644))
			err := newPlugin(t, vulkan, notADir)
			require.Error(t, err)
			assert.Contains(t, err.Error(), "write vulkan layer manifest failed")
		})
	}
}

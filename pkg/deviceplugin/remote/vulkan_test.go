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

package remote

import (
	"path/filepath"
	"strings"
	"testing"

	"github.com/coldzerofear/vgpu-manager/pkg/config/node"
	"github.com/coldzerofear/vgpu-manager/pkg/device/manager"
	"github.com/coldzerofear/vgpu-manager/pkg/util"
	"github.com/stretchr/testify/assert"
	"github.com/stretchr/testify/require"
	"k8s.io/client-go/kubernetes/fake"
	"k8s.io/component-base/featuregate"
)

// A remote consumer container has no libvgpu-control.so, so a layer
// manifest would point the Vulkan loader at a missing file (invariant L-8):
// with VulkanMemoryLimit on, the consumer still injects nothing Vulkan.
func TestConsumerAllocateInjectsNoVulkanLayer(t *testing.T) {
	gate := featuregate.NewFeatureGate()
	require.NoError(t, gate.Add(map[featuregate.Feature]featuregate.FeatureSpec{
		util.VulkanMemoryLimit: {Default: false, PreRelease: featuregate.Alpha},
		util.VulkanCoreLimit:   {Default: false, PreRelease: featuregate.Alpha},
	}))
	require.NoError(t, gate.Set(util.VulkanMemoryLimit+"=true"))
	require.NoError(t, gate.Set(util.VulkanCoreLimit+"=true"))
	require.True(t, gate.Enabled(util.VulkanMemoryLimit), "control: the gate is on")

	pod := allocatingPod(t)
	kubeClient := fake.NewClientset(pod, serverNode(t))
	nodeConfig, err := node.NewNodeConfig(node.WithNodeNameOption(testConsumerNode))
	require.NoError(t, err)
	plugin, err := New(Config{
		NodeName:     testConsumerNode,
		ResourceName: util.VGPUNumberResourceName,
		Socket:       filepath.Join(t.TempDir(), "remote.sock"),
	}, manager.NewDevicelessManager(nodeConfig, manager.WithFeatureGate(gate)),
		WithConsumerRole(kubeClient, ConsumerOptions{
			VGPUNumber:       4,
			ArtifactsDir:     stagedArtifacts(t, "12.9"),
			HostArtifactsDir: "/host/vgpu-manager/driver",
		}))
	require.NoError(t, err)
	plugin.consumer.ensureSession = (&ensuredSessions{}).ensure

	resp, err := allocateOne(t, plugin, 1)
	require.NoError(t, err)
	require.Len(t, resp.ContainerResponses, 1)
	container := resp.ContainerResponses[0]
	require.NotEmpty(t, container.Mounts, "control: the remote injection itself happened")

	for key, value := range container.Envs {
		assert.False(t, strings.Contains(key, "VULKAN") || strings.HasPrefix(key, "VK_"),
			"no Vulkan env on a remote consumer, got %s=%s", key, value)
	}
	for _, mount := range container.Mounts {
		assert.NotContains(t, strings.ToLower(mount.ContainerPath+"/"+mount.HostPath+"/"), "/vulkan/",
			"no Vulkan mount on a remote consumer")
	}
}

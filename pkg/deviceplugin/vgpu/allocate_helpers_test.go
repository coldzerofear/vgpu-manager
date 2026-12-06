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
	"context"
	"encoding/json"
	"net/http"
	"net/http/httptest"
	"path/filepath"
	"strings"
	"testing"
	"time"

	"github.com/coldzerofear/vgpu-manager/pkg/config/node"
	"github.com/coldzerofear/vgpu-manager/pkg/device"
	"github.com/coldzerofear/vgpu-manager/pkg/device/manager"
	"github.com/coldzerofear/vgpu-manager/pkg/device/nvidia"
	"github.com/coldzerofear/vgpu-manager/pkg/deviceplugin/base"
	"github.com/coldzerofear/vgpu-manager/pkg/util"
	"github.com/stretchr/testify/require"
	corev1 "k8s.io/api/core/v1"
	"k8s.io/apimachinery/pkg/api/resource"
	metav1 "k8s.io/apimachinery/pkg/apis/meta/v1"
	"k8s.io/client-go/kubernetes"
	"k8s.io/client-go/rest"
	cache2 "k8s.io/client-go/tools/cache"
	"k8s.io/component-base/featuregate"
	"k8s.io/klog/v2"
	pluginapi "k8s.io/kubelet/pkg/apis/deviceplugin/v1beta1"
	"sigs.k8s.io/controller-runtime/pkg/cache/informertest"
)

const (
	allocateTestNode = "gpu-node"
	allocateTestGPU  = "GPU-11111111-2222-3333-4444-555555555555"
)

// allocateTestGate is a device-plugin gate set holding every gate Allocate
// reads, all off except VulkanMemoryLimit when vulkan is true.
func allocateTestGate(t *testing.T, vulkan bool) featuregate.FeatureGate {
	t.Helper()
	return allocateTestGates(t, vulkan, false)
}

// allocateTestGates also sets VulkanCoreLimit when core is true.
func allocateTestGates(t *testing.T, vulkan, core bool) featuregate.FeatureGate {
	t.Helper()
	gate := featuregate.NewFeatureGate()
	specs := map[featuregate.Feature]featuregate.FeatureSpec{}
	for _, name := range []string{
		util.SharedSMUtilizationWatcher,
		util.DevicePluginClientMode,
		util.VirtualMemoryTracking,
		util.HonorPreAllocatedDeviceIDs,
		util.AllocationFailureReschedule,
		util.VulkanMemoryLimit,
		util.VulkanCoreLimit,
	} {
		specs[featuregate.Feature(name)] = featuregate.FeatureSpec{Default: false, PreRelease: featuregate.Alpha}
	}
	require.NoError(t, gate.Add(specs))
	if vulkan {
		require.NoError(t, gate.Set(util.VulkanMemoryLimit+"=true"))
	}
	if core {
		require.NoError(t, gate.Set(util.VulkanCoreLimit+"=true"))
	}
	return gate
}

// allocatingLocalPod is a pod kubelet is admitting on this node, its one
// container pre-allocated one vGPU of allocateTestGPU by the scheduler.
func allocatingLocalPod(t *testing.T, env ...corev1.EnvVar) *corev1.Pod {
	t.Helper()
	claims := device.PodDeviceClaim{{
		Name:         "app",
		DeviceClaims: []device.DeviceClaim{{Id: 0, Uuid: allocateTestGPU, Cores: 50, Memory: 1024}},
	}}
	preAllocated, err := claims.MarshalText()
	require.NoError(t, err)
	return &corev1.Pod{
		ObjectMeta: metav1.ObjectMeta{
			Name: "p", Namespace: "ns", UID: "pod-uid", ResourceVersion: "1",
			Labels: map[string]string{util.PodAssignedPhaseLabel: string(util.AssignPhaseAllocating)},
			Annotations: map[string]string{
				util.PodPredicateNodeAnnotation: allocateTestNode,
				util.PodPredicateTimeAnnotation: "1757000000000000000",
				util.PodVGPUPreAllocAnnotation:  preAllocated,
			},
		},
		Spec: corev1.PodSpec{
			NodeName: allocateTestNode,
			Containers: []corev1.Container{{
				Name: "app",
				Env:  env,
				Resources: corev1.ResourceRequirements{Limits: corev1.ResourceList{
					corev1.ResourceName(util.VGPUNumberResourceName): resource.MustParse("1"),
				}},
			}},
		},
		Status: corev1.PodStatus{Phase: corev1.PodPending},
	}
}

// podAPIServer is a kube-apiserver stand-in for the two calls Allocate makes:
// listing the pods on the node and patching the allocated one. The plugin
// holds a concrete *kubernetes.Clientset, so a fake clientset cannot be used.
func podAPIServer(t *testing.T, pod *corev1.Pod) *kubernetes.Clientset {
	t.Helper()
	server := httptest.NewServer(http.HandlerFunc(func(w http.ResponseWriter, r *http.Request) {
		w.Header().Set("Content-Type", "application/json")
		switch {
		case r.Method == http.MethodGet && r.URL.Path == "/api/v1/pods":
			_ = json.NewEncoder(w).Encode(&corev1.PodList{
				TypeMeta: metav1.TypeMeta{Kind: "PodList", APIVersion: "v1"},
				Items:    []corev1.Pod{*pod},
			})
		case r.Method == http.MethodPatch && strings.HasPrefix(r.URL.Path, "/api/v1/namespaces/"+pod.Namespace+"/pods/"):
			_ = json.NewEncoder(w).Encode(pod)
		default:
			w.WriteHeader(http.StatusNotFound)
			_ = json.NewEncoder(w).Encode(&metav1.Status{
				TypeMeta: metav1.TypeMeta{Kind: "Status", APIVersion: "v1"},
				Status:   metav1.StatusFailure, Reason: metav1.StatusReasonNotFound, Code: http.StatusNotFound,
			})
		}
	}))
	t.Cleanup(server.Close)
	clientset, err := kubernetes.NewForConfig(&rest.Config{
		Host:          server.URL,
		ContentConfig: rest.ContentConfig{ContentType: "application/json"},
	})
	require.NoError(t, err)
	return clientset
}

// newAllocateTestPlugin is a vgpu-number plugin as NewVNumberDevicePlugin
// builds it, on a node with one GPU, its per-container directories under a
// temporary directory instead of the host manager dir.
func newAllocateTestPlugin(t *testing.T, gate featuregate.FeatureGate, strategies []string, pod *corev1.Pod) *vNumberDevicePlugin {
	t.Helper()
	previous := pluginManagerDirectoryPath
	pluginManagerDirectoryPath = t.TempDir()
	t.Cleanup(func() { pluginManagerDirectoryPath = previous })

	nodeConfig, err := node.NewNodeConfig(
		node.WithNodeNameOption(allocateTestNode),
		node.WithDeviceListStrategyOption(strategies),
	)
	require.NoError(t, err)
	devManager := manager.NewFakeDeviceManager(
		manager.WithNodeConfigSpec(nodeConfig),
		manager.WithFeatureGate(gate),
		manager.WithDevices([]*manager.Device{{GPU: &manager.GPUDevice{
			GpuInfo: &nvidia.GpuInfo{UUID: allocateTestGPU, Index: 0},
			Healthy: true,
		}}}),
	)
	indexer := cache2.NewIndexer(cache2.MetaNamespaceKeyFunc, cache2.Indexers{})
	return &vNumberDevicePlugin{
		baseServer: base.NewBasePluginServer(util.VGPUNumberResourceName,
			filepath.Join(t.TempDir(), "vgpu.sock"), devManager),
		kubeClient: podAPIServer(t, pod),
		kubeCache:  &informertest.FakeInformers{},
		podCache: cache2.NewIntegerResourceVersionMutationCache(
			klog.Background(), indexer, indexer, time.Minute, true),
		cdiHandler: fakeCDIHandler{},
	}
}

// allocateOneContainer runs Allocate for the pod's one container and returns
// its response.
func allocateOneContainer(t *testing.T, plugin *vNumberDevicePlugin) *pluginapi.ContainerAllocateResponse {
	t.Helper()
	resp, err := plugin.Allocate(context.Background(), &pluginapi.AllocateRequest{
		ContainerRequests: []*pluginapi.ContainerAllocateRequest{{DevicesIds: []string{allocateTestGPU + "::0"}}},
	})
	require.NoError(t, err)
	require.Len(t, resp.ContainerResponses, 1)
	return resp.ContainerResponses[0]
}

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

package lister

import (
	"context"
	"os"
	"path/filepath"
	"testing"
	"time"

	"github.com/coldzerofear/vgpu-manager/pkg/util"
	"k8s.io/apimachinery/pkg/util/runtime"
	"k8s.io/component-base/featuregate"

	"github.com/NVIDIA/go-nvml/pkg/nvml"
	"github.com/coldzerofear/vgpu-manager/pkg/config/node"
	"github.com/coldzerofear/vgpu-manager/pkg/config/vgpu"
	"github.com/coldzerofear/vgpu-manager/pkg/device"
	"github.com/coldzerofear/vgpu-manager/pkg/device/manager"
	"github.com/coldzerofear/vgpu-manager/pkg/device/nvidia"
	dpvgpu "github.com/coldzerofear/vgpu-manager/pkg/deviceplugin/vgpu"
	"github.com/stretchr/testify/assert"
	corev1 "k8s.io/api/core/v1"
	metav1 "k8s.io/apimachinery/pkg/apis/meta/v1"
	"k8s.io/apimachinery/pkg/util/uuid"
	"k8s.io/client-go/informers"
	"k8s.io/client-go/kubernetes/fake"
)

func Test_ContainerLister(t *testing.T) {
	nodeName := "testNode"
	k8sClient := fake.NewSimpleClientset()
	factory := informers.NewSharedInformerFactory(k8sClient, 0)
	podLister := factory.Core().V1().Pods().Lister()
	basePath := "/tmp/vgpu-manager"
	_ = os.MkdirAll(basePath, 0777)
	contLister := NewContainerLister(nodeName, basePath, "", podLister)
	ctx, cancelFunc := context.WithCancel(context.Background())
	defer func() {
		cancelFunc()
		_ = os.RemoveAll(basePath)
	}()

	factory.Start(ctx.Done())
	factory.WaitForCacheSync(ctx.Done())

	containerName1 := "default1"
	containerName2 := "default2"
	pod := &corev1.Pod{
		ObjectMeta: metav1.ObjectMeta{
			UID:       uuid.NewUUID(),
			Namespace: "default",
			Name:      "test-pod",
		},
		Spec: corev1.PodSpec{
			NodeName: nodeName,
			Containers: []corev1.Container{{
				Name: containerName1,
			}, {
				Name: containerName2,
			}},
		},
	}
	_, _ = k8sClient.CoreV1().Pods(pod.Namespace).Create(ctx, pod, metav1.CreateOptions{})

	driverVersion := nvidia.DriverVersion{
		DriverVersion:     "",
		CudaDriverVersion: nvidia.CudaDriverVersion(12020),
	}
	config, err := node.NewNodeConfig(
		node.WithNodeNameOption("testNode"),
		node.WithDeviceSplitCountOption(10),
		node.WithDeviceMemoryFactorOption(1),
		node.WithDeviceCoresScalingOption(1),
		node.WithDeviceMemoryScalingOption(1),
	)
	if err != nil {
		t.Fatal(err)
	}
	gpuUUID0 := "GPU-" + string(uuid.NewUUID())
	gpuUUID1 := "GPU-" + string(uuid.NewUUID())
	devices := []*manager.Device{
		{
			GPU: &manager.GPUDevice{
				GpuInfo: &nvidia.GpuInfo{
					Index: 0,
					UUID:  gpuUUID0,
					Minor: 0,
					Memory: nvml.Memory{
						Total: 12288 << 20,
					},
					ProductName: "Nvidia RTX 3080Ti",
				},
				NumaNode: 0,
				Healthy:  true,
			},
		}, {
			GPU: &manager.GPUDevice{
				GpuInfo: &nvidia.GpuInfo{
					Index: 1,
					UUID:  gpuUUID1,
					Minor: 1,
					Memory: nvml.Memory{
						Total: 12288 << 20,
					},
					ProductName: "Nvidia RTX 3080Ti",
				},
				NumaNode: 0,
				Healthy:  true,
			},
		},
	}
	featureGate := featuregate.NewFeatureGate()
	runtime.Must(featureGate.Add(map[featuregate.Feature]featuregate.FeatureSpec{
		util.SharedSMUtilizationWatcher: {Default: true, PreRelease: featuregate.Alpha},
		util.VirtualMemoryTracking:      {Default: true, PreRelease: featuregate.Alpha},
		util.DevicePluginClientMode:     {Default: true, PreRelease: featuregate.Alpha},
		util.VulkanMemoryLimit:          {Default: false, PreRelease: featuregate.Alpha},
		util.VulkanCoreLimit:            {Default: false, PreRelease: featuregate.Alpha},
	}))

	devManager := manager.NewFakeDeviceManager(
		manager.WithNodeConfigSpec(config),
		manager.WithDevices(devices),
		manager.WithNvidiaVersion(driverVersion),
		manager.WithFeatureGate(featureGate))
	contDevClaimsMap := map[string][]device.DeviceClaim{
		containerName1: {{
			Id:     0,
			Uuid:   gpuUUID0,
			Cores:  20,
			Memory: 1024,
		}, {
			Id:     1,
			Uuid:   gpuUUID1,
			Cores:  30,
			Memory: 2048,
		}},
		containerName2: {{
			Id:     0,
			Uuid:   gpuUUID0,
			Cores:  30,
			Memory: 2048,
		}, {
			Id:     1,
			Uuid:   gpuUUID1,
			Cores:  20,
			Memory: 1024,
		}},
	}
	node := &corev1.Node{}
	contResDataMap := map[string]*vgpu.ResourceDataT{}
	for _, container := range pod.Spec.Containers {
		key := GetContainerKey(pod.UID, container.Name)
		path := filepath.Join(basePath, string(key), util.Config)
		_ = os.MkdirAll(path, 0777)
		path = filepath.Join(path, dpvgpu.VGPUConfigFileName)
		deviceClaims := contDevClaimsMap[container.Name]
		assignDevices := device.ContainerDeviceClaim{Name: container.Name, DeviceClaims: deviceClaims}
		err = vgpu.WriteVGPUConfigFile(path, devManager, pod, assignDevices, false, node)
		if err != nil {
			t.Error(err)
		}
		resData := vgpu.NewResourceDataWithOptions(
			vgpu.ResourceOption{},
			vgpu.WithPodInfo(pod),
			vgpu.WithDeviceManager(devManager),
			vgpu.WithContainerName(assignDevices.Name),
			vgpu.WithDeviceClaims(assignDevices.DeviceClaims),
			vgpu.WithMemoryOversold(false),
			vgpu.WithComputePolicy(vgpu.GetDefaultComputePolicy(pod, node)),
		)
		contResDataMap[container.Name] = resData
	}

	contLister.Start(100*time.Millisecond, ctx.Done())
	time.Sleep(time.Second)

	for _, container := range pod.Spec.Containers {
		key := GetContainerKey(pod.UID, container.Name)
		if data, ok := contLister.GetResourceData(key); !ok {
			t.Errorf("Unable to find container resource configuration file")
		} else {
			assert.Equal(t, contResDataMap[container.Name], data.GetResource())
		}
	}

	if err := os.Setenv("UNIT_TESTING", "true"); err != nil {
		t.Error(err)
	}
	_ = k8sClient.CoreV1().Pods(pod.Namespace).Delete(ctx, pod.Name, metav1.DeleteOptions{})
	time.Sleep(2 * time.Second)
	for _, container := range pod.Spec.Containers {
		key := GetContainerKey(pod.UID, container.Name)
		if _, ok := contLister.GetResourceData(key); ok {
			t.Errorf("The container resource configuration file should have been deleted by now")
		}
	}

}

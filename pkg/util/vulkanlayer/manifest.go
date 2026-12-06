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
//
// The manifest is generated rather than shipped in the image because its
// library_path has to be byte-identical to the path the library is preloaded
// from: glibc deduplicates by path, so only then does the loader's dlopen
// return the already preloaded copy, and CUDA and Vulkan share one state. The
// DRA in-container manager dir is configurable, so that path is only known
// at runtime.
package vulkanlayer

import (
	"bytes"
	"encoding/json"
	"errors"
	"fmt"
	"os"
	"path/filepath"

	"github.com/coldzerofear/vgpu-manager/pkg/util"
)

const (
	// LayerName is the layer name the loader and VK_LOADER_LAYERS_ENABLE use.
	LayerName = "VK_LAYER_VGPU_MANAGER_vgpu"
	// ManifestFileName is the file name of the manifest, on the host and in
	// the container.
	ManifestFileName = "vgpu_manager_implicit_layer.json"
	// ManifestDir is where the manifest lives, relative to the manager dir.
	ManifestDir = TopDir + "/implicit_layer.d"
	// TopDir is ManifestDir's directory directly under the manager dir, which
	// the metrics garbage collector must leave alone.
	TopDir = "vulkan"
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

	fileFormatVersion = "1.2.0"
	// apiVersion follows the Vulkan headers vendored with the library
	// (VK_HEADER_VERSION_COMPLETE 1.4.370); the loader warns when it is lower
	// than what the application asks for.
	apiVersion            = "1.4.370"
	implementationVersion = "1"
	description           = "vgpu-manager Vulkan layer: per-pod GPU memory limit"

	manifestDirPerm  = 0o755
	manifestFilePerm = 0o644
)

type manifest struct {
	FileFormatVersion string `json:"file_format_version"`
	Layer             layer  `json:"layer"`
}

type layer struct {
	Name                  string            `json:"name"`
	Type                  string            `json:"type"`
	LibraryPath           string            `json:"library_path"`
	APIVersion            string            `json:"api_version"`
	ImplementationVersion string            `json:"implementation_version"`
	Description           string            `json:"description"`
	EnableEnvironment     map[string]string `json:"enable_environment"`
	DisableEnvironment    map[string]string `json:"disable_environment"`
}

// ManifestPath is the manifest path under managerDir.
func ManifestPath(managerDir string) string {
	return filepath.Join(managerDir, ManifestDir, ManifestFileName)
}

// Envs are the environment variables injected next to the manifest mount:
// what the layer limits (the fallback for vgpu.config's two switches, 1 or 0),
// and, when it limits anything, what makes the loader load it.
func Envs(memoryLimit, coreLimit bool) map[string]string {
	envs := map[string]string{
		util.VulkanMemoryLimitEnabled: onOff(memoryLimit),
		util.VulkanCoreLimitEnabled:   onOff(coreLimit),
	}
	if memoryLimit || coreLimit {
		envs[EnableEnv] = "1"
		envs[LoaderLayersEnableEnv] = LayerName
	}
	return envs
}

// EnvList is Envs as KEY=VALUE pairs in a fixed order, for CDI edits.
func EnvList(memoryLimit, coreLimit bool) []string {
	list := []string{
		util.VulkanMemoryLimitEnabled + "=" + onOff(memoryLimit),
		util.VulkanCoreLimitEnabled + "=" + onOff(coreLimit),
	}
	if memoryLimit || coreLimit {
		list = append(list, EnableEnv+"=1", LoaderLayersEnableEnv+"="+LayerName)
	}
	return list
}

func onOff(on bool) string {
	if on {
		return "1"
	}
	return "0"
}

// Manifest renders the manifest for the layer library at libraryPath, which
// is written into it verbatim and must be absolute: a bare name would make
// the loader search its own library paths.
func Manifest(libraryPath string) ([]byte, error) {
	if !filepath.IsAbs(libraryPath) {
		return nil, fmt.Errorf("vulkan layer library path %q is not absolute", libraryPath)
	}
	data, err := json.MarshalIndent(manifest{
		FileFormatVersion: fileFormatVersion,
		Layer: layer{
			Name:                  LayerName,
			Type:                  "INSTANCE",
			LibraryPath:           libraryPath,
			APIVersion:            apiVersion,
			ImplementationVersion: implementationVersion,
			Description:           description,
			EnableEnvironment:     map[string]string{EnableEnv: "1"},
			DisableEnvironment:    map[string]string{DisableEnv: "1"},
		},
	}, "", "  ")
	if err != nil {
		return nil, err
	}
	return append(data, '\n'), nil
}

// WriteManifest writes the manifest for libraryPath to ManifestPath(managerDir)
// and returns that path. managerDir is the caller's own view of the host
// manager dir. A file that already holds the same content is left untouched;
// otherwise the new content goes to a temporary file in the same directory
// that is renamed over the old one, so a reader never sees a partial file.
func WriteManifest(managerDir, libraryPath string) (string, error) {
	data, err := Manifest(libraryPath)
	if err != nil {
		return "", err
	}
	path := ManifestPath(managerDir)
	dir := filepath.Dir(path)
	if err := util.EnsureDir(dir, manifestDirPerm); err != nil {
		return "", fmt.Errorf("prepare vulkan layer manifest directory %s: %w", dir, err)
	}
	if current, err := os.ReadFile(path); err == nil {
		if info, statErr := os.Stat(path); statErr == nil &&
			bytes.Equal(current, data) && info.Mode().Perm() == manifestFilePerm {
			return path, nil
		}
	} else if !errors.Is(err, os.ErrNotExist) {
		return "", fmt.Errorf("read vulkan layer manifest %s: %w", path, err)
	}
	if err := writeFileAtomic(path, data, manifestFilePerm); err != nil {
		return "", fmt.Errorf("write vulkan layer manifest %s: %w", path, err)
	}
	return path, nil
}

func writeFileAtomic(path string, data []byte, perm os.FileMode) (err error) {
	tmp, err := os.CreateTemp(filepath.Dir(path), "."+filepath.Base(path)+".tmp-*")
	if err != nil {
		return err
	}
	defer func() {
		if err != nil {
			_ = tmp.Close()
			_ = os.Remove(tmp.Name())
		}
	}()
	if _, err = tmp.Write(data); err != nil {
		return err
	}
	// CreateTemp makes the file 0600 regardless of umask; the loader runs
	// as the workload's user, so it has to be world readable.
	if err = tmp.Chmod(perm); err != nil {
		return err
	}
	if err = tmp.Sync(); err != nil {
		return err
	}
	if err = tmp.Close(); err != nil {
		return err
	}
	return os.Rename(tmp.Name(), path)
}

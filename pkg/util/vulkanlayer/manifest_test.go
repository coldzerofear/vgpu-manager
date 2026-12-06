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

package vulkanlayer

import (
	"encoding/json"
	"os"
	"path/filepath"
	"syscall"
	"testing"
	"time"

	"github.com/stretchr/testify/assert"
	"github.com/stretchr/testify/require"
)

const testLibraryPath = "/etc/vgpu-manager/driver/libvgpu-control.so"

// The manifest the loader reads, field by field as the design fixes it.
func TestManifestContent(t *testing.T) {
	data, err := Manifest(testLibraryPath)
	require.NoError(t, err)

	var got map[string]any
	require.NoError(t, json.Unmarshal(data, &got))
	assert.Equal(t, map[string]any{
		"file_format_version": "1.2.0",
		"layer": map[string]any{
			"name":                   "VK_LAYER_VGPU_MANAGER_vgpu",
			"type":                   "INSTANCE",
			"library_path":           testLibraryPath,
			"api_version":            "1.4.370",
			"implementation_version": "1",
			"description":            "vgpu-manager Vulkan layer: per-pod GPU memory limit",
			"enable_environment":     map[string]any{"VGPU_VULKAN_ENABLE": "1"},
			"disable_environment":    map[string]any{"VGPU_VULKAN_DISABLE": "1"},
		},
	}, got)
}

// The library path is copied verbatim: the loader's dlopen must hit the very
// string the preload used, or the library is mapped twice.
func TestManifestLibraryPathVerbatim(t *testing.T) {
	for _, path := range []string{
		testLibraryPath,
		"/opt/custom manager/driver/libvgpu-control.so",
	} {
		data, err := Manifest(path)
		require.NoError(t, err)
		var got struct {
			Layer struct {
				LibraryPath string `json:"library_path"`
			} `json:"layer"`
		}
		require.NoError(t, json.Unmarshal(data, &got))
		assert.Equal(t, path, got.Layer.LibraryPath)
	}
}

// A relative or empty path would make the loader search its own paths and
// load something else (or nothing): refuse it.
func TestManifestRejectsNonAbsoluteLibraryPath(t *testing.T) {
	for _, path := range []string{"", "libvgpu-control.so", "driver/libvgpu-control.so"} {
		_, err := Manifest(path)
		assert.Error(t, err, "library path %q", path)
	}
}

func TestManifestPath(t *testing.T) {
	assert.Equal(t, "/etc/vgpu-manager/vulkan/implicit_layer.d/vgpu_manager_implicit_layer.json",
		ManifestPath("/etc/vgpu-manager"))
	assert.Equal(t, "/etc/vulkan/implicit_layer.d/vgpu_manager_implicit_layer.json", ContainerManifestPath)
}

// The loader is told to load the layer only when some limit is on; the two
// switches are always there, and VGPU_VULKAN_DISABLE never is: it is the
// user's per-container opt-out.
func TestEnvs(t *testing.T) {
	for _, tc := range []struct {
		name         string
		memory, core bool
		want         map[string]string
		wantList     []string
	}{
		{
			name:     "both off",
			want:     map[string]string{"VGPU_VULKAN_MEMORY_LIMIT": "0", "VGPU_VULKAN_CORE_LIMIT": "0"},
			wantList: []string{"VGPU_VULKAN_MEMORY_LIMIT=0", "VGPU_VULKAN_CORE_LIMIT=0"},
		},
		{
			name: "memory", memory: true,
			want: map[string]string{
				"VGPU_VULKAN_MEMORY_LIMIT": "1", "VGPU_VULKAN_CORE_LIMIT": "0",
				"VGPU_VULKAN_ENABLE": "1", "VK_LOADER_LAYERS_ENABLE": "VK_LAYER_VGPU_MANAGER_vgpu",
			},
			wantList: []string{
				"VGPU_VULKAN_MEMORY_LIMIT=1", "VGPU_VULKAN_CORE_LIMIT=0",
				"VGPU_VULKAN_ENABLE=1", "VK_LOADER_LAYERS_ENABLE=VK_LAYER_VGPU_MANAGER_vgpu",
			},
		},
		{
			name: "core", core: true,
			want: map[string]string{
				"VGPU_VULKAN_MEMORY_LIMIT": "0", "VGPU_VULKAN_CORE_LIMIT": "1",
				"VGPU_VULKAN_ENABLE": "1", "VK_LOADER_LAYERS_ENABLE": "VK_LAYER_VGPU_MANAGER_vgpu",
			},
			wantList: []string{
				"VGPU_VULKAN_MEMORY_LIMIT=0", "VGPU_VULKAN_CORE_LIMIT=1",
				"VGPU_VULKAN_ENABLE=1", "VK_LOADER_LAYERS_ENABLE=VK_LAYER_VGPU_MANAGER_vgpu",
			},
		},
		{
			name: "both", memory: true, core: true,
			want: map[string]string{
				"VGPU_VULKAN_MEMORY_LIMIT": "1", "VGPU_VULKAN_CORE_LIMIT": "1",
				"VGPU_VULKAN_ENABLE": "1", "VK_LOADER_LAYERS_ENABLE": "VK_LAYER_VGPU_MANAGER_vgpu",
			},
			wantList: []string{
				"VGPU_VULKAN_MEMORY_LIMIT=1", "VGPU_VULKAN_CORE_LIMIT=1",
				"VGPU_VULKAN_ENABLE=1", "VK_LOADER_LAYERS_ENABLE=VK_LAYER_VGPU_MANAGER_vgpu",
			},
		},
	} {
		t.Run(tc.name, func(t *testing.T) {
			assert.Equal(t, tc.want, Envs(tc.memory, tc.core))
			assert.Equal(t, tc.wantList, EnvList(tc.memory, tc.core))
			assert.NotContains(t, Envs(tc.memory, tc.core), DisableEnv)
		})
	}
}

func statOf(t *testing.T, path string) (inode uint64, mtime time.Time, mode os.FileMode) {
	t.Helper()
	info, err := os.Stat(path)
	require.NoError(t, err)
	st, ok := info.Sys().(*syscall.Stat_t)
	require.True(t, ok)
	return st.Ino, info.ModTime(), info.Mode().Perm()
}

func TestWriteManifest(t *testing.T) {
	managerDir := t.TempDir()

	path, err := WriteManifest(managerDir, testLibraryPath)
	require.NoError(t, err)
	assert.Equal(t, ManifestPath(managerDir), path)

	data, err := os.ReadFile(path)
	require.NoError(t, err)
	want, err := Manifest(testLibraryPath)
	require.NoError(t, err)
	assert.Equal(t, string(want), string(data))

	// Readable by any container user: the loader runs as the workload's uid.
	_, _, mode := statOf(t, path)
	assert.Equal(t, os.FileMode(0o644), mode)
}

// Same content: the file is left alone (no new inode, no new mtime), so a
// restart never swaps the file under a container that has it bind-mounted.
func TestWriteManifestIdempotent(t *testing.T) {
	managerDir := t.TempDir()
	path, err := WriteManifest(managerDir, testLibraryPath)
	require.NoError(t, err)
	// Push the mtime into the past so a rewrite could not hide inside the
	// filesystem's timestamp granularity.
	past := time.Now().Add(-time.Hour).Truncate(time.Second)
	require.NoError(t, os.Chtimes(path, past, past))
	inode, mtime, _ := statOf(t, path)

	_, err = WriteManifest(managerDir, testLibraryPath)
	require.NoError(t, err)

	inode2, mtime2, _ := statOf(t, path)
	assert.Equal(t, inode, inode2, "unchanged content must not replace the file")
	assert.True(t, mtime.Equal(mtime2), "unchanged content must not rewrite the file")
}

// Different content: replaced through a rename (new inode), never truncated
// in place, and no temporary file is left behind.
func TestWriteManifestAtomicReplace(t *testing.T) {
	managerDir := t.TempDir()
	path, err := WriteManifest(managerDir, "/old/driver/libvgpu-control.so")
	require.NoError(t, err)
	inode, _, _ := statOf(t, path)

	_, err = WriteManifest(managerDir, testLibraryPath)
	require.NoError(t, err)

	inode2, _, _ := statOf(t, path)
	assert.NotEqual(t, inode, inode2, "a changed manifest must be swapped in by rename")
	data, err := os.ReadFile(path)
	require.NoError(t, err)
	want, err := Manifest(testLibraryPath)
	require.NoError(t, err)
	assert.Equal(t, string(want), string(data))

	entries, err := os.ReadDir(filepath.Dir(path))
	require.NoError(t, err)
	require.Len(t, entries, 1, "only the manifest may remain in the directory")
	assert.Equal(t, ManifestFileName, entries[0].Name())
}

// A foreign file of the same name (hand edit, older release) is corrected.
func TestWriteManifestOverwritesForeignContent(t *testing.T) {
	managerDir := t.TempDir()
	path := ManifestPath(managerDir)
	require.NoError(t, os.MkdirAll(filepath.Dir(path), 0o755))
	require.NoError(t, os.WriteFile(path, []byte("{}"), 0o600))

	_, err := WriteManifest(managerDir, testLibraryPath)
	require.NoError(t, err)

	data, err := os.ReadFile(path)
	require.NoError(t, err)
	want, err := Manifest(testLibraryPath)
	require.NoError(t, err)
	assert.Equal(t, string(want), string(data))
	_, _, mode := statOf(t, path)
	assert.Equal(t, os.FileMode(0o644), mode)
}

// A target that cannot be written is an error for the caller to fail on.
// A regular file where a directory must be works even as root, which
// ignores permission bits.
func TestWriteManifestUnwritable(t *testing.T) {
	notADir := filepath.Join(t.TempDir(), "file")
	require.NoError(t, os.WriteFile(notADir, nil, 0o644))

	_, err := WriteManifest(notADir, testLibraryPath)
	assert.Error(t, err)

	_, err = WriteManifest(t.TempDir(), "relative/libvgpu-control.so")
	assert.Error(t, err)
}

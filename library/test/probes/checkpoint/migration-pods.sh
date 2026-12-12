#!/usr/bin/env bash
set -euo pipefail
cd "${VGPU_MIGRATION_LAB_DIR:-/root/vgpu-migration-lab}"
lab=$PWD
ns=vgpu-migration-lab
role_mode=${1:-source}
case $role_mode in
    source|destination) roles=("$role_mode") ;;
    both) roles=(source destination) ;;
    *) exit 2 ;;
esac

if [[ $role_mode != destination ]]; then
    mkdir -p pod-share/tool/lib pod-share/tool/plugin
    install -m755 checkpoint-updated pod-share/tool/probe_checkpoint.new
    mv -f pod-share/tool/probe_checkpoint.new pod-share/tool/probe_checkpoint
    install -m755 criu-clean/criu/criu pod-share/tool/criu
    cp criu-clean/plugins/cuda/cuda_plugin.so pod-share/tool/plugin/
    cp cuda-checkpoint pod-share/tool/
    ldd criu-clean/criu/criu | awk '/=> \/.*\.so/ {print $3}' |
        while read -r lib; do
            case $lib in */libc.so.*) continue ;; esac
            cp -L "$lib" pod-share/tool/lib/
        done
fi

kubectl create namespace "$ns" --dry-run=client -o yaml | kubectl apply -f -
for role in "${roles[@]}"; do
    memory=512
    if [[ $role == destination ]]; then memory=${VGPU_MIGRATION_DEST_MIB:-512}; fi
    cat <<YAML | kubectl -n "$ns" apply -f -
apiVersion: v1
kind: Pod
metadata:
  name: $role
  labels:
    app.kubernetes.io/name: vgpu-migration-probe
    app.kubernetes.io/version: "1"
    app.kubernetes.io/component: $role
    app.kubernetes.io/managed-by: migration-lab
spec:
  automountServiceAccountToken: false
  nodeSelector:
    vgpu-manager: device-plugin
  restartPolicy: Never
  terminationGracePeriodSeconds: 5
  containers:
  - name: probe
    image: docker.io/library/ubuntu:24.04
    imagePullPolicy: Never
    command: [/bin/sleep, infinity]
    securityContext:
      privileged: true
    resources:
      requests:
        cpu: 100m
        memory: 256Mi
      limits:
        cpu: "1"
        memory: 1Gi
        nvidia.com/vgpu-number: 1
        nvidia.com/vgpu-memory: $memory
    volumeMounts:
    - name: lab
      mountPath: /lab
  volumes:
  - name: lab
    hostPath:
      path: $lab/pod-share
      type: Directory
YAML
    if [[ $role == source ]]; then
        kubectl -n "$ns" wait --for=condition=Ready pod/source --timeout=90s
    fi
done

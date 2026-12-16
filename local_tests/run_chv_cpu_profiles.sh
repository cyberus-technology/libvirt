#!/usr/bin/env bash

# Run directly on ferona-granite-rapids.
set -euo pipefail

SCRIPT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
source "${SCRIPT_DIR}/helper_functions.sh"

CI_JOB_ID=$1
TAPDEV=$2
VM_IP=$(get_vm_ip_address "$TAPDEV")
VM_MAC=$(get_vm_mac_address "$TAPDEV")
NFS_ROOT="/shared/ferona-turin/gitlab/${CI_JOB_ID}"
BASE_DIR="$(dirname "$SCRIPT_DIR")"

cleanup_vm() {
  local status=$?
  kill "$vmm_pid" 2>/dev/null || true
  wait "$vmm_pid" 2>/dev/null || true
  if (( status != 0 )); then
    tail -n 100 "${NFS_ROOT}/serial.log" || true
  fi
}

wait_for_guest() {
  local check=$1
  shift
  local deadline=$((SECONDS + 120))

  echo "Waiting for $check on ${VM_IP}"
  while (( SECONDS < deadline )); do
    if ! kill -0 "$vmm_pid" 2>/dev/null; then
      echo "Cloud Hypervisor exited while waiting for $check" >&2
      return 1
    fi
    if "$@"; then
      echo "$check succeeded"
      return 0
    fi
    sleep 1
  done
  echo "Timed out waiting for $check on ${VM_IP}" >&2
  return 1
}

"${BASE_DIR}/result/bin/cloud-hypervisor" \
  --net "tap=${TAPDEV},mac=${VM_MAC}" \
  --firmware "${NFS_ROOT}/CLOUDHV.fd" \
  --disk "path=${NFS_ROOT}/jammy-server-cloudimg-amd64.raw,image_type=raw,sparse=off" \
    "path=${NFS_ROOT}/cloud-init.raw,image_type=raw,sparse=off" \
  --memory size=2G --cpus boot=2,profile=granite-rapids \
  --serial "file=${NFS_ROOT}/serial.log" --console off \
  --api-socket "/tmp/chv.${CI_JOB_ID}.sock" &
vmm_pid=$!
trap cleanup_vm EXIT

wait_for_guest ping ping -c 1 -W 1 "$VM_IP"
wait_for_guest SSH timeout 10s sshpass -p ubuntu ssh -F /dev/null -o ConnectTimeout=5 \
  -o StrictHostKeyChecking=no -o UserKnownHostsFile=/dev/null "ubuntu@${VM_IP}" cat /proc/cpuinfo

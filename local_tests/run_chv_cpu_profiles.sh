#!/usr/bin/env bash

# Test the Granite Rapids CPU profile with Cloud Hypervisor on bare metal.
# The third argument selects the test case.
#
# boot (default)
#   Boot Ubuntu on ferona-granite-rapids. Check that the guest responds to
#   ping and print /proc/cpuinfo over SSH. CI uses tap17 so this test can
#   run alongside the migration tests.
#
# migration
#   Boot a fresh Ubuntu guest on ferona-granite-rapids and migrate it live
#   to a second Cloud Hypervisor instance on the same host. Both instances
#   share a multiqueue TAP during the handoff.
#   Once the source exits, ping the guest and read its boot ID over SSH.
#   The ID must match the one recorded before migration to confirm that the
#   guest resumed without rebooting.
#
# reject-boot
#   Try the same boot configuration on ferona-sapphire-rapids. Cloud Hypervisor
#   must exit with status 1 and report an incompatible CPU profile. The test
#   fails if the VM keeps running or startup fails for another reason.

set -euo pipefail

SCRIPT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
source "${SCRIPT_DIR}/helper_functions.sh"

CI_JOB_ID=$1
TAPDEV=$2
TEST_CASE=${3:-boot}
VM_IP=$(get_vm_ip_address "$TAPDEV")
VM_MAC=$(get_vm_mac_address "$TAPDEV")
NFS_ROOT="/shared/ferona-turin/gitlab/${CI_JOB_ID}"
BASE_DIR="$(dirname "$SCRIPT_DIR")"
CHV="${BASE_DIR}/result/bin/cloud-hypervisor"
CH_REMOTE="${BASE_DIR}/result/bin/ch-remote"
SRC_SOCKET="/tmp/chv.${CI_JOB_ID}.sock"
DST_SOCKET="${BASE_DIR}/destination.sock"
MIGRATION_SOCKET="${BASE_DIR}/migration.sock"

net="tap=${TAPDEV},mac=${VM_MAC}"
case "$TEST_CASE" in
  boot|reject-boot) ;;
  migration)
    NFS_ROOT+="/migration"
    # The source and destination need to attach to the same TAP concurrently.
    net+=",num_queues=4"
    ;;
  *) echo "Unknown CPU profile test: $TEST_CASE" >&2; exit 1 ;;
esac

cleanup_vm() {
  local status=$?
  local pid
  for pid in "${receive_pid:-}" "${dst_pid:-}" "${src_pid:-}"; do
    [[ -n "$pid" ]] || continue
    kill "$pid" 2>/dev/null || true
    # A receiver blocked in accept() may not process a shutdown request.
    timeout 5s tail --pid="$pid" -f /dev/null || kill -KILL "$pid" 2>/dev/null || true
    wait "$pid" 2>/dev/null || true
  done
  rm -f "$SRC_SOCKET" "$DST_SOCKET" "$MIGRATION_SOCKET"
  if (( status != 0 )); then
    tail -n 100 "${NFS_ROOT}/serial.log" || true
  fi
}

wait_for() {
  local pid=$1 check=$2
  shift 2
  local deadline=$((SECONDS + 120))

  echo "Waiting for $check"
  while (( SECONDS < deadline )); do
    if ! kill -0 "$pid" 2>/dev/null; then
      echo "Process $pid exited while waiting for $check" >&2
      return 1
    fi
    if "$@"; then
      echo "$check succeeded"
      return 0
    fi
    sleep 1
  done
  echo "Timed out waiting for $check" >&2
  return 1
}

guest_ssh() {
  timeout 10s sshpass -p ubuntu ssh -F /dev/null -o ConnectTimeout=5 \
    -o StrictHostKeyChecking=no -o UserKnownHostsFile=/dev/null "ubuntu@${VM_IP}" "$@"
}

read_boot_id() {
  boot_id=$(guest_ssh cat /proc/sys/kernel/random/boot_id) || return 1
  [[ -n "$boot_id" ]]
}

migrate_guest() {
  echo "Starting destination Cloud Hypervisor on the same host"
  "$CHV" --api-socket "$DST_SOCKET" &
  dst_pid=$!
  wait_for "$dst_pid" "destination API socket" test -S "$DST_SOCKET"
  timeout 5s "$CH_REMOTE" --api-socket "$DST_SOCKET" ping

  timeout 150s "$CH_REMOTE" --api-socket "$DST_SOCKET" receive-migration \
    "receiver_url=unix:${MIGRATION_SOCKET}" &
  receive_pid=$!
  wait_for "$receive_pid" "migration listener" test -S "$MIGRATION_SOCKET"

  echo "Live migrating the Granite Rapids guest"
  timeout 120s "$CH_REMOTE" --api-socket "$SRC_SOCKET" send-migration \
    "destination_url=unix:${MIGRATION_SOCKET},memory_mode=precopy"
  wait "$receive_pid"
  receive_pid=""

  # Ensure the source can no longer answer the connectivity checks.
  timeout 30s tail --pid="$src_pid" -f /dev/null
  wait "$src_pid"
  src_pid=""
}

echo "Granite Rapids CPU profile test: $TEST_CASE on $TAPDEV ($VM_IP)"
vm_args=(
  --net "$net"
  --firmware "${NFS_ROOT}/CLOUDHV.fd"
  --disk "path=${NFS_ROOT}/jammy-server-cloudimg-amd64.raw,image_type=raw,sparse=off"
    "path=${NFS_ROOT}/cloud-init.raw,image_type=raw,sparse=off"
  --memory size=2G --cpus boot=2,profile=granite-rapids
  --serial "file=${NFS_ROOT}/serial.log" --console off
)

if [[ "$TEST_CASE" == reject-boot ]]; then
  # A running VM will time out. Only accept an explicit CPU profile rejection.
  status=0
  output=$(timeout -k 5s 30s "$CHV" "${vm_args[@]}" 2>&1) || status=$?
  printf '%s\n' "$output"
  if (( status != 1 )) || ! grep -Fq "The selected CPU profile cannot be utilized because" <<< "$output"; then
    echo "Expected Sapphire Rapids to reject the Granite Rapids profile (exit status $status)" >&2
    exit 1
  fi
  echo "Sapphire Rapids rejected the Granite Rapids profile at launch"
  exit 0
fi

"$CHV" "${vm_args[@]}" --api-socket "$SRC_SOCKET" &
src_pid=$!
trap cleanup_vm EXIT

wait_for "$src_pid" ping ping -c 1 -W 1 "$VM_IP"
if [[ "$TEST_CASE" == boot ]]; then
  wait_for "$src_pid" SSH guest_ssh cat /proc/cpuinfo
  exit 0
fi

wait_for "$src_pid" "SSH before migration" read_boot_id
source_boot_id=$boot_id
migrate_guest
wait_for "$dst_pid" "ping after migration" ping -c 1 -W 1 "$VM_IP"
wait_for "$dst_pid" "SSH after migration" read_boot_id
if [[ "$boot_id" != "$source_boot_id" ]]; then
  echo "Guest boot ID changed during migration: $source_boot_id -> $boot_id" >&2
  exit 1
fi
echo "Live migration succeeded with unchanged guest boot ID $boot_id"

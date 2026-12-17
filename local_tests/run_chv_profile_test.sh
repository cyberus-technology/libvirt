#!/usr/bin/env bash

# Boot Ubuntu on ferona-granite-rapids and attempt live migration to
# ferona-sapphire-rapids.
#
# By default, use the Sapphire Rapids CPU profile, which both hosts support.
# Expect migration to succeed and verify that the guest responds to ping
# from the destination.
#
# With --expect-cpu-rejection, use the Granite Rapids CPU profile. Require a
# CPU compatibility error on the destination and a failed migration on the
# source so unrelated errors cannot make the test pass. Verify that the guest
# is still running on the source and responds to ping.
#
# all cleanup tasks are done by generic script: bare_metal_chv_cleanup.sh
#
# DON'T use any pipes in a `start_async` remote command

set -euo pipefail

SCRIPT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
source ${SCRIPT_DIR}/process_handling.sh
source ${SCRIPT_DIR}/helper_functions.sh

# seconds
NETWORK_TIMEOUT="60"

CI_JOB_ID=$1
CI_PROJECT_NAME=$2
TAPDEV=$3

case "${4:-}" in
  "") CPU_PROFILE=sapphire-rapids ;;
  --expect-cpu-rejection) CPU_PROFILE=granite-rapids ;;
  *) echo "Unknown migration test option: $4" >&2; exit 1 ;;
esac

# please look into helper_functions.sh
VM_IP=$(get_vm_ip_address $TAPDEV)
VM_MAC=$(get_vm_mac_address $TAPDEV)
VMM_PORT=$(get_vmm_port $TAPDEV)

HOST1="ferona-granite-rapids"   # 172.16.0.159
HOST2="ferona-sapphire-rapids"  # 172.16.0.82

NFS_ROOT="/shared/ferona-turin/gitlab/${CI_JOB_ID}"

# Perform specific tasks when we have received the INT / TERM / EXIT signals.
# This function is called in process_handling.sh
# This function is can be specific for each test script.
forward_signal_local() {
  logging "Running forward_signal_local"
  collect_logs
}

check_cpu_rejection() {
  local receiver_status=0 receiver_error
  local ch_remote="/home/benchmark/tmp-${CI_JOB_ID}/${CI_PROJECT_NAME}/result/bin/ch-remote"
  local socket="/tmp/chv.${CI_JOB_ID}.sock"
  local receiver_log="/home/benchmark/tmp-${CI_JOB_ID}/${HOST2}.receive-migration.log"

  wait "$receiver_pid" || receiver_status=$?
  if (( receiver_status != 1 )); then
    logging "Expected CPU rejection on ${HOST2}, but receive-migration exited with ${receiver_status}"
    return 1
  fi

  # Only accept a CPU compatibility error from the receiving VMM.
  receiver_error=$(ssh -F ~/.ssh/config "$HOST2" cat "$receiver_log") || return 1
  printf '%s\n' "$receiver_error"
  if ! grep -Fq \
      -e "The selected CPU profile cannot be utilized because" \
      -e "Error checking CPUID compatibility" <<< "$receiver_error"; then
    logging "No CPU compatibility error reported by ${HOST2}"
    return 1
  fi

  # ch-remote send-migration can exit successfully even when migration failed.
  if ! ssh -F ~/.ssh/config "$HOST1" "$ch_remote" --api-socket "$socket" migration-progress \
      | jq -e '.state.Failed.error_msg'; then
    logging "Expected a failed migration on ${HOST1}"
    return 1
  fi
  if ! ssh -F ~/.ssh/config "$HOST1" "$ch_remote" --api-socket "$socket" info \
      | jq -e '.state == "Running" and .config.cpus.profile == "granite-rapids"'; then
    logging "The Granite Rapids guest is no longer running on ${HOST1}"
    return 1
  fi
  check_vm "$HOST1" "$VM_IP" "$NETWORK_TIMEOUT"
  logging "Confirmed that ${HOST2} rejected the Granite Rapids profile and the source guest is reachable"
}

# Start real tests

# run vm on host1
logging "Start test-vm on host1: ${HOST1}"
start_async ssh -F ~/.ssh/config ${HOST1} \
  "/home/benchmark/tmp-${CI_JOB_ID}/${CI_PROJECT_NAME}/result/bin/cloud-hypervisor \
  --net tap=${TAPDEV},mac=${VM_MAC} \
  --firmware ${NFS_ROOT}/CLOUDHV.fd \
  --disk path=${NFS_ROOT}/jammy-server-cloudimg-amd64.raw,image_type=raw,sparse=off \
    path=${NFS_ROOT}/cloud-init.raw,image_type=raw,sparse=off \
  --memory size=2G --cpus boot=2,profile=${CPU_PROFILE} \
  --serial file=/shared/ferona-turin/gitlab/${CI_JOB_ID}/serial.log \
  --console off \
  --no-shutdown \
  --log-file /home/benchmark/tmp-${CI_JOB_ID}/${HOST1}.chv.log \
  --api-socket /tmp/chv.${CI_JOB_ID}.sock \
  -v 2> /home/benchmark/tmp-${CI_JOB_ID}/${HOST1}.chv.stderr.log"

# if the check fails collect all logs for further debugging
check_vm ${HOST1} ${VM_IP} ${NETWORK_TIMEOUT}

logging "Run CHV only with api socket on host2: ${HOST2}"
start_async ssh -F ~/.ssh/config ${HOST2} \
  "/home/benchmark/tmp-${CI_JOB_ID}/${CI_PROJECT_NAME}/result/bin/cloud-hypervisor \
  --log-file /home/benchmark/tmp-${CI_JOB_ID}/${HOST2}.chv.log \
  --no-shutdown \
  --api-socket /tmp/chv.${CI_JOB_ID}.sock \
  -v 2> /home/benchmark/tmp-${CI_JOB_ID}/${HOST2}.chv.stderr.log"

sleep 2

logging "Debug Host2 socket"
ssh -F ~/.ssh/config ${HOST2} 'ls -l /tmp/chv* || true'

logging "Run ch-remote info on host: ${HOST1}"
start_sync ssh -F ~/.ssh/config ${HOST1} \
  "/home/benchmark/tmp-${CI_JOB_ID}/${CI_PROJECT_NAME}/result/bin/ch-remote \
  --api-socket \
  /tmp/chv.${CI_JOB_ID}.sock info" || collect_logs_exit_error

logging "Run ch-remote ping on host: ${HOST1}"
start_sync ssh -F ~/.ssh/config ${HOST1} \
  "/home/benchmark/tmp-${CI_JOB_ID}/${CI_PROJECT_NAME}/result/bin/ch-remote \
  --api-socket \
  /tmp/chv.${CI_JOB_ID}.sock ping" || collect_logs_exit_error

logging "Run ch-remote ping on host: ${HOST2}"
start_sync ssh -F ~/.ssh/config ${HOST2} \
  "/home/benchmark/tmp-${CI_JOB_ID}/${CI_PROJECT_NAME}/result/bin/ch-remote \
  --api-socket \
  /tmp/chv.${CI_JOB_ID}.sock ping" || collect_logs_exit_error

# prepare host2
logging "Run ch-remote receive-migration on host2: ${HOST2}"
start_async ssh -F ~/.ssh/config ${HOST2} \
  "/home/benchmark/tmp-${CI_JOB_ID}/${CI_PROJECT_NAME}/result/bin/ch-remote \
  --api-socket \
  /tmp/chv.${CI_JOB_ID}.sock receive-migration receiver_url=tcp:0.0.0.0:${VMM_PORT} \
  > /home/benchmark/tmp-${CI_JOB_ID}/${HOST2}.receive-migration.log 2>&1"
receiver_pid=$!

wait_for_migration_receiver ${HOST2} ${VMM_PORT} ${NETWORK_TIMEOUT} || collect_logs_exit_error

logging "Debug processes on host2"
ssh -F ~/.ssh/config ${HOST2} "ps axu | grep tmp-${CI_JOB_ID}"

# send vm
logging "Run ch-remote send-migration on host: ${HOST1}"
start_sync ssh -F ~/.ssh/config ${HOST1} \
  "/home/benchmark/tmp-${CI_JOB_ID}/${CI_PROJECT_NAME}/result/bin/ch-remote \
  --api-socket \
  /tmp/chv.${CI_JOB_ID}.sock send-migration destination_url=tcp:172.16.0.82:${VMM_PORT},connections=8,keep_alive=true" || collect_logs_exit_error

if [[ "$CPU_PROFILE" == granite-rapids ]]; then
  check_cpu_rejection || collect_logs_exit_error
else
  logging "Run ch-remote info on host: ${HOST2}"
  start_sync ssh -F ~/.ssh/config ${HOST2} \
    "/home/benchmark/tmp-${CI_JOB_ID}/${CI_PROJECT_NAME}/result/bin/ch-remote \
    --api-socket \
    /tmp/chv.${CI_JOB_ID}.sock info" || collect_logs_exit_error

  logging "Migration complete from ${HOST1} to ${HOST2} - check vm on ${HOST2} now"
  check_vm ${HOST2} ${VM_IP} ${NETWORK_TIMEOUT}
fi
collect_logs
cleanup

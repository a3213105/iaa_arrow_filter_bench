#!/usr/bin/env bash
set -euo pipefail

export PATH=/usr/sbin:/usr/bin:/sbin:/bin

if (( EUID != 0 )); then
    echo "Run this host-specific provisioning script as root." >&2
    exit 1
fi

device_id=${1:-3}
group_id=${2:-3}
mode=${3:-shared}

device=iax${device_id}
wq="wq${group_id}.0"

device_sysfs="/sys/bus/dsa/devices/$device"
wq_sysfs="$device_sysfs/$wq"
queue="$device/$wq"
node="/dev/iax/$wq"

wq_size=256
# threshold is only valid for shared work queues.
if [[ "$mode" == shared ]]; then
    threshold=$((wq_size - 1))
else
    threshold=""
fi

[[ -d "$device_sysfs" ]] || {
    echo "IAA device $device not found" >&2
    exit 1
}

[[ -d "$wq_sysfs" ]] || {
    echo "IAA work queue $queue not found" >&2
    exit 1
}

# Disable WQ only if currently enabled.
if [[ $(<"$wq_sysfs/state") == enabled ]]; then
    accel-config disable-wq "$queue"
fi

# Device must be disabled before reconfiguration.
if [[ $(<"$device_sysfs/state") == enabled ]]; then
    accel-config disable-device "$device"
fi

# Put every iax${device_id} engine into group $group_id.
for engine_path in "$device_sysfs"/engine${device_id}.*; do
    [[ -d "$engine_path" ]] || continue

    engine=$(basename "$engine_path")

    accel-config config-engine \
        "$device/$engine" \
        --group-id="$group_id"
done

# Validate requested WQ size.
max_wq_size=$(<"$device_sysfs/max_work_queues_size")

if (( wq_size > max_wq_size )); then
    echo "Requested WQ size $wq_size > max $max_wq_size" >&2
    exit 1
fi

accel-config config-wq "$queue" \
    --group-id="$group_id" \
    --wq-size="$wq_size" \
    --type=user \
    --name=iaa_qpl \
    --driver-name=user \
    --mode="$mode" \
    ${threshold:+--threshold="$threshold"} \
    --priority=10 \
    --block-on-fault=1 \
    --max-transfer-size=16777216 \
    --ats-disable=0 \
    --prs-disable=0

accel-config enable-device "$device"
accel-config enable-wq "$queue"

udevadm settle --timeout=10

if [[ ! -c "$node" ]]; then
    echo "Expected character device $node" >&2
    exit 1
fi

if [[ $(<"$wq_sysfs/type") != user ]]; then
    echo "Expected user WQ" >&2
    exit 1
fi

if [[ $(<"$wq_sysfs/state") != enabled ]]; then
    echo "Expected enabled WQ" >&2
    exit 1
fi

echo "=== Device ==="
echo "state: $(<"$device_sysfs/state")"
echo "node: $(<"$device_sysfs/numa_node")"

echo "=== Engines ==="
grep -H . "$device_sysfs"/engine${device_id}.*/group_id

echo "=== Work Queue ==="
grep -H . \
    "$wq_sysfs"/{group_id,state,type,mode,size,threshold,priority} \
    2>/dev/null

echo "=== Character device ==="
stat -c '%A %U:%G %n' "$node"

grep -H . /sys/bus/dsa/devices/${device}/{engine${device_id}.*/group_id,wq${group_id}.0/group_id,wq${group_id}.0/state}

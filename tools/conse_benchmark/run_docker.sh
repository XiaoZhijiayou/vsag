#!/usr/bin/env bash
set -euo pipefail

if [[ $# != 4 ]]; then
    echo "Usage: $0 BINARY DATA_DIR CONFIG_DIR OUTPUT.csv" >&2
    exit 2
fi

binary="$(realpath "$1")"
data="$(realpath "$2")"
config="$(realpath "$3")"
output="$(realpath -m "$4")"
root="$(realpath "${CONSE_WORK_ROOT:?set CONSE_WORK_ROOT to the host mount root}")"
image="${CONSE_DOCKER_IMAGE:?set CONSE_DOCKER_IMAGE to the VSAG build image}"
for item in "$binary" "$data" "$config" "$output"; do
    [[ "$item" == "$root/"* ]] || { echo "Path is outside $root: $item" >&2; exit 2; }
done

backend="$(sed -n 's/^score_backend=//p' "$config/scoring.conf")"
device_args=()
database=()
case "${backend:-cpu}" in
    cpu) ;;
    conse|compare)
        bdf="${CONSE_SPDK_BDFS:?set the single target PCI address}"
        uio="${CONSE_UIO_DEVICE:?set the matching UIO device under /dev}"
        pci="$(realpath "/sys/bus/pci/devices/$bdf")"
        test "$(realpath "/sys/class/uio/${uio##*/}/device")" = "$pci"
        if fuser -s "$uio" "$pci/resource0"; then
            echo "PCI device is already in use: $bdf" >&2
            exit 1
        fi
        device_args=(
            --device "$uio" --cap-add IPC_LOCK --cap-add SYS_ADMIN --cap-add SYS_RAWIO
            --cap-add SYS_NICE --ulimit memlock=-1:-1
            --mount type=bind,src=/dev/hugepages,dst=/dev/hugepages
            --mount "type=bind,src=$pci,dst=$pci"
            -e CONSE_SPDK_TRANSPORT=PCIE -e "CONSE_SPDK_BDFS=$bdf"
        )
        database=("vsag_bench_$(date +%Y%m%d_%H%M%S)_$$")
        ;;
    *) echo "Invalid score_backend: $backend" >&2; exit 2 ;;
esac

docker run --rm --name vsag-conse-score-benchmark \
    "${device_args[@]}" \
    --mount "type=bind,source=$root,target=$root" \
    --mount type=bind,src=/lib64,dst=/host-lib64,readonly \
    --entrypoint /host-lib64/ld-linux-x86-64.so.2 \
    "$image" --library-path /host-lib64 "$binary" "$data" "$config" "$output" "${database[@]}"

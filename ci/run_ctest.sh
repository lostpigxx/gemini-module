#!/usr/bin/env bash
# Usage: bash ci/run_ctest.sh BUILD_DIR [CTest options...]
set -euo pipefail

dir=$1
shift
cpus=$(command -v nproc >/dev/null && nproc || sysctl -n hw.ncpu)
jobs=$(( cpus < 4 ? cpus : 4 ))

# Limit test fan-out on small machines, including memory-limited Linux containers.
if [[ -r /proc/meminfo ]]; then
  bytes=$(awk '/^MemTotal:/ {printf "%.0f", $2 * 1024}' /proc/meminfo)
  for file in /sys/fs/cgroup/memory.max /sys/fs/cgroup/memory/memory.limit_in_bytes; do
    if [[ -r $file ]]; then
      limit=$(<"$file")
      if [[ $limit =~ ^[0-9]+$ ]] && (( limit < bytes )); then
        bytes=$limit
      fi
    fi
  done
else
  bytes=$(sysctl -n hw.memsize)
fi
memory_jobs=$(( bytes / 2147483648 ))
if (( memory_jobs < jobs )); then
  jobs=$(( memory_jobs > 0 ? memory_jobs : 1 ))
fi

echo "CTest: $dir, workers=$jobs"
cd "$dir"
exec ctest -j "$jobs" --no-tests=error --output-on-failure "$@"

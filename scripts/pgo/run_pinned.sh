#!/bin/sh
threads=$1
shift
if command -v numactl >/dev/null 2>&1 &&
    binding=$(python3 scripts/pgo/pick_cores.py "$threads" 2>/dev/null) && [ -n "$binding" ]; then
    # Keep emu's output separate from "started" diagnostics.
    exec 3>&1 4>&2
    started=$(numactl $binding sh -c '
        echo started
        exec "$@" >&3 2>&4 3>&- 4>&-
    ' sh "$@" 2>/dev/null)
    status=$?
    exec 3>&- 4>&-
    if [ "$started" = started ]; then
        # Start with numactl success, exit with original command's exit code
        exit "$status"
    fi
fi
# Start with numactl fail (no free cores, or numactl does not exist etc.), fallback to normal exec
exec "$@"

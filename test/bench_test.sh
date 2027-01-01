#!/bin/bash

REPO=$(cd "$(dirname "$0")/.." && pwd)
COUNT=${1:-300}

for ((i=1; i<=COUNT; i++)); do
    N=$((RANDOM % 6 + 1))
    Y=$((RANDOM % 31 + 5))

    echo "[$i/$COUNT] N=$N Y=$Y"

    local-tasker -N "$N" mpirun -np "$N" "$REPO/tools/mpi_pi" "$Y"
    sleep 0.1
done

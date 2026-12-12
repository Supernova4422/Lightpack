#!/usr/bin/env bash
# Runs the locally built Prismatik inside a toolbox container (Fedora Atomic hosts).
# Usage: run-in-toolbox.sh [prismatik args...]   (container: $PRISMATIK_TOOLBOX, default fedora-toolbox-42)
set -euo pipefail

binary="$(cd -- "$(dirname -- "$(readlink -f -- "${BASH_SOURCE[0]}")")/../.." && pwd)/bin/Prismatik"
[[ -x "$binary" ]] || { echo "Error: $binary not found, build it inside the toolbox first (qmake -r && make)" >&2; exit 1; }

exec toolbox run --container "${PRISMATIK_TOOLBOX:-fedora-toolbox-42}" -- "$binary" "$@"

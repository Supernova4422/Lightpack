#!/usr/bin/env bash
set -euo pipefail

script_path="$(readlink -f -- "${BASH_SOURCE[0]}")"
repo_dir="$(cd -- "$(dirname -- "$script_path")" && pwd)"
container_name="${PRISMATIK_TOOLBOX:-fedora-toolbox-42}"
binary="$repo_dir/Software/bin/Prismatik"

if ! command -v toolbox >/dev/null 2>&1; then
    printf '%s\n' 'Error: toolbox is not installed.' >&2
    exit 1
fi

if [[ ! -x "$binary" ]]; then
    printf 'Error: built binary not found: %s\n' "$binary" >&2
    printf '%s\n' 'Build it first with qmake and make inside the toolbox.' >&2
    exit 1
fi

exec toolbox run --container "$container_name" -- "$binary" "$@"

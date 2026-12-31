#!/usr/bin/env bash
# Runs idf.py in the ESP-IDF Docker image, so no local toolchain is needed.
#   scripts/idf.sh examples/idf_basic build
#   scripts/idf.sh ../my-project build      (a project outside this repository)
#   PORT=/dev/ttyUSB0 scripts/idf.sh examples/idf_basic flash monitor
set -euo pipefail
root=$(cd "$(dirname "$0")/.." && pwd)
project=$(cd "$root" && cd "$1" && pwd)
shift
# The image only lets root write next to its tools, so give it a home of its own.
home=${XDG_CACHE_HOME:-$HOME/.cache}/esp-pet-idf
mkdir -p "$home"
args=(--rm -u "$(id -u):$(id -g)" -e HOME=/home/idf -v "$home:/home/idf"
      --tmpfs /opt/esp/root_managed_components:mode=1777 -v "$root:$root" -w "$project")
[[ $project/ == "$root"/* ]] || args+=(-v "$project:$project")
[ -t 0 ] && args+=(-it)
# Docker needs the real device, and does not start if it is missing.
if [[ -n ${PORT:-} && ! -e $PORT ]]; then
  echo "idf.sh: $PORT is not connected, continuing without a port" >&2
  PORT=
fi
if [ -n "${PORT:-}" ]; then
  PORT=$(readlink -f -- "$PORT")
  args+=(--device "$PORT" --group-add "$(stat -c %g "$PORT")" -e "ESPPORT=$PORT")
fi
exec docker run "${args[@]}" "espressif/idf:${IDF_VERSION:-v5.5.7}" idf.py "$@"

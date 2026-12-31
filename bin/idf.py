#!/usr/bin/env bash
# Runs idf.py in Docker, for the project in the current folder.
root=$(cd "$(dirname "$(readlink -f "$0")")/.." && pwd)
exec "$root/scripts/idf.sh" "$PWD" "$@"

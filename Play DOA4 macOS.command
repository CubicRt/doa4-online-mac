#!/bin/bash
root="$(cd "$(dirname "$0")" && pwd)"
exec "$root/tools/run_macos.sh" "$@"

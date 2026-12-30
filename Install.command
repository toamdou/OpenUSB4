#!/bin/bash
set -euo pipefail
cd "$(dirname "$0")"
pkg='Xingyao14-USB4-R39-Offline-1.0.zip'
[[ -f "$pkg" ]] || { echo "请将 $pkg 放在脚本旁，或直接双击解压后的 Install.command。"; exit 1; }
echo '6e5c8f8c6d9301881a325d2f1a12ec8e4974de4be2910514d4d7cae9d644cd92  Xingyao14-USB4-R39-Offline-1.0.zip' | /usr/bin/shasum -a 256 -c -
dir=$(/usr/bin/mktemp -d)
trap 'rm -rf "$dir"' EXIT
/usr/bin/unzip -q "$pkg" -d "$dir"
/bin/bash "$dir/Xingyao14-USB4-R39-Offline-1.0/Install.command" "$@"

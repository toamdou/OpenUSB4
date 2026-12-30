#!/bin/bash
set -euo pipefail
cd "$(dirname "$0")"
pkg='Xingyao14-USB4-R48-Offline-1.0.zip'
[[ -f "$pkg" ]] || { echo "请将 $pkg 放在脚本旁，或直接双击解压后的 Install.command。"; exit 1; }
echo '975a985cd9102bd2dfb39dfd7ce26f08256a79e446f775f0ba0e558d43ff4a1f  Xingyao14-USB4-R48-Offline-1.0.zip' | /usr/bin/shasum -a 256 -c -
dir=$(/usr/bin/mktemp -d)
trap 'rm -rf "$dir"' EXIT
/usr/bin/unzip -q "$pkg" -d "$dir"
/bin/bash "$dir/Xingyao14-USB4-R48-Offline-1.0/Install.command" "$@"

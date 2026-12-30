#!/bin/bash
set -euo pipefail
export PATH=/usr/bin:/bin:/usr/sbin:/sbin
dir=$(mktemp -d)
trap 'rm -rf "$dir"' EXIT
curl --proto '=https' --proto-redir '=https' --retry 2 -fsSL 'https://github.com/toamdou/OpenUSB4-Xingyao14-R7H255/releases/download/1.0/Xingyao14-USB4-1.0.zip' -o "$dir/package.zip"
echo '5c6116aa92feb6d70e89d5add9e8b6e70e81f517cb2fef2f3d1880736b0aa995  package.zip' | (cd "$dir" && shasum -a 256 -c -)
unzip -q "$dir/package.zip" -d "$dir"
bash "$dir/Xingyao14-USB4-1.0/Install.command" "$@"

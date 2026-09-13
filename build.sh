#!/usr/bin/env bash

set -Eeuo pipefail

readonly SCRIPT_DIR="$(cd -- "$(dirname -- "${BASH_SOURCE[0]}")" && pwd)"
cd "$SCRIPT_DIR"

for command_name in python3 makepkg; do
    if ! command -v "$command_name" >/dev/null 2>&1; then
        echo "错误：未找到命令 $command_name" >&2
        exit 1
    fi
done

echo "正在生成 calamares.zip 并更新 PKGBUILD 校验和……"
python3 tools/prepare-source.py

echo "正在运行 makepkg -f --sign……"
exec makepkg -Cfs --sign "$@"

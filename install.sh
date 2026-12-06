#!/usr/bin/env bash
# Builds and installs the layer.
#   ./install.sh                   current user, all three fixes (tested setup)
#   ./install.sh --extension-only  current user, only hides the extension
#   sudo ./install.sh --system     every user (including root)
set -euo pipefail
cd "$(dirname "$0")"
system=0
extras=1
for arg in "$@"; do
  case "$arg" in
    --system) system=1 ;;
    --extension-only) extras=0 ;;
    *) echo "unknown option: $arg" >&2; exit 1 ;;
  esac
done
make -s
if [ "$system" = 1 ]; then
  layer_dir=/etc/vulkan/implicit_layer.d
  config_dir=/etc/reims-pascal-fix
else
  layer_dir="${XDG_DATA_HOME:-$HOME/.local/share}/vulkan/implicit_layer.d"
  config_dir="$HOME/.config/reims-pascal-fix"
fi
install -D -m 755 libreims_pascal_fix.so "$layer_dir/libreims_pascal_fix.so"
install -D -m 644 VkLayer_reims_pascal_fix.json "$layer_dir/VkLayer_reims_pascal_fix.json"
if [ "$extras" = 1 ]; then
  mkdir -p "$config_dir"
  touch "$config_dir/single-queue"
  echo fifo > "$config_dir/present-mode"
fi
echo "Installed in $layer_dir (config: $config_dir)."
echo "Start the VM and look for lines starting with 'reims-pascal-fix:' in the QEMU output."

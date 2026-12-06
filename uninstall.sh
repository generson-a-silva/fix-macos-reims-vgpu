#!/usr/bin/env bash
# Removes the layer and its config. Run with sudo to remove the system-wide install too.
set -u
layer_dir="${XDG_DATA_HOME:-$HOME/.local/share}/vulkan/implicit_layer.d"
rm -f "$layer_dir/libreims_pascal_fix.so" "$layer_dir/VkLayer_reims_pascal_fix.json"
rm -rf "$HOME/.config/reims-pascal-fix"
if [ -w /etc/vulkan/implicit_layer.d ]; then
  rm -f /etc/vulkan/implicit_layer.d/libreims_pascal_fix.so /etc/vulkan/implicit_layer.d/VkLayer_reims_pascal_fix.json
  rm -rf /etc/reims-pascal-fix
fi
echo "Removed."

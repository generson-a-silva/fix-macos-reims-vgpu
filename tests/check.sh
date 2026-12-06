#!/usr/bin/env bash
# Runs the tests against the layer built in tests/build (run through `make test`).
# The layer is registered in a temporary HOME, so an installed copy is not used and the
# real config in ~/.config/reims-pascal-fix is not read.
set -uo pipefail
cd "$(dirname "$0")/.."
build="$PWD/tests/build"
tmp="$(mktemp -d)"; trap 'rm -rf "$tmp"' EXIT
failures=0
pass() { echo "ok   $1"; }
fail() { echo "FAIL $1"; failures=$((failures + 1)); }
expect() { if eval "$2"; then pass "$1"; else fail "$1"; fi; }

for d in /etc/vulkan/implicit_layer.d /usr/share/vulkan/implicit_layer.d; do
  if [ -e "$d/VkLayer_reims_pascal_fix.json" ]; then
    echo "A system-wide copy of the layer is installed in $d; remove it first (sudo ./uninstall.sh)." >&2; exit 1
  fi
done

layer_dir="$tmp/home/.local/share/vulkan/implicit_layer.d"
mkdir -p "$layer_dir" "$tmp/home/.config/reims-pascal-fix"
sed "s|\"./libreims_pascal_fix.so\"|\"$build/libreims_pascal_fix.so\"|" VkLayer_reims_pascal_fix.json >"$layer_dir/VkLayer_reims_pascal_fix.json"
touch "$tmp/home/.config/reims-pascal-fix/single-queue"
echo fifo >"$tmp/home/.config/reims-pascal-fix/present-mode"
run() { env -u XDG_DATA_HOME -u XDG_CONFIG_HOME -u VK_INSTANCE_LAYERS -u VK_LOADER_LAYERS_ENABLE \
            -u REIMS_PASCAL_FIX_HIDE_EXTENSIONS -u REIMS_PASCAL_FIX_SINGLE_QUEUE -u REIMS_PASCAL_FIX_PRESENT_MODE \
            -u REIMS_PASCAL_FIX_DISABLE -u REIMS_PASCAL_FIX_ENABLE HOME="$tmp/home" "$@"; }

echo "== multi-instance"
expect "fixes on through variables" \
  'run REIMS_PASCAL_FIX_HIDE_EXTENSIONS=VK_KHR_swapchain REIMS_PASCAL_FIX_SINGLE_QUEUE=1 "$build/multi-instance" fix VK_KHR_swapchain >"$tmp/m1" 2>&1'
expect "no variables, not QEMU: nothing changes" 'run "$build/multi-instance" none VK_KHR_swapchain >"$tmp/m2" 2>&1'
expect "REIMS_PASCAL_FIX_DISABLE=1 wins over the variables" \
  'run REIMS_PASCAL_FIX_DISABLE=1 REIMS_PASCAL_FIX_HIDE_EXTENSIONS=VK_KHR_swapchain "$build/multi-instance" none VK_KHR_swapchain >"$tmp/m3" 2>&1'
cat "$tmp"/m1 "$tmp"/m2 "$tmp"/m3 | grep -v '^reims-pascal-fix' | sed 's/^/     /'

echo "== vulkaninfo, normal and renamed to qemu-system-test"
cp "$(command -v vulkaninfo)" "$tmp/qemu-system-test"
run vulkaninfo >"$tmp/outside" 2>&1
run "$tmp/qemu-system-test" >"$tmp/inside" 2>&1
expect "the layer is loaded" 'grep -q VK_LAYER_reims_pascal_fix "$tmp/outside"'
expect "silent outside QEMU" '! grep -q "^reims-pascal-fix" "$tmp/outside"'
expect "status line inside QEMU" \
  'grep -q "^reims-pascal-fix 1\.[0-9.]*: hide=VK_NV_linear_color_attachment single-queue=on fifo=on$" "$tmp/inside"'
expect "only one status line" '[ "$(grep -c "^reims-pascal-fix [0-9]" "$tmp/inside")" = 1 ]'
expect "VK_NV_linear_color_attachment hidden inside QEMU" '! grep -q "VK_NV_linear_color_attachment *:" "$tmp/inside"'
expect "one queue per family inside QEMU" '! grep -E "queueCount += +([2-9]|[1-9][0-9])" "$tmp/inside" >/dev/null'
if grep -q "VK_NV_linear_color_attachment *:" "$tmp/outside"; then
  pass "VK_NV_linear_color_attachment still listed outside QEMU"
else
  echo "skip VK_NV_linear_color_attachment is not offered by this driver"
fi
if grep -qE "queueCount += +([2-9]|[1-9][0-9])" "$tmp/outside"; then
  pass "several queues per family outside QEMU"
else
  echo "skip the driver offers a single queue per family anyway"
fi
if grep -q PRESENT_MODE_MAILBOX_KHR "$tmp/outside"; then
  expect "MAILBOX hidden inside QEMU" '! grep -q PRESENT_MODE_MAILBOX_KHR "$tmp/inside"'
else
  echo "skip no surface with MAILBOX (run from a graphical session to check FIFO)"
fi

echo
if [ "$failures" = 0 ]; then echo "all tests passed"; else echo "$failures test(s) failed"; exit 1; fi

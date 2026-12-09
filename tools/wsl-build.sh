#!/bin/sh
# Build the driver in WSL from the Windows working tree, without committing first.
#
# usage (Git Bash on Windows): tools/wsl-build.sh <label> [--pkg]
#   Brings the WSL clone (/root/mali-g2-project in Ubuntu-26.04) to the same commit as this tree,
#   applies `git diff HEAD -- driver` on top, runs driver/build.sh, and copies the stripped
#   libvulkan_panfrost.so to tools/work/builds/<label>/. With --pkg it also packages a ZIP
#   (the label must be new, or the app keeps the old driver) into the same folder.
#   REV=<commit> builds that commit as is, without the working-tree diff.
set -eu
label=${1:?label}
pkg=${2:-}
root=$(cd "$(dirname "$0")/.." && pwd)
out="$root/tools/work/builds/$label"
mkdir -p "$out"
if [ -n "${REV:-}" ]; then
   head=$(git -C "$root" rev-parse "$REV")
   : > "$out/driver.patch"
else
   head=$(git -C "$root" rev-parse HEAD)
   git -C "$root" diff HEAD --binary -- driver > "$out/driver.patch"
fi
wout=$(wsl -d Ubuntu-26.04 -u root -- wslpath -a "$(cygpath -m "$out")" | tr -d '\r')
cat > "$out/inner.sh" <<EOF
set -e
export PATH=/usr/lib/llvm-17/bin:/usr/local/sbin:/usr/local/bin:/usr/sbin:/usr/bin:/sbin:/bin
cd /root/mali-g2-project
git cat-file -e $head 2>/dev/null || git fetch -q origin
git checkout -q -- driver tools
git clean -fdq driver/src
git checkout -q --detach $head
if [ -s '$wout/driver.patch' ]; then git apply '$wout/driver.patch'; fi
cd driver
./build.sh /opt/android-ndk-r29 > '$wout/build.log' 2>&1 || { tail -40 '$wout/build.log'; exit 1; }
cp build-android/libvulkan_panfrost.so '$wout/libvulkan_panfrost.so'
if [ '$pkg' = --pkg ]; then
   python3 android/package.py build-android/libvulkan_panfrost.so '$wout' '$label'
fi
EOF
MSYS_NO_PATHCONV=1 wsl -d Ubuntu-26.04 -u root -- bash "$wout/inner.sh"
ls -la "$out"

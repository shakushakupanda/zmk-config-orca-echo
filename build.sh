#!/usr/bin/env bash
# Orca echo（右手）用ファームをビルドする。GitHub Actions と手元の Linux の両方で使う。
#   ./build.sh            -> out/orca_echo_right.bin
#   WORK=/path ./build.sh -> 取得したソースの置き場所を変える
set -euo pipefail

ZMK_URL=https://github.com/Keychron/zmk
ZMK_REV=7f8d16732a3782e237915bff30a1f67de09268b7 # branch rtl8762g

here=$(cd "$(dirname "$0")" && pwd)
work=${WORK:-$here/.work}
app=$work/zmk/app
shield=$app/boards/shields/orca_echo_right

for tool in west cmake ninja dtc gperf arm-none-eabi-gcc; do
    command -v "$tool" >/dev/null || { echo "$tool が見つかりません。README の「手元でビルドする」を見てください。" >&2; exit 1; }
done

# 毎回、固定した版のソースに差分を当て直す
if [ ! -d "$work/zmk/.git" ]; then
    git init -q "$work/zmk"
    git -C "$work/zmk" remote add origin "$ZMK_URL"
fi
if ! git -C "$work/zmk" cat-file -e "$ZMK_REV^{commit}" 2>/dev/null; then
    git -C "$work/zmk" fetch -q --depth 1 origin "$ZMK_REV"
fi
git -C "$work/zmk" checkout -q --force --detach "$ZMK_REV"
git -C "$work/zmk" clean -qfd app
git -C "$work/zmk" apply "$here/firmware/keychron-zmk.patch"
cp -R "$here/firmware/app/." "$app/"
cp "$here/config/orca_echo_right.keymap" "$here/config/orca_echo_right.conf" "$shield/"

cd "$work/zmk"
[ -d .west ] || west init -l app
west update --narrow -o=--depth=1

export ZEPHYR_TOOLCHAIN_VARIANT=gnuarmemb
export GNUARMEMB_TOOLCHAIN_PATH=${GNUARMEMB_TOOLCHAIN_PATH:-$(dirname "$(dirname "$(command -v arm-none-eabi-gcc)")")}
unset ZEPHYR_SDK_INSTALL_DIR
export ZEPHYR_BASE=$work/zmk/zephyr
cd "$app"
west build -b keychron -p always -- -DSHIELD=orca_echo_right

mkdir -p "$here/out"
cp build/zephyr/zmk.bin "$here/out/orca_echo_right.bin"
python3 "$here/tools/orca_flash.py" check "$here/out/orca_echo_right.bin"

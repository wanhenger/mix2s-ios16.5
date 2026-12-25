#!/bin/bash
set -euo pipefail
export THEOS="$1"
output="$2"
src="$output/userland-source"
source xnu-env.sh
flags=(-arch arm64 -isysroot "$THEOS/sdks/iPhoneOS16.5.sdk" -O1 -Wall -Wextra -Werror)
xnu-clang "${flags[@]}" -fobjc-arc -fblocks -framework Foundation -framework CoreGraphics -framework UIKit \
    -dynamiclib -install_name /polaris/cellular.dylib -o "$output/cellular.dylib" "$src/mobile-settings.m"
xnu-clang "${flags[@]}" -fobjc-arc -framework Foundation -o "$output/mobile-netd" \
    "$src/mobile-netd.c" "$src/mobile-dhcp.m"
ldid -S "$output/mobile-netd"
ldid -S "$output/cellular.dylib"

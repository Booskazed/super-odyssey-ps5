#!/usr/bin/env bash
# zstd as a static archive for the PS5 title (build-odyssey.sh: .deps/ps5/zstd/{include,lib}), from the pinned release
# source with the pinned SDK. Prints the prefix.
# SPDX-License-Identifier: GPL-3.0-or-later
set -euo pipefail
root=$(cd -- "$(dirname -- "${BASH_SOURCE[0]}")/../.." && pwd)
sdk=$(bash "$root/ps5/tools/setup-deps.sh")
export PS5_PAYLOAD_SDK="$sdk"
prefix="$root/.deps/ps5/zstd"
work="$root/build/ps5/zstd"
url=https://github.com/facebook/zstd/releases/download/v1.5.7/zstd-1.5.7.tar.gz
sha=eb33e51f49a15e023950cd7825ca74a4a2b43db8354825ac24fc1b7ee09e6fa3
if [[ -f $prefix/lib/libzstd.a ]]; then printf '%s\n' "$prefix"; exit 0; fi
rm -rf -- "$work"
mkdir -p "$work/src" "$work/obj" "$prefix/include" "$prefix/lib"
curl -fL --retry 3 -o "$work/zstd.tar.gz" "$url" >&2
printf '%s  %s\n' "$sha" "$work/zstd.tar.gz" | sha256sum --check --strict >&2
tar -xzf "$work/zstd.tar.gz" -C "$work/src" --strip-components=1
# (no assembly: the portable decoder; one thread, as the runtime uses it)
for f in "$work"/src/lib/{common,compress,decompress,dictBuilder}/*.c; do
    o=${f#"$work/src/lib/"}
    sh "$root/ps5/tooling/prospero-clang18" -O3 -march=x86-64-v3 -ffunction-sections -fdata-sections \
        -DZSTD_DISABLE_ASM=1 -DZSTD_LEGACY_SUPPORT=0 -DXXH_NAMESPACE=ZSTD_ -I"$work/src/lib" -I"$work/src/lib/common" \
        -c "$f" -o "$work/obj/${o//\//_}.o"
done
"$sdk/bin/llvm-ar" rcs "$prefix/lib/libzstd.a" "$work"/obj/*.o
cp "$work"/src/lib/{zstd,zdict,zstd_errors}.h "$prefix/include/"
printf '%s\n' "$prefix"

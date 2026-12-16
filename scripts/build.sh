#!/usr/bin/env bash
set -euo pipefail
project_dir=$(cd -- "$(dirname -- "${BASH_SOURCE[0]}")/.." && pwd)
cd "$project_dir"
preset=${1:-host}
case "$preset" in
    host) ;;
    frame-arm64|frame-arm64-release)
        if [[ -z ${FRAMEKEYBOARD_SYSROOT:-} || ! -d $FRAMEKEYBOARD_SYSROOT/usr/include ]]; then
            echo 'Set FRAMEKEYBOARD_SYSROOT to your Frame sysroot. See docs/building.md.' >&2
            exit 1
        fi
        ;;
    *) echo 'Usage: scripts/build.sh [host|frame-arm64|frame-arm64-release]' >&2; exit 2 ;;
esac
configure=()
if [[ $preset == frame-arm64-release ]]; then
    # Resolve once for this release build. Reconfigures and the installer
    # reuse the same verified pair, even if GitHub publishes another tag.
    : "${FRAMEKEYBOARD_WHISPER_HOST:?set FRAMEKEYBOARD_WHISPER_HOST for native model validation (docs/building.md)}"
    models="$project_dir/build/$preset/model-release"
    python3 -I tools/chinese_release.py "$models"
    configure+=("-DFRAMEKEYBOARD_MODEL_RELEASE_DIR:PATH=$models")
    # A valid hash does not guarantee that the current decoder supports the
    # settings, tensor layout or vocabulary. Leave the developer build alone.
    check="$project_dir/build/model-check-host"
    cmake --preset host -B "$check" -DFRAMEKEYBOARD_VR=OFF -DBUILD_TESTING=ON "${configure[@]}"
    cmake --build "$check" --target chinese-search-tests
    "$check/chinese-search-tests" --check-release \
        "$check/engines/chinese/zh-cn-15m.v1.q8_0" "$check/engines/chinese/zh-tw-15m.v1.q8_0"
fi
cmake --preset "$preset" "${configure[@]}"
cmake --build --preset "$preset"
file "build/$preset/framekeyboard"
if [[ "$preset" == frame-arm64* ]]; then
    readelf -h "build/$preset/framekeyboard" | grep -q 'Machine:.*AArch64' || {
        echo 'Expected an AArch64 deployment artifact.' >&2; exit 1;
    }
fi

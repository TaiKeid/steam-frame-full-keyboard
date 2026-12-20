#!/usr/bin/env bash
# Run on the development host. Keep speech.cpp's ggml separate from Whisper's.
# Usage: tools/build-cohere.sh host|frame-arm64 PREFIX [archive-cache]
set -euo pipefail
project=$(cd -- "$(dirname -- "${BASH_SOURCE[0]}")/.." && pwd)
prefix=$(realpath -m "${2:?specify an installation prefix}")
cache=${3:-"$prefix.cache"}
args=()
case "${1:?specify host or frame-arm64}" in
    host) ;;
    frame-arm64)
        args+=(-DCMAKE_TOOLCHAIN_FILE="$project/cmake/steam-frame-aarch64.cmake"
               -DCMAKE_SHARED_LINKER_FLAGS=-fuse-ld=lld
               -DGGML_CPU_ARM_ARCH=armv8.6-a+dotprod+fp16+i8mm)
        ;;
    *) echo "Expected host or frame-arm64" >&2; exit 1 ;;
esac

mkdir -p "$cache" "$prefix/lib" "$prefix/include"
source_dir=$(mktemp -d)
trap 'rm -rf -- "$source_dir"' EXIT
unpack() {
    local repo=$1 revision=$2 digest=$3 dest=$4 archive="$cache/$1-$2.tar.gz"
    if [[ ! -f $archive ]]; then
        curl --fail --location --proto '=https' --retry 2 \
            "https://codeload.github.com/nyosegawa/$repo/tar.gz/$revision" -o "$archive.part"
        mv "$archive.part" "$archive"
    fi
    echo "$digest  $archive" | sha256sum --check
    mkdir -p "$dest"
    tar -xzf "$archive" --strip-components=1 -C "$dest"
}
unpack speech.cpp cada7450294d428390737296067faa742cb79d5f \
    45afef54b4783da6f080a0701d2bb41d511483bc37bcf3c12b77847be53ece5f "$source_dir"
unpack ggml 2e0321200c448d94b3528ff69e432125967a8430 \
    a3f6c98374cc0a2ccb006998fb07e1ad905d955f860c7355d897c43fc0e1ee14 "$source_dir/ggml"
# Upstream selects all families for native builds. Compile only the Cohere
# registry entry, avoiding unrelated speech synthesis and recognition engines.
sed -i 's/^set(SPEECH_ALL_FAMILIES .*/set(SPEECH_ALL_FAMILIES cohere-transcribe)/' "$source_dir/CMakeLists.txt"
maps="-ffile-prefix-map=$source_dir=speech.cpp"
cmake -G Ninja -S "$source_dir" -B "$source_dir/build" "${args[@]}" \
    -DCMAKE_BUILD_TYPE=Release -DCMAKE_C_FLAGS="$maps" -DCMAKE_CXX_FLAGS="$maps" \
    -DGGML_NATIVE=OFF -DGGML_OPENMP=OFF -DGGML_BLAS=OFF -DGGML_VULKAN=OFF \
    -DGGML_CPU_KLEIDIAI=OFF -DBUILD_SHARED_LIBS=OFF -DGGML_CCACHE=OFF
cmake --build "$source_dir/build" --target speech-static
install -m644 "$source_dir/include/speech.h" "$prefix/include/"
install -m644 "$source_dir/build/"{lib*.a,ggml/src/lib*.a} "$prefix/lib/"

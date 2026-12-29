#!/usr/bin/env bash
# Local PC prototype. Nothing is installed in the Steam or login session.
set -euo pipefail
cd "$(dirname "$(readlink -f "${BASH_SOURCE[0]}")")/.."
build=build/pc-linux
out=out/pc-linux
mkdir -p "$out"
dict=${FRAMEKEYBOARD_DICTIONARY_ROOT:-out/simulator/FullKeyboardSimulator.AppDir}
anthy=${FRAMEKEYBOARD_ANTHY_ROOT:-$dict}
ibus=${FRAMEKEYBOARD_IBUS_ROOT:-$dict}
tables=${FRAMEKEYBOARD_IBUS_TABLE_ROOT:-$dict}
for kind in anthy ibus ibus-table-chinese; do
    case $kind in
        anthy) root=$anthy ;;
        ibus) root=$ibus ;;
        ibus-table-chinese) root=$tables ;;
    esac
    bash scripts/simulator-appimage/verify-inputs.sh "$kind" "$root"
done

# Accept explicit host engine prefixes, otherwise keep any previously
# configured PC build paths. The ARM64 presets and sysroot are never used.
options=()
for pair in EXECUTORCH_DIR:EXECUTORCH_HOST WHISPER_DIR:WHISPER_HOST COHERE_DIR:COHERE_HOST \
            MOZC_SERVER:MOZC_HOST MODEL_PACK_DIR:MODEL_PACK_DIR; do
    env_key="FRAMEKEYBOARD_${pair#*:}"
    if [[ -n ${!env_key:-} ]]; then
        options+=("-DFRAMEKEYBOARD_${pair%:*}=${!env_key}")
    fi
done
cmake -S . -B "$build" -G Ninja -DCMAKE_BUILD_TYPE=Release -DFRAMEKEYBOARD_PC_LINUX=ON \
    -DFRAMEKEYBOARD_DEBUG_MODE=OFF -DFRAMEKEYBOARD_VERIFY_EXECUTORCH=ON "${options[@]}"
cmake --build "$build" --target framekeyboard-pc pc-desktop-tests --parallel "${FRAMEKEYBOARD_JOBS:-4}"
ctest --test-dir "$build" --output-on-failure -R '^pc-desktop$'
stage=$(mktemp -d "$out/.stage-XXXXXXXX")
cmake --install "$build" --strip --prefix "$PWD/$stage"
test -x "$stage/FullKeyboard"
test "$stage/FullKeyboard" -ef "$stage/bin/framekeyboard-pc"
test "$(find -L "$stage" -maxdepth 1 -type f -executable | wc -l)" -eq 1
for engine in framekeyboard-hangul.so framekeyboard-models.so framekeyboard-swipe.so framekeyboard-mozc \
              framekeyboard-whisper framekeyboard-cohere; do
    if [[ ! -f $stage/lib/framekeyboard/$engine ]]; then
        echo "Missing $engine. Configure the PC build with the host engine prefixes." >&2
        exit 1
    fi
done
cp -L "$anthy"/usr/lib/{libanthy.so.0,libanthydic.so.0} "$ibus/usr/lib/libibus-1.0.so.5" "$stage/lib/"
install -Dm644 "$anthy/usr/share/anthy/anthy.dic" "$stage/share/anthy/anthy.dic"
install -Dm644 "$ibus/usr/share/ibus/dicts/emoji-ja.dict" "$stage/share/ibus/dicts/emoji-ja.dict"
mkdir -p "$stage/share/ibus-table/tables" "$stage/third_party/system"
cp "$tables"/usr/share/ibus-table/tables/{cangjie5,quick5}.db "$stage/share/ibus-table/tables/"
cp -r third_party/{anthy,ibus,ibus-table-chinese} "$stage/third_party/"

# Bundle the dependency closure of the executables, modules and dynamically
# loaded language libraries. Graphics drivers and system IPC libraries must
# remain compatible with the host session.
licenses="$stage/third_party/system"
# The SDL2 compatibility library opens SDL3 by name, outside the ELF
# dependency list. Include that library and its dependencies too.
extra=()
if grep -aq 'libSDL3\.so\.0' "$(pkg-config --variable=libdir sdl2)/libSDL2-2.0.so.0"; then
    extra+=("$(pkg-config --variable=libdir sdl3)/libSDL3.so.0")
fi
for file in "$stage"/bin/* "$stage"/lib/lib{anthy,anthydic,ibus}*.so* "$stage"/lib/framekeyboard/framekeyboard-* "${extra[@]}"; do
    deps=$(LD_LIBRARY_PATH="$PWD/$stage/lib" ldd "$file")
    if [[ $file == */libSDL3.so.0 ]]; then
        deps+=$'\n'"libSDL3.so.0 => $file"
    fi
    if grep -q 'not found' <<<"$deps"; then
        echo "$deps" >&2
        exit 1
    fi
    while read -r name arrow path _; do
        [[ $arrow == '=>' && $path == /usr/lib/* && ! -e $stage/lib/$name ]] || continue
        case "$name" in
            ld-linux*|libc.so*|libm.so*|libmvec.so*|libdl.so*|librt.so*|libpthread.so*|libresolv.so*|libutil.so*|libstdc++.so*|libgcc_s.so*) continue ;;
            libGL*|libEGL*|libOpenGL*|libgbm*|libdrm*|libvulkan*|libwayland-*|libX*|libxcb*|libdecor*) continue ;;
            libasound*|libpulse*|libpipewire*|libdbus-*|libsystemd*|libudev*) continue ;;
        esac
        cp -L "$path" "$stage/lib/$name"
        package=$(pacman -Qqo "$path")
        echo "$name $(pacman -Q "$package")" >> "$licenses/BUNDLED.txt"
        if [[ -d /usr/share/licenses/$package && ! -e $licenses/$package ]]; then
            cp -rL "/usr/share/licenses/$package" "$licenses/"
        fi
        for id in $(LC_ALL=C pacman -Qi "$package" | awk -F' : ' '/^Licenses/ {print $2}'); do
            if [[ -f /usr/share/licenses/spdx/$id.txt ]]; then
                cp "/usr/share/licenses/spdx/$id.txt" "$licenses/"
            fi
        done
    done <<< "$deps"
done
# Check from outside the tree, with a disposable user profile.
# The keyboard-only portal and the tray use the host's libsystemd.
test -x "$stage/bin/framekeyboard-pc"
for engine in framekeyboard-whisper framekeyboard-cohere; do
    deps=$(env -u LD_LIBRARY_PATH ldd "$stage/lib/framekeyboard/$engine")
    if grep -q 'not found' <<<"$deps"; then
        echo "$deps" >&2
        exit 1
    fi
    while read -r name arrow path _; do
        [[ $arrow == '=>' && -f $stage/lib/$name ]] || continue
        if [[ ! $path -ef $stage/lib/$name ]]; then
            echo "$engine resolves $name outside the bundle" >&2
            exit 1
        fi
    done <<< "$deps"
done
scratch=$(mktemp -d "$PWD/$build/verify-XXXXXXXX")
launcher="$PWD/$stage/FullKeyboard"
(cd "$scratch" && HOME="$scratch" XDG_CONFIG_HOME="$scratch/config" XDG_CACHE_HOME="$scratch/cache" "$launcher" --check)
if [[ -e $out/FullKeyboard ]]; then
    [[ -f $out/FullKeyboard/FullKeyboard.vrmanifest && ! -L $out/FullKeyboard ]]
    mv "$out/FullKeyboard" "$build/previous-${stage##*.stage-}"
fi
mv "$stage" "$out/FullKeyboard"
echo "Launch $PWD/$out/FullKeyboard/FullKeyboard before or after starting SteamVR."

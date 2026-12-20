#!/usr/bin/env bash
# Build the separate Tizen 4/5 .NET host TPK without modifying the hybrid host.
set -euo pipefail

if [[ $# != 2 ]]; then
    echo "Usage: $0 <legacy-libmlengine.so> <output-directory>" >&2
    exit 2
fi

repo="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)"
engine="$(realpath "$1")"
mkdir -p "$2"
output="$(realpath "$2")"
if [[ ! -s "$engine" ]]; then
    echo "Engine library is missing or empty: $engine" >&2
    exit 2
fi

case "${BUILD_VARIANT:-release}" in
    release) configuration=Release ;;
    debug) configuration=Debug ;;
    *) echo "BUILD_VARIANT must be release or debug" >&2; exit 2 ;;
esac

# A staging directory isolates old SDK restore and package files from modern.
stage="$(mktemp -d "$output/legacy-host.XXXXXX")"
mkdir -p "$stage/lib" "$stage/shared/res"
cp "$repo/wmp/legacy-host/MoonlightHost.csproj" \
   "$repo/wmp/legacy-host/tizen-manifest.xml" "$stage/"
cp "$repo/res/icon.png" "$stage/shared/res/icon.png"
cp "$engine" "$stage/lib/libmlengine.so"

dotnet build "$stage/MoonlightHost.csproj" -c "$configuration" --nologo \
    -p:HostSourceDir="$repo/wmp/dotnet-host" \
    -p:TizenManifestFile="$stage/tizen-manifest.xml"

mapfile -t packages < <(find "$stage/bin/$configuration" -type f -name '*.tpk')
if [[ "${#packages[@]}" != 1 ]]; then
    echo "Expected one legacy host TPK, found ${#packages[@]} under $stage" >&2
    exit 1
fi

package="${packages[0]}"
filename="$(basename "$package")"
if [[ -n "${TIZEN_SIGN_PROFILE:-}" ]]; then
    mkdir -p "$stage/signed"
    tizen package -t tpk -s "$TIZEN_SIGN_PROFILE" -o "$stage/signed" -- "$package"
    package="$stage/signed/$filename"
fi

tpk="$output/$filename"
unzip -tq "$package"
contents="$(unzip -Z1 "$package")"
for required in tizen-manifest.xml bin/MoonlightHost.dll \
                bin/res/lib/libmlengine.so shared/res/icon.png; do
    if ! grep -Fxq "$required" <<< "$contents"; then
        echo "Legacy host TPK is missing $required" >&2
        exit 1
    fi
done
cp "$package" "$tpk"
echo "Legacy host TPK: $tpk"

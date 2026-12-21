#!/usr/bin/env bash
# Build the Tizen 4/5 .NET host TPK used by the unified hybrid WGT.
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
mkdir -p "$stage/shared/res"
cp "$repo/wmp/legacy-host/MoonlightHost.csproj" "$stage/MoonlightHostLegacy.csproj"
cp "$repo/wmp/legacy-host/tizen-manifest.xml" "$stage/"
cp "$repo/res/icon.png" "$stage/shared/res/WmpLegacy.png"

# Match the manifest's package version to the Web payload for every release.
python3 - "$stage/tizen-manifest.xml" "$repo/res/config.xml" <<'PYVERSION'
import sys
import xml.etree.ElementTree as ET

manifest_path, web_config = sys.argv[1:]
ET.register_namespace("", "http://tizen.org/ns/packages")
manifest = ET.parse(manifest_path)
version = ET.parse(web_config).getroot().get("version")
if not version:
    raise SystemExit("Moonlight config.xml has no package version")
manifest.getroot().set("version", version)
manifest.write(manifest_path, encoding="UTF-8", xml_declaration=True)
PYVERSION

dotnet build "$stage/MoonlightHostLegacy.csproj" -c "$configuration" --nologo \
    -p:HostSourceDir="$repo/wmp/dotnet-host" \
    -p:LegacyEnginePath="$engine" \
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
for required in tizen-manifest.xml bin/MoonlightHostLegacy.dll \
                MoonlightHostLegacy.deps.json bin/res/lib/libmlengine_legacy.so shared/res/WmpLegacy.png; do
    if ! grep -Fxq "$required" <<< "$contents"; then
        echo "Legacy host TPK is missing $required" >&2
        exit 1
    fi
done
# The SDK automatically includes files under the project's lib/ directory.
# The external engine must be copied only to the linked output path.
if grep -Fxq 'lib/libmlengine_legacy.so' <<< "$contents"; then
    echo "Legacy host TPK contains a second engine copy" >&2
    exit 1
fi
cp "$package" "$tpk"
echo "Legacy host TPK: $tpk"

set -euo pipefail
cc -O2 -Wall -Wextra -I/usr/include/libxml2 /workspace/scripts/xml-c14n.c -o "$RUNNER_TEMP/xml-c14n" -lxml2
verify_tizen_api5_restore() {
  local project_root="$1"
  local project_label="$2"
  local assets="$project_root/obj/project.assets.json"
  test -s "$assets" || { echo "::error::$project_label NuGet restore assets are missing: $assets"; return 1; }
  grep -Fq '"Tizen.NET/6.0.0.14995":' "$assets" || {
    echo "::error::$project_label did not restore Tizen.NET 6.0.0.14995."
    return 1
  }
  grep -Fq '"Tizen.NET.API5/5.0.0.14638":' "$assets" || {
    echo "::error::$project_label did not restore Tizen.NET.API5 5.0.0.14638."
    return 1
  }
  if grep -Eq '"Tizen.NET.API(4|6|8|9)/' "$assets"; then
    echo "::error::$project_label restored an unexpected Tizen API reference package."
    return 1
  fi
  echo "$project_label: verified Tizen.NET 6.0.0.14995 with Tizen.NET.API5 5.0.0.14638."
}

build_unsigned_tpk() {
  local project="$1" project_file="$2" label="$3"
  local output_dir="$project/bin/$DOTNET_BUILD_CONFIGURATION/tizen50"
  local package_root="$output_dir/tpkroot"
  local output="$output_dir/$label-unsigned.tpk"

  # Tizen.NET.Sdk normally runs _TizenTpkSign after Build. The project-level
  # TizenCreateTpkOnBuild=false prevents that automatic path. Invoke only the
  # SDK's package-staging target here, then archive its tpkroot without signing.
  rm -rf "$package_root" "$output"
  run_tz "stage-unsigned-tpk-$label" dotnet msbuild "$project/$project_file" \
    -t:_TizenPrepareTpkPackage \
    -p:TizenCreateTpkOnBuild=true \
    -p:Configuration="$DOTNET_BUILD_CONFIGURATION"
  test -d "$package_root"
  test -s "$package_root/tizen-manifest.xml"
  (cd "$package_root" && zip -qr -X "$output" .)
  test -s "$output"
  unzip -tq "$output"
  unzip -Z1 "$output" | grep -Fxq 'tizen-manifest.xml'
  if unzip -Z1 "$output" | grep -Eq '(^|/)(author-signature|signature1|signature2)[.]xml$'; then
    echo "::error::Unsigned $label TPK unexpectedly contains Tizen signature files."
    exit 1
  fi
  echo "Unsigned $label service TPK: $output"
}

capture_tizen_diagnostics() {
  local destination="$RUNNER_TEMP/tizen-diagnostics.log"
  {
    echo "===== TIZEN FAILURE CONTEXT ====="
    id
    printf 'HOME=%s\n' "$HOME"
    command -v tizen || true
    tizen --version 2>&1 || true
    for path in /home/tizen /home/tizen/tizen-studio /home/tizen/tizen-studio-data /root/.tizen /root/.metadata; do
      if [[ -e "$path" ]]; then stat -c '%A %U:%G %n' "$path"; fi
    done
    echo "===== RECENT TIZEN INTERNAL LOGS (passwords redacted) ====="
    find /home/tizen/.metadata /home/tizen/tizen-studio-data /home/tizen/tizen-studio /root/.tizen /root/.metadata /tmp \
      -type f \( -name '*.log' -o -name '*.trace' \) -mmin -20 -size -5M -print0 2>/dev/null |
      while IFS= read -r -d '' log; do
        echo "--- $log (last 200 lines) ---"
        tail -n 200 "$log"
      done
  } 2>&1 | tee "$destination"
}

run_tz() {
  local label="$1"
  shift
  local log="$RUNNER_TEMP/tz-${label//[^A-Za-z0-9_-]/_}.log"
  echo "::group::Tizen Core: $label"
  set +e
  "$@" 2>&1 | tee "$log"
  local statuses=("${PIPESTATUS[@]}")
  local command_status="${statuses[0]}"
  set -e
  echo "::endgroup::"
  if (( command_status != 0 )); then
    capture_tizen_diagnostics
    echo "::error::Tizen Core command failed in step '$label' with exit code $command_status."
    return "$command_status"
  fi
}

TIZEN_CORE_CLI="/home/tizen/tizen-studio/tools/tizen-core/tz"
DOTNET_BUILD_CONFIGURATION="${DOTNET_BUILD_CONFIGURATION:-Release}"
BASE_WGT_NAME="${BASE_WGT_NAME:-MoonlightWeb-base.wgt}"
case "$DOTNET_BUILD_CONFIGURATION" in
  Debug|Release) ;;
  *) echo "::error::Unsupported .NET build configuration: $DOTNET_BUILD_CONFIGURATION"; exit 1 ;;
esac
# The hybrid package and its service dependencies are deliberately unsigned.
# Tizen.NET.Sdk automatic TPK signing is disabled in each service project;
# the package roots are assembled into unsigned TPK containers below.



workspace="$RUNNER_TEMP/tz-production-workspace"
web_project="$workspace/MoonlightWeb"
service_project="$workspace/AmbilightService/AmbilightService"
wmp_service_project="$workspace/WmpService/WmpService"
diagnostics_service_project="$workspace/TvAudioDiagnostics/TvAudioDiagnostics"
mkdir -p "$workspace"
        
package_base_web() {
  local source="$1" name="$2" base_wgt="$3"
  local web="$workspace/$name"
  local base_project="$RUNNER_TEMP/$name-base-project"
  run_tz "create-web-project-$name" "$TIZEN_CORE_CLI" new -t Basic_Empty -n "$name" -T web -p tv-samsung-10.0 -w "$workspace"
  test -d "$web"
  cp -a "$source/." "$web/"
  # Keep the Tizen Core project metadata in the workspace because
  # later tz build commands still need it. Package a clean copy as
  # the base WGT, without the unused Basic_Empty template files.
  run_tz "set-web-build-type-$name" "$TIZEN_CORE_CLI" set -b Release -w "$web"
  grep -Fqx "build_type: Release" "$web/tizen_web_project.yaml"
  rm -rf "$base_project"
  mkdir -p "$base_project"
  cp -a "$web/." "$base_project/"
  rm -f "$base_project/tizen_web_project.yaml" "$base_project/css/style.css" "$base_project/main.js"
  rmdir "$base_project/css" 2>/dev/null || true
  # The base Web package is only an input to Tizen Core's hybrid packer.
  # Create it as an unsigned ZIP; no WGT in this pipeline needs Tizen signatures.
  (cd "$base_project" && zip -qr -X "$base_wgt" . -x '.*')
  test -s "$base_wgt"
  unzip -tq "$base_wgt"
  if unzip -Z1 "$base_wgt" | grep -Fxq 'tizen_web_project.yaml' ||
     unzip -Z1 "$base_wgt" | grep -Fxq 'css/style.css' ||
     unzip -Z1 "$base_wgt" | grep -Fxq 'main.js'; then
    echo "::error::Unused Basic_Empty template files remain in base WGT $name."
    exit 1
  fi
}
        
package_base_web "$RUNNER_TEMP/web" MoonlightWeb "$RUNNER_TEMP/$BASE_WGT_NAME"
        
run_tz "create-dotnet-service" "$TIZEN_CORE_CLI" new -t TizenServiceApp -n AmbilightService -T dotnet -p tv-samsung-6.0 -w "$workspace"
test -d "$service_project"
rm -f "$service_project/AmbilightService_App.cs"
cp ambilight-service/Program.cs ambilight-service/VideoPlaneCapture.cs \
   ambilight-service/VideoPlanePreload.cs ambilight-service/VideoPlaneHdr.cs \
   ambilight-service/VideoPlaneHdrSelfTest.cs ambilight-service/WledOutput.cs \
   ambilight-service/PpiCapture.cs ambilight-service/PpiSampler.cs \
   "$service_project/"
mkdir -p "$service_project/res"
base64 --decode ambilight-service/res/libtzcapturec.so.b64 > "$service_project/res/libtzcapturec.so"
printf '%s  %s\n' 'f064b7f6eaa3affbc229433179889228cd205fb53226cbf104f8012c3e5f8ca0' 'libtzcapturec.so' |
  (cd "$service_project/res" && sha256sum -c -)
cp ambilight-service/tizen-manifest.xml "$service_project/tizen-manifest.xml"
cp ambilight-service/TizenAmbilight.csproj "$service_project/AmbilightService.csproj"
cat > "$service_project/tizen_dotnet_project.yaml" <<YAML
csproj_file: AmbilightService.csproj
profile: tv-samsung
api_version: "5.0"
build_type: $DOTNET_BUILD_CONFIGURATION
files:
  - AmbilightService.csproj
  - Program.cs
  - VideoPlaneCapture.cs
  - VideoPlanePreload.cs
  - VideoPlaneHdr.cs
  - VideoPlaneHdrSelfTest.cs
  - WledOutput.cs
  - PpiCapture.cs
  - PpiSampler.cs
  - res/libtzcapturec.so
  - tizen-manifest.xml
  - shared/res/AmbilightService.png
deps: []
YAML
        
# Create WMP as a first-class Tizen Core .NET service project.
# Its managed sources, manifest and native engine payload are built and
# packaged by Tizen Core as a dependency of the main Web project.
run_tz "create-wmp-dotnet-service" "$TIZEN_CORE_CLI" new -t TizenServiceApp -n WmpService -T dotnet -p tv-samsung-6.0 -w "$workspace"
# Resolve the project root from Tizen Core metadata; do not assume the
# template's directory nesting.
mapfile -t wmp_project_metadata < <(find "$workspace/WmpService" -type f -name tizen_dotnet_project.yaml -print)
if (( ${#wmp_project_metadata[@]} != 1 )); then
  echo "::error::Expected exactly one WMP Tizen Core project metadata file; found ${#wmp_project_metadata[@]}."
  printf '%s\\n' "${wmp_project_metadata[@]}"
  exit 1
fi
wmp_service_project="$(dirname "${wmp_project_metadata[0]}")"
test -f "$wmp_service_project/tizen-manifest.xml"
rm -f "$wmp_service_project/WmpService_App.cs"
# Keep this source list in sync with compile-tizen-host.yml.
cp wmp/dotnet-host/Program.cs \
   wmp/dotnet-host/EngineApi.cs \
   wmp/dotnet-host/HostLog.cs \
   wmp/dotnet-host/HostProtocol.cs \
   wmp/dotnet-host/SurroundUpmixFailureCoordinator.cs \
   wmp/dotnet-host/SurroundUpmixPendingRequestDispatcher.cs \
   wmp/dotnet-host/TvAudioNativeDiagnostics.cs \
   tv-audio-diagnostics/TvAudioDiagnosticsNative.cs \
   wmp/dotnet-host/ManualLoader.cs \
   wmp/dotnet-host/WmpSupervisor.cs \
   "$wmp_service_project/"
# Keep the project filename generated by Tizen Core. The assembly name remains
# MoonlightHost, so the service manifest continues to launch MoonlightHost.dll.
cp wmp/dotnet-host/MoonlightHost.csproj "$wmp_service_project/WmpService.csproj"
rm -f "$wmp_service_project/MoonlightHost.csproj"
# The Tizen Core project has its own generated icon; discard the upstream relative icon reference.
sed -i '/<None Include="..\/..\/res\/icon.png"/d' "$wmp_service_project/WmpService.csproj"
cp wmp/dotnet-host/tizen-manifest.xml "$wmp_service_project/tizen-manifest.xml"
# Tizen Core does not generate the WMP icon in this workspace; stage the app icon explicitly.
mkdir -p "$wmp_service_project/shared/res"
cp res/icon.png "$wmp_service_project/shared/res/WmpService.png"
test -s "$wmp_service_project/shared/res/WmpService.png"

# Build the diagnostics bridge as a separate Tizen service application.
run_tz "create-tv-audio-diagnostics-service" "$TIZEN_CORE_CLI" new -t TizenServiceApp -n TvAudioDiagnostics -T dotnet -p tv-samsung-6.0 -w "$workspace"
mapfile -t diagnostics_project_metadata < <(find "$workspace/TvAudioDiagnostics" -type f -name tizen_dotnet_project.yaml -print)
if (( ${#diagnostics_project_metadata[@]} != 1 )); then
  echo "::error::Expected exactly one TV diagnostics Tizen Core project metadata file; found ${#diagnostics_project_metadata[@]}."
  printf '%s\\n' "${diagnostics_project_metadata[@]}"
  exit 1
fi
diagnostics_service_project="$(dirname "${diagnostics_project_metadata[0]}")"
test -f "$diagnostics_service_project/tizen-manifest.xml"
rm -f "$diagnostics_service_project/TvAudioDiagnostics_App.cs"
cp tv-audio-diagnostics/service/Program.cs tv-audio-diagnostics/TvAudioDiagnosticsNative.cs "$diagnostics_service_project/"
cp tv-audio-diagnostics/service/TvAudioDiagnostics.csproj "$diagnostics_service_project/TvAudioDiagnostics.csproj"
cp tv-audio-diagnostics/service/tizen-manifest.xml "$diagnostics_service_project/tizen-manifest.xml"
mkdir -p "$diagnostics_service_project/res/lib" "$diagnostics_service_project/shared/res"
cp res/icon.png "$diagnostics_service_project/shared/res/TvAudioDiagnostics.png"

# Stage the local-test media exactly once in the hybrid package's shared
# resource directory. The web app and WMP service read this same package-level
# shared/res tree through their respective Tizen APIs.
local_test_assets=(
  LFE-SBR-video.h264
  LFE-SBR-audio.eac3
  LFE-SBR-audio.opus
  LFE-SBR-video-index.json
  LFE-SBR-eac3-index.json
  LFE-SBR-opus-index.json
)
mkdir -p "$wmp_service_project/shared/res/local-test"
for asset in "${local_test_assets[@]}"; do
  test -s "res/$asset" || {
    echo "::error::Missing generated local-test asset: res/$asset"
    exit 1
  }
  cp "res/$asset" "$wmp_service_project/shared/res/local-test/$asset"
done
python3 - "$wmp_service_project/tizen-manifest.xml" "$web_project/config.xml" <<'PY'
import sys
import xml.etree.ElementTree as ET

manifest_path, config_path = sys.argv[1:]
ET.register_namespace("", "http://tizen.org/ns/packages")
manifest_tree = ET.parse(manifest_path)
manifest = manifest_tree.getroot()
config = ET.parse(config_path).getroot()
version = config.get("version")
if not version:
    raise SystemExit("Moonlight config.xml has no package version")
if manifest.get("package") != "MoonLightS" or manifest.get("api-version") != "5.0":
    raise SystemExit("WMP .NET package must target Tizen 5.0 / API 5")
manifest.set("version", version)
manifest_tree.write(manifest_path, encoding="UTF-8", xml_declaration=True)
print(f"WMP Tizen Core project manifest version synchronized to {version}.")
PY
python3 - "$diagnostics_service_project/tizen-manifest.xml" "$web_project/config.xml" <<'PY'
import sys
import xml.etree.ElementTree as ET

manifest_path, config_path = sys.argv[1:]
ET.register_namespace("", "http://tizen.org/ns/packages")
tree = ET.parse(manifest_path)
manifest = tree.getroot()
version = ET.parse(config_path).getroot().get("version")
if not version or manifest.get("package") != "MoonLightS" or manifest.get("api-version") != "5.0":
    raise SystemExit("TV diagnostics service manifest package identity/version is invalid")
manifest.set("version", version)
tree.write(manifest_path, encoding="UTF-8", xml_declaration=True)
print(f"TV diagnostics Tizen Core project manifest version synchronized to {version}.")
PY
test -s wmp/dotnet-host/lib/libmlengine_legacy.so
test -s wmp/dotnet-host/lib/libmlengine_tizen10.so
# Native TV_SID call-level diagnostics are compiled into the shared reader
# only for Debug packages. Release keeps the original silent implementation.
if [[ "$DOTNET_BUILD_CONFIGURATION" == "Debug" ]]; then
  DEBUG_DIAGNOSTICS=1 bash tv-audio-diagnostics/native/build.sh
else
  bash tv-audio-diagnostics/native/build.sh
fi
test -s tv-audio-diagnostics/native/libmoonlight_tv_audio_diagnostics.so
mkdir -p "$wmp_service_project/res/lib"
cp wmp/dotnet-host/lib/libmlengine_legacy.so wmp/dotnet-host/lib/libmlengine_tizen10.so tv-audio-diagnostics/native/libmoonlight_tv_audio_diagnostics.so "$wmp_service_project/res/lib/"
cp tv-audio-diagnostics/native/libmoonlight_tv_audio_diagnostics.so "$diagnostics_service_project/res/lib/"
cat > "$wmp_service_project/tizen_dotnet_project.yaml" <<YAML
csproj_file: WmpService.csproj
profile: tv-samsung
api_version: "5.0"
build_type: $DOTNET_BUILD_CONFIGURATION
files:
  - WmpService.csproj
  - Program.cs
  - EngineApi.cs
  - HostLog.cs
  - HostProtocol.cs
  - TvAudioNativeDiagnostics.cs
  - TvAudioDiagnosticsNative.cs
  - SurroundUpmixFailureCoordinator.cs
  - SurroundUpmixPendingRequestDispatcher.cs
  - ManualLoader.cs
  - WmpSupervisor.cs
  - tizen-manifest.xml
  - res/lib/libmlengine_legacy.so
  - res/lib/libmlengine_tizen10.so
  - res/lib/libmoonlight_tv_audio_diagnostics.so
  - shared/res/WmpService.png
  - shared/res/local-test/LFE-SBR-video.h264
  - shared/res/local-test/LFE-SBR-audio.eac3
  - shared/res/local-test/LFE-SBR-audio.opus
  - shared/res/local-test/LFE-SBR-video-index.json
  - shared/res/local-test/LFE-SBR-eac3-index.json
  - shared/res/local-test/LFE-SBR-opus-index.json
deps: []
YAML

cat > "$diagnostics_service_project/tizen_dotnet_project.yaml" <<YAML
csproj_file: TvAudioDiagnostics.csproj
profile: tv-samsung
api_version: "5.0"
build_type: $DOTNET_BUILD_CONFIGURATION
files:
  - TvAudioDiagnostics.csproj
  - Program.cs
  - TvAudioDiagnosticsNative.cs
  - tizen-manifest.xml
  - res/lib/libmoonlight_tv_audio_diagnostics.so
  - shared/res/TvAudioDiagnostics.png
deps: []
YAML

run_tz "build-web-standalone" "$TIZEN_CORE_CLI" build -w "$web_project" -b Release
ambilight_dependency="$(realpath --relative-to="$web_project" "$service_project")"
wmp_dependency="$(realpath --relative-to="$web_project" "$wmp_service_project")"
diagnostics_dependency="$(realpath --relative-to="$web_project" "$diagnostics_service_project")"
test -f "$service_project/tizen_dotnet_project.yaml"
test -f "$wmp_service_project/tizen_dotnet_project.yaml"
test -f "$diagnostics_service_project/tizen_dotnet_project.yaml"
echo "Tizen Core dependencies: $ambilight_dependency,$wmp_dependency,$diagnostics_dependency"

# Capture all generated dependency projects immediately before add-deps.
# This is diagnostic only: it does not modify either project.
echo "::group::Tizen Core dependency project comparison"
for project in "$service_project" "$wmp_service_project" "$diagnostics_service_project"; do
  echo "===== PROJECT ROOT: $project ====="
  printf 'resolved='
  realpath "$project"
  stat -c 'directory mode=%A owner=%U:%G inode=%i' "$project"
  echo "--- FILE TREE (depth <= 5) ---"
  find "$project" -maxdepth 5 -printf '%y %P\n' | sort
  for file in tizen_dotnet_project.yaml tizen-manifest.xml; do
    if [[ -f "$project/$file" ]]; then
      echo "--- $file ---"
      cat "$project/$file"
    else
      echo "::warning::Missing $file in $project"
    fi
  done
  mapfile -t project_files < <(find "$project" -maxdepth 1 -type f \( -name '*.csproj' -o -name '*.cs' \) -printf '%f\n' | sort)
  for file in "${project_files[@]}"; do
    echo "--- $file ---"
    cat "$project/$file"
  done
done
echo "===== YAML DIFF: Ambilight -> WMP ====="
diff -u "$service_project/tizen_dotnet_project.yaml" "$wmp_service_project/tizen_dotnet_project.yaml" || true
echo "===== MANIFEST DIFF: Ambilight -> WMP ====="
diff -u "$service_project/tizen-manifest.xml" "$wmp_service_project/tizen-manifest.xml" || true
echo "===== CSPROJ DIFF: Ambilight -> WMP ====="
ambilight_csproj="$(find "$service_project" -maxdepth 1 -type f -name '*.csproj' -print -quit)"
wmp_csproj="$(find "$wmp_service_project" -maxdepth 1 -type f -name '*.csproj' -print -quit)"
if [[ -n "$ambilight_csproj" && -n "$wmp_csproj" ]]; then
  diff -u "$ambilight_csproj" "$wmp_csproj" || true
else
  echo "::warning::Could not locate both service project files for comparison."
fi
echo "::endgroup::"

# Build Ambilight first, explicitly, so the Tizen.NET workload is initialized before
# the WMP project is evaluated. The dependency graph may otherwise schedule WMP
# first; on a cold build that can make MSBuild fail to resolve Tizen.NET.Sdk/1.1.6.
run_tz "build-ambilight-sdk-bootstrap" "$TIZEN_CORE_CLI" build -w "$service_project" -b "$DOTNET_BUILD_CONFIGURATION"
verify_tizen_api5_restore "$service_project" "Ambilight service"
build_unsigned_tpk "$service_project" "AmbilightService.csproj" "ambilight"
service_tpk="$service_project/bin/$DOTNET_BUILD_CONFIGURATION/tizen50/ambilight-unsigned.tpk"

run_tz "add-service-dependencies" "$TIZEN_CORE_CLI" add-deps "$web_project" -d "$ambilight_dependency,$wmp_dependency,$diagnostics_dependency"
run_tz "build-hybrid" "$TIZEN_CORE_CLI" build -w "$web_project" -b Release

# The hybrid Web build uses Release for its own configuration. Tizen Core may
# consequently build WMP and diagnostics in Release despite their build_type.
# Build the standalone TV diagnostics service independently of the WMP project.
run_tz "build-tv-audio-diagnostics-service" "$TIZEN_CORE_CLI" build -w "$diagnostics_service_project" -b "$DOTNET_BUILD_CONFIGURATION"
verify_tizen_api5_restore "$diagnostics_service_project" "TV audio diagnostics service"
build_unsigned_tpk "$diagnostics_service_project" "TvAudioDiagnostics.csproj" "diagnostics"
diagnostics_tpk="$diagnostics_service_project/bin/$DOTNET_BUILD_CONFIGURATION/tizen50/diagnostics-unsigned.tpk"

# Build WMP explicitly afterwards in the requested .NET configuration so the
# TPK collected below always matches DOTNET_BUILD_CONFIGURATION.
run_tz "build-wmp-service" "$TIZEN_CORE_CLI" build -w "$wmp_service_project" -b "$DOTNET_BUILD_CONFIGURATION"
verify_tizen_api5_restore "$wmp_service_project" "WMP service"
build_unsigned_tpk "$wmp_service_project" "WmpService.csproj" "wmp"
wmp_tpk="$wmp_service_project/bin/$DOTNET_BUILD_CONFIGURATION/tizen50/wmp-unsigned.tpk"

# Collect the TPK dependencies for the final hybrid pack from the selected .NET configuration.
test -s "$service_tpk"
echo "Ambilight service TPK: $service_tpk"
unzip -tq "$service_tpk"
unzip -Z1 "$service_tpk" | grep -Fxq 'res/libtzcapturec.so'
stub_sha="$(unzip -p "$service_tpk" res/libtzcapturec.so | sha256sum | cut -d' ' -f1)"
if [[ "$stub_sha" != "f064b7f6eaa3affbc229433179889228cd205fb53226cbf104f8012c3e5f8ca0" ]]; then
  echo "::error::Ambilight TPK is missing the verified upstream capture stub or its SHA-256 differs."
  exit 1
fi
echo "Verified upstream libtzcapturec.so in Ambilight TPK: $stub_sha"

test -s "$wmp_tpk"
unzip -tq "$wmp_tpk"
python3 - "$wmp_tpk" "$DOTNET_BUILD_CONFIGURATION" <<'PY'
import sys, zipfile
import xml.etree.ElementTree as ET
configuration = sys.argv[2]
with zipfile.ZipFile(sys.argv[1]) as package:
    names = set(package.namelist())
    pdb_files = sorted(name for name in names if name.lower().endswith(".pdb"))
    if configuration == "Release" and pdb_files:
        raise SystemExit("Release WMP TPK contains forbidden debug symbol files: " + ", ".join(pdb_files))
    required = {"bin/MoonlightHost.dll", "res/lib/libmlengine_legacy.so", "res/lib/libmlengine_tizen10.so", "res/lib/libmoonlight_tv_audio_diagnostics.so", "shared/res/WmpService.png", "tizen-manifest.xml", "shared/res/local-test/LFE-SBR-video.h264", "shared/res/local-test/LFE-SBR-audio.eac3", "shared/res/local-test/LFE-SBR-audio.opus", "shared/res/local-test/LFE-SBR-video-index.json", "shared/res/local-test/LFE-SBR-eac3-index.json", "shared/res/local-test/LFE-SBR-opus-index.json"}
    missing = sorted(required - names)
    if missing:
        raise SystemExit("WMP TPK is missing: " + ", ".join(missing))
    nonempty = ["bin/MoonlightHost.dll", "res/lib/libmlengine_legacy.so", "res/lib/libmlengine_tizen10.so", "res/lib/libmoonlight_tv_audio_diagnostics.so"] + sorted(required - {"tizen-manifest.xml"})
    if any(not package.read(name) for name in nonempty):
        raise SystemExit("WMP TPK contains an empty required managed, native, or shared resource")
    manifest = ET.fromstring(package.read("tizen-manifest.xml"))
    apps = [n for n in manifest.iter() if n.tag.endswith("service-application")]
    app_by_id = {app.get("appid"): app for app in apps}
    expected_ids = {"MoonLightS.WmpService", "MoonLightS.WmpSupervisor"}
    if manifest.get("package") != "MoonLightS" or manifest.get("api-version") != "5.0":
        raise SystemExit("WMP TPK must target Tizen 5.0 / API 5")
    if len(apps) != 2 or set(app_by_id) != expected_ids:
        raise SystemExit(
            "WMP TPK must contain exactly the WMP service and its independent supervisor; "
            f"found {sorted(app_by_id)!r}"
        )
    for app_id, app in app_by_id.items():
        if app.get("exec") != "MoonlightHost.dll" or app.get("type") != "dotnet" or app.get("api-version") != "5":
            raise SystemExit(f"WMP TPK service {app_id} must use the Tizen API 5 .NET host")
        if not any(
            n.tag.endswith("background-category") and n.get("value") == "background-network"
            for n in app
        ):
            raise SystemExit(f"WMP TPK service {app_id} is missing background-network capability")
print("WMP Tizen Core dependency TPK payload and manifest verified.")
PY
echo "WMP service TPK: $wmp_tpk"

test -s "$diagnostics_tpk"
unzip -tq "$diagnostics_tpk"
python3 - "$diagnostics_tpk" "$DOTNET_BUILD_CONFIGURATION" <<'PY'
import sys, zipfile
import xml.etree.ElementTree as ET
configuration = sys.argv[2]
with zipfile.ZipFile(sys.argv[1]) as package:
    names = set(package.namelist())
    pdb_files = sorted(name for name in names if name.lower().endswith(".pdb"))
    if configuration == "Release" and pdb_files:
        raise SystemExit("Release TV diagnostics TPK contains forbidden debug symbols: " + ", ".join(pdb_files))
    required = {"bin/MoonlightTvAudioDiagnostics.dll", "res/lib/libmoonlight_tv_audio_diagnostics.so", "tizen-manifest.xml"}
    missing = sorted(required - names)
    if missing:
        raise SystemExit("TV diagnostics TPK is missing: " + ", ".join(missing))
    if any(not package.read(name) for name in required - {"tizen-manifest.xml"}):
        raise SystemExit("TV diagnostics TPK contains an empty required file")
    manifest = ET.fromstring(package.read("tizen-manifest.xml"))
    apps = [node for node in manifest.iter() if node.tag.endswith("service-application")]
    if manifest.get("package") != "MoonLightS" or manifest.get("api-version") != "5.0":
        raise SystemExit("TV diagnostics TPK must target Tizen 5.0 / API 5")
    if len(apps) != 1 or apps[0].get("appid") != "MoonLightS.TvAudioDiagnostics":
        raise SystemExit("TV diagnostics TPK must contain exactly MoonLightS.TvAudioDiagnostics")
    if apps[0].get("exec") != "MoonlightTvAudioDiagnostics.dll" or apps[0].get("type") != "dotnet" or apps[0].get("api-version") != "5":
        raise SystemExit("TV diagnostics service must use its independent Tizen API 5 .NET host")
print("TV audio diagnostics Tizen Core dependency TPK verified.")
PY
echo "TV audio diagnostics service TPK: $diagnostics_tpk"

add_forcegm_metadata() {
  local config="$1"
  python3 - "$config" <<'PY'
import sys
from pathlib import Path

config = Path(sys.argv[1])
content = config.read_text(encoding="utf-8")
marker = '<tizen:metadata key="http://samsung.com/tv/metadata/use.voiceguide"'
metadata = '<tizen:metadata key="http://samsung.com/tv/metadata/use.game.mode" value="true"/>\n    '
if 'key="http://samsung.com/tv/metadata/use.game.mode"' in content:
    raise SystemExit(f"ForceGM metadata already exists in {config}")
if content.count(marker) != 1:
    raise SystemExit(
        f"Expected exactly one voiceguide metadata insertion point in {config}; "
        f"found {content.count(marker)}"
    )
config.write_text(content.replace(marker, metadata + marker, 1), encoding="utf-8")
PY
  grep -Fq 'key="http://samsung.com/tv/metadata/use.game.mode" value="true"' "$config"
}

package_hybrid() {
  local source="$1" name="$2" base_wgt="$3" output="$4"
  local draft="$RUNNER_TEMP/$name-unsigned.wgt"
  local project="$RUNNER_TEMP/$name-final-project"

  # 1. Assemble the hybrid WGT without asking Tizen Core to sign it.
  run_tz "pack-hybrid-wgt-$name" "$TIZEN_CORE_CLI" pack --type wgt --ref-pkgs "$service_tpk;$wmp_tpk;$diagnostics_tpk" --base-pkg "$base_wgt" --out-path "$draft"
  test -s "$draft"
  unzip -tq "$draft"

  # 2. Expand the assembled package for final manifest normalization and audit.
  rm -rf "$project"
  mkdir -p "$project"
  unzip -q "$draft" -d "$project"

  # Tizen Core signs the draft WGT with its default certificates even when
  # the final package is intended to be unsigned. Remove those package-level
  # signatures before any manifest normalization or final ZIP assembly.
  rm -f "$project/author-signature.xml" "$project/signature1.xml" "$project/signature2.xml"

  # ForceGM is the sole variant-specific payload change. Apply its metadata
  # after assembling the common hybrid package and before creating the final WGT.
  if [[ "$name" == *ForceGM* ]]; then
    add_forcegm_metadata "$project/res/wgt/config.xml"
  fi

  # Tizen Core's hybrid packer currently rewrites the Samsung-specific
  # web.service declaration into the W3C feature namespace. Restore the
  # required Tizen namespace in the outer WGT config.xml.
  python3 - "$project/config.xml" <<'PY'
import sys
import xml.etree.ElementTree as ET

config_path = sys.argv[1]
widget_ns = "http://www.w3.org/ns/widgets"
tizen_ns = "http://tizen.org/ns/widgets"
web_service = "http://tizen.org/feature/web.service"

ET.register_namespace("", widget_ns)
ET.register_namespace("tizen", tizen_ns)
tree = ET.parse(config_path)
root = tree.getroot()

# Remove only exact duplicate Tizen privileges declared directly under
# the outer widget root. Keep the first occurrence and preserve all
# distinct privileges and unrelated XML elements.
privilege_tag = f"{{{tizen_ns}}}privilege"
original_privileges = []
seen_privileges = set()
duplicate_privileges = []
for node in list(root):
    if node.tag != privilege_tag:
        continue
    privilege_name = node.get("name")
    if not privilege_name:
        raise SystemExit("Outer config.xml contains a tizen:privilege without a name")
    original_privileges.append(privilege_name)
    if privilege_name in seen_privileges:
        duplicate_privileges.append(privilege_name)
        root.remove(node)
    else:
        seen_privileges.add(privilege_name)

matches = [
    node for node in list(root)
    if node.tag.rsplit("}", 1)[-1] == "feature"
    and node.get("name") == web_service
]
if len(matches) != 1:
    raise SystemExit(
        "Outer config.xml must contain exactly one web.service feature; "
        f"found {len(matches)}"
    )
matches[0].tag = f"{{{tizen_ns}}}feature"
tree.write(config_path, encoding="UTF-8", xml_declaration=True)

# Reparse and verify the namespace rather than trusting serialization.
check = ET.parse(config_path).getroot()
valid = [
    node for node in list(check)
    if node.tag == f"{{{tizen_ns}}}feature"
    and node.get("name") == web_service
]
invalid = [
    node for node in list(check)
    if node.tag == f"{{{widget_ns}}}feature"
    and node.get("name") == web_service
]
if len(valid) != 1 or invalid:
    raise SystemExit("Outer config.xml web.service feature has the wrong namespace")

# Reparse the serialized document and verify privilege deduplication without
# losing or changing the set of declared privilege URIs.
checked_privileges = [
    node.get("name") for node in list(check)
    if node.tag == privilege_tag
]
if any(not name for name in checked_privileges):
    raise SystemExit("Outer config.xml contains a tizen:privilege without a name after normalization")
if len(checked_privileges) != len(set(checked_privileges)):
    raise SystemExit("Outer config.xml still contains duplicate Tizen privileges")
if set(checked_privileges) != set(original_privileges):
    raise SystemExit("Outer config.xml privilege URIs changed during normalization")
if duplicate_privileges:
    print("Removed duplicate outer WGT privileges: " + ", ".join(duplicate_privileges))
print("Outer WGT config.xml web.service namespace and privilege URIs verified.")
PY

  # The outer config.xml is the manifest of the installed hybrid Tizen app.
  # ForceGM must be declared there as well as in the embedded Web manifest.
  if [[ "$name" == *ForceGM* ]]; then
    add_forcegm_metadata "$project/config.xml"
  fi

  # Verify the WMP host, independent diagnostics host and shared native reader are present.
  test -s "$project/bin/MoonlightHost.dll"
  test -s "$project/res/lib/libmlengine_legacy.so"
  test -s "$project/res/lib/libmlengine_tizen10.so"
  test -s "$project/res/lib/libmoonlight_tv_audio_diagnostics.so"
  test -s "$project/bin/MoonlightTvAudioDiagnostics.dll"

  # 3. Keep the Web installation floor at Tizen 5.0 and explicitly
  #    merge all four service-application declarations into the outer manifest.
  #    Tizen Core embeds the referenced TPK payloads, but does not merge
  #    every referenced service application into this manifest.
  python3 scripts/normalize-hybrid-manifest.py "$project/tizen-manifest.xml" "$service_tpk" "$wmp_tpk" "$diagnostics_tpk"

  # 4. Write the final WGT as a plain ZIP. Never invoke "tizen package":
  #    it injects author-signature.xml and distributor signature files.
  rm -f "$output"
  (cd "$project" && zip -qr -X "$output" . -x '.*')
  test -s "$output"
  unzip -tq "$output"

  local signature_check="$RUNNER_TEMP/$name-unsigned-package-check"
  rm -rf "$signature_check"
  mkdir -p "$signature_check"
  unzip -q "$output" -d "$signature_check"

  # 5. Validate the final unsigned WGT and its expanded service payloads.
  python3 - "$output" "$service_tpk" "$wmp_tpk" "$diagnostics_tpk" "$source" "$DOTNET_BUILD_CONFIGURATION" <<'PY'
import sys
import zipfile
import xml.etree.ElementTree as ET
from pathlib import Path, PurePosixPath

package_path, service_tpk_path, wmp_tpk_path, diagnostics_tpk_path, source_path = map(Path, sys.argv[1:6])
configuration = sys.argv[6]
with zipfile.ZipFile(package_path) as package, zipfile.ZipFile(service_tpk_path) as service, zipfile.ZipFile(wmp_tpk_path) as wmp, zipfile.ZipFile(diagnostics_tpk_path) as diagnostics:
    names = set(package.namelist())
    pdb_files = sorted(name for name in names if name.lower().endswith(".pdb"))
    if configuration == "Release" and pdb_files:
        raise SystemExit("Final unsigned Release hybrid WGT contains forbidden debug symbol files: " + ", ".join(pdb_files))
    service_names = set(service.namelist())
    wmp_names = set(wmp.namelist())
    # Tizen Core's hybrid packer expands the referenced service TPK
    # into the outer WGT; it does not retain a nested .tpk archive.
    # Verify every service payload member byte-for-byte at its
    # package-root path. The service manifest/signatures are metadata
    # and are represented by the combined outer manifest/signatures.
    service_metadata = {
        "tizen-manifest.xml", "author-signature.xml",
        "signature1.xml", "signature2.xml",
    }
    embedded_service_count = 0
    for label, archive, archive_names in (
        ("Ambilight", service, service_names),
        ("WMP", wmp, wmp_names),
        ("TV audio diagnostics", diagnostics, set(diagnostics.namelist())),
    ):
        service_payload = {
            name for name in archive_names
            if not name.endswith("/") and name not in service_metadata
        }
        missing_service = sorted(service_payload - names)
        if missing_service:
            raise SystemExit(
                f"Final unsigned hybrid WGT is missing expanded {label} TPK files: "
                + ", ".join(missing_service)
            )
        changed_service = [
            name for name in sorted(service_payload)
            if package.read(name) != archive.read(name)
        ]
        if changed_service:
            raise SystemExit(
                f"Expanded {label} TPK payload changed during hybrid signing: "
                + ", ".join(changed_service)
            )
        embedded_service_count += len(service_payload)

    forbidden_signatures = {"author-signature.xml", "signature1.xml", "signature2.xml"}
    present_signatures = sorted(forbidden_signatures & names)
    if present_signatures:
        raise SystemExit("Unsigned WGT unexpectedly contains Tizen signatures: " + ", ".join(present_signatures))
    required = {
        "config.xml", "tizen-manifest.xml", "bin/MoonlightAmbilight.dll", "res/libtzcapturec.so",
        "bin/MoonlightHost.dll", "res/lib/libmlengine_legacy.so",
        "res/lib/libmlengine_tizen10.so",
        "shared/res/WmpService.png",
        "shared/res/local-test/LFE-SBR-video.h264",
        "shared/res/local-test/LFE-SBR-audio.eac3",
        "shared/res/local-test/LFE-SBR-audio.opus",
        "shared/res/local-test/LFE-SBR-video-index.json",
        "shared/res/local-test/LFE-SBR-eac3-index.json",
        "shared/res/local-test/LFE-SBR-opus-index.json",
        "res/wgt/config.xml", "res/wgt/index.html",
        "res/wgt/moonlight-wasm.js", "res/wgt/moonlight-wasm.wasm",
        "res/wgt/service/service.js",
    }
    missing = sorted(required - names)
    if missing:
        raise SystemExit("Final unsigned hybrid WGT missing: " + ", ".join(missing))
    duplicated_test_assets = sorted(
        "res/wgt/static/res/" + name
        for name in (
            "LFE-SBR-video.h264",
            "LFE-SBR-audio.eac3",
            "LFE-SBR-audio.opus",
            "LFE-SBR-video-index.json",
            "LFE-SBR-eac3-index.json",
            "LFE-SBR-opus-index.json",
        )
        if "res/wgt/static/res/" + name in names
    )
    if duplicated_test_assets:
        raise SystemExit(
            "Local-test assets must exist only in shared/res, not in the Web payload: "
            + ", ".join(duplicated_test_assets)
        )

    manifest = ET.fromstring(package.read("tizen-manifest.xml"))
    service_app_nodes = [
        node for node in manifest.iter()
        if node.tag.endswith("service-application")
    ]
    service_app_ids = [node.get("appid") for node in service_app_nodes]
    expected_service_ids = {
        "MoonLightS.MoonlightAmbilight",
        "MoonLightS.WmpService",
        "MoonLightS.WmpSupervisor",
        "MoonLightS.TvAudioDiagnostics",
    }
    if len(service_app_nodes) != 4 or set(service_app_ids) != expected_service_ids:
        raise SystemExit(
            "Final hybrid manifest must declare Ambilight, WMP, its independent supervisor "
            "and the independent TV audio diagnostics service; "
            f"found {service_app_ids!r}"
        )
    if manifest.get("package") != "MoonLightS" or manifest.get("api-version") != "5.0":
        raise SystemExit("Final hybrid package identity/API floor changed")
    root_metadata = {
        "author": "Moonlight Tizen",
        "description": "Native Moonlight Tizen services: WMP playback, process supervision, TV audio diagnostics and Ambilight.",
    }
    for tag, expected in root_metadata.items():
        node = manifest.find("{http://tizen.org/ns/packages}" + tag)
        if node is None or (node.text or "").strip() != expected:
            raise SystemExit(f"Final hybrid package {tag} must be {expected!r}")
    web_config = ET.parse(source_path / "config.xml").getroot()
    if manifest.get("version") != web_config.get("version"):
        raise SystemExit("Final hybrid package version differs from the embedded Moonlight Web version")
    service_apps = {node.get("appid"): node for node in service_app_nodes}
    ambilight_app = service_apps["MoonLightS.MoonlightAmbilight"]
    expected_ambilight = {
        "api-version": "5",
        "exec": "MoonlightAmbilight.dll",
        "type": "dotnet",
        "nodisplay": "true",
        "on-boot": "false",
        "auto-restart": "false",
        "multiple": "false",
        "taskmanage": "false",
    }
    for key, value in expected_ambilight.items():
        if ambilight_app.get(key) != value:
            raise SystemExit(f"Final Ambilight service manifest {key} must be {value!r}")
    if not any(
        node.tag.endswith("background-category") and node.get("value") == "background-network"
        for node in ambilight_app
    ):
        raise SystemExit("Final Ambilight service is missing background-network capability")
    if "bin/MoonlightAmbilight.dll" not in names or not package.read("bin/MoonlightAmbilight.dll"):
        raise SystemExit("Final unsigned WGT is missing the Ambilight service assembly")
    wmp_app = service_apps["MoonLightS.WmpService"]
    expected_wmp = {
        "exec": "MoonlightHost.dll",
        "api-version": "5",
        "nodisplay": "true",
        "on-boot": "false",
        "auto-restart": "false",
        "multiple": "false",
        "type": "dotnet",
        "taskmanage": "false",
    }
    if "bin/MoonlightHost.dll" not in names or not package.read("bin/MoonlightHost.dll"):
        raise SystemExit("Final unsigned WGT is missing the WMP .NET service assembly")
    for key, value in expected_wmp.items():
        if wmp_app.get(key) != value:
            raise SystemExit(f"Final WMP service manifest {key} must be {value!r}")
    if not any(
        node.tag.endswith("background-category") and node.get("value") == "background-network"
        for node in wmp_app
    ):
        raise SystemExit("Final WMP service is missing background-network capability")
    supervisor_app = service_apps["MoonLightS.WmpSupervisor"]
    for key, value in expected_wmp.items():
        if supervisor_app.get(key) != value:
            raise SystemExit(f"Final WMP supervisor manifest {key} must be {value!r}")
    if not any(
        node.tag.endswith("background-category") and node.get("value") == "background-network"
        for node in supervisor_app
    ):
        raise SystemExit("Final WMP supervisor is missing background-network capability")
    required_privileges = {
        "http://tizen.org/privilege/internet",
        "http://tizen.org/privilege/network.get",
        "http://tizen.org/privilege/appmanager.launch",
        "http://developer.samsung.com/privilege/esplay",
    }
    declared_privileges = {
        (node.text or "").strip() for node in manifest.iter()
        if node.tag.endswith("privilege")
    }
    if not required_privileges <= declared_privileges:
        raise SystemExit("Final hybrid manifest is missing required WMP/ESPlus privileges")

    for name in names:
        path = PurePosixPath(name)
        if path.is_absolute() or ".." in path.parts:
            raise SystemExit(f"Unsafe path in final hybrid WGT: {name}")

    for item in source_path.rglob("*"):
        if item.is_file():
            member = "res/wgt/" + item.relative_to(source_path).as_posix()
            if member not in names or package.read(member) != item.read_bytes():
                raise SystemExit("Moonlight Web payload changed or missing in unsigned WGT: " + member)

    outer_config = ET.fromstring(package.read("config.xml"))
    web_config_payload = ET.fromstring(package.read("res/wgt/config.xml"))
    game_mode_key = "http://samsung.com/tv/metadata/use.game.mode"
    outer_game_mode = [
        node for node in outer_config.iter()
        if node.tag.endswith("metadata") and node.get("key") == game_mode_key
    ]
    web_game_mode = [
        node for node in web_config_payload.iter()
        if node.tag.endswith("metadata") and node.get("key") == game_mode_key
    ]
    expected_game_mode_count = 1 if "ForceGM" in package_path.name else 0
    if len(outer_game_mode) != expected_game_mode_count:
        raise SystemExit(
            "Final outer config.xml ForceGM metadata count must be "
            f"{expected_game_mode_count}; found {len(outer_game_mode)}"
        )
    if len(web_game_mode) != expected_game_mode_count:
        raise SystemExit(
            "Final embedded res/wgt/config.xml ForceGM metadata count must be "
            f"{expected_game_mode_count}; found {len(web_game_mode)}"
        )
    if any(node.get("value") != "true" for node in outer_game_mode + web_game_mode):
        raise SystemExit("ForceGM metadata must have value=true in both manifests")

    tizen_widgets_ns = "{http://tizen.org/ns/widgets}"
    widget_ns = "{http://www.w3.org/ns/widgets}"
    web_service_features = [
        node for node in list(outer_config)
        if node.tag == tizen_widgets_ns + "feature"
        and node.get("name") == "http://tizen.org/feature/web.service"
    ]
    misplaced_web_service_features = [
        node for node in list(outer_config)
        if node.tag == widget_ns + "feature"
        and node.get("name") == "http://tizen.org/feature/web.service"
    ]
    if len(web_service_features) != 1 or misplaced_web_service_features:
        raise SystemExit("Final outer config.xml must declare web.service in the Tizen namespace")

    config = ET.fromstring(package.read("res/wgt/config.xml"))
    if any(node.tag.endswith("video_splash_screen") for node in config.iter()):
        raise SystemExit("Obsolete native video splash declaration remains in the WGT")
    obsolete_splash_assets = sorted(
        name for name in names
        if name.startswith("res/wgt/static/res/launch-screen")
    )
    if obsolete_splash_assets:
        raise SystemExit(
            "Obsolete static/animated splash assets remain in the WGT: "
            + ", ".join(obsolete_splash_assets)
        )


    print("Final unsigned hybrid WGT verified:")
    print(f"  Expanded Ambilight, WMP and TV audio diagnostics TPK payloads byte-for-byte preserved: {embedded_service_count} files.")
    print("  No author or distributor XML signature files are present.")
    print("  Moonlight Web payload and manifest are preserved; obsolete native splash assets are absent.")
PY

  # Validate the native engine from the final unsigned WGT.
  for engine_name in libmlengine_legacy.so libmlengine_tizen10.so; do
    local engine="$signature_check/res/lib/$engine_name"
  local elf_header="$RUNNER_TEMP/$name-engine-elf-header.txt"
  if ! readelf -h "$engine" > "$elf_header"; then
    echo "::error::readelf failed for $engine_name in $output."
    return 1
  fi
  if ! grep -Eq 'Class:[[:space:]]+ELF32' "$elf_header"; then
    echo "::error::$engine_name in $output is not ELF32."
    return 1
  fi
  if ! grep -Eq 'Machine:[[:space:]]+ARM([[:space:]]|$)' "$elf_header"; then
    echo "::error::$engine_name in $output is not ARM."
    return 1
  fi
  echo "PASS: ELF32 / ARM verified for $engine_name in $output."
  if ! readelf -d "$engine" | awk -v expected="$engine_name" '
    /\(SONAME\)/ {
      soname = $0
      sub(/^.*Library soname: \[/, "", soname)
      sub(/\].*$/, "", soname)
      if (soname == expected) found = 1
    }
    END { exit !found }
  '; then
    echo "::error::Unexpected or missing DT_SONAME for $engine_name in $output."
    return 1
  fi
  done
}

mkdir -p "$RUNNER_TEMP/hybrid-output"

if [[ -n "${BUILD_OUTPUT_NAME:-}" ]]; then
  # Backward-compatible single-package mode used by release-stable.
  package_hybrid "$RUNNER_TEMP/web" MoonlightWeb "$RUNNER_TEMP/$BASE_WGT_NAME" "$RUNNER_TEMP/$BUILD_OUTPUT_NAME"
  cp "$RUNNER_TEMP/$BUILD_OUTPUT_NAME" "$RUNNER_TEMP/hybrid-output/$BUILD_OUTPUT_NAME"
else
  # Build/package all shared components once, then create the two final
  # variants. They diverge only in res/wgt/config.xml; both final WGTs remain unsigned.
  standard_name="Moonlight.wgt"
  forcegm_name="Moonlight-ForceGM.wgt"
  if [[ "$DOTNET_BUILD_CONFIGURATION" == "Debug" ]]; then
    standard_name="Moonlight-Debug.wgt"
    forcegm_name="Moonlight-Debug-ForceGM.wgt"
  fi

  forcegm_source="$RUNNER_TEMP/web-forcegm"
  cp -a "$RUNNER_TEMP/web" "$forcegm_source"
  add_forcegm_metadata "$forcegm_source/config.xml"

  package_hybrid "$RUNNER_TEMP/web" MoonlightWeb "$RUNNER_TEMP/$BASE_WGT_NAME" "$RUNNER_TEMP/$standard_name"
  package_hybrid "$forcegm_source" MoonlightWebForceGM "$RUNNER_TEMP/$BASE_WGT_NAME" "$RUNNER_TEMP/$forcegm_name"

  # Enforce the key invariant: apart from regenerated signatures, the
  # only differing members are the outer and embedded Web config.xml manifests.
  python3 - "$RUNNER_TEMP/$standard_name" "$RUNNER_TEMP/$forcegm_name" <<'PY'
import sys
import zipfile

standard_path, forcegm_path = sys.argv[1:]
signature_files = {"author-signature.xml", "signature1.xml", "signature2.xml"}
with zipfile.ZipFile(standard_path) as standard, zipfile.ZipFile(forcegm_path) as forcegm:
    standard_names = set(standard.namelist())
    forcegm_names = set(forcegm.namelist())
    if standard_names != forcegm_names:
        raise SystemExit("Standard and ForceGM WGTs have different archive members")
    changed = sorted(
        name for name in standard_names
        if name not in signature_files and standard.read(name) != forcegm.read(name)
    )
    expected_changes = ["config.xml", "res/wgt/config.xml"]
    if changed != expected_changes:
        raise SystemExit(
            "Standard and ForceGM WGTs must differ only in config.xml and "
            "res/wgt/config.xml (excluding regenerated signatures); "
            f"changed members: {changed}"
        )
    metadata_key = 'key="http://samsung.com/tv/metadata/use.game.mode"'
    for member in ("config.xml", "res/wgt/config.xml"):
        standard_config = standard.read(member).decode("utf-8")
        forcegm_config = forcegm.read(member).decode("utf-8")
        if metadata_key in standard_config or forcegm_config.count(metadata_key) != 1:
            raise SystemExit(
                f"ForceGM metadata presence is incorrect in final {member}"
            )
print("Standard and ForceGM WGTs verified: identical payloads except ForceGM metadata in both manifests and regenerated signatures.")
PY

  cp "$RUNNER_TEMP/$standard_name" "$RUNNER_TEMP/hybrid-output/$standard_name"
  cp "$RUNNER_TEMP/$forcegm_name" "$RUNNER_TEMP/hybrid-output/$forcegm_name"
fi

(cd "$RUNNER_TEMP/hybrid-output" && sha256sum *.wgt > SHA256SUMS)


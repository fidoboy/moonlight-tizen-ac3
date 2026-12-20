#!/usr/bin/env bash
set -euo pipefail

ROOT="$(cd "$(dirname "$0")/.." && pwd)"
OUT="${1:?Usage: build-tizen50-web.sh <output-directory>}"
mkdir -p "$OUT"
OUT="$(cd "$OUT" && pwd)"
WEB="$OUT/web"
if [[ -e "$WEB" ]]; then
  echo "Web staging directory already exists: $WEB" >&2
  exit 1
fi
mkdir "$WEB"
cp -a "$ROOT/wasm/static" "$ROOT/wasm/platform" "$WEB/"
cp "$ROOT/wasm/index.html" "$ROOT/res/platform.js" "$ROOT/res/config.xml" "$ROOT/res/icon.png" "$WEB/"

# The standalone legacy host supplies both the GameStream HTTP client and
# media engine. Select it before any application script evaluates settings.
python3 - "$WEB" "$(git -C "$ROOT" rev-parse --short HEAD)" <<'PY'
from pathlib import Path
import sys
import xml.etree.ElementTree as ET

web = Path(sys.argv[1])
commit = sys.argv[2]
widget = "http://www.w3.org/ns/widgets"
tizen = "http://tizen.org/ns/widgets"
ET.register_namespace("", widget)
ET.register_namespace("tizen", tizen)
config = web / "config.xml"
tree = ET.parse(config)
root = tree.getroot()
root.find(f"{{{tizen}}}application").set("required_version", "5.0")

# Preview and the hybrid service applications are omitted from this target.
# The host and watchdog are separately signed TPK UI applications.
for child in list(root):
    if (
        child.tag == f"{{{tizen}}}service"
        or child.get("name") == "http://tizen.org/feature/web.service"
        or child.get("name") == "http://tizen.org/privilege/appmanager.kill"
        or child.get("key") == "http://samsung.com/tv/metadata/use.preview"
    ):
        root.remove(child)
privilege = "http://tizen.org/privilege/messageport"
if not any(child.get("name") == privilege for child in root):
    profile = root.find(f"{{{tizen}}}profile")
    root.insert(list(root).index(profile),
                ET.Element(f"{{{tizen}}}privilege", {"name": privilege}))
tree.write(config, encoding="utf-8", xml_declaration=True)

(web / "platform/tizen50-config.js").write_text(
    "window.MOONLIGHT_TIZEN50 = true;\n", encoding="utf-8")
index = web / "index.html"
html = index.read_text(encoding="utf-8")
head = "<head>"
assert head in html
index.write_text(html.replace(head, head +
    '\n  <script src="platform/tizen50-config.js"></script>', 1), encoding="utf-8")

index_js = web / "platform/index.js"
source = index_js.read_text(encoding="utf-8")
for before, after in {
    "__BUILD_TYPE__": "release",
    "__BUILD_COMMIT__": commit,
    "__OFFICIAL_RELEASE__": "false",
    "__REPO_OWNER__": "fidoboy",
    "__REPO_NAME__": "moonlight-tizen-ac3",
}.items():
    source = source.replace(before, after, 1)
index_js.write_text(source, encoding="utf-8")
PY

while IFS= read -r -d '' file; do
  node --check "$file"
done < <(find "$WEB" -type f -name '*.js' -print0)

# Sign both this WGT and the legacy host TPK using the same author.
# Without a profile, the staged Web payload can be inspected independently.
if [[ -n "${TIZEN_SIGN_PROFILE:-}" ]]; then
  tizen package -t wgt -s "$TIZEN_SIGN_PROFILE" -- "$WEB"
  mapfile -t packages < <(find "$WEB" -maxdepth 1 -type f -name '*.wgt')
  if (( ${#packages[@]} != 1 )); then
    echo "Expected exactly one signed WGT." >&2
    exit 1
  fi
  mv "${packages[0]}" "$OUT/Moonlight-Tizen50.wgt"
  unzip -tq "$OUT/Moonlight-Tizen50.wgt"
fi
echo "Tizen 5.0 Web payload built: $WEB"

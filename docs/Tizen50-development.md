# Experimental unified Tizen 5.0+ package

This developer target extends the early WebAssembly compatibility checks
introduced in v1.3.2. Samsung's supported WebAssembly runtime begins at Tizen
5.5. The Tizen 5.0 target uses the existing native ESPlusPlayer engine and
GameStream HTTP implementation from the ordinary Hosts and Apps screens.

One hybrid WGT contains the existing web application and both host variants.
The minimum Web and native manifest platform versions are 5.0.
The legacy host uses two no-display CoreUIApplication declarations under the
existing MoonLightS package ID, with the API 4.0 framework references used by
moonlight-tizen50-core. The existing trusted MessagePort protocol, certificate
identity and release barrier are shared with the modern host. The legacy
cleanup uses cooperative host termination.

| TV platform | Web streaming path | Native WMP host and supervisor |
| --- | --- | --- |
| 5.0 | Native ESPlusPlayer and native HTTP | Legacy |
| 5.5 | Existing WASM/EMSS or ESPlusPlayer, according to capability and preference | Legacy |
| 6.0+ | Existing WASM/EMSS or ESPlusPlayer, according to capability and preference | Modern |

The legacy application IDs are MoonLightS.WmpServiceLegacy and
MoonLightS.WmpSupervisorLegacy. They use MoonlightHostLegacy.dll and
libmlengine_legacy.so, while the modern applications retain their IDs and
binary names. The ESPlus ABI adapter detects ADD and SET at runtime.

## Build

Initialize the repository's submodules first. The existing Tizen build image
provides static ARM cURL/OpenSSL dependencies and the tools needed for the
native engine. Use a scratch directory with an absolute, space-free path.

    export RUNNER_TEMP=/runner-temp
    # Run inside the existing build container, with the checkout at /workspace.
    WMP_TIZEN_VERSION=5.0 bash scripts/build-wmp-native.sh

The first command fetches the public Tizen 5.0 ARM SDK into its own cache,
builds FFmpeg and the engine, and verifies its ELF versioned imports against
the 5.0 SDK. The engine is under
`$RUNNER_TEMP/wmp-native-5.0/engine-build/libmlengine.so`.
The proprietary ESPlusPlayer library is resolved by the existing runtime
adapter, so it is not a build-time input.

Build the legacy managed host with the same engine. The existing optimized
CI image can restore the pinned API 4.0 NuGet packages and build the TPK.

    bash scripts/build-wmp-legacy-host.sh \
        "$RUNNER_TEMP/wmp-native-5.0/engine-build/libmlengine.so" \
        "$RUNNER_TEMP/legacy-host"

The ordinary hybrid pipeline builds the WMP modern engine and Web/WASM payload,
then packages both host variants into a single signed WGT. The legacy TPK is
an intermediate build artifact. Use the normal hybrid build workflow (or
provide the matching legacy TPK to the packager via WMP_LEGACY_TPK).
The output retains the project's standard and ForceGM variants. Each WGT
supports the same platform selection.

For TV deployment, sign the completed WGT using the authorized Samsung TV
development certificate. No separate native-host installation is needed.

## Validation

The build and static verification were performed against the 5.0 SDK, and
platform selection, native-only HTTP and trusted shutdown paths have automated
tests. The existing ESPlus adapter supports the legacy ADD and newer SET
families, with the ABI tests shared between targets.

### Installation compatibility investigation

The public Tizen 5.0 package manager sources provide evidence for the unified
manifest shape.

- [wgt-backend 0.10.7](https://download.tizen.org/snapshots/TIZEN/Tizen-5.0/Tizen-5.0-Unified/latest/repos/standard/source/wgt-backend-0.10.7-1.src.rpm)
  includes a HybridInstaller that reads the native manifest and embedded web
  config, checks the platform version and combines native and web privileges.
- [pkgmgr-info 0.13.9](https://download.tizen.org/snapshots/TIZEN/Tizen-5.0/Tizen-5.0-Unified/latest/repos/standard/source/pkgmgr-info-0.13.9-1.src.rpm)
  describes both UI and service applications in the native manifest schema.
  The original schema has nondeterministic choices rejected by libxml2,
  so this inspection does not establish formal XSD validation.
- [app-installers 1.26.10](https://download.tizen.org/snapshots/TIZEN/Tizen-5.0/Tizen-5.0-Unified/latest/repos/standard/source/app-installers-1.26.10-1.src.rpm)
  uses the native package's API version when creating application records.
- [privilege-checker 1.0.13](https://download.tizen.org/snapshots/TIZEN/Tizen-5.0/Tizen-5.0-Unified/latest/repos/standard/source/privilege-checker-1.0.13-0.src.rpm)
  ignores privilege names unknown to its database during the level check,
  while known privilege levels must match the signing authorization.

The unified manifest declares a package floor of 5.0 and retains the newer
services for selection on current models. The package privileges are combined
at installation time rather than selected by the Web application at runtime.
The existing modern service privileges therefore require an actual Samsung
TV installation test. In particular, appmanager.kill has a partner
privilege level and esplay is documented from Tizen 5.5 with a partner level.
The public installer behavior may differ from Samsung's TV firmware policy.
See the [Application API](https://developer.samsung.com/smarttv/develop/api-references/tizen-web-device-api-references/application-api.html)
and [ESPlayer API](https://developer.samsung.com/smarttv/develop/api-references/tizenfx-tv-api-references/tizen.tv.multimedia/esplayer-class.html).

The first device test should install the unified WGT and launch its UI, then
connect by host IP, pair, play stereo video,
receive controller input, disconnect and reconnect. After that, verify 4K60
HEVC HDR, two simultaneous gamepads, and the Dolby Digital output selected in
the app. The non-display host and supervisor lifecycle also needs testing on
the actual TV.

On the legacy platforms the UI disables Ambilight and Smart Hub Preview
publication. On native-only startup, STUN external address discovery and
Wake-on-LAN through the WASM bridge are unavailable. The normal native HTTP
path and existing local gamepad routing are included. The E-AC-3 transcode
path needs separate receiver testing on Tizen 5.0, even where a prior AC-3 5.1
implementation was validated.

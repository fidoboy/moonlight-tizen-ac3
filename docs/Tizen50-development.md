# Experimental Tizen 5.0 target

This developer target extends the early WebAssembly compatibility checks
introduced in v1.3.2. Samsung's supported WebAssembly runtime begins at Tizen
5.5. The Tizen 5.0 target uses the existing native ESPlusPlayer engine and
GameStream HTTP implementation from the ordinary Hosts and Apps screens.

The normal hybrid release continues to use the existing target and build.
The experimental target consists of a Web WGT and a separate .NET host TPK.
The WGT retains the Web application ID. The host uses two no-display
CoreUIApplication declarations under one package ID, with the API 4.0 framework
references used by moonlight-tizen50-core. The existing trusted MessagePort
protocol, certificate identity and release barrier are shared with the hybrid
host. The legacy cleanup uses cooperative host termination.

## Build

Initialize the repository's submodules first. The existing Tizen build image
provides static ARM cURL/OpenSSL dependencies and the tools needed for the
native engine. Use a scratch directory with an absolute, space-free path.

    export RUNNER_TEMP=/tmp/moonlight50-build
    WMP_TIZEN_VERSION=5.0 bash scripts/build-wmp-native.sh
    bash scripts/build-tizen50-web.sh /tmp/moonlight50-web

The first command fetches the public Tizen 5.0 ARM SDK into its own cache,
builds FFmpeg and the engine, and verifies its ELF versioned imports against
the 5.0 SDK. The engine is under
`$RUNNER_TEMP/wmp-native-5.0/engine-build/libmlengine.so`.
The proprietary ESPlusPlayer library is resolved by the existing runtime
adapter, so it is not a build-time input.

The Web staging command requires Python 3, Node.js and Git. It copies the normal
Web assets, adds the explicit native-only flag and generates a 5.0 manifest.
It omits the WASM payload and the Smart Hub preview Web service.

In an environment with the older Tizen .NET SDK NuGet packages, a compatible
.NET SDK and the Tizen CLI, build the host with the same engine.

    TIZEN_SIGN_PROFILE=dev bash scripts/build-wmp-legacy-host.sh \
        /tmp/moonlight50-build/wmp-native-5.0/engine-build/libmlengine.so \
        /tmp/moonlight50-host

Sign the staged Web directory using the same Tizen author profile.

    tizen package -t wgt -s dev -- /tmp/moonlight50-web/web

When all the required tools and the signing profile exist in one environment,
the Web staging command can also sign the WGT by setting
`TIZEN_SIGN_PROFILE=dev`. A device test requires a valid Samsung TV development
signature on both packages with the same author certificate.

## Validation

The build and static verification were performed against the 5.0 SDK, and the
native-only HTTP and trusted shutdown paths have automated tests. The existing
ESPlus adapter supports the legacy ADD and newer SET families, with the ABI
tests shared between targets.

The first device test should connect by host IP, pair, play stereo video,
receive controller input, disconnect and reconnect. After that, verify 4K60
HEVC HDR, two simultaneous gamepads, and the Dolby Digital output selected in
the app. The non-display host and supervisor lifecycle also needs testing on
the actual TV.

The experimental target disables Ambilight and Smart Hub Preview publication.
STUN external address discovery and Wake-on-LAN through the WASM bridge are
unavailable. The normal native HTTP path and existing local gamepad routing
are included. The E-AC-3 transcode path needs separate receiver testing on
Tizen 5.0, even where a prior AC-3 5.1 implementation was validated.

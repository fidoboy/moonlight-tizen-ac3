# Legacy Tizen WMP host

The unified Moonlight WGT contains the existing modern .NET WMP services and
an additional host compiled against the Tizen 4.0 .NET API. The native engine
for Tizen 5.0/5.5 is built with the Tizen 5.0 ARM SDK. Both managed hosts use
the shared WMP source and trusted MessagePort protocol.

The legacy host and supervisor use no-display `CoreUIApplication` instances
with the following application IDs in the `MoonLightS` package:

- `MoonLightS.WmpServiceLegacy`
- `MoonLightS.WmpSupervisorLegacy`

Both reference `bin/MoonlightHostLegacy.dll`, which loads the suffixed
`bin/res/lib/libmlengine_legacy.so`. The legacy supervisor accepts the
`shutdown` command over its trusted `moonlight-wmp-supervisor/1` control
port exclusively from the original Web application ID.

## Build

The normal hybrid packaging script builds both native components and
includes the payloads in each final signed WGT. It uses the Tizen .NET
NuGet packages `Tizen.NET 4.0.1.14164`, `Tizen.NET.Sdk 1.1.9`, and
`Tizen.NET.TV 4.4.0.1341` for the legacy host.

When using a separately built Tizen 5.0 engine, the legacy TPK can be built
as an intermediate artifact:

```sh
scripts/build-wmp-legacy-host.sh /path/to/libmlengine.so /path/to/output
```

Set `WMP_LEGACY_TPK` to that TPK's absolute path before running
`scripts/package-hybrid-wgt.sh`. The final WGT is signed as a single
package, covering every payload file and the unified manifest. The
intermediate TPK is used only at build time.

Installation of the unified package and launching both legacy UI
components still require real-device verification on Tizen 5.0.

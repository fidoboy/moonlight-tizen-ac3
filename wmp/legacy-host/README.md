# Tizen 5.0 legacy host

This optional host target extends the existing WMP host. The default Tizen 8
hybrid build continues to use its existing service application manifest.

Samsung Tizen 5.0 uses a separate TV-profile .NET package with API version 4.
The WMP playback host and supervisor use no-display `CoreUIApplication`
instances. They share the original C# source and protocol with the modern host.

Build using a Tizen .NET SDK environment with NuGet packages
`Tizen.NET 4.0.1.14164`, `Tizen.NET.Sdk 1.1.9`, and
`Tizen.NET.TV 4.4.0.1341`. Provide an ARM engine library linked against
Tizen 5.0-compatible system libraries.

```sh
scripts/build-wmp-legacy-host.sh /path/to/libmlengine.so /path/to/output
```

This builds a legacy TPK using the SDK build certificate. To sign the TPK
using the same Tizen CLI security profile as the web package, set
`TIZEN_SIGN_PROFILE` (for example `TIZEN_SIGN_PROFILE=dev`).
Re-sign both packages with the appropriate Samsung TV developer certificates
before installation. The matching web app keeps its original
application ID, `MoonLightS.MoonlightWasm`, and addresses the following host
applications.

- `org.fidoboy.moonlight.host.WmpService`
- `org.fidoboy.moonlight.host.WmpSupervisor`

The host and web packages must use the same trusted signing identity.
The legacy supervisor additionally accepts the `shutdown` command over
its existing `moonlight-wmp-supervisor/1` trusted control port, exclusively
from the original web application ID.

Successful packaging alone does not validate opening both no-display UI
applications or observing the WMP application's termination on a Tizen 5.0 TV.
These behaviors, supervisor cleanup, and playback need real-device testing.

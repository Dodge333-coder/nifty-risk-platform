# Requirements

## Platform

| Item | Version | Notes |
|---|---|---|
| OS | Windows 10 / 11, x64 | `live-transport` uses WinHTTP and the Windows WebSocket API |
| Compiler | MSVC v143 (Visual Studio 2022 or Build Tools 2022) | C++20 (`/std:c++20`) |
| Windows SDK | 10.0.19041 or later | WinHTTP, WebSocket, `advapi32`, `winmm` |
| CMake | 3.25 or later | Presets version 6 |
| Ninja | 1.11 or later | Generator used by the presets |
| Python | 3.10 or later (optional) | Standard library only: secret scan, dependency-direction and hygiene checks |

## Third-party libraries

None. The project uses only the C++ standard library and the Windows SDK.
SHA-256 (audit hash chain) and raw inflate (compressed market-data payloads)
are implemented in the repository.

## Install (example with winget)

```powershell
winget install Microsoft.VisualStudio.2022.BuildTools --override "--quiet --add Microsoft.VisualStudio.Workload.VCTools --includeRecommended"
winget install Kitware.CMake
winget install Ninja-build.Ninja
winget install Python.Python.3.12   # optional
```

## Runtime (live tools only)

The `live_*` executables in `live-transport/tools/` need broker endpoints and
credentials. These are supplied at run time through command-line flags and
environment variables (see `live-transport/include/live_transport/transport_config.hpp`
and `live-transport/README.md`). The repository contains no credentials, no
endpoints other than RFC 2606 reserved names, and no market data.

All unit tests run offline and need none of the above.

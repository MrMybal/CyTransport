# Local CyInsightLib update — 4 December 2026

[English](VALIDATION-2026-12-04.md) · [Français](VALIDATION-2026-12-04.fr.md) · [Reproduction](README.md#local-unpublished-updates)

CyTransport was rebuilt against the owner's local CyInsightLib working tree, including its
then-unpublished commit `6e7496f16cf5b31169fac6afca0e81165b6affbc`. That working tree was clean during
validation. No CyInsightLib source changes, downloads or pushes were needed.

The starting CyTransport revision was `a5315d1`. The local runtime was still version 0.1.0, but this update
adds dynamic sites, explicit scopes, logical coroutine tracks, scope-misuse diagnostics and extended
trace records. The existing transport instrumentation remains source-compatible.

## Local configuration

All new build configurations use `FETCHCONTENT_SOURCE_DIR_CYINSIGHTLIB` pointing directly at the
local source directory. CMake caches confirmed that directory as `CyInsightLib_SOURCE_DIR`;
no fetched source copy was created. Application and backend modules were rebuilt together.

The ignored `CMakeUserPresets.json` in this experiment defines:

| Preset | Instrumentation | CyTransport libraries | TLS | Configuration |
| --- | --- | --- | --- | --- |
| `insight-local-on` | ON | Shared | ON | RelWithDebInfo |
| `insight-local-off` | OFF | Shared | ON | RelWithDebInfo |
| `insight-local-debug` | ON | Shared | OFF | Debug |

These are machine-local presets; they contain the source and OpenSSL paths and are not committed.
Run the configure, build and test presets from `experiments/cyinsight`. See the README for the
portable command-line override. The published GitHub pin remains usable for other checkouts.

## Results

Windows x64, MSVC 19.40.33821, Visual Studio 2022 generator; existing OpenSSL 3.5.2 for TLS.
CyTransport and integration application warnings were treated as errors.

| Configuration | Passed checks |
| --- | --- |
| Local runtime, shared backends, tracing ON, TLS included | 13/13 CTest checks |
| Local runtime, shared backends, tracing OFF, TLS included | 8/8 CTest checks |
| Local runtime, shared backends, tracing ON, Debug without TLS | 12/12 CTest checks |
| Local CyInsightLib tests, installed consumer and script VM example | 4/4 CTest checks |
| Original GitHub runtime (`fc67532`), compatibility checks after harness adaptation | 6/6 CTest checks |

The existing live/file, manual collection, live-only, startup-failure, restart and buffer-overflow
checks pass. Four delivery modes are verified on each backend: 288 messages per TLS-enabled
workload, or 192 without TLS. The harness now also rejects nonzero `scope_errors` in live and file
diagnostics when that field is available. The same source still builds with the published runtime,
whose diagnostics do not yet expose it.

The runtime's own tests cover its new explicit-scope and track APIs. `CyInsightScriptVmExample`
also passes with dynamic script-function sites and coroutine tracks resumed across threads.
CyTransport itself continues to use its existing C++ scope instrumentation; no scripting engine
or coroutine scheduler was added to the transport library.

PE imports confirm that the application and all four backend DLLs resolve `CyInsightLib.dll` in
ON mode, with one runtime DLL in the build tree. OFF removes that dependency from all five binaries
and creates no capture. Normal captures are read back strictly, without recovery.

No regression or runtime defect was reproduced in these checks. This is a local Windows validation;
Linux, Android, macOS and the graphical CyInsights reader were not exercised in this update.
The original [2 December results](VALIDATION.md) remain available. No GitHub Actions were run.

## Published 0.1.1 follow-up

Later on 4 December, the update was published as
[CyInsightLib v0.1.1](https://github.com/MrMybal/CyInsightLib/tree/v0.1.1), at commit
`bc844721f2c1be0d037cc506be4f7d0d921329a4`. Its C++ sources and public headers are identical to the
local revision tested above; the release changes the CMake package version to 0.1.1 and updates
documentation and package-consumer version requirements.

The experiment now fetches `v0.1.1` by default, matching the current integration guide. New ON and
OFF build directories downloaded that tag directly from GitHub with an empty
`FETCHCONTENT_SOURCE_DIR_CYINSIGHTLIB`. Both checkouts resolved to the release commit above.
The optional local-source presets remain available for future unpublished work.

| GitHub 0.1.1 configuration | Passed checks |
| --- | --- |
| Shared backends, tracing ON, TLS included, RelWithDebInfo | 13/13 CTest checks |
| Shared backends, tracing OFF, TLS included, RelWithDebInfo | 1/1 workload integration check |
| Runtime tests, 0.1.1 installed-package consumer and script VM example | 4/4 CTest checks |

PE imports again confirm the runtime dependency in ON and its absence from the application and
all four backend DLLs in OFF. No runtime source fix was needed, and no GitHub Actions were launched.

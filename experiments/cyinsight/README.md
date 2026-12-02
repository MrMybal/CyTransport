# CyInsightLib integration experiment

[English](README.md) · [Français](README.fr.md) · [Validation results](VALIDATION.md)

This application tests one application-owned CyInsightLib session across CyTransport's Loopback,
encrypted UDP, Channels and optional TLS backends. It follows the
[integration guide](https://github.com/MrMybal/CyInsightLib/blob/main/docs/Integration.en.md),
pinning runtime revision `fc67532b4e4d4a848820e537b594ccb003ef3895` as recommended there.
The newer guide revision changes documentation, not the C++ runtime or CMake implementation.

The ordinary CyTransport build needs no CyInsight dependency. Instrumentation is private to the
implementation: no public API or header is changed. This experiment disables package installation;
it is a development integration, not an installed instrumentation API.

## Build and run

Run from the CyTransport repository root, with CMake 3.24+, a C++20 compiler, Git and access to the
private CyInsightLib repository. Keep credentials in your existing Git credential manager.

```sh
cmake -S experiments/cyinsight -B build/insight-on -DCMAKE_BUILD_TYPE=RelWithDebInfo -DBUILD_SHARED_LIBS=ON
cmake --build build/insight-on --config RelWithDebInfo
ctest --test-dir build/insight-on -C RelWithDebInfo --output-on-failure
```

CyTransport's libraries retain the `BUILD_SHARED_LIBS` choice; CyInsightLib is always shared.
One runtime DLL is placed beside the application and all backend DLLs on Windows. The application
owns the session and joins the backends' workers before stopping it. For Debug, use `--config Debug`
and `-C Debug`, or configure `CMAKE_BUILD_TYPE=Debug` with a single-configuration generator.

Add `-DCYTRANSPORT_BUILD_TLS=ON` to include TLS; provide a compatible OpenSSL 3 installation through
the usual `OPENSSL_ROOT_DIR` or toolchain settings. Match architecture, compiler and C/C++ runtime
between the application, backends, CyInsightLib and OpenSSL.

To reuse a local checkout without another download, add
`-DFETCHCONTENT_SOURCE_DIR_CYINSIGHTLIB=/absolute/path/to/CyInsightLib`, checked out at the pinned
revision. The default FetchContent route was also exercised against GitHub.

## Compare instrumentation ON and OFF

```sh
cmake -S experiments/cyinsight -B build/insight-off -DCMAKE_BUILD_TYPE=RelWithDebInfo -DBUILD_SHARED_LIBS=ON -DCYTRANSPORT_INSIGHT_TRACE=OFF
cmake --build build/insight-off --config RelWithDebInfo
ctest --test-dir build/insight-off -C RelWithDebInfo --output-on-failure
```

OFF uses the real CyInsight headers with `CYINSIGHTLIB_ENABLED=0`: macro arguments are not evaluated,
the same transport workload runs, and the application/backends have no CyInsight runtime dependency.
Like the guide's recipe, configuration still fetches the dependency and the default build can compile
its unused targets. OFF does not promise a first build without network access.

## What the tests check

Each workload sends one verified message per delivery mode and per frame: unreliable, sequenced,
reliable ordered and reliable unordered. There are 24 frames per backend: 48 frames / 192 messages
without TLS, or 72 frames / 288 messages with it. Test traffic stays on this machine; UDP uses its
default encryption. Ephemeral keys remain in memory and payloads contain generated test data.

| CTest check | Expected behavior |
| --- | --- |
| `CyTransport.Insight` | Application, backend, dispatch and channel scopes reach one live snapshot and one readable `.cytrace`; frames, logs, counters and file event totals match; no losses |
| `CyTransport.InsightStartFailure` | An invalid capture directory makes `Start` fail; all transport work still completes |
| `CyTransport.InsightManual` | Same validation with `background_thread=false` and explicit `Pump()` |
| `CyTransport.InsightRestart` | Two captures through the same session object; fresh frames and counters on restart |
| `CyTransport.InsightLiveOnly` | Empty file name collects live data without writing a capture |
| `CyTransport.InsightOverflow` | A two-event buffer intentionally overflows; losses agree between snapshot and complete, readable file |

The existing CyTransport suites and standalone public-header checks also build. OFF runs only the
workload integration check plus the existing suites; it verifies that no capture is written.
To rerun only the integration checks, add `-R CyTransport.Insight` to the CTest command.

## Captures and interpretation

Captures are written in the selected build directory: `integration.cytrace`, `manual.cytrace`,
`restart.cytrace`, `restart.cytrace.restart.cytrace` and `overflow.cytrace`. Open them in CyInsights;
the tests independently validate them using `CyInsightLib::Trace` with recovery disabled.
Build directories and their captures stay outside version control.

Frames are shared across the process. One application loop should own `CYI_FRAME_BEGIN/END`; worker
scopes join the active frame. Separate backend loops must not each drive overlapping frame boundaries.
Scope durations are elapsed time, so `App/Exchange` includes waiting for the transport callbacks.

Collection is bounded: watch `dropped`, `oversized`, `live_dropped`, `history_misses` and `error`.
The normal test uses larger buffers than CyInsightLib's defaults to retain all instrumented work;
the overflow test deliberately checks the loss path. A manual collector in a long-running application
must call `Pump()` regularly, outside measured work. This small experiment can pump after its workload
because its buffers are sized to retain it.

Windows x64 validation is documented in [VALIDATION.md](VALIDATION.md). This experiment has not yet
been validated on Linux, Android, macOS or with the CyInsights graphical reader. It does not measure
profiling overhead. CyTransport and [CyInsightLib](https://github.com/MrMybal/CyInsightLib/blob/fc67532b4e4d4a848820e537b594ccb003ef3895/LICENSE)
are MIT licensed; dependency sources and binaries are not vendored here.

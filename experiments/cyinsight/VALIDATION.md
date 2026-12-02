# CyInsightLib integration validation — 2 December 2026

[English](VALIDATION.md) · [Français](VALIDATION.fr.md) · [Reproduction](README.md)

No CyInsightLib runtime defect or CyTransport regression was reproduced in this Windows integration.
The experiment was validated on `codex/cyinsight-integration`, based on CyTransport `a685a9d`.
It remains opt-in and does not publish an installed tracing API.

## Revisions and environment

- Guide: CyInsightLib `main`, commit `3f8c9f4273372006e6fb051f60b3a90e4671e704`.
- Runtime: guide-pinned `fc67532b4e4d4a848820e537b594ccb003ef3895`.
  Comparison with the guide revision found no C++ or CMake changes.
- Windows x64, MSVC 19.40.33821, Visual Studio 2022 generator; warnings treated as errors for
  CyTransport and the integration application. Public headers compiled individually.
- TLS configurations use the existing OpenSSL 3.5.2 installation. No dependencies were installed
  system-wide. Debug coverage uses Loopback, UDP and Channels; TLS coverage uses RelWithDebInfo.

## Results

| Configuration | Passed checks |
| --- | --- |
| Normal CyTransport build, no CyInsight dependency, TLS included | 7/7 existing CTest suites |
| Static CyTransport libraries, shared CyInsight runtime, RelWithDebInfo, TLS included | 7/7 existing suites and 6/6 integration checks, run separately |
| Four shared CyTransport libraries, one shared runtime, RelWithDebInfo | 13/13 CTest checks |
| Four shared CyTransport libraries, tracing OFF, RelWithDebInfo | 8/8 CTest checks |
| Three shared CyTransport libraries, tracing ON, Debug, TLS disabled | 12/12 CTest checks |
| CyInsightLib's own shared-runtime tests, RelWithDebInfo | 3/3 checks, including disabled macros and installed-package consumer |

The capture and session-restart checks also passed ten consecutive runs each with the shared
libraries. All four delivery modes were exercised on every enabled backend. One TLS-enabled
reference capture held 2,533 events from 11 threads, 72 complete frames and 288 verified messages,
with no reported loss. Timing-dependent event counts can differ between runs.

Live data and strict file re-reading checked application/backend/channel/dispatch scopes, scope
durations, complete frames, logs, the exact received-message counter, event totals and collection
error/loss fields. Manual collection, live-only mode and restarting the same session also passed.
When file creation failed, all 288 transport messages still arrived. With a deliberately saturated
two-event buffer, losses were reported consistently and the capture remained complete and readable.

PE import inspection found `CyInsightLib.dll` in the application and all four backend DLLs when
ON, with exactly one runtime DLL in the build tree. OFF removed that dependency from all five
binaries, evaluated no disabled-macro arguments and produced no capture.

The shared ON configuration used the real GitHub FetchContent download at the pinned revision.
Other configurations reused the local source override. Normal CyTransport configuration generated
its package exports without fetching or linking CyInsightLib.

## Integration constraints

The application must own one session, close measured scopes and join producers before stopping
or unloading modules. All shared modules must resolve the same runtime with compatible compiler,
architecture and C/C++ runtime settings. CyTransport implementations never start sessions or files.

Frames are process-wide, not per worker or per backend. One application loop must drive their
boundaries. Bounded collection can drop events; applications must monitor the loss/error fields
and size buffers or pump a manual collector often enough. OFF removes runtime linkage, but the
guide's FetchContent recipe can still download and build unused dependency targets.

This validation covers local Windows traffic. Linux, Android, macOS, sanitizers, graphical display
in CyInsights, real NAT paths and instrumentation overhead were not tested in this experiment.
No GitHub Actions were run. Captures, downloaded sources and build artifacts remain ignored.

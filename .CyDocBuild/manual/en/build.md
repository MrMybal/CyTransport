---
id: build
title: Build and integrate
description: Configure CMake, select components and consume an installed package.
section: Start here
order: 10
revision: 3
parent: overview
previous: overview#start
next: quickstart#example
---

## Requirements {#requirements}

- CMake 3.24 or newer.
- A C++20 compiler and standard library. `std::expected`, `std::format` and `std::jthread` are not
  used.

## Build and test the C++ library {#build}

```sh
cmake --preset dev
cmake --build --preset dev
ctest --preset dev
```

| Option | Default | Effect |
| --- | --- | --- |
| `CYTRANSPORT_BUILD_LOOPBACK` | `ON` | Build `CyTransport::Loopback`. |
| `CYTRANSPORT_BUILD_UDP` | `ON` | Build `CyTransport::Udp` using system sockets. |
| `CYTRANSPORT_BUILD_CHANNELS` | `ON` | Build `CyTransport::Channels`. |
| `CYTRANSPORT_BUILD_TLS` | `OFF` | Build `CyTransport::Tls`. Needs OpenSSL 3; nothing is downloaded. |
| `CYTRANSPORT_BUILD_TESTS` | `ON` when top-level | Build the unit tests. |
| `CYTRANSPORT_BUILD_EXAMPLES` | `ON` when top-level | Build the programs of `examples/`. |
| `CYTRANSPORT_INSTALL` | `ON` when top-level | Generate the install and package rules. |
| `CYTRANSPORT_WARNINGS_AS_ERRORS` | `OFF` | Fail the build on a warning. |

Android uses the NDK toolchain file; the `android-arm64` preset expects `ANDROID_NDK_HOME` and Ninja.

## Integrate an installed package {#integrate}

Installed package:

```sh
cmake --preset release
cmake --build --preset release
cmake --install build/release --config Release --prefix <prefix>
```

```cmake
find_package(CyTransport 0.1 CONFIG REQUIRED)                   # the contract
find_package(CyTransport 0.1 CONFIG REQUIRED COMPONENTS Loopback) # the contract and the loopback
find_package(CyTransport 0.1 CONFIG REQUIRED COMPONENTS Tls)      # the contract and TLS over TCP

find_package(CyTransport 0.1 CONFIG REQUIRED COMPONENTS Udp Channels)

target_link_libraries(cyptchat PUBLIC CyTransport::CyTransport)
target_link_libraries(cyptchat_tests PRIVATE CyTransport::Loopback)
```

As a subdirectory (tests, examples and install rules are then off by default):

```cmake
add_subdirectory(external/CyTransport)
target_link_libraries(cyptchat PUBLIC CyTransport::CyTransport)
```

`tests/package` is a stand-alone consumer that checks the installed package.

## Enable TLS {#tls-build}

Install OpenSSL 3 for the same architecture and runtime as your C++ toolchain. CMake never
downloads it. With a package already discoverable through `CMAKE_PREFIX_PATH`, configure:

```sh
cmake --preset dev -DCYTRANSPORT_BUILD_TLS=ON
cmake --build --preset dev
ctest --preset dev
```

If discovery needs help, pass `-DOPENSSL_ROOT_DIR=<openssl-prefix>` using the real installation
prefix, or use your vcpkg toolchain. Keep separate build directories for different compilers and
static/shared configurations. Set `-DBUILD_SHARED_LIBS=ON` to build shared backends. The TLS
target's compile definitions describe DLL import/export automatically.

To install a TLS-enabled package, configure the `release` preset with
`-DCYTRANSPORT_BUILD_TLS=ON`, build and install it as above. An installed package containing TLS
also requires OpenSSL to be discoverable when a consumer loads the package.

## Examples and scope {#examples}

`CyTransportLoopbackDemo` is built when Loopback and examples are enabled. The TLS examples build
`CyTransportTlsIdentity`. UDP examples include `CyTransportUdpGameDemo` and `CyTransportUdpBench`.
With a single-configuration generator, executables are in the build's
`bin/`; Visual Studio adds `Debug/` or `Release/` beneath it.

Windows covers all backends. Contract, Loopback, UDP and Channels also have Linux x64 and
Android arm64 coverage; TLS is currently covered on Windows and needs a matching OpenSSL build
for other targets. macOS remains unverified. The CyInsight integration has Windows x64 validation.


## Collect debug traces {#debug}

The optional application in `experiments/cyinsight` fetches CyInsightLib `v0.1.1` from GitHub.
Configure it separately from the normal library build:

```sh
cmake -S experiments/cyinsight -B build/insight-trace -DCMAKE_BUILD_TYPE=Debug -DBUILD_SHARED_LIBS=ON -DFETCHCONTENT_SOURCE_DIR_CYINSIGHTLIB=
cmake --build build/insight-trace --config Debug
ctest --test-dir build/insight-trace -C Debug
```

The application owns one session shared by its backends. Its checks write `integration.cytrace`
in the build directory and validate live snapshots and capture contents. Open the capture in
CyInsights to inspect timings. Use a separate directory with `-DCYTRANSPORT_INSIGHT_TRACE=OFF` to
compare the same workload without runtime linkage. Normal CyTransport builds do not need CyInsightLib.
See the [integration README](https://github.com/MrMybal/CyTransport/blob/main/experiments/cyinsight/README.md)
for TLS, local-source overrides and collection modes.

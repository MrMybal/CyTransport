---
id: build
title: Build and integrate
description: Configure CMake, select components and consume an installed package.
section: Start here
order: 10
revision: 2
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
`CyTransportTlsIdentity`. With a single-configuration generator, executables are in the build's
`bin/`; Visual Studio adds `Debug/` or `Release/` beneath it.

Windows supports both backends. The contract and Loopback also work with GCC/Clang on Linux;
the TLS backend's current compilation coverage is Windows. Android has compile coverage for
the contract/Loopback; TLS needs a matching OpenSSL build before linking. macOS is an intended
target without compilation coverage yet.

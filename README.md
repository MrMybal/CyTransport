<table width="100%">
  <tr>
    <td width="300" align="left" valign="top">
      <a href="Documentation/Documentation.html#/en/overview">Manual</a><br>
      <a href="https://github.com/MrMybal/CyTransport">GitHub</a><br><br>
      <sub>README</sub><br>
      <a href="README.md">English</a> · <a href="README.fr.md">Français</a>
    </td>
    <td width="400" align="center" valign="middle">
      <strong>CyTransport</strong><br><sub>C++20</sub>
    </td>
    <td width="300" align="right" valign="top">
      <p><sub>Library license</sub><br><a href="LICENSE"><strong>MIT</strong></a></p>
      <p><sub>Version</sub><br><a href="VERSION.md"><strong>0.1.1</strong></a><br><strong>IN DEVELOPMENT</strong></p>
    </td>
  </tr>
</table>

<h1 align="center">CyTransport</h1>


The C++20 transport contract of the CyLink ecosystem. Build application protocols against
authenticated peer sessions, multiplexed byte streams and per-channel datagrams, then select
the backend in your application. The header-only contract uses the standard library alone.

> **IN DEVELOPMENT · 0.1.1**
>
> Interfaces may change between minor versions. Read the [changes and known limitations](VERSION.md)
> before integrating this source version.

## What it provides

| CMake target | Role | Dependencies |
| --- | --- | --- |
| `CyTransport::CyTransport` | Header-only interfaces and value types | C++20 standard library |
| `CyTransport::Loopback` | In-memory transport for local wiring and protocol tests | Contract, threads |
| `CyTransport::Tls` | Optional TLS 1.3 over TCP transport | Contract, OpenSSL 3, threads |

- Multiplex reliable streams with protocol IDs, priorities and flow control.
- Handle all-or-nothing sends through `BufferFull` and `onWritable`.
- Share a session between datagram users through per-channel handlers.
- Select Loopback without sockets, or TLS with certificate fingerprint pinning.
- Reuse a Syncthing certificate/key pair to keep the same peer identity.

TLS datagrams are framed in TCP and share its head-of-line blocking. The TLS backend has no
NAT traversal or relay. QUIC and Syncthing tunnel backends are separate projects.

## Manual

Open [Documentation/Documentation.html](Documentation/Documentation.html#/en/overview) from a local
checkout. Keep the complete `Documentation/` folder together. The searchable reader includes
English and French guides, public API reference, flow-control rules, TLS identity setup and the
wire protocol. Guided reading paths, section-aware search, expandable diagrams and a text-accessible
API object graph help you find the right explanation; reading needs no server or Node.js.

---

## Installation

CyTransport is currently distributed as source. Use a C++20 compiler and CMake 3.24 or newer.
The contract and Loopback need no external library. Install OpenSSL 3 separately to enable TLS;
CMake configuration does not download dependencies.

Windows supports both backends. GCC/Clang on Linux cover the contract and Loopback; TLS compilation
coverage is currently Windows. See the [platform scope](VERSION.md#platform-scope) for Android
and macOS limits.

## Source, build and integration

```sh
git clone https://github.com/MrMybal/CyTransport.git
cd CyTransport
cmake --preset dev
cmake --build --preset dev
ctest --preset dev
```

To include TLS, install a matching OpenSSL 3 build and configure with:

```sh
cmake --preset dev -DCYTRANSPORT_BUILD_TLS=ON
```

If needed, supply `OPENSSL_ROOT_DIR`, `CMAKE_PREFIX_PATH` or a vcpkg toolchain. TLS stays off by
default. Link only the components your application uses:

```cmake
add_subdirectory(external/CyTransport)
target_link_libraries(myapp PRIVATE CyTransport::CyTransport)
target_link_libraries(myapp PRIVATE CyTransport::Loopback)
# With CYTRANSPORT_BUILD_TLS=ON:
# target_link_libraries(myapp PRIVATE CyTransport::Tls)
```

Include `<CyTransport/CyTransport.hpp>` for the shared interfaces. Backend headers live under
`CyTransport/Loopback/` and `CyTransport/Tls/`. The manual covers
[installation and package exports](Documentation/Documentation.html#/en/build),
[the first exchange tutorial](Documentation/Documentation.html#/en/quickstart/example), and
[callback ownership](Documentation/Documentation.html#/en/contract/lifetime).

---

## License

CyTransport uses the [MIT license](LICENSE), copyright 2026 Cyberalien.

| Library · source | License · terms | Use / scope |
| --- | --- | --- |
| [OpenSSL 3](https://github.com/openssl/openssl) | [Apache-2.0](.CyDocBuild/assets/notices/OpenSSL-3.5.2-Apache-2.0.txt) | External dependency of the optional TLS backend; neither bundled nor required by Loopback |
| [CyDoc 0.2.0](https://github.com/MrMybal/CyDoc) | [MIT](.CyDocBuild/assets/notices/CyDoc-MIT.txt) | Generated documentation reader; independent of the C++ runtime |
| [marked](https://github.com/markedjs/marked) | [MIT](.CyDocBuild/assets/notices/marked-MIT.txt) | Documentation Markdown compilation |
| [PrismJS](https://github.com/PrismJS/prism) | [MIT](.CyDocBuild/assets/notices/PrismJS-MIT.txt) | Documentation code highlighting during generation |
| [esbuild](https://github.com/evanw/esbuild) | [MIT](.CyDocBuild/assets/notices/esbuild-MIT.txt) | Documentation bundling during generation |

Retain the full notices for the components distributed with your application, including the
actual OpenSSL build when TLS is linked. The table is an index of components, not a substitute
for their complete notices.

## References

- [English manual](Documentation/Documentation.html#/en/overview) · [French manual](Documentation/Documentation.html#/fr/overview)
- [Version notes and limitations](VERSION.md)
- [TLS wire specification](docs/TlsWireProtocol.md)
- [Source repository](https://github.com/MrMybal/CyTransport)
- [Issue tracker](https://github.com/MrMybal/CyTransport/issues)

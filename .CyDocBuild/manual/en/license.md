---
id: license
title: License and components
description: Distinguish the project license, optional TLS dependency and documentation tools.
section: Reference
order: 80
revision: 2
previous: troubleshooting
next:
---

## Project license {#project}

CyTransport is licensed under the MIT license, copyright 2026 Cyberalien. Preserve the copyright
and permission notice in copies or substantial portions of the software. The full project
license is in the repository's `LICENSE` file.

## Components {#components}

| Component | License | Scope |
| --- | --- | --- |
| CyTransport | MIT | Contract, Loopback and TLS backend source code |
| OpenSSL 3 | Apache-2.0 | External dependency of the optional TLS backend; not required by the contract or Loopback |
| CyDoc 0.2.0 | MIT | This generated documentation reader; separate from the C++ runtime |
| marked, PrismJS, esbuild | MIT | Documentation compilation and bundling tools; not C++ dependencies |

Full notices are distributed under `DocData/assets/notices/` beside this reader. When distributing
a TLS-linked application, retain the notices belonging to the OpenSSL build you actually ship.
The component index does not replace those full notices.

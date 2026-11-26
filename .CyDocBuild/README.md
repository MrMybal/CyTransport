# Build the CyTransport manual

The complete public reader is `../Documentation/Documentation.html`. Reading it requires no
Node.js, server, account or GitHub Actions workflow.

Author English pages under `manual/en/` and complete French translations under `manual/fr/`.
Keep page IDs, parent IDs and explicit anchors identical across languages. Increase `revision`
and update the corresponding French `sourceRevision` together. Change source Markdown and
regenerate; do not edit `Documentation/DocData/` by hand.

Generation uses Node.js 22+ and the official **CyDoc 0.1.0** built checkout from
[MrMybal/CyDoc](https://github.com/MrMybal/CyDoc). Follow that checkout's build instructions to
install its dependencies and build its `dist/`. Do not install an unrelated registry package
named `cydoc`.

By default the generator expects CyDoc beside CyTransport. Set `CYDOC_ROOT` to another built
checkout when needed. Then run from this directory:

```sh
npm run build
npm run check
```

Both commands validate and regenerate `../Documentation/`. The wrapper copies CyDoc's tooling
under the ignored `internal/toolchain/` and references its existing dependencies. It does not
change the original checkout. This Node.js tooling is separate from the C++ CMake build.

Open the exported HTML directly through a file URL. Check English/French navigation, search,
deep links and narrow layouts before committing the complete `Documentation/` export. Keep
working notes, screenshots and validation reports under ignored `internal/`, outside the manual.
Do not add workflow files or dispatch GitHub Actions to build the documentation.

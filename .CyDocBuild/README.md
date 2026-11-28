# Build the CyTransport manual

The complete public reader is `../Documentation/Documentation.html`. Reading it requires no
Node.js, server, account or GitHub Actions workflow.

Author English pages under `manual/en/` and complete French translations under `manual/fr/`.
Keep page IDs, parent IDs and explicit anchors identical across languages. Increase `revision`
and update the corresponding French `sourceRevision` together. Change source Markdown and
regenerate; do not edit `Documentation/DocData/` by hand.

Generation uses Node.js 22+, Git, and the official **CyDoc 0.2.0** checkout from
[MrMybal/CyDoc](https://github.com/MrMybal/CyDoc), pinned to commit `9837f81` in
`cydoc-toolchain.json`. Install that checkout's development dependencies with `npm ci`.
The wrapper compiles its TypeScript reader in the private cache, so a pre-existing `dist/`
is not required. Do not install an unrelated registry package named `cydoc`.

By default the generator expects CyDoc beside CyTransport. Set `CYDOC_ROOT` to another built
checkout when needed. Then run from this directory:

```sh
npm run build
npm run check
```

Both commands validate and regenerate `../Documentation/`. The wrapper verifies the pinned
revision and clean toolchain sources, copies them under an ignored versioned `internal/` cache,
and references the checkout's existing dependencies. It does not
change the original checkout. This Node.js tooling is separate from the C++ CMake build.

Page parents define the navigation tree; `previous` and `next` define the guided reading path.
Preserve existing page, heading, code and media IDs. Use matching destinations in both languages,
and validate the entire export when moving a topic. Static diagrams need no module; the public
API object map uses only the optional `graph` module. No mesh dependency is shipped.

Open the exported HTML directly through a file URL. Check English/French navigation, search,
deep links and narrow layouts before committing the complete `Documentation/` export. Keep
working notes, screenshots and validation reports under ignored `internal/`, outside the manual.
Do not add workflow files or dispatch GitHub Actions to build the documentation.

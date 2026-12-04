import { cp, mkdir, readFile, realpath, symlink, writeFile } from 'node:fs/promises';
import { dirname, join, resolve } from 'node:path';
import { fileURLToPath } from 'node:url';
import { spawnSync } from 'node:child_process';

const workspace = dirname(fileURLToPath(import.meta.url));
const command = process.argv[2] || 'build';
if (!['build', 'check'].includes(command)) throw new Error('Use build or check. Both regenerate the export.');
if (Number(process.versions.node.split('.')[0]) < 22) throw new Error('Node.js 22 or newer is required.');

const checkout = resolve(process.env.CYDOC_ROOT || join(workspace, '../../CyDoc'));
const metadata = JSON.parse(await readFile(join(checkout, 'package.json'), 'utf8'));
const pinned = JSON.parse(await readFile(join(workspace, 'cydoc-toolchain.json'), 'utf8'));
if (metadata.name !== 'cydoc' || metadata.version !== pinned.version ||
    metadata.repository?.url !== 'git+https://github.com/MrMybal/CyDoc.git') {
  throw new Error(`CYDOC_ROOT must identify the official CyDoc ${pinned.version} checkout.`);
}
const revision = spawnSync('git', ['-c', `safe.directory=${checkout.replaceAll('\\', '/')}`,
  '-C', checkout, 'rev-parse', 'HEAD'], { encoding: 'utf8' });
if (revision.status !== 0 || revision.stdout.trim() !== pinned.commit) {
  throw new Error(`CyDoc must be checked out at ${pinned.commit}.`);
}
const clean = spawnSync('git', ['-c', `safe.directory=${checkout.replaceAll('\\', '/')}`,
  '-C', checkout, 'diff', '--quiet', 'HEAD', '--', 'src', 'tools', 'web', 'tsconfig.json', 'package.json']);
if (clean.status !== 0) throw new Error('The pinned CyDoc toolchain has local source changes.');

// Compile the pinned reader in a private cache; never modify the CyDoc checkout.
const toolchain = join(workspace, `internal/toolchain-${pinned.version}-${pinned.commit.slice(0, 7)}`);
await mkdir(toolchain, { recursive: true });
for (const directory of ['src', 'tools', 'web']) {
  await cp(join(checkout, directory), join(toolchain, directory), { recursive: true });
}
await cp(join(checkout, 'package.json'), join(toolchain, 'package.json'));
await cp(join(checkout, 'tsconfig.json'), join(toolchain, 'tsconfig.json'));
const readerPath = join(toolchain, 'web/reader.html');
const readerTemplate = (await readFile(readerPath, 'utf8'))
  .replace('<html lang="fr">', '<html lang="en">')
  .replace(/<meta name="description" content="[^"]*">/,
    '<meta name="description" content="CyTransport 0.1.2: C++20 networking with Loopback, encrypted UDP, TLS/TCP and message channels.">')
  .replace(/^\s*<link rel="icon"[^>]*>\r?\n/m, '')
  .replace('<title>CyDoc — Documentation</title>', '<title>CyTransport — Documentation</title>')
  .replace('Activez JavaScript pour utiliser le lecteur de documentation CyDoc.',
    'Enable JavaScript to read the CyTransport manual.');
await writeFile(readerPath, readerTemplate);
const dependencyLink = join(toolchain, 'node_modules');
const dependencies = await realpath(join(checkout, 'node_modules'));
try {
  if (await realpath(dependencyLink) !== dependencies) throw new Error('The cached toolchain points to another dependency directory.');
} catch (error) {
  if (error.code !== 'ENOENT') throw error;
  await symlink(dependencies, dependencyLink, process.platform === 'win32' ? 'junction' : 'dir');
}
const compiled = spawnSync(process.execPath,
  [join(dependencies, 'typescript/bin/tsc'), '--project', join(toolchain, 'tsconfig.json')],
  { cwd: toolchain, stdio: 'inherit' });
if (compiled.error) throw compiled.error;
if (compiled.status !== 0) process.exit(compiled.status || 1);

const built = spawnSync(process.execPath,
  [join(toolchain, 'tools/cli.mjs'), command, join(workspace, 'cydoc.config.json')],
  { cwd: workspace, stdio: 'inherit' });
if (built.error) throw built.error;
if (built.status !== 0) process.exit(built.status || 1);
await writeFile(join(workspace, '../Documentation/DocAI.md'),
  await readFile(join(workspace, 'DocAI.md')));

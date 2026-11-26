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
if (metadata.name !== 'cydoc' || metadata.version !== '0.1.0' ||
    metadata.repository?.url !== 'git+https://github.com/MrMybal/CyDoc.git') {
  throw new Error('CYDOC_ROOT must identify a built official CyDoc 0.1.0 checkout.');
}

// CyDoc's exporter refreshes its dist/viewer.css. Use a private toolchain copy so the
// documentation build never changes the original CyDoc checkout.
const toolchain = join(workspace, 'internal/toolchain');
await mkdir(toolchain, { recursive: true });
for (const directory of ['dist', 'tools', 'web']) {
  await cp(join(checkout, directory), join(toolchain, directory), { recursive: true });
}
await cp(join(checkout, 'package.json'), join(toolchain, 'package.json'));
const readerPath = join(toolchain, 'web/reader.html');
const readerTemplate = (await readFile(readerPath, 'utf8'))
  .replace('<html lang="fr">', '<html lang="en">')
  .replace(/<meta name="description" content="[^"]*">/,
    '<meta name="description" content="CyTransport 0.1.1: C++20 transport contract, Loopback and TLS over TCP.">')
  .replace(/^\s*<link rel="icon"[^>]*>\r?\n/m, '')
  .replace('<title>CyDoc — Documentation</title>', '<title>CyTransport — Documentation</title>')
  .replace('Activez JavaScript pour utiliser le lecteur de documentation CyDoc.',
    'Enable JavaScript to read the CyTransport manual.');
await writeFile(readerPath, readerTemplate);
await mkdir(join(toolchain, 'src'), { recursive: true });
await cp(join(checkout, 'src/viewer.css'), join(toolchain, 'src/viewer.css'));
const dependencyLink = join(toolchain, 'node_modules');
const dependencies = await realpath(join(checkout, 'node_modules'));
try {
  if (await realpath(dependencyLink) !== dependencies) throw new Error('The cached toolchain points to another dependency directory.');
} catch (error) {
  if (error.code !== 'ENOENT') throw error;
  await symlink(dependencies, dependencyLink, process.platform === 'win32' ? 'junction' : 'dir');
}

const built = spawnSync(process.execPath,
  [join(toolchain, 'tools/cli.mjs'), command, join(workspace, 'cydoc.config.json')],
  { cwd: workspace, stdio: 'inherit' });
if (built.error) throw built.error;
if (built.status !== 0) process.exit(built.status || 1);
await writeFile(join(workspace, '../Documentation/DocAI.md'),
  await readFile(join(workspace, 'DocAI.md')));

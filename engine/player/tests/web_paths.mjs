// web_paths.mjs <folder> <host folder>...: no file of a web runtime or a built web game names a folder of the build host or a temporary file of the linker.
import { existsSync, readdirSync, readFileSync } from 'node:fs';
import { homedir } from 'node:os';
import { join } from 'node:path';

const [folder, ...roots] = process.argv.slice(2);
const hosts = [...roots, homedir()].map(root => root.replace(/\/+$/, '')).filter(Boolean).map(root => root + '/');
const temporary = /\btmp[a-z0-9_]{8}\.js\b/;
const found = [];
let files = 0;
for (const entry of readdirSync(folder, { recursive: true, withFileTypes: true })) {
  if (!entry.isFile()) continue;
  const path = join(entry.parentPath, entry.name);
  const bytes = readFileSync(path);
  ++files;
  for (const host of hosts) if (bytes.includes(host)) found.push(`${path} names ${host}`);
  const name = /\.(m?js|html|json|txt)$/.test(entry.name) && temporary.exec(bytes.toString('latin1'));
  if (name) found.push(`${path} names the temporary file ${name[0]}`);
}
if (!existsSync(join(folder, 'jage-player.js'))) found.push(`${folder} has no jage-player.js`);
if (found.length) {
  console.error(found.join('\n'));
  process.exit(1);
}
console.log(`${files} files name no folder of the build host`);

// Runs every entry of a WGSL text index on the browser's adapter, one browser per entry, several at once.
// usage: node wgsl_adapter_census.mjs <web_run.mjs> <chrome> <folder with wgsl_adapter_run.html and the texts> <index.tsv> <out.tsv> [--sw] [--jobs n] [--only substring] [--wait ms]
// index.tsv rows: source file, entry, stage, slang-ok, text file. --sw asks Chrome for its software adapter on a host with a GPU.
import { spawn } from 'node:child_process';
import fs from 'node:fs';

const [harness, chrome, folder, index, outFile, ...rest] = process.argv.slice(2);
const sw = rest.includes('--sw');
const arg = (n, d) => { const i = rest.indexOf(n); return i >= 0 ? rest[i + 1] : d; };
const jobs = Number(arg('--jobs', 4)), only = arg('--only', ''), wait = Number(arg('--wait', 20000));
const rows = fs.readFileSync(index, 'utf8').split('\n').map(l => l.split('\t')).filter(f => f.length >= 5 && f[3] === 'slang-ok' && (!only || f.join(' ').includes(only)));
const out = fs.createWriteStream(outFile);
let next = 0, done = 0;
function one() {
  if (next >= rows.length) return;
  const [file, entry, stage, , text] = rows[next++];
  const args = [harness, '--chrome', chrome, '--timeout', String(Math.ceil(wait / 1000) + 25)];
  if (sw) args.push('--flag', '--use-webgpu-adapter=swiftshader', '--flag', '--enable-unsafe-swiftshader');
  args.push(folder, 'wgsl_adapter_run.html', `file=${encodeURIComponent(text)}&stage=${stage}&wait=${wait}`);
  const p = spawn(process.execPath, args, { stdio: ['ignore', 'pipe', 'pipe'] });
  let log = '';
  p.stdout.on('data', d => { log += d; });
  p.stderr.on('data', d => { log += d; });
  p.on('exit', c => {
    const result = (/^RESULT .*$/m.exec(log) || ['RESULT none'])[0];
    const errors = [...log.matchAll(/^(ERROR .*|\[exception\].*|SKIP .*|web_run: .*)$/mg)].map(m => m[0].slice(0, 300)).slice(0, 2).join(' | ');
    out.write([file, entry, stage, c, result, errors].join('\t') + '\n');
    if (++done % 20 === 0 || done === rows.length) console.log(`${done} of ${rows.length}`);
    one();
  });
}
for (let i = 0; i < jobs; ++i) one();

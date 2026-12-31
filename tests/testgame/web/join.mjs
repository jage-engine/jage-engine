// One world for pages and desktop clients (manual 25, "Browser clients"): starts a native server on UDP, WebSocket and WebTransport, joins it with a
// native client over UDP and with two pages in the pinned Chrome, and compares their resting state line by line. A page of a third origin is refused.
// usage: node join.mjs --jage <native jage> --chrome <binary> [--seconds <s>] <folder> <page>
import { execFileSync, spawn } from 'node:child_process';
import { randomBytes } from 'node:crypto';
import fs from 'node:fs';
import http from 'node:http';
import os from 'node:os';
import path from 'node:path';
import { fileURLToPath } from 'node:url';

const o = { seconds: 60, rest: [] };
for (let i = 2; i < process.argv.length; ++i) {
  const a = process.argv[i];
  if (a === '--jage' || a === '--chrome' || a === '--seconds') o[a.slice(2)] = process.argv[++i];
  else o.rest.push(a);
}
const [folder, page] = o.rest;
if (!o.jage || !o.chrome || !folder || !page) { console.error('usage: node join.mjs --jage <native jage> --chrome <binary> [--seconds <s>] <folder> <page>'); process.exit(2); }

const kNpcs = 12, kStopAt = 40 * 30, kGhosts = kNpcs + 3;  // the ships of the three clients that are let in
const temp = fs.mkdtempSync(path.join(os.tmpdir(), 'jage-join-'));
const key = path.join(temp, 'token.key');
fs.writeFileSync(key, randomBytes(32).toString('hex'), { mode: 0o600 });
const children = [];
const listen = server => new Promise(resolve => server.listen(0, '127.0.0.1', () => resolve(server.address().port)));

// a child whose output is kept by line, each printed with its name
function start(name, command, args) {
  const child = { name, lines: [], waiting: [] };
  child.process = spawn(command, args, { stdio: ['ignore', 'pipe', 'pipe'] });
  children.push(child);
  for (const stream of [child.process.stdout, child.process.stderr]) {
    let rest = '';
    stream.on('data', data => {
      const parts = (rest + data).split(/\r?\n/);
      rest = parts.pop();
      for (const line of parts) {
        child.lines.push(line);
        console.log('[' + name + '] ' + line);
        child.waiting = child.waiting.filter(wait => !wait(line));
      }
    });
  }
  child.ended = new Promise(resolve => child.process.on('exit', code => resolve(code)));
  return child;
}
const line = (child, pattern) => new Promise((resolve, reject) => {
  const wait = text => { const m = pattern.exec(text); if (m) resolve(m); return !!m; };
  if (child.lines.some(wait)) return;
  child.waiting.push(wait);
  child.ended.then(code => reject(Error(child.name + ' ended with ' + code + ' before ' + pattern)));
});
async function end(code, why) {
  if (why) console.error('join: ' + why);
  for (const c of children) if (c.process.exitCode === null) c.process.kill();
  await Promise.all(children.map(c => c.ended));
  fs.rmSync(temp, { recursive: true, force: true });
  process.exit(code);
}
setTimeout(() => end(124, 'not finished in time'), (Number(o.seconds) + 180) * 1000).unref();

// the pages' ports are known before the server starts: it names their origins
const reserve = await Promise.all([0, 1, 2].map(async () => { const s = http.createServer(); const port = await listen(s); await new Promise(r => s.close(r)); return port; }));
const origins = reserve.map(port => 'http://127.0.0.1:' + port);

try {
  const server = start('server', o.jage, ['net', 'session', 'host', '--bind', '127.0.0.1:0', '--key', 'file:' + key, '--websocket', '0', '--webtransport', '0', '--web-host', '127.0.0.1',
    '--web-origin', origins[0], '--web-origin', origins[1], '--npcs', String(kNpcs), '--stop-at', String(kStopAt), '--seconds', String(Number(o.seconds) + 170)]);
  const address = (await line(server, /^listening on (\S+)$/))[1];
  const ws = (await line(server, /^listening for pages on (ws:\S+)$/))[1];
  const wt = (await line(server, /^listening for pages on (https:\S+)$/))[1];

  // the account service: another origin than the pages', which it names, and a login each ticket needs
  const login = randomBytes(16).toString('hex');
  let issued = 0;
  const accounts = http.createServer((req, res) => {
    const cors = { 'Access-Control-Allow-Origin': origins.includes(req.headers.origin) ? req.headers.origin : 'null', 'Access-Control-Allow-Headers': 'authorization, content-type', 'Access-Control-Allow-Methods': 'POST' };
    if (req.method === 'OPTIONS') { res.writeHead(204, cors); res.end(); return; }
    let body = '';
    req.on('data', d => { body += d; }).on('end', () => {
      if (req.method !== 'POST' || req.url !== '/ticket' || req.headers.authorization !== 'Bearer ' + login || !JSON.parse(body).endpoint) { res.writeHead(401, cors); res.end('{"error":"unknown"}'); return; }
      const file = path.join(temp, 'ticket-' + ++issued);
      execFileSync(o.jage, ['net', 'token', '--key', 'file:' + key, '--server', address, '--timeout', '20', '--out', file]);
      res.writeHead(200, { ...cors, 'content-type': 'application/octet-stream' });
      res.end(fs.readFileSync(file));
    });
  });
  const tickets = 'http://127.0.0.1:' + await listen(accounts) + '/ticket';

  const desktop = start('udp', o.jage, ['net', 'session', 'join', address, '--key', 'file:' + key, '--stop-at', String(kStopAt), '--seconds', String(o.seconds)]);
  const open = (name, port, endpoint, seconds) => start(name, process.execPath, [fileURLToPath(new URL('../../../tools/ci/web_run.mjs', import.meta.url)), '--chrome', o.chrome, '--port', String(port),
    '--timeout', String(Number(o.seconds) + 120), folder, page, [tickets, login, endpoint, '--stop-at', kStopAt, '--seconds', seconds].map(a => 'arg=' + encodeURIComponent(a)).join('&')]);
  const pages = [open('websocket', reserve[0], ws, o.seconds), open('webtransport', reserve[1], wt, o.seconds)];
  const strangers = [open('foreign websocket', reserve[2], ws, 5)];

  for (const c of [desktop, ...pages]) { const code = await c.ended; if (code !== 0) await end(1, c.name + ' ended with ' + code); }
  for (const c of strangers) if (await c.ended !== 1 || !c.lines.some(l => l.includes('no WebSocket session with '))) await end(1, 'a page of an origin the server does not list joined, or said nothing');
  accounts.close();

  // the sea rests: the server repeats one number, and every client says the same one and stands behind its own ship
  const states = c => c.lines.map(l => /^state ([0-9a-f]{16}) ghosts (\d+)( predicted close| predicted apart)?$/.exec(l)).filter(m => m && Number(m[2]) === kGhosts);
  const said = states(server).map(m => m[1]);
  const resting = said.find((hash, i) => said[i + 1] === hash && said[i + 2] === hash);
  if (!resting) await end(1, 'the server never rested with ' + kGhosts + ' ghosts');
  for (const c of [desktop, ...pages]) if (!states(c).some(m => m[1] === resting && m[3] === ' predicted close')) await end(1, c.name + ' never held the server\'s state ' + resting);
  console.log('join: one state ' + resting + ' with ' + kGhosts + ' ghosts on the server, over UDP, WebSocket and WebTransport');
  await end(0);
} catch (error) {
  await end(1, String(error));
}

// Runs a page of a wasm32 build in the pinned headless Chrome (manual 01, "Web"): serves a folder with the isolation headers SharedArrayBuffer needs,
// opens the page, prints the console of the page and its workers, and exits with the code of the first "jage-exit <n>" line.
// usage: node web_run.mjs [--chrome <binary>] [--timeout <seconds>] [--port <n>] [--flag <chrome flag>]... [--browser-log] [--write-frame <file>] <folder> <page> [query]
// --port serves the folder on that port of 127.0.0.1 in place of a free one, for a server that has to name the page's origin before it runs.
// --export http://127.0.0.1:<port>/ replaces folder and page with a running jage web serve and checks the game and fullscreen.
// A headless --export takes --expected-hash <decimal> from the same game's native run.
// --browser-log prints the browser's own log lines (its GPU process among them) with the prefix [browser].
// --write-frame writes the bytes the page prints as hex between jage-frame-begin and jage-frame-end into <file> and asks the page with frame=1.
// Exit codes: the page's own; 124 when no jage-exit line came in time; 125 when the browser or the page failed to start.
import { spawn } from 'node:child_process';
import fs from 'node:fs';
import http from 'node:http';
import os from 'node:os';
import path from 'node:path';

// --disable-dev-shm-usage: a container's 64 MB /dev/shm leaves the browser's helper processes unstarted and every navigation hanging
const kFlags = ['--headless=new', '--no-sandbox', '--enable-unsafe-webgpu', '--disable-dev-shm-usage'];
// Linux hosts have no GPU: ANGLE's Vulkan on the software adapter; other hosts keep the browser's own GPU path
const kLinuxFlags = ['--use-angle=vulkan', '--enable-features=Vulkan', '--disable-vulkan-surface', '--enable-unsafe-swiftshader'];
const kTypes = { '.html': 'text/html', '.js': 'text/javascript', '.mjs': 'text/javascript', '.wasm': 'application/wasm', '.json': 'application/json', '.data': 'application/octet-stream' };

function parse(argv) {
  const o = { chrome: process.env.JAGE_CHROME || '', timeout: 300, flags: [], rest: [], log: false, frame: '', port: 0 };
  for (let i = 0; i < argv.length; ++i) {
    const a = argv[i];
    if (a === '--chrome') o.chrome = argv[++i];
    else if (a === '--timeout') o.timeout = Number(argv[++i]);
    else if (a === '--port') o.port = Number(argv[++i]);
    else if (a === '--flag') o.flags.push(argv[++i]);
    else if (a === '--browser-log') o.log = true;
    else if (a === '--export') o.origin = argv[++i];
    else if (a === '--expected-hash') o.expectedHash = argv[++i];
    else if (a === '--write-frame') o.frame = argv[++i];
    else o.rest.push(a);
  }
  return o;
}

const opts = parse(process.argv.slice(2));
if (opts.origin?.endsWith('?headless') && !/^[0-9]+$/.test(opts.expectedHash)) {
  console.error('web_run: a headless export needs --expected-hash from native play');
  process.exit(125);
}
const [folder, page, given = ''] = opts.rest;
const query = opts.frame ? [given.replace(/^\?/, ''), 'frame=1'].filter(Boolean).join('&') : given;
if (!opts.chrome || (opts.origin ? !/^http:\/\/127\.0\.0\.1:\d+\/(\?headless)?$/.test(opts.origin) : !folder || !page)) {
  console.error('usage: node web_run.mjs --chrome <binary> [--timeout <seconds>] [--port <n>] [--flag <flag>]... <folder> <page> [query] (JAGE_CHROME may name the binary)');
  process.exit(125);
}
const root = path.resolve(folder || '.');

const server = http.createServer((req, res) => {
  const rel = decodeURIComponent(new URL(req.url, 'http://local').pathname).replace(/^\/+/, '');
  const file = path.resolve(root, rel || page);
  if (!file.startsWith(root + path.sep) || !fs.existsSync(file) || !fs.statSync(file).isFile()) { res.writeHead(404); res.end(); return; }
  res.writeHead(200, {
    'content-type': kTypes[path.extname(file)] || 'application/octet-stream',
    'cache-control': 'no-store',
    'Cross-Origin-Opener-Policy': 'same-origin',
    'Cross-Origin-Embedder-Policy': 'require-corp',
  });
  fs.createReadStream(file).pipe(res);
});
if (!opts.origin) await new Promise(r => server.listen(opts.port, '127.0.0.1', r));
const port = server.address()?.port;

const profile = fs.mkdtempSync(path.join(os.tmpdir(), 'jage-chrome-'));
// the DevTools protocol over the pipe pair fd 3 (commands) and fd 4 (replies and events), NUL-separated JSON
const hostFlags = [...kFlags, ...(process.platform === 'linux' ? kLinuxFlags : []), ...(opts.log ? ['--enable-logging=stderr', '--v=0'] : [])];
const chrome = spawn(opts.chrome, [...hostFlags, ...opts.flags, '--remote-debugging-pipe', '--user-data-dir=' + profile, '--no-first-run', 'about:blank'], { stdio: ['ignore', 'ignore', 'pipe', 'pipe', 'pipe'], detached: true });
let chromeErr = '';
chrome.stderr.on('data', d => {
  chromeErr = (chromeErr + d.toString()).slice(-8000);
  if (opts.log) for (const l of d.toString().split('\n')) if (l.trim()) console.log('[browser] ' + l);
});

let code = null;
function finish(c) {
  if (code !== null) return;
  code = c;
  // the browser's whole process group: a GPU process busy in a draw outlives its browser otherwise
  try { process.kill(-chrome.pid, 'SIGKILL'); } catch { try { chrome.kill('SIGKILL'); } catch { } }
  if (!opts.origin) server.close();
  setTimeout(() => { fs.rmSync(profile, { recursive: true, force: true }); process.exit(code); }, 300);
}
chrome.on('exit', () => { if (code === null) { console.error('web_run: the browser ended before a jage-exit line\n' + chromeErr.slice(-4000)); finish(125); } });
const timer = setTimeout(() => { console.error(`web_run: no jage-exit line within ${opts.timeout} s`); finish(124); }, opts.timeout * 1000);

const out = chrome.stdio[3], inp = chrome.stdio[4];
let id = 0;
const pending = new Map();
const send = (method, params = {}, sessionId) => new Promise(resolve => {
  const msg = { id: ++id, method, params };
  if (sessionId) msg.sessionId = sessionId;
  pending.set(msg.id, resolve);
  out.write(JSON.stringify(msg) + '\0');
});
let pageSession;
async function fullscreen() {
  const result = await send('Runtime.evaluate', {
    expression: '(' + (async () => {
      const canvas = document.getElementById('canvas');
      const box = canvas.parentElement;
      const before = canvas.clientWidth;
      box.style.width = '50%';
      const embedded = canvas.clientWidth;
      box.style.width = '';
      if (!embedded || embedded >= before || canvas.clientWidth !== before) throw Error('canvas does not follow its container');
      const button = document.getElementById('fullscreen');
      if (!button || button.hidden) throw Error('missing fullscreen control');
      const changed = new Promise(resolve => document.addEventListener('fullscreenchange', resolve, { once: true }));
      button.click();
      await changed;
      if (document.fullscreenElement !== canvas) throw Error('wrong fullscreen element');
      await document.exitFullscreen();
      return !document.fullscreenElement;
    }).toString() + ')()', userGesture: true, awaitPromise: true,
  }, pageSession);
  if (!result.result?.result?.value) { console.error('fullscreen failed', result); finish(1); return; }
  console.log('web export: canvas followed its container, fullscreen entered and left');
  clearTimeout(timer);
  finish(0);
}
let frameHex = null;
const line = text => {
  if (opts.frame && text.startsWith('jage-frame-begin ')) { frameHex = []; console.log(text); return; }
  if (frameHex !== null) {
    if (text.trim() !== 'jage-frame-end') { frameHex.push(text.trim()); return; }
    const bytes = Buffer.from(frameHex.join(''), 'hex');
    fs.writeFileSync(opts.frame, bytes);
    console.log(`web_run: wrote ${bytes.length} bytes to ${opts.frame}`);
    frameHex = null;
  }
  console.log(text);
  if (opts.origin && (text.startsWith('web export: first frame ') || text === 'web export: simulation complete')) { fullscreen(); return; }
  const m = /^jage-exit (-?\d+)\s*$/.exec(text);
  if (m) { clearTimeout(timer); finish((Number(m[1]) & 255) || (opts.origin ? 1 : 0)); }
};
function onMessage(m) {
  if (m.id !== undefined && pending.has(m.id)) { const r = pending.get(m.id); pending.delete(m.id); r(m); return; }
  if (m.method === 'Runtime.consoleAPICalled') line(m.params.args.map(a => a.value ?? a.description ?? '').join(' '));
  else if (m.method === 'Runtime.exceptionThrown') { const d = m.params.exceptionDetails; console.log('[exception] ' + (d.exception?.description || d.text)); }
  else if (m.method === 'Target.attachedToTarget') {
    const s = m.params.sessionId;
    send('Runtime.enable', {}, s);
    send('Target.setAutoAttach', { autoAttach: true, waitForDebuggerOnStart: false, flatten: true }, s);
    send('Runtime.runIfWaitingForDebugger', {}, s);
  }
}
let buffered = '';
inp.on('data', d => {
  buffered += d.toString();
  let at;
  while ((at = buffered.indexOf('\0')) >= 0) {
    const text = buffered.slice(0, at);
    buffered = buffered.slice(at + 1);
    if (text) onMessage(JSON.parse(text));
  }
});

const created = await send('Target.createTarget', { url: 'about:blank' });
const targetId = created.result?.targetId;
if (!targetId) { console.error('web_run: no page target\n' + chromeErr.slice(-4000)); clearTimeout(timer); finish(125); }
else {
  const attached = await send('Target.attachToTarget', { targetId, flatten: true });
  const session = attached.result.sessionId;
  await send('Runtime.enable', {}, session);
  await send('Page.enable', {}, session);
  await send('Target.setAutoAttach', { autoAttach: true, waitForDebuggerOnStart: false, flatten: true }, session);
  if (opts.origin) {
    pageSession = session;
    const probe = expectedHash => {
      const headless = new URLSearchParams(location.search).has('headless');
      let started = false, simulated = false;
      const fail = e => { console.error('web export failed', String(e)); console.log('jage-exit 1'); };
      window.addEventListener('jage-error', e => fail(e.detail), true);
      window.addEventListener('jage-ready', e => {
        const { backend, width, height } = e.detail;
        const canvas = document.getElementById('canvas');
        if (!crossOriginIsolated || e.target !== canvas.parentElement || !canvas.clientWidth || !canvas.clientHeight)
          return fail('canvas or isolation missing');
        if (headless) {
          started = backend === 'headless';
          return;
        }
        if (backend !== 'webgpu' || !width || !height) return fail(JSON.stringify(e.detail));
        console.log('web export: first frame ' + backend + ' ' + width + 'x' + height);
      }, true);
      window.addEventListener('jage-result', e => {
        const { game, frames, steps, entities, hash } = e.detail;
        console.log('web export: simulation ' + JSON.stringify(e.detail));
        if (hash !== expectedHash) return fail('world hash ' + hash + ' differs from native ' + expectedHash);
        simulated = started && game === 'jage_testgame' && frames === 600 && steps === 600 && entities === 216;
      }, true);
      window.addEventListener('jage-exit', () => {
        if (!headless || !simulated) return fail('game ended without its expected result');
        console.log('web export: simulation complete');
      }, true);
    };
    await send('Page.addScriptToEvaluateOnNewDocument', { source: '(' + probe.toString() + ')(' + JSON.stringify(opts.expectedHash ?? null) + ')' }, session);
  }
  await send('Page.navigate', { url: opts.origin || `http://127.0.0.1:${port}/${page}${query ? (query.startsWith('?') ? query : '?' + query) : ''}` }, session);
}

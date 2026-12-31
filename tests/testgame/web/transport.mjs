// The page's network objects under library_webnet.js and its requests under library_web.js (manual 25, "Browser clients") without a browser:
// a WebSocket server of this file, a stand-in for WebTransport and one for XMLHttpRequest.
import { strict as check } from 'node:assert';
import { createHash } from 'node:crypto';
import { readFileSync } from 'node:fs';
import http from 'node:http';
import { test } from 'node:test';
import { runInNewContext } from 'node:vm';

const script = path => readFileSync(new URL('../../../engine/' + path, import.meta.url), 'utf8');
const webnet = script('net/src/web/library_webnet.js');
const kBuffer = 4096, kSize = 2048, kDatagram = 1200;
const until = async (what, ready) => {
  for (const end = Date.now() + 10000; !ready();) {
    check.ok(Date.now() < end, 'in time: ' + what);
    await new Promise(resolve => setTimeout(resolve, 5));
  }
};

// the module around the library: its memory, its string helpers, and the calls web_link_browser.cpp takes
function module(globals = {}) {
  const memory = new Uint8Array(65536), calls = [];
  const text = at => Buffer.from(memory.subarray(at, memory.indexOf(0, at))).toString();
  const host = {
    HEAPU8: memory, setTimeout, clearTimeout, WebSocket, console, ...globals,
    UTF8ToString: text,
    stringToUTF8(value, at, size) { const bytes = Buffer.from(value).subarray(0, size - 1); memory.set(bytes, at); memory[at + bytes.length] = 0; },
    _jage_webnet_opened: (id, datagram) => calls.push(['opened', id, datagram]),
    _jage_webnet_received: (id, size) => calls.push(['received', id, Buffer.from(memory.subarray(kBuffer, kBuffer + size)).toString()]),
    _jage_webnet_closed: (id, failed) => calls.push(['closed', id, failed ? text(kBuffer) : '']),
    addToLibrary(library) { host.library = library; host.jageNet = library.$jageNet; },
  };
  runInNewContext(webnet, host);
  const put = (value, at) => { memory.set(Buffer.from(value + '\0'), at); return at; };
  return {
    calls,
    open: (id, webtransport, url, { pins = [], timeout = 5000 } = {}) => {
      pins.forEach((pin, i) => memory.set(pin, 512 + 32 * i));
      host.library.jage_webnet_open(id, webtransport, put(url, 0), put('jage', 300), 512, pins.length, timeout, kBuffer, kSize, kDatagram);
    },
    send: (id, value) => { memory.set(Buffer.from(value), 1024); return host.library.jage_webnet_send(id, 1024, Buffer.byteLength(value)); },
    close: id => host.library.jage_webnet_close(id),
    of: kind => calls.filter(call => call[0] === kind),
  };
}

// one binary frame per message, enough of RFC 6455 for an echo
async function echo({ accept = true } = {}) {
  const seen = { protocols: [], closes: [], sockets: [] };
  const server = http.createServer();
  server.on('upgrade', (request, socket) => {
    seen.protocols.push(request.headers['sec-websocket-protocol']);
    if (!accept) { socket.end('HTTP/1.1 403 Forbidden\r\nContent-Length: 0\r\n\r\n'); return; }
    seen.sockets.push(socket);
    const key = createHash('sha1').update(request.headers['sec-websocket-key'] + '258EAFA5-E914-47DA-95CA-C5AB0DC85B11').digest('base64');
    socket.write('HTTP/1.1 101 Switching Protocols\r\nUpgrade: websocket\r\nConnection: Upgrade\r\nSec-WebSocket-Accept: ' + key + '\r\nSec-WebSocket-Protocol: jage\r\n\r\n');
    let bytes = Buffer.alloc(0);
    socket.on('data', data => {
      for (bytes = Buffer.concat([bytes, data]); bytes.length >= 6;) {
        const size = bytes[1] & 127, end = 6 + size;
        if (bytes.length < end) return;
        const body = Buffer.from(bytes.subarray(6, end)).map((b, i) => b ^ bytes[2 + i % 4]), opcode = bytes[0] & 15;
        bytes = bytes.subarray(end);
        if (opcode === 8) { seen.closes.push(body.readUInt16BE(0)); socket.end(Buffer.from([0x88, 2, body[0], body[1]])); return; }
        socket.write(Buffer.concat([Buffer.from([0x82, size]), body]));
      }
    });
    socket.on('error', () => {});
  });
  await new Promise(resolve => server.listen(0, '127.0.0.1', resolve));
  return { seen, url: 'ws://127.0.0.1:' + server.address().port + '/jage', stop: () => { seen.sockets.forEach(s => s.destroy()); server.close(); } };
}

test('a WebSocket session carries datagrams both ways and ends with the engine\'s close', async () => {
  const server = await echo(), page = module();
  page.open(1, 0, server.url);
  check.equal(page.send(1, 'early'), 0, 'nothing leaves before the session is open');
  await until('open', () => page.of('opened').length);
  check.deepEqual(page.calls[0], ['opened', 1, kDatagram]);
  check.deepEqual(server.seen.protocols, ['jage']);
  check.equal(page.send(1, 'hello'), 1);
  check.equal(page.send(1, 'again'), 1);
  await until('two echoes', () => page.of('received').length === 2);
  check.deepEqual(page.of('received'), [['received', 1, 'hello'], ['received', 1, 'again']]);
  page.close(1);
  check.equal(page.send(1, 'late'), 0);
  await until('the close frame', () => server.seen.closes.length);
  check.deepEqual(server.seen.closes, [1000]);
  check.equal(page.of('closed').length, 0, 'a close the engine asked for reports nothing back');
  server.stop();
});

test('a refused upgrade, a lost server and a bad address each end the session once with a reason', async () => {
  const refusing = await echo({ accept: false }), page = module();
  page.open(1, 0, refusing.url);
  await until('the refusal', () => page.of('closed').length);
  check.match(page.of('closed')[0][2], /^no WebSocket session with ws:.*host name or the page's origin$/);
  refusing.stop();
  const server = await echo();
  page.open(2, 0, server.url);
  await until('open', () => page.of('opened').length);
  server.stop();
  await until('the loss', () => page.of('closed').length === 2);
  check.match(page.of('closed')[1][2], /ended with code 1006/);
  page.open(3, 0, 'nonsense://127.0.0.1');
  check.equal(page.of('closed').length, 3);
  check.match(page.of('closed')[2][2], /^nonsense:/);
  check.equal(page.of('opened').length, 1);
});

// what a page's WebTransport shows the library; `faults` decide how the session goes
function transports(faults = {}) {
  const made = [];
  class WebTransport {
    constructor(url, options) {
      Object.assign(this, { url, options, written: [], closes: 0 });
      made.push(this);
      this.ready = faults.refuse ? Promise.reject(Error('Opening handshake failed.')) : faults.silent ? new Promise(() => {}) : Promise.resolve();
      this.closed = new Promise((resolve, reject) => { this.end = resolve; if (faults.refuse) reject(Error('Opening handshake failed.')); });
      const self = this;
      let push;
      this.arrive = value => push.enqueue(new Uint8Array(Buffer.from(value)));
      this.datagrams = {
        maxDatagramSize: 1180, incomingHighWaterMark: 1, outgoingHighWaterMark: 1,
        readable: new ReadableStream({ start(controller) { push = controller; } }),
        writable: new WritableStream({ write: chunk => faults.stall ? new Promise(() => {}) : void self.written.push(Buffer.from(chunk).toString()) }),
      };
    }
    close() { ++this.closes; this.end({ closeCode: 0, reason: '' }); }
  }
  return { WebTransport, made };
}

test('a WebTransport session pins the certificate, buffers a frame\'s burst and carries datagrams both ways', async () => {
  const { WebTransport, made } = transports(), page = module({ WebTransport });
  const pin = Uint8Array.from({ length: 32 }, (_, i) => i);
  page.open(7, 1, 'https://play.example:4433/jage', { pins: [pin, pin] });
  await until('open', () => page.of('opened').length);
  check.deepEqual(page.calls[0], ['opened', 7, 1180]);
  check.equal(made[0].url, 'https://play.example:4433/jage');
  check.equal(made[0].options.requireUnreliable, true);
  check.equal(made[0].options.serverCertificateHashes.length, 2);
  check.equal(made[0].options.serverCertificateHashes[1].algorithm, 'sha-256');
  check.deepEqual([...made[0].options.serverCertificateHashes[1].value], [...pin]);
  check.equal(made[0].datagrams.incomingHighWaterMark, 256);
  check.equal(page.send(7, 'up'), 1);
  made[0].arrive('down');
  made[0].arrive('x'.repeat(kDatagram + 1));
  made[0].arrive('last');
  await until('the arrivals', () => page.of('received').length === 2);
  check.deepEqual(page.of('received').map(call => call[2]), ['down', 'last'], 'a datagram past the engine\'s limit is dropped');
  check.deepEqual(made[0].written, ['up']);
  check.equal(page.send(7, 'goodbye'), 1);
  page.close(7);
  await until('the close', () => made[0].closes);
  check.deepEqual(made[0].written, ['up', 'goodbye'], 'the last datagram leaves before the session closes');
  check.equal(page.of('closed').length, 0);
});

test('without a pin the browser\'s own trust decides, and a full queue refuses the datagram', async () => {
  const { WebTransport, made } = transports({ stall: true }), page = module({ WebTransport });
  page.open(1, 1, 'https://play.example:4433/jage');
  await until('open', () => page.of('opened').length);
  check.equal('serverCertificateHashes' in made[0].options, false);
  let taken = 0;
  while (page.send(1, 'state') && taken < 1000) ++taken;
  check.equal(taken, 256);
});

test('a WebTransport session that fails, never opens or is ended by the server says so once', async () => {
  const refused = module({ WebTransport: transports({ refuse: true }).WebTransport });
  refused.open(1, 1, 'https://play.example:4433/jage');
  await until('the failure', () => refused.of('closed').length);
  check.match(refused.of('closed')[0][2], /^the WebTransport session with https:.*failed: Error: Opening handshake failed/);

  const silent = transports({ silent: true }), waiting = module({ WebTransport: silent.WebTransport });
  waiting.open(1, 1, 'https://play.example:4433/jage', { timeout: 30 });
  await until('the timeout', () => waiting.of('closed').length);
  check.match(waiting.of('closed')[0][2], /within 30 ms$/);
  await until('its close', () => silent.made[0].closes);

  const ended = transports(), page = module({ WebTransport: ended.WebTransport });
  page.open(1, 1, 'https://play.example:4433/jage');
  await until('open', () => page.of('opened').length);
  ended.made[0].end({ closeCode: 9, reason: 'full' });
  await until('the end', () => page.of('closed').length);
  check.equal(page.of('closed')[0][2], 'the server ended the WebTransport session with code 9: full');

  const old = module();
  old.open(1, 1, 'https://play.example:4433/jage');
  check.match(old.of('closed')[0][2], /join over wss:/);
  await new Promise(resolve => setTimeout(resolve, 50));
  for (const side of [refused, waiting, page, old]) check.equal(side.of('closed').length, 1);
});

test('a request sends its method, headers and body and returns the answer\'s', () => {
  // the preprocessor's setters as Emscripten expands them
  const library = script('platform/src/web/library_web.js').replace(/\{\{\{ makeSetValue\('(\w+)', 0, (['"])(.*?)\2, '(i32|\*)'\) \}\}\}/g, 'HEAP32[$1 >>> 2] = $3')
    .replace(/\{\{\{ makeSetValue\('(\w+)', 0, (-\d+), 'i32'\) \}\}\}/g, 'HEAP32[$1 >>> 2] = $2').replace(/\{\{\{ makeDynCall.*?\}\}\}/g, 'dynCall');
  const memory = new ArrayBuffer(65536), bytes = new Uint8Array(memory), words = new Int32Array(memory);
  let free = 8192, answer = { status: 201, body: 'made', headers: 'content-type: application/json\r\n' };
  const sent = {};
  const allocate = size => { const at = free; free += size + 8 & ~7; return at; };
  const put = value => { const at = allocate(value.length + 1); bytes.set(Buffer.from(value + '\0'), at); return at; };
  const text = at => Buffer.from(bytes.subarray(at, bytes.indexOf(0, at))).toString();
  let api;
  const host = {
    HEAPU8: bytes, HEAP32: words, Uint8Array, _malloc: allocate, UTF8ToString: text, stringToNewUTF8: put, addToLibrary(l) { api = l; },
    XMLHttpRequest: class {
      headers = {};
      open(method, url, async) { Object.assign(sent, { method, url, async }); }
      setRequestHeader(name, value) { this.headers[name] = value; }
      send(body) {
        Object.assign(sent, { headers: this.headers, timeout: this.timeout, body: body && Buffer.from(body).toString() });
        if (answer.fault) throw Object.assign(Error(answer.fault), { name: answer.fault });
        this.status = answer.status;
        this.response = new Uint8Array(Buffer.from(answer.body)).buffer;
      }
      getAllResponseHeaders() { return answer.headers; }
    },
  };
  runInNewContext(library, host);
  const request = (method, body) => {
    const out = [allocate(4), allocate(4), allocate(4)];
    const p = api.jage_web_request(put(method), put('https://accounts.example/v1/sessions'), put('Content-Type: application/json\r\nAuthorization: Bearer a:b\r\n'), put(body), body.length, 1500, ...out);
    return { p, status: words[out[0] >> 2], body: p && Buffer.from(bytes.subarray(p, p + words[out[1] >> 2])).toString(), headers: p && text(words[out[2] >> 2]) };
  };
  const made = request('POST', '{"name":"anne"}');
  check.deepEqual({ ...sent, headers: { ...sent.headers } }, { method: 'POST', url: 'https://accounts.example/v1/sessions', async: false, headers: { 'Content-Type': 'application/json', Authorization: 'Bearer a:b' }, timeout: 1500, body: '{"name":"anne"}' });
  check.deepEqual([made.status, made.body, made.headers], [201, 'made', 'content-type: application/json\r\n']);
  request('GET', '');
  check.equal(sent.body, null);
  answer = { fault: 'TimeoutError' };
  check.deepEqual([request('GET', '').p, request('GET', '').status], [0, -3]);
  answer = { fault: 'NetworkError' };
  check.deepEqual([request('GET', '').p, request('GET', '').status], [0, -2]);
});

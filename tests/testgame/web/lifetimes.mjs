import { strict as check } from 'node:assert';
import { readFileSync } from 'node:fs';
import { runInNewContext } from 'node:vm';
import { test } from 'node:test';

const script = path => readFileSync(new URL('../../../engine/' + path, import.meta.url), 'utf8');
const persistent = script('platform/src/web/persistent_pre.js');
const audio = script('audio/src/library_webaudio.js');
const tick = () => new Promise(resolve => setImmediate(resolve));

function directory(faults = {}) {
  const files = new Map();
  return {
    kind: 'directory', files,
    async *entries() { yield* files; },
    async getDirectoryHandle(name) {
      if (!files.has(name)) files.set(name, directory(faults));
      return files.get(name);
    },
    async getFileHandle(name, options = { create: true }) {
      if (!files.has(name) && !options.create) throw Object.assign(Error('missing'), { name: 'NotFoundError' });
      if (!files.has(name)) files.set(name, {
        kind: 'file', bytes: [],
        async getFile() { return { arrayBuffer: async () => this.bytes, text: async () => String(this.bytes) }; },
        async move(destination, target) {
          files.delete(name);
          destination.files.set(target, this);
        },
        async createWritable() {
          let pending;
          return {
            write(bytes) {
              if (faults.pause && typeof bytes != "string") return new Promise(() => {});
              if (faults.reject === name) { delete faults.reject; throw Error('quota'); }
              pending = bytes;
            },
            abort() { faults.aborted = true; },
            close: () => { this.bytes = pending; },
          };
        },
      });
      return files.get(name);
    },
    async removeEntry(name) {
      if (faults.keepMarker && name.startsWith('https%')) { delete faults.keepMarker; throw Error('marker busy'); }
      if (files.get(name)?.files?.size) throw Error('directory not empty');
      files.delete(name);
    },
  };
}

function origin(faults = {}) {
  const disk = directory(faults), locks = new Set(), waiting = new Map();
  return {
    moves: faults.moves,
    storage: { getDirectory: async () => disk },
    locks: { async request(name, options, take) {
      if (faults.lateLock) {  // a starting page takes the answer after every timer that is due
        for (let i = 0; i < 3; ++i) await tick();
        if (options.signal?.aborted) throw options.signal.reason;
      }
      if (locks.has(name)) {
        if (options.ifAvailable) return take(null);
        await new Promise((resolve, reject) => {
          waiting.set(name, resolve);
          options.signal?.addEventListener('abort', () => {
            waiting.delete(name);
            reject(options.signal.reason);
          });
        });
      }
      locks.add(name);
      try { await take({ name }); } finally { locks.delete(name); }
    } },
    closeOwner() {
      for (const name of locks) { locks.delete(name); waiting.get(name)?.(); }
    },
    locksHeld: locks,
    disk,
  };
}

async function page(navigator, game = 'one', before = () => {}) {
  const files = new Map(), events = {}, errors = [];
  const host = { addEventListener(name, fn) { events[name] = fn; }, visibilityState: 'hidden' };
  const notices = [];
  let now = 0;  // a timer of the page ends at once and moves its clock
  const find = path => path.split('/').slice(2).reduce((dir, key) => dir.get(key), files);
  const put = (path, data) => find(path.slice(0, path.lastIndexOf('/'))).set(path.split('/').pop(), data);
  const page = {
    CustomEvent: class { constructor(type, init) { Object.assign(this, { type }, init); } },
    Module: { canvas: { dispatchEvent: event => notices.push(event) }, jageRoot: 'https://games.test/' + game + '/' }, document: host, window: host, navigator,
    AbortController, performance: { now: () => now }, setTimeout: (fn, ms = 0) => setImmediate(() => { now += ms; fn(); }), clearTimeout: clearImmediate,
    ENVIRONMENT_IS_PTHREAD: false, location: { pathname: '/' }, err: e => errors.push(e),
    FS: {
      mkdir(path) { if (path !== '/persistent') put(path, new Map()); },
      readdir: path => [...find(path).keys()],
      isDir: mode => mode, stat: path => ({ mode: find(path) instanceof Map }),
      writeFile: put, readFile: path => Uint8Array.from(find(path)),
    },
    addRunDependency() {}, removeRunDependency() { page.ready = true; },
  };
  if (navigator.moves) page.FileSystemFileHandle = class { move() {} };
  runInNewContext(persistent, page);
  page.Module.preRun[0]();
  before(events);
  for (let i = 0; i < 200 && !page.ready; ++i) await tick();
  return { files, errors, events, notices, state: page.jagePersist, ready: page.ready };
}

async function seed(browser) {
  const tab = await page(browser);
  tab.files.set('slot', [7]);
  await tab.state.flush();
  browser.locksHeld.clear();
  return tab.state.directory();
}

test('hide during load does not clear a save', async () => {
  const browser = origin(), disk = await seed(browser);
  const slot = disk.files.get('slot'), canRead = Promise.withResolvers();
  slot.getFile = async () => { await canRead.promise; return { arrayBuffer: () => [7] }; };
  await page(browser, 'one', events => { events.visibilitychange(); events.pagehide(); });
  canRead.resolve();
  await tick();
  check.equal(disk.files.get('slot'), slot);
});

test('failed load leaves every save intact', async () => {
  const browser = origin(), disk = await seed(browser);
  disk.files.get('slot').getFile = async () => { throw Error('read failed'); };
  const tab = await page(browser);
  check.ok(tab.ready && tab.errors.length);
  tab.events.pagehide();
  await tick();
  check.ok(disk.files.has('slot'));
});

test('only the first tab writes and only deletes its own entries', async () => {
  const browser = origin(), first = await page(browser), second = await page(browser);
  first.files.set('a', [2]);
  await first.state.flush();
  const disk = await first.state.directory();
  await disk.getFileHandle('unrelated');
  second.files.set('a', [9]);
  second.events.pagehide();
  await tick();
  check.equal(disk.files.get('a').bytes[0], 2);
  first.files.delete('a');
  await first.state.flush();
  check.deepEqual([...disk.files.keys()], ['unrelated']);
});

test('a failed first write leaves no empty save and cannot block the next save', async () => {
  const faults = { reject: 'new' }, browser = origin(faults), tab = await page(browser);
  tab.files.set('slot3', new Map([['new', [8]]]));
  await check.rejects(tab.state.flush(), /quota/);
  const slot = (await tab.state.directory()).files.get('slot3');
  check.ok(faults.aborted && !slot.files.has('new'));
  await slot.getFileHandle('unrelated');
  tab.files.delete('slot3');
  tab.files.set('next', [9]);
  await check.rejects(tab.state.flush(), /directory not empty/);
  check.equal((await tab.state.directory()).files.get('next').bytes[0], 9);
  check.ok(slot.files.has('unrelated'));
  await slot.removeEntry('unrelated');
  await tab.state.flush();
  check.ok(!(await tab.state.directory()).files.has('slot3'));
});

test('a blocked tab never overwrites newer or deleted saves after the owner closes', async () => {
  const browser = origin(), first = await page(browser);
  first.files.set('slot', [1]);
  first.files.set('old', [2]);
  await first.state.flush();
  const second = await page(browser);
  check.equal(second.files.get('slot')[0], 1);
  first.files.set('slot', [3]);
  first.files.delete('old');
  await first.state.flush();
  browser.closeOwner();
  await tick();
  second.events.pagehide();
  await tick();
  const disk = await first.state.directory();
  check.equal(disk.files.get('slot').bytes[0], 3);
  check.ok(!disk.files.has('old'));
  check.ok(second.ready && !second.state.writable);
  check.equal(second.errors.length, 1);
  check.match(second.errors[0], /reload to save/);
  check.equal(second.notices[0].type, 'jage-error');
  check.ok(second.notices[0].bubbles);
  check.match(second.notices[0].detail.message, /reload to save/);
  const fresh = await page(browser);
  check.ok(fresh.state.writable);
  check.equal(fresh.files.get('slot')[0], 3);
});

test('a reload takes the lock before reading the last save', async () => {
  const browser = origin(), first = await page(browser);
  first.files.set('slot', [4]);
  await first.state.flush();
  const reload = await page(browser, 'one', () => browser.closeOwner());
  check.ok(reload.ready && reload.state.writable);
  check.equal(reload.errors.length, 0);
  check.equal(reload.files.get('slot')[0], 4);
});

test('a page that takes the answer of a free lock late still owns its saves', async () => {
  const faults = {}, browser = origin(faults);
  await seed(browser);
  faults.lateLock = true;
  const tab = await page(browser);
  check.ok(tab.ready && tab.state.writable);
  check.equal(tab.errors.length, 0);
  tab.files.set('slot', [8]);
  await tab.state.flush();
  check.equal((await tab.state.directory()).files.get('slot').bytes[0], 8);
  const second = await page(browser);
  check.ok(second.ready && !second.state.writable);
});

test('a failed write still drains the requested second snapshot', async () => {
  const browser = origin({ reject: 'slot' }), first = await page(browser);
  first.files.set('slot', [5]);
  const pending = first.state.flush();
  first.files.set('slot', [6]);
  check.equal(first.state.flush(), pending);
  await check.rejects(pending, /quota/);
  check.equal((await first.state.directory()).files.get('slot')?.bytes[0], 6);
});

for (const moves of [true, false]) test('a lost tab leaves no empty save on reload, move support ' + moves, async () => {
  const faults = { moves, pause: true }, browser = origin(faults), first = await page(browser);
  first.files.set('slot', [7]);
  first.events.pagehide();
  await tick();
  browser.closeOwner();
  const next = await page(browser);
  check.ok(!next.files.has('slot'));
  faults.pause = false;
  next.files.set('slot', [9]);
  await next.state.flush();
  check.equal((await next.state.directory()).files.get('slot').bytes[0], 9);
});

test('a deliberately empty file survives a reload without move support', async () => {
  const browser = origin(), first = await page(browser);
  first.files.set('empty', []);
  await first.state.flush();
  browser.closeOwner();
  const next = await page(browser);
  check.equal(next.files.get('empty').length, 0);
});

test('two games on one origin use different folders', async () => {
  const browser = origin(), a = await page(browser);
  a.files.set('save', [3]);
  await a.state.flush();
  const b = await page(browser, 'two');
  check.ok(!b.files.has('save'));
  await b.state.flush();
  check.ok((await a.state.directory()).files.has('save'));
});

for (const gesture of ['pointerdown', 'pointerup', 'keydown']) test('suspended output resumes on the first ' + gesture, async () => {
  let api, active = false, attempts = 0;
  const host = {
    addToLibrary(lib) { api = lib; host.jageAudio = lib.$jageAudio; },
    AudioContext: class {
      sampleRate = 48000;
      state = 'suspended';
      audioWorklet = { async addModule() {} };
      async resume() {
        ++attempts;
        if (!active) return Promise.reject(new Error('gesture required'));
        this.state = 'running';
      }
      async close() {}
    },
    AudioWorkletNode: class { connect() {} disconnect() {} },
    URL, Blob, document: new EventTarget(),
    HEAP32: new Int32Array(128), wasmMemory: {}, _free() {},
  };
  runInNewContext(audio, host);
  const id = api.jage_webaudio_open(48000, 2, 4, 8, 64);
  await tick();
  check.equal(api.jage_webaudio_state(id), 0);
  if (gesture === 'pointerup') {
    host.document.dispatchEvent(new Event('pointerdown'));
    await tick();
    check.equal(api.jage_webaudio_state(id), 0);
  }
  active = true;
  host.document.dispatchEvent(new Event(gesture));
  active = false;
  check.equal(api.jage_webaudio_state(id), 1);
  host.jageAudio.contexts[id].ctx.state = 'suspended';
  api.jage_webaudio_close(id);
  await tick();
  const closed = attempts;
  host.document.dispatchEvent(new Event(gesture));
  check.equal(attempts, closed);
});

test('close and reopen while a worklet starts', async () => {
  const loading = Promise.withResolvers(), closed = Promise.withResolvers();
  let api, starts = 0, resumes = 0;
  const freed = [];
  const host = {
    addToLibrary(lib) { api = lib; host.jageAudio = lib.$jageAudio; },
    AudioContext: class {
      sampleRate = 48000;
      state = 'suspended';
      pending = Promise.withResolvers();
      audioWorklet = { addModule: () => loading.promise };
      resume() { this.started = true; ++resumes; return this.pending.promise; }
      close() {
        if (this.started) this.pending.reject(new Error('AudioContext is closed'));
        return closed.promise;
      }
    },
    AudioWorkletNode: class { constructor() { ++starts; } connect() {} disconnect() {} },
    URL, Blob, document: { addEventListener() {}, removeEventListener() {} },
    HEAP32: new Int32Array(128), wasmMemory: {}, _free(p) { freed.push(p); },
  };
  runInNewContext(audio, host);
  const id = api.jage_webaudio_open(48000, 2, 4, 8, 64);
  api.jage_webaudio_close(id);
  const next = api.jage_webaudio_open(48000, 2, 128, 8, 192);
  loading.resolve();
  await tick();
  check.equal(starts, 1);
  check.equal(resumes, 1);
  check.equal(host.HEAP32[21], 0);
  check.equal(host.HEAP32[53], 48000);
  check.deepEqual(freed, []);
  closed.resolve();
  await tick();
  check.deepEqual(freed, [4, 64]);
  api.jage_webaudio_close(next);
  await tick();
  check.deepEqual(freed, [4, 64, 128, 192]);
});

for (const mode of ['interrupted', 'quota', 'complete']) test('rename across save folders, ' + mode, async () => {
  const faults = {}, browser = origin(faults), tab = await page(browser);
  const saves = new Map([['Old', new Map([['slot', [7]]])], ['New', new Map()]]);
  tab.files.set('saves', saves);
  await tab.state.flush();
  saves.get('New').set('slot', saves.get('Old').get('slot'));
  saves.get('Old').delete('slot');
  if (mode === 'interrupted') {
    faults.pause = true;
    tab.events.pagehide();
    await tick();
  } else if (mode === 'quota') {
    faults.reject = 'slot';
    await check.rejects(tab.state.flush(), /quota/);
  } else await tab.state.flush();
  browser.closeOwner();
  const next = await page(browser), loaded = next.files.get('saves');
  const folder = mode === 'complete' ? 'New' : 'Old';
  check.equal(loaded.get(folder).get('slot')?.[0], 7);
  if (mode === 'complete') check.ok(!loaded.get('Old').has('slot'));
});

test('a full quota permits deleting a save without rewriting its neighbour', async () => {
  const faults = {}, browser = origin(faults), first = await page(browser);
  first.files.set('keep', [9]);
  first.files.set('discard', [8]);
  await first.state.flush();
  browser.closeOwner();
  const next = await page(browser);
  faults.reject = 'keep';
  next.files.delete('discard');
  await next.state.flush();
  const disk = await next.state.directory();
  check.ok(!disk.files.has('discard'));
  check.equal(disk.files.get('keep').bytes[0], 9);
  delete faults.reject;
  next.files.get('keep')[0] = 4;
  await next.state.flush();
  check.equal(disk.files.get('keep').bytes[0], 4);
});

test('a failed marker removal cannot hide a deliberate empty replacement', async () => {
  const browser = origin({ keepMarker: true }), tab = await page(browser);
  tab.files.set('slot', [8]);
  await check.rejects(tab.state.flush(), /marker busy/);
  tab.files.set('slot', []);
  await tab.state.flush();
  browser.closeOwner();
  const next = await page(browser);
  check.equal(next.files.get('slot')?.length, 0);
});

test('a file and a folder can replace each other', async () => {
  const browser = origin(), tab = await page(browser);
  for (const data of [[2], new Map([['save', [3]]]), [4]]) {
    tab.files.set('entry', data);
    await tab.state.flush();
  }
  check.equal((await tab.state.directory()).files.get('entry').bytes[0], 4);
});

for (const missing of ['storage', 'locks']) test('missing ' + missing + ' warns the page', async () => {
  const browser = origin();
  delete browser[missing];
  const tab = await page(browser);
  check.equal(tab.notices[0].type, 'jage-error');
  check.match(tab.notices[0].detail.message, /read-only/);
});

test('the flush bridge reports the reason and writes a high flag address', async () => {
  const source = script('platform/src/web/library_web.js').replace(/{{{.*?}}}/g, '0');
  let api, result;
  const messages = [];
  runInNewContext(source, {
    addToLibrary(lib) { api = lib; }, HEAP32: {}, navigator: origin(),
    jagePersist: { flush: () => Promise.reject(Error('quota')), report: e => messages.push(String(e)) },
    Atomics: { store(heap, index, value) { result = [index, value]; } },
  });
  check.equal(api.jage_web_flush_persistent(-2147483648), 1);
  await tick();
  check.deepEqual(result, [536870912, -1]);
  check.match(messages[0], /quota/);
});

test('the player page keeps a storage warning visible through startup and exit', async () => {
  const html = script('player/app/web/index.html');
  const body = html.split('<script type="module">')[1].split('</script>')[0].replace(/import .*?;/, '');
  const events = {}, status = { textContent: 'Loading game...' };
  const game = { addEventListener(name, fn) { events[name] = fn; } };
  const document = { getElementById: name => ({ status, game, fullscreen: {} })[name] };
  await runInNewContext('(async () => {' + body + '})()', {
    document, location: { search: '' }, URLSearchParams,
    async mount() {
      events['jage-error']({ detail: Error('read-only') });
      return { canvas: { focus() {} }, ready: Promise.resolve() };
    },
  });
  check.equal(status.textContent, 'read-only');
  events['jage-error']({ detail: Error('quota') });
  events['jage-exit']();
  check.match(status.textContent, /quota/);
});

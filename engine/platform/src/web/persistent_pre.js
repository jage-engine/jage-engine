// The page owns its save folder only after a complete load under an exclusive lock.
if (!ENVIRONMENT_IS_PTHREAD && typeof document == 'object') {
  var jagePersist = { root: '/persistent', store: 'jage-persistent', flushing: null, again: false, writable: false };
  jagePersist.app = encodeURIComponent(Module['jageRoot'] || location.pathname);
  jagePersist.report = message => {
    err(message);
    const target = Module['canvas'] || window;
    target.dispatchEvent(new CustomEvent('jage-error', { detail: Error(message), bubbles: true }));
  };
  jagePersist.directory = async () => {
    const root = await navigator.storage.getDirectory();
    const store = await root.getDirectoryHandle(jagePersist.store, { create: true });
    return store.getDirectoryHandle(jagePersist.app, { create: true });
  };
  jagePersist.pending = async create => {
    const root = await navigator.storage.getDirectory();
    return root.getDirectoryHandle('jage-pending', { create });
  };
  jagePersist.load = async (handle, path, pending, writable) => {
    const known = new Map();
    for await (const [name, entry] of handle.entries()) {
      const at = path + '/' + name;
      if (entry.kind == 'directory') {
        FS.mkdir(at);
        known.set(name, await jagePersist.load(entry, at, pending, writable));
      } else {
        const bytes = new Uint8Array(await (await entry.getFile()).arrayBuffer());
        if (at == pending && !bytes.length) {
          if (writable) await handle.removeEntry(name);
          continue;
        }
        FS.writeFile(at, bytes);
        known.set(name, bytes.slice());
      }
    }
    return known;
  };
  jagePersist.snapshot = (path) => {
    const files = new Map();
    for (const name of FS.readdir(path)) {
      if (name == '.' || name == '..') continue;
      const at = path + '/' + name;
      files.set(name, FS.isDir(FS.stat(at).mode) ? jagePersist.snapshot(at) : FS.readFile(at));
    }
    return files;
  };
  jagePersist.finishWrite = async () => {
    const pending = jagePersist.cleanup;
    if (!pending) return;
    if (pending.incomplete) {
      await pending.handle.removeEntry(pending.name);
      pending.incomplete = false;
    }
    if (pending.journal) await pending.journal.removeEntry(jagePersist.app);
    jagePersist.cleanup = null;
  };
  jagePersist.write = async (handle, known, name, data, at) => {
    let file, out, staging;
    try {
      file = await handle.getFileHandle(name, { create: false });
    } catch (e) {
      if (e.name != 'NotFoundError') throw e;
      if (typeof FileSystemFileHandle != 'undefined' && FileSystemFileHandle.prototype.move) {
        const root = await navigator.storage.getDirectory();
        staging = await root.getDirectoryHandle('jage-staging', { create: true });
        file = await staging.getFileHandle(jagePersist.app, { create: true });
      } else {
        const pending = { handle, name };
        if (data.length) {
          const journal = await jagePersist.pending(true);
          const marker = await journal.getFileHandle(jagePersist.app, { create: true });
          const stream = await marker.createWritable();
          try {
            await stream.write(at);
            await stream.close();
          } catch (error) {
            try { await stream.abort(); } catch {}
            throw error;
          }
          pending.journal = journal;
        }
        jagePersist.cleanup = pending;
        file = await handle.getFileHandle(name, { create: true });
        pending.incomplete = true;
      }
    }
    try {
      out = await file.createWritable();
      await out.write(data);
      await out.close();
      if (staging) await file.move(handle, name);
      if (jagePersist.cleanup) jagePersist.cleanup.incomplete = false;
      known.set(name, data);
    } catch (e) {
      if (out) {
        try { await out.abort(); } catch {}
      }
      if (staging) {
        try { await staging.removeEntry(jagePersist.app); } catch {}
      }
      throw e;
    } finally {
      await jagePersist.finishWrite();
    }
  };
  jagePersist.remove = async (handle, known, name) => {
    const children = known.get(name);
    try {
      if (children instanceof Map) await jagePersist.prune(await handle.getDirectoryHandle(name), children, new Map());
      await handle.removeEntry(name);
    } catch (e) {
      if (e.name != 'NotFoundError') throw e;
    }
    known.delete(name);
  };
  jagePersist.prune = async (handle, known, files) => {
    let failure;
    for (const [name, children] of known) {
      try {
        if (!files.has(name)) await jagePersist.remove(handle, known, name);
        else if (children instanceof Map) await jagePersist.prune(await handle.getDirectoryHandle(name), children, files.get(name));
      } catch (e) { failure ||= e; }
    }
    if (failure) throw failure;
  };
  jagePersist.mirror = async (handle, known, files, path = jagePersist.root) => {
    for (const [name, data] of files) {
      const previous = known.get(name);
      const folder = data instanceof Map;
      if (known.has(name) && folder != (previous instanceof Map)) await jagePersist.remove(handle, known, name);
      if (folder) {
        const dir = await handle.getDirectoryHandle(name, { create: true });
        if (!known.has(name)) known.set(name, new Map());
        await jagePersist.mirror(dir, known.get(name), data, path + '/' + name);
      } else {
        if (previous?.length === data.length && data.every((byte, i) => byte === previous[i])) continue;
        await jagePersist.write(handle, known, name, data, path + '/' + name);
      }
    }
  };
  jagePersist.flush = () => {
    if (!jagePersist.writable) return Promise.reject(Error('save folder is read-only'));
    if (jagePersist.flushing) { jagePersist.again = true; return jagePersist.flushing; }
    jagePersist.flushing = (async () => {
      let failure;
      do {
        jagePersist.again = false;
        try {
          const files = jagePersist.snapshot(jagePersist.root);
          await jagePersist.finishWrite();
          await jagePersist.mirror(jagePersist.folder, jagePersist.known, files);
          await jagePersist.prune(jagePersist.folder, jagePersist.known, files);
        } catch (e) { failure ||= e; }
      } while (jagePersist.again);
      if (failure) throw failure;
    })().finally(() => { jagePersist.flushing = null; });
    return jagePersist.flushing;
  };
  Module['preRun'] = [].concat(Module['preRun'] || [], () => {
    FS.mkdir(jagePersist.root);
    if (!navigator.storage?.getDirectory || !navigator.locks?.request) {
      jagePersist.report('persistent data is read-only without private storage and Web Locks');
      return;
    }
    addRunDependency('jage-persistent');
    const save = () => {
      if (jagePersist.writable) jagePersist.flush().catch(e => jagePersist.report('persistent data not saved: ' + e));
    };
    document.addEventListener('visibilitychange', () => { if (document.visibilityState == 'hidden') save(); });
    window.addEventListener('pagehide', save);
    const key = jagePersist.store + '/' + jagePersist.app;
    const load = async writable => {
      jagePersist.folder = await jagePersist.directory();
      let journal, pending;
      try {
        journal = await jagePersist.pending(false);
        const marker = await journal.getFileHandle(jagePersist.app, { create: false });
        pending = await (await marker.getFile()).text();
      } catch (e) {
        if (e.name != 'NotFoundError') throw e;
      }
      jagePersist.known = await jagePersist.load(jagePersist.folder, jagePersist.root, pending, writable);
      if (writable && pending !== undefined) await journal.removeEntry(jagePersist.app);
      jagePersist.writable = writable;
      if (!writable) jagePersist.report('persistent data is read-only in this tab, reload to save');
      removeRunDependency('jage-persistent');
    };
    // A starting page can take an answer seconds late: only a question asked after the wait may end it, never a timer.
    const own = async () => { await load(true); await new Promise(() => {}); };
    const take = async until => {
      for (;;) {
        const last = performance.now() >= until;
        await navigator.locks.request(key, { ifAvailable: true }, lock => lock ? own() : undefined);
        if (last) return load(false);
        await new Promise(next => setTimeout(next, 50));
      }
    };
    take(performance.now() + 1000).catch(e => {
      jagePersist.report('persistent data not loaded: ' + e);
      removeRunDependency('jage-persistent');
    });
  });
}

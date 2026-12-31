// Some WebGPU bindings reject growable memory views. Restrict the conversion to this player's workers.
if (ENVIRONMENT_IS_PTHREAD && typeof GPUQueue === 'function') {
  for (const [name, index] of [['writeBuffer', 2], ['writeTexture', 1]]) {
    const write = GPUQueue.prototype[name];
    let copy = false;
    GPUQueue.prototype[name] = function(...args) {
      const data = args[index];
      if (!data?.buffer?.growable) return write.apply(this, args);
      if (!copy) {
        try { return write.apply(this, args); }
        catch (e) { if (!(e instanceof TypeError)) throw e; }
      }
      args[index] = data.slice();
      const result = write.apply(this, args);
      copy = true;
      return result;
    };
  }
}

// Make the same signed layout available to Content::open_game before the main worker starts.
if (typeof document === 'object') {
  Module['preRun'] = [].concat(Module['preRun'] || [], () => {
    addRunDependency('jage-content');
    async function read(path) {
      const parts = path.split('/');
      if (parts.some(p => !p || p === '.' || p === '..' || /[\\:\0]/.test(p))) throw Error('Invalid game path ' + path);
      const response = await fetch(new URL(parts.map(encodeURIComponent).join('/'), Module['jageRoot']), { redirect: 'error' });
      if (!response.ok) throw Error(path + ' returned HTTP ' + response.status);
      const bytes = new Uint8Array(await response.arrayBuffer());
      parts.pop();
      FS.mkdirTree('/game/' + parts.join('/'));
      FS.writeFile('/game/' + path, bytes);
      return bytes;
    }
    async function load() {
      const files = JSON.parse(new TextDecoder().decode(await read('manifest.json'))).files;
      await read('manifest.sig');
      let next = 0;
      async function worker() {
        while (next < files.length) {
          const file = files[next++];
          if (file.path === 'manifest.json' || file.path === 'manifest.sig') throw Error('Invalid game manifest');
          if ((await read(file.path)).length !== file.size) throw Error('Wrong file size for ' + file.path);
        }
      }
      await Promise.all(Array.from({ length: 4 }, worker));
      removeRunDependency('jage-content');
    }
    load().catch(e => abort(e.message));
  });
}

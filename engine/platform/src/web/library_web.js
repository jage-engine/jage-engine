// The presenter's frame loop of engine/platform/src/web/host_web.cpp (manual 04, "Web"), linked with --js-library.
addToLibrary({
  jage_web_presenter__deps: ['$callUserCallback', '$runtimeKeepalivePush', '$runtimeKeepalivePop'],
  jage_web_presenter: (frame, user) => {
    var raf = typeof requestAnimationFrame == 'function' ? requestAnimationFrame : (f) => setTimeout(() => f(performance.now()), 1000 / 60);
    runtimeKeepalivePush();
    var tick = (t) => callUserCallback(() => {
      if ({{{ makeDynCall('idp', 'frame') }}}(t, user)) raf(tick);
      else runtimeKeepalivePop();
    });
    raf(tick);
  },
  jage_web_flush_persistent__proxy: 'sync',
  jage_web_flush_persistent: (flag) => {
    if (typeof jagePersist == 'undefined' || !navigator.storage || !navigator.storage.getDirectory) return 0;
    jagePersist.flush().then(() => Atomics.store(HEAP32, flag >>> 2, 1), error => {
      Atomics.store(HEAP32, flag >>> 2, -1);
      jagePersist.report('persistent data not saved: ' + error);
    });
    return 1;
  },
  jage_web_fetch__deps: ['malloc'],
  jage_web_fetch: (url, size, status) => {
    if (typeof XMLHttpRequest != 'function') { {{{ makeSetValue('status', 0, -1, 'i32') }}}; return 0; }
    var xhr = new XMLHttpRequest();
    xhr.open('GET', UTF8ToString(url), false);
    xhr.responseType = 'arraybuffer';
    try { xhr.send(null); } catch (e) { {{{ makeSetValue('status', 0, -2, 'i32') }}}; return 0; }
    {{{ makeSetValue('status', 0, 'xhr.status', 'i32') }}};
    if (xhr.status != 200 || !xhr.response) return 0;
    var bytes = new Uint8Array(xhr.response);
    var p = _malloc(Math.max(1, bytes.length));
    if (!p) return 0;
    HEAPU8.set(bytes, p >>> 0);
    {{{ makeSetValue('size', 0, 'bytes.length', 'i32') }}};
    return p;
  },
  jage_web_request__deps: ['malloc', '$UTF8ToString', '$stringToNewUTF8'],
  jage_web_request: (method, url, fields, body, length, timeout, status, size, answer) => {
    {{{ makeSetValue('status', 0, -1, 'i32') }}};
    if (typeof XMLHttpRequest != 'function') return 0;
    var xhr = new XMLHttpRequest();
    try {
      xhr.open(UTF8ToString(method), UTF8ToString(url), false);
      xhr.responseType = 'arraybuffer';
      xhr.timeout = timeout;
      UTF8ToString(fields).split('\r\n').forEach((field) => {
        var colon = field.indexOf(':');
        if (colon > 0) xhr.setRequestHeader(field.slice(0, colon), field.slice(colon + 1).trim());
      });
      // slice copies out of the shared memory, which the browser's objects refuse
      xhr.send(length ? HEAPU8.slice(body >>> 0, (body >>> 0) + length) : null);
    } catch (error) {
      {{{ makeSetValue('status', 0, "error.name == 'TimeoutError' ? -3 : -2", 'i32') }}};
      return 0;
    }
    var bytes = new Uint8Array(xhr.response || 0), p = _malloc(Math.max(1, bytes.length)), text = stringToNewUTF8(xhr.getAllResponseHeaders());
    if (!p || !text) return 0;
    HEAPU8.set(bytes, p >>> 0);
    {{{ makeSetValue('size', 0, 'bytes.length', 'i32') }}};
    {{{ makeSetValue('answer', 0, 'text', '*') }}};
    {{{ makeSetValue('status', 0, 'xhr.status', 'i32') }}};
    return p;
  },
});

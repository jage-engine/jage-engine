// The browser's WebSocket and WebTransport objects under web_link_browser.cpp (manual 25, "Browser clients"), linked with --js-library.
// Every call and every event runs on the one thread that owns the objects.
addToLibrary({
  $jageNet__deps: ['$stringToUTF8', 'jage_webnet_opened', 'jage_webnet_received', 'jage_webnet_closed'],
  $jageNet: {
    sessions: {},
    // what the browser may hold back before a datagram counts as lost: late state is worth less than the next one
    waiting: 256,
    over: (id, failure) => {
      var session = jageNet.sessions[id];
      if (!session) return;
      delete jageNet.sessions[id];
      clearTimeout(session.timer);
      stringToUTF8(failure, jageNet.buffer, jageNet.size);
      _jage_webnet_closed(id, failure ? 1 : 0);
    },
    opened: (id, datagram) => {
      var session = jageNet.sessions[id];
      if (!session) return false;
      clearTimeout(session.timer);
      _jage_webnet_opened(id, datagram);
      return true;
    },
    arrived: (id, bytes) => {
      if (!jageNet.sessions[id] || !bytes.length || bytes.length > jageNet.datagram) return;
      HEAPU8.set(bytes, jageNet.buffer);
      _jage_webnet_received(id, bytes.length);
    },
    webSocket: (id, url, protocol) => {
      var socket = new WebSocket(url, protocol), open = false;
      socket.binaryType = 'arraybuffer';
      socket.onopen = () => { open = true; jageNet.opened(id, jageNet.datagram); };
      socket.onmessage = (event) => { if (typeof event.data != 'string') jageNet.arrived(id, new Uint8Array(event.data)); };
      // a page is never told why a handshake failed
      socket.onclose = (event) => jageNet.over(id, !open ? 'no WebSocket session with ' + url + ': the server is away, or it refused this host name or the page\'s origin'
        : event.code == 1000 ? '' : 'the WebSocket session with ' + url + ' ended with code ' + event.code + (event.reason ? ': ' + event.reason : ''));
      return {
        send: (bytes) => {
          if (socket.readyState != 1 || socket.bufferedAmount > jageNet.waiting * jageNet.datagram) return 0;
          socket.send(bytes);
          return 1;
        },
        close: () => socket.close(1000),
      };
    },
    webTransport: (id, url, hashes) => {
      if (typeof WebTransport != 'function') throw Error('this browser has no WebTransport, or the page is no secure context; join over wss://');
      var options = { requireUnreliable: true, congestionControl: 'low-latency' };
      if (hashes.length) options.serverCertificateHashes = hashes.map((value) => ({ algorithm: 'sha-256', value: value }));
      var transport = new WebTransport(url, options), writer, pending = 0, last = Promise.resolve();
      var failed = (error) => jageNet.over(id, 'the WebTransport session with ' + url + ' failed: ' + error);
      var read = async (reader) => {
        for (;;) {
          var part = await reader.read();
          if (part.done) return;
          jageNet.arrived(id, part.value);
        }
      };
      transport.closed.then((info) => jageNet.over(id, info && info.closeCode ? 'the server ended the WebTransport session with code ' + info.closeCode + (info.reason ? ': ' + info.reason : '') : ''), failed);
      transport.ready.then(() => {
        var datagrams = transport.datagrams;
        // the default holds one datagram, and a burst of a frame would lose the rest
        if ('incomingMaxBufferedDatagrams' in datagrams) datagrams.incomingMaxBufferedDatagrams = datagrams.outgoingMaxBufferedDatagrams = jageNet.waiting;
        else datagrams.incomingHighWaterMark = datagrams.outgoingHighWaterMark = jageNet.waiting;
        writer = (datagrams.createWritable ? datagrams.createWritable() : datagrams.writable).getWriter();
        if (jageNet.opened(id, datagrams.maxDatagramSize)) read(datagrams.readable.getReader()).catch(() => {});
      }).catch(failed);
      return {
        send: (bytes) => {
          if (!writer || pending >= jageNet.waiting) return 0;
          ++pending;
          var done = () => { --pending; };
          last = writer.write(bytes).then(done, done);
          return 1;
        },
        // the goodbye of the transport leaves first
        close: () => {
          var end = () => { try { transport.close(); } catch (error) { } };
          setTimeout(end, 250);
          last.then(end);
        },
      };
    },
  },
  jage_webnet_open__deps: ['$jageNet', '$UTF8ToString'],
  jage_webnet_open: (id, webtransport, url, protocol, pins, count, timeout, buffer, size, datagram) => {
    jageNet.buffer = buffer >>> 0;
    jageNet.size = size;
    jageNet.datagram = datagram;
    var address = UTF8ToString(url), hashes = [];
    for (var i = 0; i < count; ++i) hashes.push(HEAPU8.slice((pins >>> 0) + 32 * i, (pins >>> 0) + 32 * i + 32));
    var session = jageNet.sessions[id] = {};
    try {
      Object.assign(session, webtransport ? jageNet.webTransport(id, address, hashes) : jageNet.webSocket(id, address, UTF8ToString(protocol)));
    } catch (error) {
      jageNet.over(id, address + ': ' + error);
      return;
    }
    session.timer = setTimeout(() => {
      session.close();
      jageNet.over(id, 'no web session with ' + address + ' within ' + timeout + ' ms');
    }, timeout);
  },
  jage_webnet_send__deps: ['$jageNet'],
  jage_webnet_send: (id, data, size) => {
    var session = jageNet.sessions[id];
    // slice copies out of the shared memory, which the browser's objects refuse
    return session && session.send ? session.send(HEAPU8.slice(data >>> 0, (data >>> 0) + size)) : 0;
  },
  jage_webnet_close__deps: ['$jageNet'],
  jage_webnet_close: (id) => {
    var session = jageNet.sessions[id];
    if (!session) return;
    delete jageNet.sessions[id];
    clearTimeout(session.timer);
    session.close();
  },
});

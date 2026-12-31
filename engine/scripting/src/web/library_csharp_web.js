// The JavaScript side Mono's browser runtime imports, which dotnet.runtime.js gives a .NET app (manual 22, "C# in the browser").
// The engine's module uses no JavaScript interop of .NET: no deputy or I/O thread, no jiterpreter, no synchronization context.
addToLibrary({
  mono_wasm_pthread_on_pthread_registered: (pthread) => {},
  mono_wasm_pthread_on_pthread_attached: (pthread, threadName, isBackground, isThreadPool, isExternalEventLoop, isDebugger) => {},
  mono_wasm_pthread_on_pthread_unregistered: (pthread) => {},
  mono_wasm_pthread_set_name: (name) => {},
  mono_wasm_dump_threads: () => {},
  mono_wasm_schedule_synchronization_context: () => {},
  mono_wasm_start_deputy_thread_async: () => 0,
  mono_wasm_start_io_thread_async: () => 0,
  mono_interp_tier_prepare_jiterpreter: () => 0,
  mono_wasm_free_method_data: (method, imethod, data) => {},
  SystemJS_GetCurrentProcessId: () => 1,
  mono_wasm_process_current_pid: () => 1,
  // System.Native's random bytes: the host's crypto, which takes no view of shared memory, so through a copy
  mono_wasm_browser_entropy: (buffer, length) => {
    if (!globalThis.crypto?.getRandomValues) return -1;
    const bytes = new Uint8Array(Math.min(length, 65536));
    for (let at = 0; at < length; at += 65536) {
      const part = bytes.subarray(0, length - at);
      globalThis.crypto.getRandomValues(part);
      HEAPU8.set(part, (buffer >>> 0) + at);
    }
    return 0;
  },
});

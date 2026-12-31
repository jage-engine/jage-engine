// libsodium's randombytes reads Module.getRandomValue, which its stir sets on one thread only: every thread of the module sets it here.
Module["getRandomValue"] = () => globalThis.crypto.getRandomValues(new Uint32Array(1))[0] >>> 0;

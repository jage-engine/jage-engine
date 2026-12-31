// The embed's graphics preflight with browser APIs supplied by the test.
import assert from 'node:assert/strict';
import { pathToFileURL } from 'node:url';

const { graphics } = await import(pathToFileURL(process.argv[2]));
const linked = process.argv[3] === '1';
const browser = { gpu: { requestAdapter: async () => ({}) } };
Object.defineProperty(globalThis, 'navigator', { value: browser });
let gl = false;
globalThis.document = { createElement: tag => ({
  getContext: api => tag === 'canvas' && api === 'webgl2' && gl ? {} : null,
}) };

assert.equal(await graphics(), 'webgpu');
browser.gpu.requestAdapter = async () => null;
await assert.rejects(graphics(), /needs WebGPU or WebGL2/);
gl = true;
for (const gpu of [undefined, browser.gpu, { requestAdapter: async () => { throw Error('adapter refused'); } }]) {
  browser.gpu = gpu;
  if (linked) assert.equal(await graphics(), 'webgl2');
  else await assert.rejects(graphics(), /WebGL2.*player.*WebGPU/);
}

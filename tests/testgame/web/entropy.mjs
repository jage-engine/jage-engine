import { strict as check } from 'node:assert';
import { readFileSync } from 'node:fs';
import { test } from 'node:test';
import { runInNewContext } from 'node:vm';

const source = readFileSync(new URL('../../../engine/scripting/src/web/library_csharp_web.js', import.meta.url), 'utf8');

function runtime(crypto, heap = new Uint8Array(70002)) {
  let fill;
  runInNewContext(source, { crypto, HEAPU8: heap, addToLibrary(lib) { fill = lib.mono_wasm_browser_entropy; } });
  return { heap, fill };
}

test('the browser fills a long range in bounded calls', () => {
  const sizes = [];
  const { heap, fill } = runtime({ getRandomValues(bytes) {
    check.ok(bytes.length <= 65536);
    sizes.push(bytes.length);
    return bytes.fill(sizes.length);
  } });
  check.equal(fill(1, 70000), 0);
  check.deepEqual(sizes, [65536, 4464]);
  check.equal(heap[0], 0);
  check.ok(heap.subarray(1, 65537).every(x => x === 1));
  check.ok(heap.subarray(65537, 70001).every(x => x === 2));
  check.equal(heap[70001], 0);
});

test('an absent entropy source reports failure', () => {
  check.equal(runtime(undefined).fill(1, 8), -1);
});

test('addresses in the upper half of the wasm heap stay unsigned', () => {
  const offsets = [];
  const { fill } = runtime({ getRandomValues() {} }, { set(part, offset) { offsets.push(offset); } });
  check.equal(fill(-2147483648, 65537), 0);
  check.deepEqual(offsets, [2147483648, 2147549184]);
});

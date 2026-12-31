// Generates the glTF extension fixtures in engine/assets/tests/fixtures/model (assets.model.gltf_ext, assets.model.meshopt):
//   meshopt.glb        EXT_meshopt_compression + KHR_mesh_quantization, fallback buffer without data: ATTRIBUTES (no filter, octahedral,
//                      exponential, quaternion), TRIANGLES (16 and 32 bit indices) and INDICES streams, an animation and a triangle strip
//   meshopt_plain.glb  the same scene with every compressed view replaced by the bytes the reference decoder produces for it
//   ext_materials.gltf KHR_texture_transform on every texture, KHR_materials_emissive_strength and KHR_mesh_quantization with
//                      BYTE, SHORT, UNSIGNED_BYTE and UNSIGNED_SHORT attributes (normalized and not)
// The streams come from the reference encoder of meshoptimizer (MIT, github.com/zeux/meshoptimizer, npm package "meshoptimizer"),
// the expected bytes from its reference decoder. Reproduce with:
//   mkdir /tmp/meshopt && cd /tmp/meshopt && npm install meshoptimizer@1.3.0
//   node engine/assets/tests/model_fixtures.mjs /tmp/meshopt engine/assets/tests/fixtures/model
import fs from 'node:fs';
import path from 'node:path';
import { pathToFileURL } from 'node:url';

const [pkgDir, outDir] = process.argv.slice(2);
if (!pkgDir || !outDir) {
	console.error('usage: node model_fixtures.mjs <directory with node_modules/meshoptimizer> <output directory>');
	process.exit(2);
}
const { MeshoptEncoder, MeshoptDecoder } = await import(pathToFileURL(path.join(pkgDir, 'node_modules/meshoptimizer/index.js')).href);
await MeshoptEncoder.ready;
await MeshoptDecoder.ready;

const pad4 = (n) => (n + 3) & ~3;
const bytesOf = (typed) => new Uint8Array(typed.buffer, typed.byteOffset, typed.byteLength);

// ---- the compressed scene -------------------------------------------------------------------------------------------------
const views = [];
function stream(source, count, stride, mode, filter = 'NONE', target = 0) {
	const compressed = MeshoptEncoder.encodeGltfBuffer(source, count, stride, mode);
	const decoded = new Uint8Array(count * stride);
	MeshoptDecoder.decodeGltfBuffer(decoded, count, stride, compressed, mode, filter);
	views.push({ compressed, decoded, count, stride, mode, filter, target });
	return views.length - 1;
}

const ARRAY_BUFFER = 34962, ELEMENT_ARRAY_BUFFER = 34963;
const SEG = 24, RING = 16, RADIUS = 1000;
const sphereCount = (SEG + 1) * (RING + 1);
const position = new Int16Array(sphereCount * 4), normal = new Float32Array(sphereCount * 4), tangent = new Float32Array(sphereCount * 4), uv = new Uint16Array(sphereCount * 2);
for (let r = 0; r <= RING; r++) {
	const phi = (Math.PI * r) / RING;
	for (let s = 0; s <= SEG; s++) {
		const theta = (2 * Math.PI * s) / SEG, i = r * (SEG + 1) + s;
		const x = Math.sin(phi) * Math.cos(theta), y = Math.cos(phi), z = Math.sin(phi) * Math.sin(theta);
		position.set([Math.round(x * RADIUS), Math.round(y * RADIUS), Math.round(z * RADIUS), 0], i * 4);
		normal.set([x, y, z, 0], i * 4);
		tangent.set([-Math.sin(theta), 0, Math.cos(theta), 1], i * 4);
		uv.set([Math.round((s / SEG) * 65535), Math.round((r / RING) * 65535)], i * 2);
	}
}
const sphereIndices = [];
for (let r = 0; r < RING; r++) for (let s = 0; s < SEG; s++) {
	const a = r * (SEG + 1) + s, b = a + 1, c = a + SEG + 1, d = c + 1;
	sphereIndices.push(a, b, c, b, d, c);
}
const vPosition = stream(bytesOf(position), sphereCount, 8, 'ATTRIBUTES', 'NONE', ARRAY_BUFFER);
const vNormal = stream(MeshoptEncoder.encodeFilterOct(normal, sphereCount, 4, 8), sphereCount, 4, 'ATTRIBUTES', 'OCTAHEDRAL', ARRAY_BUFFER);
const vTangent = stream(MeshoptEncoder.encodeFilterOct(tangent, sphereCount, 4, 8), sphereCount, 4, 'ATTRIBUTES', 'OCTAHEDRAL', ARRAY_BUFFER);
const vUv = stream(bytesOf(uv), sphereCount, 4, 'ATTRIBUTES', 'NONE', ARRAY_BUFFER);
const vSphereIndex = stream(bytesOf(Uint16Array.from(sphereIndices)), sphereIndices.length, 2, 'TRIANGLES', 'NONE', ELEMENT_ARRAY_BUFFER);

const N = 10, planeCount = (N + 1) * (N + 1);
const planePos = new Float32Array(planeCount * 3), planeIndices = [];
for (let y = 0; y <= N; y++) for (let x = 0; x <= N; x++) planePos.set([x * 0.37 - 1.85, y * 0.37 - 1.85, 0.1 * Math.sin(x + y)], (y * (N + 1) + x) * 3);
for (let y = 0; y < N; y++) for (let x = 0; x < N; x++) {
	const a = y * (N + 1) + x, b = a + 1, c = a + N + 1, d = c + 1;
	planeIndices.push(a, b, c, b, d, c);
}
const vPlanePos = stream(MeshoptEncoder.encodeFilterExp(planePos, planeCount, 12, 15, 'SharedVector'), planeCount, 12, 'ATTRIBUTES', 'EXPONENTIAL', ARRAY_BUFFER);
const vPlaneIndex = stream(bytesOf(Uint32Array.from(planeIndices)), planeIndices.length, 4, 'TRIANGLES', 'NONE', ELEMENT_ARRAY_BUFFER);

const stripCount = 16, stripPos = new Float32Array(stripCount * 3);
for (let i = 0; i < stripCount; i++) stripPos.set([(i >> 1) * 0.5, (i & 1) * 0.5, 0], i * 3);
const stripIndices = [0, 1, 2, 3, 4, 5, 5, 6, 6, 7, 8, 9, 10, 11, 12, 13, 14, 15];
const vStripPos = stream(bytesOf(stripPos), stripCount, 12, 'ATTRIBUTES', 'NONE', ARRAY_BUFFER);
const vStripIndex = stream(bytesOf(Uint16Array.from(stripIndices)), stripIndices.length, 2, 'INDICES', 'NONE', ELEMENT_ARRAY_BUFFER);

const KEYS = 12;
const times = new Float32Array(KEYS), rotations = new Float32Array(KEYS * 4), translations = new Float32Array(KEYS * 3);
for (let k = 0; k < KEYS; k++) {
	const t = (k / (KEYS - 1)) * 2, a = t * Math.PI;
	times[k] = t;
	rotations.set([0, Math.sin(a / 2), 0, Math.cos(a / 2)], k * 4);
	translations.set([0, 0.5 * Math.sin(t), k * 0.1], k * 3);
}
const vTimes = stream(MeshoptEncoder.encodeFilterExp(times, KEYS, 4, 23, 'Separate'), KEYS, 4, 'ATTRIBUTES', 'EXPONENTIAL');
const vRotations = stream(MeshoptEncoder.encodeFilterQuat(rotations, KEYS, 8, 12), KEYS, 8, 'ATTRIBUTES', 'QUATERNION');
const vTranslations = stream(MeshoptEncoder.encodeFilterExp(translations, KEYS, 12, 15, 'SharedVector'), KEYS, 12, 'ATTRIBUTES', 'EXPONENTIAL');

const accessors = [
	{ bufferView: vPosition, componentType: 5122, count: sphereCount, type: 'VEC3', min: [-RADIUS, -RADIUS, -RADIUS], max: [RADIUS, RADIUS, RADIUS] },  // 0
	{ bufferView: vNormal, componentType: 5120, normalized: true, count: sphereCount, type: 'VEC3' },                                                  // 1
	{ bufferView: vTangent, componentType: 5120, normalized: true, count: sphereCount, type: 'VEC4' },                                                 // 2
	{ bufferView: vUv, componentType: 5123, normalized: true, count: sphereCount, type: 'VEC2' },                                                      // 3
	{ bufferView: vSphereIndex, componentType: 5123, count: sphereIndices.length, type: 'SCALAR' },                                                    // 4
	{ bufferView: vPlanePos, componentType: 5126, count: planeCount, type: 'VEC3', min: [-1.85, -1.85, -0.1], max: [1.85, 1.85, 0.1] },               // 5
	{ bufferView: vPlaneIndex, componentType: 5125, count: planeIndices.length, type: 'SCALAR' },                                                      // 6
	{ bufferView: vStripPos, componentType: 5126, count: stripCount, type: 'VEC3', min: [0, 0, 0], max: [3.5, 0.5, 0] },                               // 7
	{ bufferView: vStripIndex, componentType: 5123, count: stripIndices.length, type: 'SCALAR' },                                                      // 8
	{ bufferView: vTimes, componentType: 5126, count: KEYS, type: 'SCALAR', min: [0], max: [2] },                                                      // 9
	{ bufferView: vRotations, componentType: 5122, normalized: true, count: KEYS, type: 'VEC4' },                                                      // 10
	{ bufferView: vTranslations, componentType: 5126, count: KEYS, type: 'VEC3' },                                                                     // 11
];
const meshes = [
	{ name: 'Sphere', primitives: [{ attributes: { POSITION: 0, NORMAL: 1, TANGENT: 2, TEXCOORD_0: 3 }, indices: 4 }] },
	{ name: 'Plane', primitives: [{ attributes: { POSITION: 5 }, indices: 6 }] },
	{ name: 'Strip', primitives: [{ attributes: { POSITION: 7 }, indices: 8, mode: 5 }] },
];
const nodes = [
	{ name: 'Spin', children: [1] },
	{ name: 'Sphere', mesh: 0, scale: [1 / RADIUS, 1 / RADIUS, 1 / RADIUS] },
	{ name: 'Plane', mesh: 1, translation: [4, 0, 0] },
	{ name: 'Strip', mesh: 2, translation: [-4, 0, 0] },
];
const animations = [{
	name: 'Turn',
	samplers: [{ input: 9, output: 10, interpolation: 'LINEAR' }, { input: 9, output: 11, interpolation: 'LINEAR' }],
	channels: [{ sampler: 0, target: { node: 0, path: 'rotation' } }, { sampler: 1, target: { node: 0, path: 'translation' } }],
}];

function glb(json, bin) {
	const jsonText = Buffer.from(JSON.stringify(json), 'utf8');
	const jsonChunk = Buffer.concat([jsonText, Buffer.alloc(pad4(jsonText.length) - jsonText.length, 0x20)]);
	const binChunk = Buffer.concat([bin, Buffer.alloc(pad4(bin.length) - bin.length, 0)]);
	const header = Buffer.alloc(12);
	header.write('glTF', 0, 'latin1');
	header.writeUInt32LE(2, 4);
	header.writeUInt32LE(12 + 8 + jsonChunk.length + 8 + binChunk.length, 8);
	const chunkHead = (len, type) => { const h = Buffer.alloc(8); h.writeUInt32LE(len, 0); h.writeUInt32LE(type, 4); return h; };
	return Buffer.concat([header, chunkHead(jsonChunk.length, 0x4e4f534a), jsonChunk, chunkHead(binChunk.length, 0x004e4942), binChunk]);
}

function scene(compressed) {
	const chunks = [];
	let binSize = 0, fallbackSize = 0;
	const bufferViews = views.map((v) => {
		const view = { buffer: compressed ? 1 : 0, byteOffset: 0, byteLength: v.decoded.length };
		if (v.target === ARRAY_BUFFER) view.byteStride = v.stride;
		if (v.target !== 0) view.target = v.target;
		const payload = compressed ? v.compressed : v.decoded;
		const offset = binSize;
		chunks.push(Buffer.from(payload), Buffer.alloc(pad4(payload.length) - payload.length, 0));
		binSize += pad4(payload.length);
		if (compressed) {
			view.byteOffset = fallbackSize;
			fallbackSize += pad4(v.decoded.length);
			view.extensions = { EXT_meshopt_compression: { buffer: 0, byteOffset: offset, byteLength: v.compressed.length, byteStride: v.stride, mode: v.mode, count: v.count, ...(v.filter !== 'NONE' ? { filter: v.filter } : {}) } };
		} else {
			view.byteOffset = offset;
		}
		return view;
	});
	const buffers = [{ byteLength: binSize }];
	if (compressed) buffers.push({ byteLength: fallbackSize, extensions: { EXT_meshopt_compression: { fallback: true } } });
	const extensions = compressed ? ['KHR_mesh_quantization', 'EXT_meshopt_compression'] : ['KHR_mesh_quantization'];
	const json = {
		asset: { version: '2.0', generator: 'engine/assets/tests/model_fixtures.mjs' },
		extensionsUsed: extensions, extensionsRequired: extensions,
		scene: 0, scenes: [{ nodes: [0, 2, 3] }], nodes, meshes, accessors, bufferViews, buffers, animations,
	};
	return glb(json, Buffer.concat(chunks));
}
fs.writeFileSync(path.join(outDir, 'meshopt.glb'), scene(true));
fs.writeFileSync(path.join(outDir, 'meshopt_plain.glb'), scene(false));

// ---- quantized attributes, texture transforms and emissive strength -------------------------------------------------------------
function pack(parts) {
	const chunks = [];
	const views2 = [];
	let size = 0;
	for (const p of parts) {
		const b = Buffer.from(bytesOf(p.data));
		views2.push({ buffer: 0, byteOffset: size, byteLength: b.length, ...(p.stride ? { byteStride: p.stride } : {}) });
		chunks.push(b, Buffer.alloc(pad4(b.length) - b.length, 0));
		size += pad4(b.length);
	}
	return { bin: Buffer.concat(chunks), views: views2, size };
}
const q = pack([
	{ data: Int16Array.from([-100, -100, 0, 0, 100, -100, 0, 0, 100, 100, 0, 0, -100, 100, 300, 0]), stride: 8 },                      // POSITION SHORT, scaled by the node
	{ data: Int8Array.from([0, 0, 127, 0, 0, 127, 0, 0, -127, 0, 0, 0, 0, -128, 0, 0]), stride: 4 },                                 // NORMAL BYTE normalized (-128 clamps to -1)
	{ data: Int8Array.from([127, 0, 0, 127, 127, 0, 0, -127, 0, 127, 0, 127, 0, 0, 127, -127]), stride: 4 },                         // TANGENT BYTE normalized
	{ data: Uint16Array.from([0, 0, 65535, 0, 65535, 65535, 0, 32768]), stride: 4 },                                                   // TEXCOORD_0 UNSIGNED_SHORT normalized
	{ data: Int8Array.from([2, 3, 0, 0, 6, 3, 0, 0, 6, 9, 0, 0, 2, 9, 0, 0]), stride: 4 },                                                                      // TEXCOORD_1 BYTE, not normalized
	{ data: Uint8Array.from([255, 0, 0, 255, 0, 255, 0, 128, 0, 0, 255, 255, 255, 255, 255, 0]), stride: 4 },                         // COLOR_0 UNSIGNED_BYTE normalized
	{ data: Uint8Array.from([0, 1, 2, 0, 2, 3]) },                                                                                      // indices UNSIGNED_BYTE
]);
const textureInfo = (extra) => ({ index: 0, ...extra });
const materialJson = [
	{
		name: 'Transformed',
		pbrMetallicRoughness: {
			baseColorTexture: textureInfo({ extensions: { KHR_texture_transform: { offset: [0.25, 0.5], scale: [2, 3], texCoord: 1 } } }),
			metallicRoughnessTexture: textureInfo({ extensions: { KHR_texture_transform: { rotation: 0.5 } } }),
		},
		normalTexture: textureInfo({ scale: 0.8, extensions: { KHR_texture_transform: { offset: [0.1, 0.2] } } }),
		occlusionTexture: textureInfo({ strength: 0.9, texCoord: 1, extensions: { KHR_texture_transform: { scale: [4, 4] } } }),
		emissiveTexture: textureInfo({ extensions: { KHR_texture_transform: { offset: [-0.5, 0.75], rotation: 1.5, scale: [0.5, 0.25] } } }),
		emissiveFactor: [0.5, 0.25, 1],
		extensions: { KHR_materials_emissive_strength: { emissiveStrength: 4 } },
	},
	{ name: 'Plain', pbrMetallicRoughness: { baseColorTexture: textureInfo({ texCoord: 1 }) }, emissiveFactor: [1, 0.5, 0.25], extensions: { KHR_materials_emissive_strength: {} } },
];
const ext = {
	asset: { version: '2.0', generator: 'engine/assets/tests/model_fixtures.mjs' },
	extensionsUsed: ['KHR_texture_transform', 'KHR_materials_emissive_strength', 'KHR_mesh_quantization', 'KHR_materials_unlit'],
	extensionsRequired: ['KHR_mesh_quantization', 'KHR_texture_transform'],
	scene: 0, scenes: [{ nodes: [0] }],
	nodes: [{ name: 'Quad', mesh: 0, scale: [0.01, 0.01, 0.01], translation: [1, 2, 3] }],
	meshes: [{ name: 'Quad', primitives: [{ attributes: { POSITION: 0, NORMAL: 1, TANGENT: 2, TEXCOORD_0: 3, TEXCOORD_1: 4, COLOR_0: 5 }, indices: 6, material: 0 }] }],
	materials: materialJson,
	textures: [{ source: 0 }], images: [{ uri: 'crate_albedo.png' }],
	accessors: [
		{ bufferView: 0, componentType: 5122, count: 4, type: 'VEC3', min: [-100, -100, 0], max: [100, 100, 300] },
		{ bufferView: 1, componentType: 5120, normalized: true, count: 4, type: 'VEC3' },
		{ bufferView: 2, componentType: 5120, normalized: true, count: 4, type: 'VEC4' },
		{ bufferView: 3, componentType: 5123, normalized: true, count: 4, type: 'VEC2' },
		{ bufferView: 4, componentType: 5120, count: 4, type: 'VEC2' },
		{ bufferView: 5, componentType: 5121, normalized: true, count: 4, type: 'VEC4' },
		{ bufferView: 6, componentType: 5121, count: 6, type: 'SCALAR' },
	],
	bufferViews: q.views,
	buffers: [{ byteLength: q.size, uri: 'data:application/octet-stream;base64,' + q.bin.toString('base64') }],
};
fs.writeFileSync(path.join(outDir, 'ext_materials.gltf'), JSON.stringify(ext, null, '\t') + '\n');
console.log('wrote meshopt.glb, meshopt_plain.glb, ext_materials.gltf');

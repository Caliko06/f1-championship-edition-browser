// tools/gpubench.mjs — WebGPU twin of tools/glbench.mjs: what do N tiny draws cost through Dawn/Metal when each draw changes
// pipeline (K distinct pipelines), bind groups and vertex buffers? Answers "is ANGLE/WebGL the floor?" in seconds.
// usage: node tools/gpubench.mjs [draws=2400] [frames=10]
import { launch } from "./_browser.mjs";

const DRAWS = +process.argv[2] || 2400;
const FRAMES = +process.argv[3] || 10;

const page_js = `(async (DRAWS, FRAMES) => {
  if (!navigator.gpu) return { error: "no navigator.gpu" };
  const adapter = await navigator.gpu.requestAdapter({ powerPreference: "high-performance" });
  if (!adapter) return { error: "no adapter" };
  const device = await adapter.requestDevice();
  const W = 1280, H = 720, IDX = 90, VERTS = 32, S = 64;
  const colorMs = device.createTexture({ size: [W, H], format: "rgba8unorm", sampleCount: 4, usage: GPUTextureUsage.RENDER_ATTACHMENT });
  const colorRes = device.createTexture({ size: [W, H], format: "rgba8unorm", usage: GPUTextureUsage.RENDER_ATTACHMENT | GPUTextureUsage.COPY_SRC });
  const depth = device.createTexture({ size: [W, H], format: "depth24plus-stencil8", sampleCount: 4, usage: GPUTextureUsage.RENDER_ATTACHMENT });
  const wgsl = (k) => \`
    struct B { d : array<vec4f, 16> };
    @group(0) @binding(0) var<uniform> b : B;
    @group(1) @binding(0) var s0 : texture_2d<f32>;
    @group(1) @binding(1) var s1 : texture_2d<f32>;
    @group(1) @binding(2) var s2 : texture_2d<f32>;
    @group(1) @binding(3) var smp : sampler;
    struct VO { @builtin(position) pos : vec4f, @location(0) uv : vec2f, @location(1) col : vec4f };
    @vertex fn vs(@location(0) p : vec3f, @location(1) n : vec4f, @location(2) t : vec4f, @location(3) c : vec4f) -> VO {
      var o : VO; o.pos = vec4f(p.xy * 0.03, p.z * 0.5 + 0.5, 1.0); o.uv = t.xy; o.col = c * b.d[\${k % 16}]; return o; }
    @fragment fn fs(i : VO) -> @location(0) vec4f {
      return i.col * textureSample(s0, smp, i.uv) + vec4f(\${(k * 0.001).toFixed(3)}) * textureSample(s1, smp, i.uv * 2.0) * textureSample(s2, smp, i.uv * 0.5); }\`;
  const mods = []; for (let k = 0; k < 64; k++) mods.push(device.createShaderModule({ code: wgsl(k) }));
  const bgl0 = device.createBindGroupLayout({ entries: [{ binding: 0, visibility: GPUShaderStage.VERTEX, buffer: { type: "uniform", hasDynamicOffset: true } }] });
  const bgl1 = device.createBindGroupLayout({ entries: [0, 1, 2].map((b) => ({ binding: b, visibility: GPUShaderStage.FRAGMENT, texture: {} })).concat([{ binding: 3, visibility: GPUShaderStage.FRAGMENT, sampler: {} }]) });
  const layout = device.createPipelineLayout({ bindGroupLayouts: [bgl0, bgl1] });
  const BL = [["one", "zero"], ["src-alpha", "one-minus-src-alpha"], ["one", "one"], ["dst", "zero"], ["src-alpha", "one"], ["zero", "src"], ["one", "one-minus-src-alpha"], ["one-minus-dst-alpha", "one"]];
  const CM = [0xF, 0x7, 0x8, 0x1, 0x2, 0x4, 0xB, 0xE];
  const fmtOf = (v) => (v & 1) ? "float32x4" : "float32x4";
  const pipes = new Map();
  const getPipe = (pr, v) => { const key = pr + ":" + v; let p = pipes.get(key); if (p) return p;
    const bl = BL[v & 7], cm = CM[(v >> 3) & 7], a1 = ((v >> 6) & 1) ? "unorm8x4" : "float32x4";
    p = device.createRenderPipeline({ layout, vertex: { module: mods[pr], entryPoint: "vs", buffers: [
        { arrayStride: S, attributes: [{ shaderLocation: 0, offset: 0, format: "float32x3" }] },
        { arrayStride: S, attributes: [{ shaderLocation: 1, offset: 16, format: a1 }] },
        { arrayStride: S, attributes: [{ shaderLocation: 2, offset: 32, format: "float32x4" }] },
        { arrayStride: S, attributes: [{ shaderLocation: 3, offset: 48, format: "float32x4" }] }] },
      fragment: { module: mods[pr], entryPoint: "fs", targets: [{ format: "rgba8unorm", writeMask: cm, blend: { color: { srcFactor: bl[0], dstFactor: bl[1] }, alpha: { srcFactor: bl[0], dstFactor: bl[1] } } }] },
      primitive: { topology: "triangle-list", cullMode: "back" }, depthStencil: { format: "depth24plus-stencil8", depthWriteEnabled: true, depthCompare: "less" }, multisample: { count: 4 } });
    pipes.set(key, p); return p; };
  const vd = new Float32Array(DRAWS * VERTS * S / 4);
  for (let m = 0; m < DRAWS; m++) { const ox = (Math.random() * 2 - 1) * 20, oy = (Math.random() * 2 - 1) * 12;
    for (let v = 0; v < VERTS; v++) { const b = (m * VERTS + v) * (S / 4); const a = v / VERTS * 6.283; vd[b] = ox + Math.cos(a) * 0.4; vd[b + 1] = oy + Math.sin(a) * 0.4; vd[b + 2] = 0; vd[b + 8] = v / VERTS; vd[b + 9] = 0.5; } }
  const vbuf = device.createBuffer({ size: vd.byteLength, usage: GPUBufferUsage.VERTEX | GPUBufferUsage.COPY_DST }); device.queue.writeBuffer(vbuf, 0, vd);
  const idx = new Uint16Array(IDX); for (let i = 0; i < 30; i++) { idx[i * 3] = 0; idx[i * 3 + 1] = 1 + (i % 30); idx[i * 3 + 2] = 2 + (i % 30); }
  const ibuf = device.createBuffer({ size: 256, usage: GPUBufferUsage.INDEX | GPUBufferUsage.COPY_DST }); device.queue.writeBuffer(ibuf, 0, idx);
  const ubuf = device.createBuffer({ size: 256 * 64, usage: GPUBufferUsage.UNIFORM | GPUBufferUsage.COPY_DST });
  const bg0 = device.createBindGroup({ layout: bgl0, entries: [{ binding: 0, resource: { buffer: ubuf, size: 256 } }] });
  const smp = device.createSampler({ magFilter: "linear", minFilter: "linear" });
  const texs = []; for (let k = 0; k < 128; k++) { const t = device.createTexture({ size: [64, 64], format: "rgba8unorm", usage: GPUTextureUsage.TEXTURE_BINDING | GPUTextureUsage.COPY_DST });
    device.queue.writeTexture({ texture: t }, new Uint8Array(64 * 64 * 4).fill(180), { bytesPerRow: 256 }, [64, 64]); texs.push(t.createView()); }
  const bg1 = []; for (let k = 0; k < 128; k++) bg1.push(device.createBindGroup({ layout: bgl1, entries: [
      { binding: 0, resource: texs[k] }, { binding: 1, resource: texs[(k + 1) & 127] }, { binding: 2, resource: texs[(k + 2) & 127] }, { binding: 3, resource: smp }] }));
  const out = {};
  const frame = async (K, mode) => {
    const t0 = performance.now();
    const enc = device.createCommandEncoder();
    const pass = enc.beginRenderPass({ colorAttachments: [{ view: colorMs.createView(), resolveTarget: colorRes.createView(), loadOp: "clear", storeOp: "discard", clearValue: [0, 0, 0, 1] }],
      depthStencilAttachment: { view: depth.createView(), depthLoadOp: "clear", depthClearValue: 1, depthStoreOp: "discard", stencilLoadOp: "clear", stencilStoreOp: "discard" } });
    for (let i = 0; i < DRAWS; i++) {
      const key = (i * 37) % K; const pr = key % 64, v = (key / 64) | 0;
      pass.setPipeline(getPipe(pr, mode === "fixed" ? 0 : v));
      pass.setBindGroup(0, bg0, [(i & 63) * 256]);
      pass.setBindGroup(1, bg1[i & 127]);
      const base = (i % DRAWS) * VERTS * S;
      for (let a = 0; a < 4; a++) pass.setVertexBuffer(a, vbuf, base);
      pass.setIndexBuffer(ibuf, "uint16");
      pass.drawIndexed(IDX);
    }
    pass.end(); const tEnc = performance.now() - t0;
    device.queue.submit([enc.finish()]); await device.queue.onSubmittedWorkDone();
    return [performance.now() - t0, tEnc];
  };
  // K distinct (program x blend x mask x format) pipelines; keys cycled every draw, like the game's 450 transitions/frame
  for (const K of [1, 16, 64, 96, 128, 152, 256, 512, 1024]) {
    for (let w = 0; w < 3; w++) await frame(K); // creates pipelines lazily + warms
    const tot = [], enc = []; for (let r = 0; r < FRAMES; r++) { const [a, b] = await frame(K); tot.push(a); enc.push(b); }
    tot.sort((x, y) => x - y); enc.sort((x, y) => x - y);
    out["K=" + String(K).padStart(4) + " distinct pipelines (" + pipes.size + " built)"] = [+tot[tot.length >> 1].toFixed(2), +enc[enc.length >> 1].toFixed(2)];
  }
  out.adapter = (adapter.info ? adapter.info.description + " " + adapter.info.vendor : "?");
  return out;
})`;

const b = await launch(["--enable-unsafe-webgpu", "--enable-features=WebGPU"]);
const p = await b.newPage();
await p.goto(process.env.BENCH_URL || "http://127.0.0.1:8458/robots.txt");
p.on("console", (m) => { if (m.type() === "error" || m.type() === "warning") console.log("[page]", m.text().slice(0, 200)); });
const r = await p.evaluate(`${page_js}(${DRAWS}, ${FRAMES})`);
await b.close();
if (r.error) { console.log(r.error); process.exit(1); }
console.log(`WebGPU, draws/frame=${DRAWS}, median of ${FRAMES} frames: total ms (to GPU done) / JS encode ms  | ${r.adapter}`);
for (const [k, v] of Object.entries(r)) if (Array.isArray(v)) console.log(`${String(v[0]).padStart(8)} ms  [${(v[0] / DRAWS * 1000).toFixed(2).padStart(6)} us/draw]  encode ${String(v[1]).padStart(6)} ms   ${k}`);

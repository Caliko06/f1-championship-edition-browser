// tools/replaybench.mjs — replay a race's REAL programs in their REAL per-draw order (captured from the render worker
// with a [glslcap] dump: {seq: program id per draw, progs: [{id, vs, fs}]}) as tiny draws, and time Chrome's GPU-process
// path for variants of the program stream: what the game's shader set itself costs ANGLE-Metal, in seconds.
// usage: node tools/replaybench.mjs <cap.json> [frames=8]      (headless, muted, same flags as qa.mjs)
import fs from "fs";
import { launch } from "./_browser.mjs";

const cap = JSON.parse(fs.readFileSync(process.argv[2], "utf8"));
const FRAMES = +process.argv[3] || 8;
const body = (s) => s.slice(s.indexOf("void main"));

// program-id remaps evaluated on the same draw sequence
const ids = cap.progs.map((p) => p.id);
const byId = new Map(cap.progs.map((p) => [p.id, p]));
const remap = {};
remap["real"] = Object.fromEntries(ids.map((i) => [i, i]));
{ const rep = new Map(); remap["cube/2D variants merged"] = Object.fromEntries(ids.map((i) => { const p = byId.get(i), k = p.vs + "\u0000" + body(p.fs); if (!rep.has(k)) rep.set(k, i); return [i, rep.get(k)]; })); }
for (const cap_ of [96, 80, 64, 48]) {   // only the cap_ most used programs keep their identity, the rest fold onto them
  const cnt = new Map(); for (const x of cap.seq) cnt.set(x, (cnt.get(x) || 0) + 1);
  const top = [...cnt.entries()].sort((a, b) => b[1] - a[1]).map((e) => e[0]).slice(0, cap_);
  remap[`fold to ${cap_} programs`] = Object.fromEntries(ids.map((i) => [i, top.includes(i) ? i : top[i % top.length]]));
}

// exact merge: K programs with the same header (FC[] size normalized to the largest) become one GL program whose
// main() calls the selected original main (renamed), chosen by a uniform: each branch is the unchanged original code
const hdrOf = (s) => s.slice(0, s.indexOf("void main"));
const fcN = (s) => +((/uniform vec4 FC\[(\d+)\];/.exec(s) || [0, 0])[1]);
const merged = {};
for (const K of [2, 4, 8]) {
  const groups = new Map();
  for (const p of cap.progs) { const k = hdrOf(p.vs) + "\u0000" + hdrOf(p.fs).replace(/uniform vec4 FC\[\d+\];/, "uniform vec4 FC[N];");
    if (!groups.has(k)) groups.set(k, []); groups.get(k).push(p); }
  const out = [];   // {vs, fs, members: [id...]}
  for (const list of groups.values()) for (let i = 0; i < list.length; i += K) {
    const mem = list.slice(i, i + K), fmax = Math.max(1, ...mem.map((m) => fcN(m.fs)));
    const mk = (key) => { const h = hdrOf(mem[0][key]).replace(/uniform vec4 FC\[\d+\];/, "uniform vec4 FC[" + fmax + "];");
      let src = h + "uniform int u_sel;\n";
      mem.forEach((m, j) => { src += m[key].slice(m[key].indexOf("void main")).replace("void main()", "void fce_m" + j + "()") + "\n"; });
      src += "void main() {\n"; mem.forEach((m, j) => { src += (j ? " else " : " ") + (j < mem.length - 1 ? "if (u_sel == " + j + ") " : "") + "fce_m" + j + "();\n"; }); return src + "}\n"; };
    out.push({ vs: mk("vs"), fs: mk("fs"), members: mem.map((m) => m.id) });
  }
  merged[K] = out;
}
const page_js = `(async (CAP, REMAP, FRAMES, MERGED) => {
  const c = document.createElement("canvas"); c.width = 1280; c.height = 720; document.body.append(c);
  const gl = c.getContext("webgl2", { antialias: false, alpha: false, depth: false, stencil: false, powerPreference: "high-performance" });
  const rbC = gl.createRenderbuffer(); gl.bindRenderbuffer(gl.RENDERBUFFER, rbC); gl.renderbufferStorageMultisample(gl.RENDERBUFFER, 4, gl.RGBA8, 1280, 720);
  const rbD = gl.createRenderbuffer(); gl.bindRenderbuffer(gl.RENDERBUFFER, rbD); gl.renderbufferStorageMultisample(gl.RENDERBUFFER, 4, gl.DEPTH24_STENCIL8, 1280, 720);
  const fb = gl.createFramebuffer(); gl.bindFramebuffer(gl.FRAMEBUFFER, fb);
  gl.framebufferRenderbuffer(gl.FRAMEBUFFER, gl.COLOR_ATTACHMENT0, gl.RENDERBUFFER, rbC);
  gl.framebufferRenderbuffer(gl.FRAMEBUFFER, gl.DEPTH_STENCIL_ATTACHMENT, gl.RENDERBUFFER, rbD);
  gl.viewport(0, 0, 1280, 720); gl.enable(gl.DEPTH_TEST);
  const t0 = performance.now();
  const link = (vs, fs) => { const pr = gl.createProgram();
    for (const [ty, src] of [[gl.VERTEX_SHADER, vs], [gl.FRAGMENT_SHADER, fs]]) { const s = gl.createShader(ty); gl.shaderSource(s, src); gl.compileShader(s); gl.attachShader(pr, s); }
    gl.linkProgram(pr); return pr; };
  const progs = new Map(), tiny = new Map(), bad = [];
  const tvs = (k) => "#version 300 es\\nlayout(location=0) in vec4 a0; uniform vec4 k; void main(){ gl_Position = a0 * 0.001 + k * " + k + ".0; }";
  const tfs = (k) => "#version 300 es\\nprecision highp float; out vec4 o; void main(){ o = vec4(" + (k / 1000).toFixed(4) + "); }";
  for (const p of CAP.progs) { progs.set(p.id, link(p.vs, p.fs)); tiny.set(p.id, link(tvs(p.id), tfs(p.id))); }
  for (const [id, pr] of progs) { if (!gl.getProgramParameter(pr, gl.LINK_STATUS)) { bad.push(id); continue; }
    gl.useProgram(pr); const nb = gl.getProgramParameter(pr, gl.ACTIVE_UNIFORM_BLOCKS); for (let b = 0; b < nb; b++) gl.uniformBlockBinding(pr, b, b);
    const nu = gl.getProgramParameter(pr, gl.ACTIVE_UNIFORMS);
    for (let u = 0; u < nu; u++) { const inf = gl.getActiveUniform(pr, u); const m = /^(v?)tex(\\d+)/.exec(inf.name);
      if (m && (inf.type === gl.SAMPLER_2D || inf.type === gl.SAMPLER_CUBE)) gl.uniform1i(gl.getUniformLocation(pr, inf.name), (m[1] ? 16 : 0) + +m[2]); } }
  for (const id of bad) progs.delete(id);
  const mtab = {}, mbad = {};
  for (const K of Object.keys(MERGED)) { const t = new Map(); mbad[K] = 0;
    for (const g of MERGED[K]) { const pr = link(g.vs, g.fs); if (!gl.getProgramParameter(pr, gl.LINK_STATUS)) { mbad[K]++; if (mbad[K] === 1) console.log("merge link fail " + gl.getProgramInfoLog(pr)); continue; }
      gl.useProgram(pr); const nb = gl.getProgramParameter(pr, gl.ACTIVE_UNIFORM_BLOCKS); for (let b = 0; b < nb; b++) gl.uniformBlockBinding(pr, b, b);
      const nu = gl.getProgramParameter(pr, gl.ACTIVE_UNIFORMS);
      for (let u = 0; u < nu; u++) { const inf = gl.getActiveUniform(pr, u); const m = /^(v?)tex(\\d+)/.exec(inf.name);
        if (m && (inf.type === gl.SAMPLER_2D || inf.type === gl.SAMPLER_CUBE)) gl.uniform1i(gl.getUniformLocation(pr, inf.name), (m[1] ? 16 : 0) + +m[2]); }
      const ls = gl.getUniformLocation(pr, "u_sel"); g.members.forEach((id, j) => t.set(id, { pr, ls, j })); }
    mtab[K] = t; }
  const t_link = performance.now() - t0;
  // all 16 attributes enabled from one buffer, 16 fragment + 4 vertex units with a 2D and a cube texture, 3 UBOs
  const vbo = gl.createBuffer(); gl.bindBuffer(gl.ARRAY_BUFFER, vbo); gl.bufferData(gl.ARRAY_BUFFER, new Float32Array(64 * 4).fill(0.01), gl.STATIC_DRAW);
  const vao = gl.createVertexArray(); gl.bindVertexArray(vao); for (let a = 0; a < 16; a++) { gl.enableVertexAttribArray(a); gl.vertexAttribPointer(a, 4, gl.FLOAT, false, 16, 0); }
  const ibo = gl.createBuffer(); gl.bindBuffer(gl.ELEMENT_ARRAY_BUFFER, ibo); gl.bufferData(gl.ELEMENT_ARRAY_BUFFER, new Uint16Array([0, 1, 2, 2, 1, 3]), gl.STATIC_DRAW);
  const px = new Uint8Array(16 * 16 * 4).fill(128);
  for (let u = 0; u < 20; u++) { gl.activeTexture(gl.TEXTURE0 + u);
    const t = gl.createTexture(); gl.bindTexture(gl.TEXTURE_2D, t); gl.texImage2D(gl.TEXTURE_2D, 0, gl.RGBA8, 16, 16, 0, gl.RGBA, gl.UNSIGNED_BYTE, px); gl.texParameteri(gl.TEXTURE_2D, gl.TEXTURE_MIN_FILTER, gl.LINEAR);
    const cb = gl.createTexture(); gl.bindTexture(gl.TEXTURE_CUBE_MAP, cb); for (let f = 0; f < 6; f++) gl.texImage2D(gl.TEXTURE_CUBE_MAP_POSITIVE_X + f, 0, gl.RGBA8, 16, 16, 0, gl.RGBA, gl.UNSIGNED_BYTE, px); gl.texParameteri(gl.TEXTURE_CUBE_MAP, gl.TEXTURE_MIN_FILTER, gl.LINEAR); }
  gl.activeTexture(gl.TEXTURE0);
  const ubo = gl.createBuffer(); gl.bindBuffer(gl.UNIFORM_BUFFER, ubo); gl.bufferData(gl.UNIFORM_BUFFER, 4096, gl.DYNAMIC_DRAW);
  for (let b = 0; b < 4; b++) gl.bindBufferRange(gl.UNIFORM_BUFFER, b, ubo, b * 1024, 1024);
  const rbR = gl.createRenderbuffer(); gl.bindRenderbuffer(gl.RENDERBUFFER, rbR); gl.renderbufferStorage(gl.RENDERBUFFER, gl.RGBA8, 1280, 720);
  const fbR = gl.createFramebuffer(); gl.bindFramebuffer(gl.FRAMEBUFFER, fbR); gl.framebufferRenderbuffer(gl.FRAMEBUFFER, gl.COLOR_ATTACHMENT0, gl.RENDERBUFFER, rbR);
  const px1 = new Uint8Array(4);
  const sync = () => { gl.bindFramebuffer(gl.READ_FRAMEBUFFER, fb); gl.bindFramebuffer(gl.DRAW_FRAMEBUFFER, fbR); gl.blitFramebuffer(0, 0, 1, 1, 0, 0, 1, 1, gl.COLOR_BUFFER_BIT, gl.NEAREST);
    gl.bindFramebuffer(gl.READ_FRAMEBUFFER, fbR); gl.readPixels(0, 0, 1, 1, gl.RGBA, gl.UNSIGNED_BYTE, px1); gl.bindFramebuffer(gl.FRAMEBUFFER, fb); };
  const SEQ = CAP.seq, PER = Math.round(SEQ.length / 8);   // ~one game frame of draws
  const run = (tbl, rm, sorted) => { const out = [];
    for (let f = 0; f < FRAMES + 2; f++) { gl.clear(gl.COLOR_BUFFER_BIT | gl.DEPTH_BUFFER_BIT); sync();
      let fr = SEQ.slice((f % 8) * PER, (f % 8 + 1) * PER).map((x) => rm[x]).filter((x) => tbl.has(x)); if (sorted) fr = fr.slice().sort((a, b) => a - b);
      const t = performance.now(); let last = -1;
      for (const id of fr) { if (id !== last) { gl.useProgram(tbl.get(id)); last = id; } gl.drawElements(gl.TRIANGLES, 6, gl.UNSIGNED_SHORT, 0); }
      sync(); out.push(performance.now() - t); }
    out.splice(0, 2); out.sort((a, b) => a - b); return +out[out.length >> 1].toFixed(2); };
  const runM = (t) => { const out = [];
    for (let f = 0; f < FRAMES + 2; f++) { gl.clear(gl.COLOR_BUFFER_BIT | gl.DEPTH_BUFFER_BIT); sync();
      const fr = SEQ.slice((f % 8) * PER, (f % 8 + 1) * PER).filter((x) => t.has(x));
      const tt = performance.now(); let lastP = null; const selOf = new Map();
      for (const id of fr) { const e = t.get(id); if (e.pr !== lastP) { gl.useProgram(e.pr); lastP = e.pr; } if (selOf.get(e.pr) !== e.j) { gl.uniform1i(e.ls, e.j); selOf.set(e.pr, e.j); } gl.drawElements(gl.TRIANGLES, 6, gl.UNSIGNED_SHORT, 0); }
      sync(); out.push(performance.now() - tt); }
    out.splice(0, 2); out.sort((a, b) => a - b); return +out[out.length >> 1].toFixed(2); };
  const res = { t_link: Math.round(t_link), bad: bad.length, draws_per_frame: PER };
  const names = Object.keys(REMAP);
  const cases = []; for (const n of names) cases.push(["real shaders, " + n, progs, REMAP[n], false]);
  cases.push(["tiny shaders, real", tiny, REMAP["real"], false]); cases.push(["real shaders, real, sorted by program", progs, REMAP["real"], true]);
  for (const [n, t, rm, s] of cases) run(t, rm, s);   // warm
  for (const K of Object.keys(mtab)) runM(mtab[K]);
  res.merge_link_fail = mbad;
  for (let rep = 0; rep < 3; rep++) for (const [n, t, rm, s] of cases) { const v = run(t, rm, s); res[n] = Math.min(res[n] ?? 1e9, v); }
  for (let rep = 0; rep < 3; rep++) for (const K of Object.keys(mtab)) { const v = runM(mtab[K]); const n = "real shaders, exact " + K + "-way merge (" + new Set([...mtab[K].values()].map((e) => e.pr)).size + " GL programs total)"; res[n] = Math.min(res[n] ?? 1e9, v); }
  return res;
})`;

const b = await launch();
const p = await b.newPage();
await p.goto("about:blank");
const r = await p.evaluate(`${page_js}(${JSON.stringify(cap)}, ${JSON.stringify(remap)}, ${FRAMES}, ${JSON.stringify(merged)})`);
await b.close();
const distinct = (rm) => new Set(cap.seq.slice(0, Math.round(cap.seq.length / 8)).map((x) => rm[x])).size;
for (const [k, v] of Object.entries(r)) { if (typeof v === "object") { console.log(k, JSON.stringify(v)); continue; }
  const n = k.replace(/^(real|tiny) shaders, /, "");
  console.log(`${String(v).padStart(8)}  ${k}${remap[n] ? `   (${distinct(remap[n])} programs in one frame)` : ""}`);
}

// tools/glbench.mjs — WebGL2 command-path microbench: what one draw and each state call cost in Chrome's GPU process
// (ANGLE -> Metal), in seconds instead of a 60 s race. Draws are tiny, so the wall time is the command stream, not fill.
// usage: node tools/glbench.mjs [draws=2400] [frames=12]      (headless, muted, same flags as qa.mjs)
import { launch } from "./_browser.mjs";

const DRAWS = +process.argv[2] || 2400;
const FRAMES = +process.argv[3] || 12;

const page_js = `(async (DRAWS, FRAMES, SWEEP, SWEEPLIST) => {
  const c = document.createElement("canvas"); c.width = 1280; c.height = 720; document.body.append(c);
  const gl = c.getContext("webgl2", { antialias: false, alpha: false, depth: false, stencil: false, powerPreference: "high-performance" });
  const mdi = gl.getExtension("WEBGL_multi_draw");
  const bi = gl.getExtension("WEBGL_draw_instanced_base_vertex_base_instance");
  const mbi = gl.getExtension("WEBGL_multi_draw_instanced_base_vertex_base_instance");
  // 4x MSAA colour + depth/stencil, like the game's render target
  const rbC = gl.createRenderbuffer(); gl.bindRenderbuffer(gl.RENDERBUFFER, rbC); gl.renderbufferStorageMultisample(gl.RENDERBUFFER, 4, gl.RGBA8, 1280, 720);
  const rbD = gl.createRenderbuffer(); gl.bindRenderbuffer(gl.RENDERBUFFER, rbD); gl.renderbufferStorageMultisample(gl.RENDERBUFFER, 4, gl.DEPTH24_STENCIL8, 1280, 720);
  const fb = gl.createFramebuffer(); gl.bindFramebuffer(gl.FRAMEBUFFER, fb);
  gl.framebufferRenderbuffer(gl.FRAMEBUFFER, gl.COLOR_ATTACHMENT0, gl.RENDERBUFFER, rbC);
  gl.framebufferRenderbuffer(gl.FRAMEBUFFER, gl.DEPTH_STENCIL_ATTACHMENT, gl.RENDERBUFFER, rbD);
  gl.viewport(0, 0, 1280, 720); gl.enable(gl.DEPTH_TEST); gl.enable(gl.CULL_FACE);
  const vs = (k) => "#version 300 es\\nlayout(location=0) in vec3 p; layout(location=1) in vec3 n; layout(location=2) in vec2 t; layout(location=3) in vec4 col;\\n" +
    "layout(std140) uniform B { vec4 d[16]; }; out vec2 vt; out vec4 vc;\\n" +
    "void main(){ vt=t; vc=col*d[" + (k % 16) + "]; gl_Position=vec4(p.xy*0.03+d[1].xy*0.0, p.z*0.5+0.5, 1.0); }";
  const fs = (k) => "#version 300 es\\nprecision highp float; uniform sampler2D s0; uniform sampler2D s1; uniform sampler2D s2; uniform sampler2D s3; in vec2 vt; in vec4 vc; out vec4 o;\\n" +
    "void main(){ o = vc*texture(s0, vt) + vec4(" + (k * 0.001).toFixed(3) + ")*texture(s1, vt*2.0)*texture(s2, vt*0.5); }";
  const mk = (k) => { const pr = gl.createProgram(); for (const [ty, src] of [[gl.VERTEX_SHADER, vs(k)], [gl.FRAGMENT_SHADER, fs(k)]]) { const s = gl.createShader(ty); gl.shaderSource(s, src); gl.compileShader(s); gl.attachShader(pr, s); }
    gl.linkProgram(pr); if (!gl.getProgramParameter(pr, gl.LINK_STATUS)) throw new Error(gl.getProgramInfoLog(pr));
    gl.useProgram(pr); gl.uniformBlockBinding(pr, gl.getUniformBlockIndex(pr, "B"), 0);
    for (let u = 0; u < 4; u++) gl.uniform1i(gl.getUniformLocation(pr, "s" + u), u); return pr; };
  const progs = []; for (let k = 0; k < 64; k++) progs.push(mk(k));
  const texs = []; const px = new Uint8Array(64 * 64 * 4).fill(180);
  for (let k = 0; k < 128; k++) { const t = gl.createTexture(); gl.bindTexture(gl.TEXTURE_2D, t); gl.texImage2D(gl.TEXTURE_2D, 0, gl.RGBA8, 64, 64, 0, gl.RGBA, gl.UNSIGNED_BYTE, px);
    gl.texParameteri(gl.TEXTURE_2D, gl.TEXTURE_MIN_FILTER, gl.LINEAR); texs.push(t); }
  // geometry: DRAWS meshes of 30 tris / 32 verts, stride 36 (3f 3f 2f 4ub... 3*4+3*4+2*4+4 = 36)
  const STRIDE = 36, VERTS = 32, IDX = 90;
  const vdata = new ArrayBuffer(DRAWS * VERTS * STRIDE); const f = new Float32Array(vdata), u8 = new Uint8Array(vdata);
  for (let m = 0; m < DRAWS; m++) { const ox = (Math.random() * 2 - 1) * 20, oy = (Math.random() * 2 - 1) * 12;
    for (let v = 0; v < VERTS; v++) { const b = (m * VERTS + v) * 9; const a = v / VERTS * 6.283; f[b] = ox + Math.cos(a) * 0.4; f[b + 1] = oy + Math.sin(a) * 0.4; f[b + 2] = Math.random() * 0.2 - 0.1;
      f[b + 3] = 0; f[b + 4] = 0; f[b + 5] = 1; f[b + 6] = v / VERTS; f[b + 7] = 0.5; u8[(m * VERTS + v) * STRIDE + 32] = 255; } }
  const idx = new Uint16Array(IDX); for (let i = 0; i < 30; i++) { idx[i * 3] = 0; idx[i * 3 + 1] = 1 + (i % 30); idx[i * 3 + 2] = 2 + (i % 30); }
  const idxAll = new Uint16Array(DRAWS * IDX); for (let m = 0; m < DRAWS; m++) idxAll.set(idx.map(v => v % VERTS), m * IDX);
  const vbo = gl.createBuffer(); gl.bindBuffer(gl.ARRAY_BUFFER, vbo); gl.bufferData(gl.ARRAY_BUFFER, vdata, gl.STATIC_DRAW);
  const vbo2 = gl.createBuffer(); gl.bindBuffer(gl.ARRAY_BUFFER, vbo2); gl.bufferData(gl.ARRAY_BUFFER, vdata, gl.STATIC_DRAW);
  const ibo = gl.createBuffer(); gl.bindBuffer(gl.ELEMENT_ARRAY_BUFFER, ibo); gl.bufferData(gl.ELEMENT_ARRAY_BUFFER, idx, gl.STATIC_DRAW);
  const ibo2 = gl.createBuffer(); gl.bindBuffer(gl.ELEMENT_ARRAY_BUFFER, ibo2); gl.bufferData(gl.ELEMENT_ARRAY_BUFFER, idxAll, gl.STATIC_DRAW);
  const ubo = gl.createBuffer(); gl.bindBuffer(gl.UNIFORM_BUFFER, ubo); gl.bufferData(gl.UNIFORM_BUFFER, 256 * 64, gl.DYNAMIC_DRAW);
  const setAttr = (off) => { gl.vertexAttribPointer(0, 3, gl.FLOAT, false, STRIDE, off); gl.vertexAttribPointer(1, 3, gl.FLOAT, false, STRIDE, off + 12);
    gl.vertexAttribPointer(2, 2, gl.FLOAT, false, STRIDE, off + 24); gl.vertexAttribPointer(3, 4, gl.UNSIGNED_BYTE, true, STRIDE, off + 32); };
  const mkVao = () => { const v = gl.createVertexArray(); gl.bindVertexArray(v); gl.bindBuffer(gl.ARRAY_BUFFER, vbo); gl.bindBuffer(gl.ELEMENT_ARRAY_BUFFER, ibo);
    for (let a = 0; a < 4; a++) gl.enableVertexAttribArray(a); setAttr(0); return v; };
  const vaos = [mkVao(), mkVao(), mkVao(), mkVao()];
  const vaoAll = (() => { const v = gl.createVertexArray(); gl.bindVertexArray(v); gl.bindBuffer(gl.ARRAY_BUFFER, vbo); gl.bindBuffer(gl.ELEMENT_ARRAY_BUFFER, ibo2); for (let a = 0; a < 4; a++) gl.enableVertexAttribArray(a); setAttr(0); return v; })();
  const reset = () => { gl.bindFramebuffer(gl.FRAMEBUFFER, fb); gl.bindVertexArray(vaos[0]); gl.useProgram(progs[0]); gl.bindBufferRange(gl.UNIFORM_BUFFER, 0, ubo, 0, 256);
    for (let u = 0; u < 4; u++) { gl.activeTexture(gl.TEXTURE0 + u); gl.bindTexture(gl.TEXTURE_2D, texs[u]); } gl.activeTexture(gl.TEXTURE0); };
  const px1 = new Uint8Array(4);
  // gl.finish() does not wait in Chrome (it only flushes): a blocking readPixels from a resolved 1x1 corner is the real sync
  const rbR = gl.createRenderbuffer(); gl.bindRenderbuffer(gl.RENDERBUFFER, rbR); gl.renderbufferStorage(gl.RENDERBUFFER, gl.RGBA8, 1280, 720);
  const fbR = gl.createFramebuffer(); gl.bindFramebuffer(gl.FRAMEBUFFER, fbR); gl.framebufferRenderbuffer(gl.FRAMEBUFFER, gl.COLOR_ATTACHMENT0, gl.RENDERBUFFER, rbR);
  const sync = () => { gl.bindFramebuffer(gl.READ_FRAMEBUFFER, fb); gl.bindFramebuffer(gl.DRAW_FRAMEBUFFER, fbR); gl.blitFramebuffer(0, 0, 1, 1, 0, 0, 1, 1, gl.COLOR_BUFFER_BIT, gl.NEAREST);
    gl.bindFramebuffer(gl.READ_FRAMEBUFFER, fbR); gl.readPixels(0, 0, 1, 1, gl.RGBA, gl.UNSIGNED_BYTE, px1); gl.bindFramebuffer(gl.FRAMEBUFFER, fb); };
  const patterns = {
    "draw only":              (i) => { gl.drawElements(gl.TRIANGLES, IDX, gl.UNSIGNED_SHORT, 0); },
    "+bindVAO":               (i) => { gl.bindVertexArray(vaos[i & 3]); gl.drawElements(gl.TRIANGLES, IDX, gl.UNSIGNED_SHORT, 0); },
    "+4xvertexAttribPointer": (i) => { gl.bindBuffer(gl.ARRAY_BUFFER, vbo); setAttr((i * VERTS * STRIDE) % (DRAWS * VERTS * STRIDE)); gl.drawElements(gl.TRIANGLES, IDX, gl.UNSIGNED_SHORT, 0); },
    "+bindBuffer(ARRAY)":     (i) => { gl.bindBuffer(gl.ARRAY_BUFFER, (i & 1) ? vbo : vbo2); gl.drawElements(gl.TRIANGLES, IDX, gl.UNSIGNED_SHORT, 0); },
    "+bindBufferRange(UBO)":  (i) => { gl.bindBufferRange(gl.UNIFORM_BUFFER, 0, ubo, (i & 63) * 256, 256); gl.drawElements(gl.TRIANGLES, IDX, gl.UNSIGNED_SHORT, 0); },
    "+1 bindTexture":         (i) => { gl.bindTexture(gl.TEXTURE_2D, texs[i & 127]); gl.drawElements(gl.TRIANGLES, IDX, gl.UNSIGNED_SHORT, 0); },
    "+3 bindTexture(+active)": (i) => { for (let u = 0; u < 3; u++) { gl.activeTexture(gl.TEXTURE0 + u); gl.bindTexture(gl.TEXTURE_2D, texs[(i * 3 + u) & 127]); } gl.drawElements(gl.TRIANGLES, IDX, gl.UNSIGNED_SHORT, 0); },
    "+useProgram":            (i) => { gl.useProgram(progs[i & 63]); gl.drawElements(gl.TRIANGLES, IDX, gl.UNSIGNED_SHORT, 0); },
    "game mix (per draw: bindVAO .86, 4xVAP .33, 0.55 tex, bbr .53, prog .2)": (i) => {
      gl.bindVertexArray(vaos[i & 3]); if ((i % 3) === 0) { gl.bindBuffer(gl.ARRAY_BUFFER, vbo); setAttr((i * VERTS * STRIDE) % (DRAWS * VERTS * STRIDE)); }
      if (i % 2) { gl.activeTexture(gl.TEXTURE0 + (i % 3)); gl.bindTexture(gl.TEXTURE_2D, texs[i & 127]); gl.activeTexture(gl.TEXTURE0); }
      if (i % 2) gl.bindBufferRange(gl.UNIFORM_BUFFER, 0, ubo, (i & 63) * 256, 256); if (i % 5 === 0) gl.useProgram(progs[i & 63]);
      gl.drawElements(gl.TRIANGLES, IDX, gl.UNSIGNED_SHORT, 0); },
  };

  // ---- game-like variation classes: what changes the pipeline key / dirty bits per draw
  const S64 = 64;
  const vd64 = new ArrayBuffer(DRAWS * VERTS * S64); const f64 = new Float32Array(vd64);
  for (let m = 0; m < DRAWS; m++) { const ox = (Math.random() * 2 - 1) * 20, oy = (Math.random() * 2 - 1) * 12;
    for (let v = 0; v < VERTS; v++) { const b = (m * VERTS + v) * (S64 / 4); const a = v / VERTS * 6.283; f64[b] = ox + Math.cos(a) * 0.4; f64[b + 1] = oy + Math.sin(a) * 0.4; f64[b + 2] = 0; } }
  const vbo64 = gl.createBuffer(); gl.bindBuffer(gl.ARRAY_BUFFER, vbo64); gl.bufferData(gl.ARRAY_BUFFER, vd64, gl.STATIC_DRAW);
  const T = [[gl.FLOAT, 3, false, 12], [gl.HALF_FLOAT, 4, false, 8], [gl.BYTE, 4, true, 4], [gl.SHORT, 2, true, 4], [gl.UNSIGNED_BYTE, 4, true, 4], [gl.FLOAT, 2, false, 8], [gl.UNSIGNED_SHORT, 2, true, 4], [gl.FLOAT, 4, false, 16]];
  const fmtVaos = []; for (let k = 0; k < 32; k++) { const v = gl.createVertexArray(); gl.bindVertexArray(v); gl.bindBuffer(gl.ARRAY_BUFFER, vbo64); gl.bindBuffer(gl.ELEMENT_ARRAY_BUFFER, ibo);
    gl.enableVertexAttribArray(0); gl.vertexAttribPointer(0, 3, gl.FLOAT, false, S64, 0);
    for (let a = 1; a < 4; a++) { const on = ((k >> (a - 1)) & 1) || a === 1; if (!on) continue; const t = T[(k * 3 + a * 5) % T.length]; gl.enableVertexAttribArray(a); gl.vertexAttribPointer(a, t[1], t[0], t[2], S64, 16 * a); }
    fmtVaos.push(v); }
  const fbos = []; for (let k = 0; k < 8; k++) { const f_ = gl.createFramebuffer(); gl.bindFramebuffer(gl.FRAMEBUFFER, f_);
    const c_ = gl.createRenderbuffer(); gl.bindRenderbuffer(gl.RENDERBUFFER, c_); gl.renderbufferStorageMultisample(gl.RENDERBUFFER, 4, gl.RGBA8, 1280, 720); gl.framebufferRenderbuffer(gl.FRAMEBUFFER, gl.COLOR_ATTACHMENT0, gl.RENDERBUFFER, c_);
    const d_ = gl.createRenderbuffer(); gl.bindRenderbuffer(gl.RENDERBUFFER, d_); gl.renderbufferStorageMultisample(gl.RENDERBUFFER, 4, gl.DEPTH24_STENCIL8, 1280, 720); gl.framebufferRenderbuffer(gl.FRAMEBUFFER, gl.DEPTH_STENCIL_ATTACHMENT, gl.RENDERBUFFER, d_); fbos.push(f_); }
  gl.bindFramebuffer(gl.FRAMEBUFFER, fb);
  const qs = []; for (let k = 0; k < 400; k++) qs.push(gl.createQuery());
  const upd = new Float32Array(1024), u4 = new Float32Array(4);
  const D = () => gl.drawElements(gl.TRIANGLES, IDX, gl.UNSIGNED_SHORT, 0);
  const BASE = (i) => { gl.bindVertexArray(vaos[i & 3]); };
  const V = {
    "V1 vertex formats: 32 VAOs (attr types/enables) per draw":  (i) => { gl.bindVertexArray(fmtVaos[(i * 7) & 31]); D(); },
    "V1b same 32 VAOs but sorted (changes every 75 draws)":     (i) => { gl.bindVertexArray(fmtVaos[(i / 75 | 0) & 31]); D(); },
    "V3 blend on/off + 4 blend funcs per draw":                 (i) => { if (i & 1) gl.enable(gl.BLEND); else gl.disable(gl.BLEND); const k = (i >> 1) & 3; gl.blendFunc(k < 2 ? gl.SRC_ALPHA : gl.ONE, k & 1 ? gl.ONE_MINUS_SRC_ALPHA : gl.ONE); D(); },
    "V4 colorMask 4 variants per draw":                         (i) => { const k = i & 3; gl.colorMask(k !== 2, k !== 2 && k !== 3, k !== 2 && k !== 3, k === 0); D(); },
    "V5 depthMask/depthFunc/cull toggles per draw":             (i) => { gl.depthMask(!!(i & 1)); gl.depthFunc((i & 2) ? gl.LESS : gl.LEQUAL); if (i & 4) gl.disable(gl.CULL_FACE); else gl.enable(gl.CULL_FACE); D(); },
    "V7 occlusion query every 6th draw (begin/end only)":       (i) => { if (i % 6 === 0) { gl.beginQuery(gl.ANY_SAMPLES_PASSED_CONSERVATIVE, qs[(i / 6 | 0) % 400]); D(); gl.endQuery(gl.ANY_SAMPLES_PASSED_CONSERVATIVE); } else D(); },
    "V8 FBO switch every 120 draws (20 passes, MSAA 4x)":       (i) => { if (i % 120 === 0) gl.bindFramebuffer(gl.FRAMEBUFFER, fbos[(i / 120 | 0) & 7]); D(); },
    "V6 bufferData(4KB) every 15th draw":                       (i) => { if (i % 15 === 0) { gl.bindBuffer(gl.ARRAY_BUFFER, vbo64); gl.bufferData(gl.ARRAY_BUFFER, upd, gl.STREAM_DRAW); gl.bindBuffer(gl.ARRAY_BUFFER, vbo); } D(); },
    "V9 uniform4fv every 14th draw":                            (i) => { if (i % 14 === 0) { u4[0] = i; gl.uniform4fv(gl.getUniformLocation(progs[0], "s0") , u4); } D(); },
  };
  for (const [name, per] of Object.entries(V)) patterns[name] = per;
  // everything together, one draw of the above per ~20 draws each, on top of the game mix
  const mkAll = (on) => (i) => {
    if (on.fbo && i % 120 === 0) gl.bindFramebuffer(gl.FRAMEBUFFER, fbos[(i / 120 | 0) & 7]);
    if (on.fmt) gl.bindVertexArray(fmtVaos[(i * 7) & 31]); else gl.bindVertexArray(vaos[i & 3]);
    if (on.blend) { if (i & 1) gl.enable(gl.BLEND); else gl.disable(gl.BLEND); const k = (i >> 1) & 3; gl.blendFunc(k < 2 ? gl.SRC_ALPHA : gl.ONE, k & 1 ? gl.ONE_MINUS_SRC_ALPHA : gl.ONE); }
    if (on.cmask) { const m = i & 3; gl.colorMask(m !== 2, m !== 2 && m !== 3, m !== 2 && m !== 3, m === 0); }
    if (on.depth) { gl.depthMask(!!(i & 1)); gl.depthFunc((i & 2) ? gl.LESS : gl.LEQUAL); }
    if (on.tex && i % 2) { gl.activeTexture(gl.TEXTURE0 + (i % 3)); gl.bindTexture(gl.TEXTURE_2D, texs[i & 127]); gl.activeTexture(gl.TEXTURE0); }
    if (on.ubo && i % 2) gl.bindBufferRange(gl.UNIFORM_BUFFER, 0, ubo, (i & 63) * 256, 256);
    if (on.prog && i % 5 === 0) gl.useProgram(progs[i & 63]);
    if (on.query && i % 6 === 0) { gl.beginQuery(gl.ANY_SAMPLES_PASSED_CONSERVATIVE, qs[(i / 6 | 0) % 400]); D(); gl.endQuery(gl.ANY_SAMPLES_PASSED_CONSERVATIVE); } else D(); };
  const ALLON = { fbo: 1, fmt: 1, blend: 1, cmask: 1, depth: 1, tex: 1, ubo: 1, prog: 1, query: 1 };
  patterns["ALL"] = mkAll(ALLON);
  for (const k of Object.keys(ALLON)) patterns["ALL minus " + k] = mkAll({ ...ALLON, [k]: 0 });
  const NONE = { fbo: 0, fmt: 0, blend: 0, cmask: 0, depth: 0, tex: 0, ubo: 0, prog: 0, query: 0 };
  for (const k of Object.keys(ALLON)) patterns["only " + k] = mkAll({ ...NONE, [k]: 1 });
  if (SWEEP === true) {
    for (const k of Object.keys(patterns)) delete patterns[k];
    const mk2 = (nprog, on) => (i) => {
      gl.bindVertexArray(on.fmt ? fmtVaos[(i * 7) & 31] : vaos[i & 3]);
      if (on.blend) { if (i & 1) gl.enable(gl.BLEND); else gl.disable(gl.BLEND); const k = (i >> 1) & 3; gl.blendFunc(k < 2 ? gl.SRC_ALPHA : gl.ONE, k & 1 ? gl.ONE_MINUS_SRC_ALPHA : gl.ONE); }
      if (on.cmask) { const m = i & 3; gl.colorMask(m !== 2, m !== 2 && m !== 3, m !== 2 && m !== 3, m === 0); }
      if (on.depth) { gl.depthMask(!!(i & 1)); gl.depthFunc((i & 2) ? gl.LESS : gl.LEQUAL); }
      if (on.prog && i % 5 === 0) gl.useProgram(progs[(i / 5 | 0) % nprog]); D(); };
    // K distinct pipeline keys = (program, blend func, colour mask); cycled per draw ("mixed") or in runs ("sorted")
    const BL = [[gl.ONE, gl.ZERO], [gl.SRC_ALPHA, gl.ONE_MINUS_SRC_ALPHA], [gl.ONE, gl.ONE], [gl.DST_COLOR, gl.ZERO], [gl.SRC_ALPHA, gl.ONE], [gl.ZERO, gl.SRC_COLOR], [gl.ONE, gl.ONE_MINUS_SRC_ALPHA], [gl.ONE_MINUS_DST_ALPHA, gl.ONE]];
    const CM = [[1, 1, 1, 1], [1, 1, 1, 0], [0, 0, 0, 1], [1, 0, 0, 0], [0, 1, 0, 0], [0, 0, 1, 0], [1, 1, 0, 1], [0, 1, 1, 1]];
    const keyDraw = (key) => { const pr = key % 64, v = (key / 64) | 0; gl.useProgram(progs[pr]); gl.blendFunc(BL[v & 7][0], BL[v & 7][1]); const c = CM[(v >> 3) & 7]; gl.colorMask(!!c[0], !!c[1], !!c[2], !!c[3]); gl.bindVertexArray(fmtVaos[(v >> 6) & 3]); D(); };
    // knee: K distinct keys built from P programs; variants v = blend(8) x cmask(8) x vertex format(4) = 256 per program
    for (const [np, K] of (SWEEPLIST || [[2, 80], [2, 96], [2, 104], [2, 112], [2, 120], [2, 124], [2, 128], [2, 136], [2, 160], [1, 100], [1, 120], [1, 128], [1, 200], [4, 100], [4, 128], [16, 100], [16, 128], [64, 100], [64, 128]])) {
      const nv = Math.ceil(K / np);
      patterns["P=" + String(np).padStart(2) + " K=" + String(K).padStart(3) + " mixed"] = (i) => { if (i === 0) gl.enable(gl.BLEND); const key = (i * 37) % K; keyDraw((key % np) + ((key / np | 0) * 64)); };
    }
  }
  if (SWEEP === "casc") {
    // dirty-state cascade: what a pipeline change / uniform write costs with game-shaped programs (RSX FP: 16 float
    // arrays of per-unit params in the default block + fc[] + N samplers) vs tiny ones
    for (const k of Object.keys(patterns)) delete patterns[k];
    const mkP = (nsamp, fat, ubo) => { const pr = gl.createProgram();
      const decl = fat ? (ubo ? "layout(std140) uniform T { vec4 u_tex[48]; vec4 fc[32]; };\\n" : "uniform float u_lod_bias[16]; uniform float u_flip[16]; uniform vec2 u_tex_scale[16]; uniform float u_depth[16]; uniform float u_remap[16]; uniform vec4 fc[32];\\n") : "";
      let body = "vec4 a = vc;"; for (let u = 0; u < nsamp; u++) body += " a += texture(s" + u + ", vt" + (fat ? (ubo ? "*u_tex[" + u + "].xy + u_tex[" + (16 + u) + "].x" : "*u_tex_scale[" + u + "] + u_lod_bias[" + u + "]*u_flip[" + u + "]*u_depth[" + u + "]*u_remap[" + u + "]") : "") + ");";
      if (fat) body += " a *= fc[int(vc.x)] + fc[31];";
      let sd = ""; for (let u = 0; u < nsamp; u++) sd += "uniform sampler2D s" + u + "; ";
      const fsrc = "#version 300 es\\nprecision highp float; " + sd + decl + "in vec2 vt; in vec4 vc; out vec4 o;\\nvoid main(){ " + body + " o = a; }";
      for (const [ty, src] of [[gl.VERTEX_SHADER, vs(0)], [gl.FRAGMENT_SHADER, fsrc]]) { const sh = gl.createShader(ty); gl.shaderSource(sh, src); gl.compileShader(sh); if (!gl.getShaderParameter(sh, gl.COMPILE_STATUS)) throw new Error(gl.getShaderInfoLog(sh)); gl.attachShader(pr, sh); }
      gl.linkProgram(pr); if (!gl.getProgramParameter(pr, gl.LINK_STATUS)) throw new Error(gl.getProgramInfoLog(pr));
      gl.useProgram(pr); gl.uniformBlockBinding(pr, gl.getUniformBlockIndex(pr, "B"), 0); if (ubo) gl.uniformBlockBinding(pr, gl.getUniformBlockIndex(pr, "T"), 1);
      for (let u = 0; u < nsamp; u++) gl.uniform1i(gl.getUniformLocation(pr, "s" + u), u); return pr; };
    const tub = gl.createBuffer(); gl.bindBuffer(gl.UNIFORM_BUFFER, tub); gl.bufferData(gl.UNIFORM_BUFFER, 80 * 16 * 64, gl.DYNAMIC_DRAW);
    const bindAll = () => { for (let u = 0; u < 16; u++) { gl.activeTexture(gl.TEXTURE0 + u); gl.bindTexture(gl.TEXTURE_2D, texs[u]); } gl.activeTexture(gl.TEXTURE0); gl.bindBufferRange(gl.UNIFORM_BUFFER, 1, tub, 0, 80 * 16); };
    const arr = new Float32Array(128).fill(0.5);
    for (const [nm, ns, fat, ubo] of [["tiny 1 sampler", 1, 0, 0], ["tiny 8 samplers", 8, 0, 0], ["fat default-block 4 samplers", 4, 1, 0], ["fat default-block 8 samplers", 8, 1, 0], ["fat UBO 8 samplers", 8, 1, 1]]) {
      const P2 = [mkP(ns, fat, ubo), mkP(ns, fat, ubo)];
      const L = P2.map(pr => ({ fc: gl.getUniformLocation(pr, "fc"), lb: gl.getUniformLocation(pr, "u_lod_bias"), ts: gl.getUniformLocation(pr, "u_tex_scale") }));
      patterns[nm + ": same pipeline"] = (i) => { if (i === 0) { bindAll(); gl.useProgram(P2[0]); } D(); };
      patterns[nm + ": blend toggle/draw (pipeline change)"] = (i) => { if (i === 0) { bindAll(); gl.useProgram(P2[0]); } if (i & 1) gl.enable(gl.BLEND); else gl.disable(gl.BLEND); D(); };
      patterns[nm + ": program A/B per draw"] = (i) => { if (i === 0) bindAll(); gl.useProgram(P2[i & 1]); D(); };
      patterns[nm + ": 1 bindTexture/draw"] = (i) => { if (i === 0) { bindAll(); gl.useProgram(P2[0]); } gl.bindTexture(gl.TEXTURE_2D, texs[16 + (i & 63)]); D(); };
      if (fat && !ubo) patterns[nm + ": fc uniform4fv(8)/draw"] = (i) => { if (i === 0) { bindAll(); gl.useProgram(P2[0]); } arr[0] = i; gl.uniform4fv(L[0].fc, arr, 0, 32); D(); };
      if (fat && !ubo) patterns[nm + ": 5 tex arrays/draw"] = (i) => { if (i === 0) { bindAll(); gl.useProgram(P2[0]); } arr[0] = i; for (let r = 0; r < 4; r++) gl.uniform1fv(L[0].lb, arr, 0, 16); gl.uniform2fv(L[0].ts, arr, 0, 32); D(); };
      if (ubo) patterns[nm + ": UBO range rebind/draw"] = (i) => { if (i === 0) { bindAll(); gl.useProgram(P2[0]); } gl.bindBufferRange(gl.UNIFORM_BUFFER, 1, tub, (i & 63) * 80 * 16, 80 * 16); D(); };
    }
  }
  if (typeof SWEEP !== "undefined" && SWEEP === "conv") {
    for (const k of Object.keys(patterns)) delete patterns[k];
    const vao1 = gl.createVertexArray(); gl.bindVertexArray(vao1); gl.bindBuffer(gl.ELEMENT_ARRAY_BUFFER, ibo);
    for (let a = 0; a < 4; a++) gl.enableVertexAttribArray(a);
    const setp = (base, kind) => { gl.vertexAttribPointer(0, 3, gl.FLOAT, false, S64, base);
      const o = kind.off || 0;
      if (kind.t === "f4") { for (let a = 1; a < 4; a++) gl.vertexAttribPointer(a, 4, gl.FLOAT, false, S64, base + 16 * a + o); }
      if (kind.t === "h3") { for (let a = 1; a < 4; a++) gl.vertexAttribPointer(a, 3, gl.HALF_FLOAT, false, S64, base + 16 * a + o); }
      if (kind.t === "b3") { for (let a = 1; a < 4; a++) gl.vertexAttribPointer(a, 3, gl.BYTE, true, S64, base + 16 * a + o); }
      if (kind.t === "s3") { for (let a = 1; a < 4; a++) gl.vertexAttribPointer(a, 3, gl.SHORT, true, S64, base + 16 * a + o); }
      if (kind.t === "u3") { for (let a = 1; a < 4; a++) gl.vertexAttribPointer(a, 3, gl.UNSIGNED_BYTE, true, S64, base + 16 * a + o); }
      if (kind.t === "pk") { for (let a = 1; a < 4; a++) gl.vertexAttribPointer(a, 4, gl.UNSIGNED_INT_2_10_10_10_REV, true, S64, base + 16 * a + o); }
      if (kind.t === "fx") { for (let a = 1; a < 4; a++) gl.vertexAttribPointer(a, 4, gl.FIXED, false, S64, base + 16 * a + o); }
      if (kind.t === "f4s") { gl.vertexAttribPointer(1, 4, gl.FLOAT, false, 58, base + 16 + o); gl.vertexAttribPointer(2, 4, gl.FLOAT, false, S64, base + 32); gl.vertexAttribPointer(3, 4, gl.FLOAT, false, S64, base + 48); } };
    const kinds = { "float4 aligned": { t: "f4" }, "float4 offset+1": { t: "f4", off: 1 }, "float4 offset+2": { t: "f4", off: 2 }, "half3 aligned": { t: "h3" }, "byte3 norm": { t: "b3" }, "short3 norm": { t: "s3" },
      "ubyte3 norm": { t: "u3" }, "2_10_10_10": { t: "pk" }, "FIXED": { t: "fx" }, "float4 stride 58 (unaligned) attr1": { t: "f4s" } };
    for (const [nm, kd] of Object.entries(kinds)) {
      patterns["ptr moves per draw, " + nm] = (i) => { gl.bindVertexArray(vao1); gl.bindBuffer(gl.ARRAY_BUFFER, vbo64); setp((i % DRAWS) * VERTS * S64, kd); D(); };
      patterns["ptr fixed (static VAO), " + nm] = (i) => { if (i === 0) { gl.bindVertexArray(vao1); gl.bindBuffer(gl.ARRAY_BUFFER, vbo64); setp(0, kd); } D(); };
    }
  }
  const out = {};
  const time = (name, fn) => { const ts = []; for (let r = 0; r < FRAMES + 2; r++) { reset(); gl.clearColor(0, 0, 0, 1); gl.clear(gl.COLOR_BUFFER_BIT); sync(); const t0 = performance.now(); fn(); sync(); ts.push(performance.now() - t0); }
    ts.splice(0, 2); ts.sort((a, b) => a - b); out[name] = +ts[ts.length >> 1].toFixed(2); };
  const names = Object.keys(patterns);
  for (const n of names) { time("warm " + n, () => { for (let i = 0; i < DRAWS; i++) patterns[n](i); }); delete out["warm " + n]; }
  const best = {};
  for (let rep = 0; rep < 3; rep++) for (let k = 0; k < names.length; k++) { const n = names[(k + rep * 5) % names.length];
    time("t", () => { for (let i = 0; i < DRAWS; i++) patterns[n](i); }); best[n] = Math.min(best[n] ?? 1e9, out.t); }
  delete out.t; Object.assign(out, best);
  // architecture alternatives: same geometry, no per-draw state
  if (mdi) {
    const counts = new Int32Array(DRAWS).fill(IDX), offs = new Int32Array(DRAWS).fill(0);
    time("ONE multiDrawElements (all draws, 1 state)", () => { gl.bindVertexArray(vaos[0]); mdi.multiDrawElementsWEBGL(gl.TRIANGLES, counts, 0, gl.UNSIGNED_SHORT, offs, 0, DRAWS); });
  }
  if (bi) {
    time("drawElementsInstancedBaseVertexBaseInstance per draw", () => { gl.bindVertexArray(vaos[0]); for (let i = 0; i < DRAWS; i++) bi.drawElementsInstancedBaseVertexBaseInstanceWEBGL(gl.TRIANGLES, IDX, gl.UNSIGNED_SHORT, 0, 1, i * VERTS, 0); });
  }
  if (mbi) {
    const counts = new Int32Array(DRAWS).fill(IDX), offs = new Int32Array(DRAWS).fill(0), inst = new Int32Array(DRAWS).fill(1), bv = new Int32Array(DRAWS), bin = new Uint32Array(DRAWS);
    for (let i = 0; i < DRAWS; i++) bv[i] = i * VERTS;
    time("ONE multiDrawElementsInstancedBaseVertexBaseInstance", () => { gl.bindVertexArray(vaos[0]); mbi.multiDrawElementsInstancedBaseVertexBaseInstanceWEBGL(gl.TRIANGLES, counts, 0, gl.UNSIGNED_SHORT, offs, 0, inst, 0, bv, 0, bin, 0, DRAWS); });
  }
  out.glerr = gl.getError();
  out.renderer = gl.getParameter(gl.getExtension("WEBGL_debug_renderer_info").UNMASKED_RENDERER_WEBGL);
  out.ext = { mdi: !!mdi, bi: !!bi, mbi: !!mbi };
  return out;
})`;

const b = await launch();
const p = await b.newPage();
await p.goto("about:blank");
const r = await p.evaluate(`${page_js}(${DRAWS}, ${FRAMES}, ${["conv","casc"].includes(process.argv[4]) ? JSON.stringify(process.argv[4]) : process.argv[4] === "sweep"}, ${process.env.SWEEPLIST || "null"})`);
await b.close();
const base = r["draw only"];
console.log(`draws/frame=${DRAWS}, median of ${FRAMES} frames (ms for the whole frame; us/draw in brackets), ${r.renderer}`);
for (const [k, v] of Object.entries(r)) if (typeof v === "number" && k !== "glerr") console.log(`${String(v).padStart(8)} ms  [${(v / DRAWS * 1000).toFixed(2).padStart(6)} us/draw]  ${k}${k === "draw only" ? "" : `   (+${(v - base).toFixed(2)} vs draw only)`}`);
console.log("ext", JSON.stringify(r.ext), "glerr", r.glerr);

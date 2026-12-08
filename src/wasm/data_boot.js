// The loader uses libc for the SELF and PARAM.SFO before the guest FS starts.
(() => {
  if (!ENVIRONMENT_IS_WEB) return;

  const loaderFiles = ['USRDIR/@F1CE_BOOT_IMAGE@.BIN', 'PARAM.SFO'];
  let files;
  const beforeMain = Module['onRuntimeInitialized'];
  Module['onRuntimeInitialized'] = () => {
    for (const [path, size, url] of files) {
      ccall('f1ce_data_add_file', null, ['string', 'string', 'number'], [path, url, size]);
    }
    files = undefined;
    beforeMain?.call(Module);
  };

  // Disc files served as brotli grid chunks (manifest "brc", tools/stage_brc.py): their URLs, for the IO worker.
  const brcFiles = (paths) => {
    const set = new Set(paths || []);
    Module['f1ceBrc'] = files.filter(([path]) => set.has(path)).map(([, , url]) => url);
  };

  async function prepareDisc() {
    if (Module['fceBootPreload']) {
      const preloaded = await Module['fceBootPreload'];
      files = preloaded.files;
      brcFiles(preloaded.brc);
      FS.mkdirTree('/PS3_GAME/USRDIR');
      for (const [name, bytes] of preloaded.boot) FS.writeFile('/PS3_GAME/' + name, bytes, {canOwn: true});
      return;
    }
    const manifestUrl = Module['f1ceManifestUrl'] || 'data_manifest.json';
    const base = new URL(Module['f1ceDataUrl'] || 'PS3_GAME/', location.href);
    if (!base.pathname.endsWith('/')) base.pathname += '/';
    const response = await fetch(manifestUrl);
    if (!response.ok) throw new Error(manifestUrl + ' returned HTTP ' + response.status);
    const manifest = await response.json();
    files = Object.entries(manifest.files).map(([path, size]) => {
      const parts = path.split('/');
      if (!parts.every(part => part && part !== '.' && part !== '..' && !part.includes('\\')) ||
          !Number.isSafeInteger(size) || size < 0) {
        throw new Error('invalid manifest entry: ' + path);
      }
      const url = new URL(parts.map(encodeURIComponent).join('/'), base).href;
      return [path, size, url];
    });
    brcFiles(manifest.brc);

    const boot = await Promise.all(loaderFiles.map(async name => {
      const file = files.find(([path]) => path === name);
      if (!file) throw new Error('missing from manifest: ' + name);
      const [, size, url] = file;
      const response = await fetch(url);
      if (!response.ok) throw new Error(url + ' returned HTTP ' + response.status);
      const bytes = new Uint8Array(await response.arrayBuffer());
      if (bytes.length !== size) throw new Error('unexpected size: ' + url);
      return [name, bytes];
    }));
    FS.mkdirTree('/PS3_GAME/USRDIR');
    for (const [name, bytes] of boot) FS.writeFile('/PS3_GAME/' + name, bytes, {canOwn: true});
  }

  Module['preRun'] = [].concat(Module['preRun'] || [], () => {
    addRunDependency('f1ce-disc');
    prepareDisc().then(() => removeRunDependency('f1ce-disc'),
                       error => abort('FCE disc: ' + error.message));
  });
})();

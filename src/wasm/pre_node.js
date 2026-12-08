// node runs: pass the F1CE_* environment variables to the game's getenv (emscripten's ENV starts empty)
Module['preRun'] = (Module['preRun'] || []).concat([() => {
  if (typeof process === 'object' && process.env)
    for (const k in process.env) if (k.startsWith('F1CE_')) ENV[k] = process.env[k];
}]);

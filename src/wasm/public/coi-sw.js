// Registered by index.html only when an unframed page comes out not cross-origin isolated: a school filter or proxy
// dropped the COOP/COEP headers, so SharedArrayBuffer (the game's threads) is off. Putting them back on documents,
// scripts and workers is enough; disc ranges, streams and the API pass untouched.
self.addEventListener('install', () => self.skipWaiting());
self.addEventListener('activate', e => e.waitUntil(self.clients.claim()));
self.addEventListener('fetch', e => {
  if (!['document', 'iframe', 'script', 'worker', 'sharedworker', 'audioworklet'].includes(e.request.destination)) return;
  e.respondWith(fetch(e.request).then(res => {
    if (!res.status) return res;
    const headers = new Headers(res.headers);
    headers.set('cross-origin-opener-policy', 'same-origin');
    headers.set('cross-origin-embedder-policy', 'require-corp');
    headers.set('cross-origin-resource-policy', 'same-origin');
    return new Response([204, 205, 304].includes(res.status) ? null : res.body, { status: res.status, statusText: res.statusText, headers });
  }));
});

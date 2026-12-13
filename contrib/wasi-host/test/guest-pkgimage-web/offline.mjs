// This file is a part of Julia. License is MIT: https://julialang.org/license

let offline = false;
self.addEventListener('install', event => event.waitUntil(self.skipWaiting()));
self.addEventListener('activate', event => event.waitUntil(self.clients.claim()));
self.addEventListener('message', ({ data, ports }) => {
  offline = data.offline;
  ports[0].postMessage(offline);
});
self.addEventListener('fetch', event => {
  const path = new URL(event.request.url).pathname;
  if (!path.startsWith('/h/') && path !== '/carriers/packaging.json' && path !== '/stdlib.tar') {
    if (offline) event.respondWith(Response.error());
    return;
  }
  event.respondWith((async () => {
    const cache = await caches.open('fixture-shell');
    if (offline) return await cache.match(event.request) ?? Response.error();
    const response = await fetch(event.request);
    if (response.ok) await cache.put(event.request, response.clone());
    return response;
  })());
});

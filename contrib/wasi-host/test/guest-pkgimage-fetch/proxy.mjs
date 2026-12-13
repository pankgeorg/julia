// This file is a part of Julia. License is MIT: https://julialang.org/license

import { request } from 'node:http';

export default function handle(req, res, url) {
  if (req.headers.host === 'localhost:' + req.socket.localPort && url.pathname.endsWith('/check.html')) {
    res.writeHead(302, { location: 'http://127.0.0.1:' + req.socket.localPort + url.pathname });
    res.end();
    return true;
  }
  if (!url.pathname.startsWith('/julia-pkgimages/')) return false;
  const upstream = request(process.env.IMAGE_ORIGIN + url.pathname, { method: req.method }, response => {
    res.writeHead(response.statusCode, response.headers);
    response.pipe(res);
  });
  upstream.on('error', () => { res.writeHead(503); res.end(); });
  req.pipe(upstream);
  return true;
}

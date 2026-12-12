// This file is a part of Julia. License is MIT: https://julialang.org/license

export default function handle(req, res, url) {
  if (url.pathname === '/download-check/redirect') {
    res.writeHead(302, { Location: '/download-check/body' });
    res.end();
  } else if (url.pathname === '/download-check/body') {
    res.writeHead(200, { 'Access-Control-Allow-Origin': '*', 'Content-Type': 'text/plain' });
    res.end(req.url);
  } else {
    return false;
  }
  return true;
}

// Serves the browser build (docs/WEB.md) to this PC and to the phones on its private networks: scripts/serve-web.ps1 runs it.
//   node scripts/serve_web.mjs <folder> <port> <address>...   (one listener per address)
// Node, not Python, because Windows' firewall here already lets Node accept connections (the owner's own rule), so nothing in the
// firewall changes. It serves the build folder's files only, read only: GET and HEAD, no listing, nothing outside the folder;
// "no-cache" with Last-Modified, so a phone asks again on every load and a rebuild reaches it.
import { createServer } from 'node:http';
import { createReadStream, statSync } from 'node:fs';
import { extname, join, normalize, resolve, sep } from 'node:path';

const [folder, portText, ...addresses] = process.argv.slice(2);
if (!folder || !portText || !addresses.length) throw new Error('usage: node serve_web.mjs <folder> <port> <address>...');
const root = resolve(folder);
const port = Number(portText);
const types = {
  '.html': 'text/html; charset=utf-8',
  '.js': 'text/javascript',
  '.wasm': 'application/wasm',
  '.webmanifest': 'application/manifest+json',
  '.png': 'image/png',
};

function handle(req, res) {
  if (req.method !== 'GET' && req.method !== 'HEAD') {
    res.writeHead(405, { Allow: 'GET, HEAD' }).end();
    return;
  }
  let path;
  try {
    path = decodeURIComponent(new URL(req.url, 'http://local').pathname);
  } catch {
    res.writeHead(400).end();
    return;
  }
  if (path.endsWith('/')) path += 'index.html';
  const file = normalize(join(root, path));
  if (!file.startsWith(root + sep)) {
    res.writeHead(403).end();
    return;
  }
  let st;
  try {
    st = statSync(file);
  } catch {
    st = null;
  }
  if (!st || !st.isFile()) {
    res.writeHead(404, { 'Content-Type': 'text/plain' }).end('not found');
    return;
  }
  const modified = new Date(Math.floor(st.mtimeMs / 1000) * 1000);
  const since = Date.parse(req.headers['if-modified-since'] || '');
  const headers = { 'Cache-Control': 'no-cache', 'Last-Modified': modified.toUTCString() };
  if (!Number.isNaN(since) && since >= modified.getTime()) {
    res.writeHead(304, headers).end();
    return;
  }
  res.writeHead(200, { ...headers, 'Content-Type': types[extname(file)] || 'application/octet-stream', 'Content-Length': st.size });
  if (req.method === 'HEAD') {
    res.end();
    return;
  }
  createReadStream(file).pipe(res);
}

for (const address of addresses) {
  createServer(handle)
    .on('error', (e) => console.error(`${address}:${port}: ${e.message}`))
    .listen(port, address, () => console.log(`serving ${root} at http://${address}:${port}/`));
}

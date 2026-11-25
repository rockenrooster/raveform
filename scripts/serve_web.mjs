// Serves the browser build (docs/WEB.md) to this PC and to the phones on its private networks: scripts/serve-web.ps1 runs it.
//   node scripts/serve_web.mjs <folder> <port> <address>...   (one listener per address)
// Node, not Python, because Windows' firewall here already lets Node accept connections (the owner's own rule), so nothing in the
// firewall changes. It serves the build folder's files only, read only: GET and HEAD, no listing, nothing outside the folder;
// "no-cache" with Last-Modified, so a phone asks again on every load and a rebuild reaches it. And the co-op room server the site
// has (POST /api/coop: web/netlify/coop_core.mjs), its rooms kept in memory while this runs.
import { createServer } from 'node:http';
import { createReadStream, statSync } from 'node:fs';
import { extname, join, normalize, resolve, sep } from 'node:path';
import { handle as coop } from '../web/netlify/coop_core.mjs';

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
  '.json': 'application/json',
};

// Netlify Blobs' calls the room server makes, over a Map.
const memory = new Map();
const store = {
  get: async (key) => (memory.has(key) ? JSON.parse(memory.get(key)) : null),
  setJSON: async (key, value) => void memory.set(key, JSON.stringify(value)),
  delete: async (key) => void memory.delete(key),
  list: async ({ prefix = '' } = {}) => ({ blobs: [...memory.keys()].filter((k) => k.startsWith(prefix)).map((key) => ({ key })) }),
};

function room(req, res) {
  let text = '';
  req.setEncoding('utf8');
  req.on('data', (chunk) => {
    text += chunk;
    if (text.length > 65536) req.destroy();
  });
  req.on('end', async () => {
    const [status, body] = await coop(text, store);
    res.writeHead(status, { 'Content-Type': 'application/json', 'Cache-Control': 'no-store' }).end(JSON.stringify(body));
  });
}

function handle(req, res) {
  if (req.method === 'POST' && req.url === '/api/coop') {
    room(req, res);
    return;
  }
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

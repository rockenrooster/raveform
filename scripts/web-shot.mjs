// Drives the browser build (docs/WEB.md) in a headless Chrome (or Edge) through its DevTools protocol: off screen, muted, a
// throwaway profile. It prints the game's console, takes pictures and taps, so the build can be checked without a window.
//   node scripts/web-shot.mjs --url "http://localhost:8080/?silent" --out captures/web [--phone] [--size 1600x720] <steps...>
// --phone: an iPhone held sideways (852 x 393 CSS pixels at density 3, touch, coarse pointer); else a desktop page of --size.
// --cpu N: the page's CPU slowed N times (Chrome's throttling: a phone's main thread, roughly).
// --fast-frames: no vsync, animation frames as fast as they come (what a 120 Hz panel does to the frame loop, and more).
// --port N: the browser's DevTools port (9333): two at once on other ports are two players (co-op over the page's room server).
// Steps, in order: wait:<ms>  shot:<name> (<out>/<name>.png)  tap:<x>,<y> (fractions of the page)  drag:<x0>,<y0>,<x1>,<y1>,<ms>
//                  hold:<x>,<y>,<ms> (a finger down that long)  key:<key> (Enter, Escape, ArrowUp, w ...)  eval:<javascript>
import { spawn } from 'node:child_process';
import { mkdirSync, mkdtempSync, rmSync, writeFileSync, existsSync } from 'node:fs';
import { tmpdir } from 'node:os';
import { join } from 'node:path';

const args = process.argv.slice(2);
const opt = { url: 'http://localhost:8080/?silent', out: 'captures/web', phone: false, size: '1600x720', steps: [] };
for (let i = 0; i < args.length; ++i) {
  const a = args[i];
  if (a === '--url') opt.url = args[++i];
  else if (a === '--out') opt.out = args[++i];
  else if (a === '--size') opt.size = args[++i];
  else if (a === '--phone') opt.phone = true;
  else if (a === '--cpu') opt.cpu = Number(args[++i]);  // CPU slowed this many times (a phone's main thread, roughly)
  else if (a === '--fast-frames') opt.fastFrames = true;  // no vsync: animation frames as fast as they come (a 120 Hz panel and more)
  else if (a === '--port') opt.port = Number(args[++i]);
  else opt.steps.push(a);
}
const browsers = [
  process.env.RF_BROWSER,
  'C:/Program Files/Google/Chrome/Application/chrome.exe',
  'C:/Program Files (x86)/Microsoft/Edge/Application/msedge.exe',
].filter((p) => p && existsSync(p));
if (!browsers.length) throw new Error('no Chrome or Edge found (set RF_BROWSER)');
mkdirSync(opt.out, { recursive: true });

const port = opt.port || 9333;
const profile = mkdtempSync(join(tmpdir(), 'rf-web-shot-'));
const [w, h] = opt.size.split('x').map(Number);
const browser = spawn(browsers[0], [
  '--headless=new', `--remote-debugging-port=${port}`, `--user-data-dir=${profile}`, `--window-size=${w},${h}`,
  '--mute-audio', '--autoplay-policy=no-user-gesture-required', '--no-first-run', '--no-default-browser-check',
  '--ignore-gpu-blocklist', '--enable-gpu', '--enable-unsafe-swiftshader',
  ...(opt.fastFrames ? ['--disable-gpu-vsync', '--disable-frame-rate-limit'] : []), 'about:blank',
], { stdio: 'ignore' });

const sleep = (ms) => new Promise((r) => setTimeout(r, ms));
let target = null;
for (let tries = 0; tries < 100 && !target; ++tries) {
  await sleep(100);
  try {
    const list = await (await fetch(`http://127.0.0.1:${port}/json/list`)).json();
    target = list.find((t) => t.type === 'page');
  } catch { /* not up yet */ }
}
if (!target) throw new Error('the browser did not start');

const ws = new WebSocket(target.webSocketDebuggerUrl);
await new Promise((r, j) => { ws.onopen = r; ws.onerror = j; });
let nextId = 1;
const pending = new Map();
ws.onmessage = (m) => {
  const msg = JSON.parse(m.data);
  if (msg.id && pending.has(msg.id)) {
    const { resolve, reject } = pending.get(msg.id);
    pending.delete(msg.id);
    msg.error ? reject(new Error(msg.error.message)) : resolve(msg.result);
  } else if (msg.method === 'Runtime.consoleAPICalled') {
    const text = msg.params.args.map((a) => (a.value !== undefined ? a.value : a.description || '')).join(' ');
    console.log(`[${msg.params.type}] ${text}`);
  } else if (msg.method === 'Runtime.exceptionThrown') {
    console.log(`[exception] ${msg.params.exceptionDetails.exception?.description || msg.params.exceptionDetails.text}`);
  }
};
const send = (method, params = {}) => new Promise((resolve, reject) => {
  const id = nextId++;
  pending.set(id, { resolve, reject });
  ws.send(JSON.stringify({ id, method, params }));
});

await send('Runtime.enable');
await send('Page.enable');
const view = opt.phone
  ? { width: 852, height: 393, deviceScaleFactor: 3, mobile: true, screenOrientation: { type: 'landscapePrimary', angle: 90 } }
  : { width: w, height: h, deviceScaleFactor: 1, mobile: false };
await send('Emulation.setDeviceMetricsOverride', view);
if (opt.phone) await send('Emulation.setTouchEmulationEnabled', { enabled: true, maxTouchPoints: 5 });
if (opt.cpu > 1) await send('Emulation.setCPUThrottlingRate', { rate: opt.cpu });
await send('Page.navigate', { url: opt.url });

const at = (fx, fy) => ({ x: Number(fx) * view.width, y: Number(fy) * view.height });
const touch = async (type, p) => {
  if (opt.phone) {
    await send('Input.dispatchTouchEvent', { type, touchPoints: type === 'touchEnd' ? [] : [{ x: p.x, y: p.y, id: 1 }] });
  } else {
    const t = { touchStart: 'mousePressed', touchMove: 'mouseMoved', touchEnd: 'mouseReleased' }[type];
    await send('Input.dispatchMouseEvent', { type: t, x: p.x, y: p.y, button: 'left', buttons: type === 'touchEnd' ? 0 : 1, clickCount: 1 });
  }
};
let last = { x: 0, y: 0 };
for (const step of opt.steps) {
  const [kind, ...rest] = step.split(':');
  const value = rest.join(':');
  if (kind === 'wait') {
    await sleep(Number(value));
  } else if (kind === 'shot') {
    const { data } = await send('Page.captureScreenshot', { format: 'png' });
    const file = join(opt.out, `${value}.png`);
    writeFileSync(file, Buffer.from(data, 'base64'));
    console.log(`[shot] ${file}`);
  } else if (kind === 'tap') {
    last = at(...value.split(','));
    await touch('touchStart', last);
    await sleep(60);
    await touch('touchEnd', last);
  } else if (kind === 'hold') {
    const [x, y, ms] = value.split(',');
    last = at(x, y);
    await touch('touchStart', last);
    await sleep(Number(ms));
    await touch('touchEnd', last);
  } else if (kind === 'drag') {
    const [x0, y0, x1, y1, ms] = value.split(',').map(Number);
    const a = at(x0, y0), b = at(x1, y1), n = Math.max(2, Math.round(Number(ms) / 16));
    await touch('touchStart', a);
    for (let k = 1; k <= n; ++k) {
      await touch('touchMove', { x: a.x + ((b.x - a.x) * k) / n, y: a.y + ((b.y - a.y) * k) / n });
      await sleep(16);
    }
    await touch('touchEnd', b);
  } else if (kind === 'key') {
    for (const type of ['keyDown', 'keyUp']) await send('Input.dispatchKeyEvent', { type, key: value, code: value.length === 1 ? `Key${value.toUpperCase()}` : value });
  } else if (kind === 'eval') {
    const r = await send('Runtime.evaluate', { expression: value, returnByValue: true, awaitPromise: true });
    console.log(`[eval] ${JSON.stringify(r.result.value)}`);
  } else {
    console.log(`[step?] ${step}`);
  }
}
ws.close();
browser.kill();
await sleep(300);
try { rmSync(profile, { recursive: true, force: true }); } catch { /* still held by the browser: left in the temp folder */ }

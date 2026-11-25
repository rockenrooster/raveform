// The browser build's room server (web/netlify/coop_core.mjs, docs/WEB.md) over a Map, as scripts/serve_web.mjs runs it: a host,
// a joiner and the calls between them, a stranger, bad input and time going by. `node tests/coop_server_check.mjs` (exit 1 on a fail).
import { handle } from '../web/netlify/coop_core.mjs';

const memory = new Map();
const store = {
  get: async (key) => (memory.has(key) ? JSON.parse(memory.get(key)) : null),
  setJSON: async (key, value) => void memory.set(key, JSON.stringify(value)),
  delete: async (key) => void memory.delete(key),
  list: async ({ prefix = '' } = {}) => ({ blobs: [...memory.keys()].filter((k) => k.startsWith(prefix)).map((key) => ({ key })) }),
};
let now = 1_000_000;
const call = (body) => handle(typeof body === 'string' ? body : JSON.stringify(body), store, now);
let failures = 0;
const check = (ok, what) => {
  if (!ok) {
    ++failures;
    console.log('FAIL ' + what);
  }
};
const beacon = Buffer.from('RFBC' + 'x'.repeat(30)).toString('base64');  // (34 bytes: the server keeps them as they come)

const [s1, host] = await call({ op: 'host' });
check(s1 === 200 && /^[34679ACDFHJKMPQR]{4}$/.test(host.code) && host.code !== '3333' && /^[0-9a-f]{32}$/.test(host.secret), 'host gets a code and a secret');
const { code, secret } = host;
check((await call({ op: 'rooms' }))[1].rooms.length === 0, 'a room without a beacon is not listed');
check((await call({ op: 'beat', code, secret, beacon }))[0] === 200, 'beat');
check((await call({ op: 'rooms' }))[1].rooms[0] === beacon, 'the beacon is listed');
check((await call({ op: 'beat', code, secret: 'f'.repeat(32), beacon }))[0] === 403, 'a stranger cannot beat for the room');
const [s2, joined] = await call({ op: 'join', code, sdp: 'v=0\r\noffer' });
check(s2 === 200 && /^[0-9a-f]{32}$/.test(joined.id), 'join leaves an offer');
check((await call({ op: 'poll', code, id: joined.id }))[1].wait === true, 'no answer yet');
const [, beat] = await call({ op: 'beat', code, secret, beacon });
check(beat.offers.length === 1 && beat.offers[0].id === joined.id && beat.offers[0].sdp === 'v=0\r\noffer', 'the host gets the offer');
check((await call({ op: 'answer', code, secret: 'f'.repeat(32), id: joined.id, sdp: 'v=0\r\nx' }))[0] === 403, 'a stranger cannot answer');
check((await call({ op: 'answer', code, secret, id: joined.id, sdp: 'v=0\r\nanswer' }))[0] === 200, 'the host answers');
check((await call({ op: 'beat', code, secret, beacon }))[1].offers.length === 0, 'an answered offer is gone');
check((await call({ op: 'poll', code, id: joined.id }))[1].sdp === 'v=0\r\nanswer', 'the joiner gets the answer');
check((await call({ op: 'poll', code, id: joined.id }))[1].wait === true, 'the answer is taken once');
check((await call({ op: 'join', code: 'AAAA', sdp: 'v=0' }))[1].error === 'no room', 'no such room');
check((await call({ op: 'join', code: 'aaaa', sdp: 'v=0' }))[0] === 400, 'a bad code');
check((await call({ op: 'join', code, sdp: 'not sdp' }))[0] === 400, 'a bad offer');
check((await call({ op: 'join', code, sdp: 'v=0' + 'x'.repeat(20000) }))[0] === 400, 'an offer too long');
check((await call('{not json'))[0] === 400 && (await call('[1]'))[0] === 400 && (await call('x'.repeat(20000)))[0] === 400, 'bad bodies');
check((await call({ op: 'drop tables' }))[0] === 400, 'an unknown call');
now += 31_000;
check((await call({ op: 'rooms' }))[1].rooms.length === 0, 'a room not heard for 30 s is not listed');
check((await call({ op: 'join', code, sdp: 'v=0' }))[1].error === 'no room', '... and cannot be joined');
check((await call({ op: 'beat', code, secret, beacon }))[0] === 200 && (await call({ op: 'rooms' }))[1].rooms.length === 1, 'back, listed again');
check((await call({ op: 'close', code, secret }))[0] === 200 && !memory.has(`room/${code}`), 'close deletes the room');
const [, again] = await call({ op: 'host' });
await call({ op: 'join', code: again.code, sdp: 'v=0' });
now += 601_000;
await call({ op: 'rooms' });
check(memory.size === 0, 'a room forgotten for 10 minutes is deleted with its offers');
console.log(failures ? `${failures} failed` : 'coop server: all passed');
process.exit(failures ? 1 : 0);

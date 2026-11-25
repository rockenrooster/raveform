// The room server of the browser build's co-op (docs/WEB.md, web/net.js): the rooms open on the site, their beacons, and the offers
// and answers that open a WebRTC channel between a joiner and a host. Nothing of the game passes through it: once the channel is
// open the two pages talk to each other directly. On the site it is a Netlify function over Netlify Blobs
// (web/netlify/functions/coop.mjs); on the PC, scripts/serve_web.mjs runs it over a Map.
//
// One POST a call, JSON both ways: { op, ... } -> { ... } or { error }. The keys:
//   room/<CODE>          the host's: its secret, its beacon (base64, src/net/lobby.cpp's 34 bytes), when it was last heard
//   offer/<CODE>/<id>    a joiner's offer, until the host answers it
//   answer/<CODE>/<id>   the host's answer, until the joiner takes it
// A room not heard for 30 s is not listed and cannot be joined; after 10 minutes it is deleted and its code can be given again.
// The store needs get(key, { type: 'json' }), setJSON(key, value), delete(key) and list({ prefix }) (Netlify Blobs' own).

import { randomBytes, randomInt } from 'node:crypto';

export const ALPHABET = '34679ACDFHJKMPQR';  // src/net/lobby.h kRoomAlphabet
const CODE = /^[34679ACDFHJKMPQR]{4}$/;
const HEX = /^[0-9a-f]{32}$/;
const B64 = /^[A-Za-z0-9+/=]{0,64}$/;
const LIVE_MS = 30000;
const FORGET_MS = 600000;
const OFFER_MS = 60000;   // an offer the host has not taken in a minute is dropped
const MAX_BODY = 16384;
const MAX_SDP = 12000;
const MAX_LISTED = 8;     // src/net/lobby.h BeaconBrowser::kMaxRooms
const MAX_SCANNED = 64;   // rooms looked at for one list (the rest wait for the next)

const hex = (bytes) => randomBytes(bytes).toString('hex');
const codeOf = (bits) => [12, 8, 4, 0].map((s) => ALPHABET[(bits >> s) & 15]).join('');
const sdpOk = (sdp) => typeof sdp === 'string' && sdp.length <= MAX_SDP && sdp.startsWith('v=0');
const get = (store, key) => store.get(key, { type: 'json' });

async function forgetRoom(store, code) {
  const { blobs } = await store.list({ prefix: `offer/${code}/` });
  const answers = await store.list({ prefix: `answer/${code}/` });
  await Promise.all([...blobs, ...answers.blobs].map((b) => store.delete(b.key)));
  await store.delete(`room/${code}`);
}

async function op(body, store, now) {
  const { code, secret, id } = body;
  if (body.op !== 'host' && body.op !== 'rooms' && !CODE.test(code ?? '')) return [400, { error: 'bad code' }];
  switch (body.op) {
    case 'host': {
      // A free code (never 3333: the game's 0 means "none yet"), with a secret only this host knows.
      for (let tries = 0; tries < 24; ++tries) {
        const bits = randomInt(1, 65536);
        const c = codeOf(bits);
        const room = await get(store, `room/${c}`);
        if (room && room.t > now - FORGET_MS) continue;
        if (room) await forgetRoom(store, c);
        const s = hex(16);
        await store.setJSON(`room/${c}`, { secret: s, beacon: '', t: now });
        return [200, { code: c, secret: s }];
      }
      return [503, { error: 'busy' }];
    }
    case 'beat': {
      // The host is still there: its newest beacon, and the offers waiting for it.
      if (!HEX.test(secret ?? '') || !B64.test(body.beacon ?? '')) return [400, { error: 'bad request' }];
      const room = await get(store, `room/${code}`);
      if (room && room.secret !== secret) return [403, { error: 'not your room' }];
      await store.setJSON(`room/${code}`, { secret, beacon: body.beacon, t: now });
      const { blobs } = await store.list({ prefix: `offer/${code}/` });
      const offers = [];
      for (const b of blobs.slice(0, 8)) {
        const o = await get(store, b.key);
        if (o && o.t > now - OFFER_MS) offers.push({ id: b.key.slice(b.key.lastIndexOf('/') + 1), sdp: o.sdp });
        else await store.delete(b.key);
      }
      return [200, { offers }];
    }
    case 'join': {
      if (!sdpOk(body.sdp)) return [400, { error: 'bad offer' }];
      const room = await get(store, `room/${code}`);
      if (!room || room.t <= now - LIVE_MS) return [404, { error: 'no room' }];
      const joinId = hex(16);
      await store.setJSON(`offer/${code}/${joinId}`, { sdp: body.sdp, t: now });
      return [200, { id: joinId }];
    }
    case 'answer': {
      if (!HEX.test(secret ?? '') || !HEX.test(id ?? '') || !sdpOk(body.sdp)) return [400, { error: 'bad answer' }];
      const room = await get(store, `room/${code}`);
      if (!room || room.secret !== secret) return [403, { error: 'not your room' }];
      await store.setJSON(`answer/${code}/${id}`, { sdp: body.sdp, t: now });
      await store.delete(`offer/${code}/${id}`);
      return [200, { ok: true }];
    }
    case 'poll': {
      // The joiner waits for its answer (taken once); the room gone, it stops.
      if (!HEX.test(id ?? '')) return [400, { error: 'bad id' }];
      const answer = await get(store, `answer/${code}/${id}`);
      if (answer) {
        await store.delete(`answer/${code}/${id}`);
        return [200, { sdp: answer.sdp }];
      }
      const room = await get(store, `room/${code}`);
      if (!room || room.t <= now - LIVE_MS) return [404, { error: 'no room' }];
      return [200, { wait: true }];
    }
    case 'rooms': {
      // The rooms heard in the last 30 s, the newest first; the long-forgotten ones are deleted on the way.
      const { blobs } = await store.list({ prefix: 'room/' });
      const rooms = [];
      await Promise.all(
        blobs.slice(0, MAX_SCANNED).map(async (b) => {
          const room = await get(store, b.key);
          const c = b.key.slice(5);
          if (!room || !CODE.test(c)) return;
          if (room.t <= now - FORGET_MS) await forgetRoom(store, c);
          else if (room.t > now - LIVE_MS && room.beacon) rooms.push(room);
        }),
      );
      rooms.sort((a, b) => b.t - a.t);
      return [200, { rooms: rooms.slice(0, MAX_LISTED).map((r) => r.beacon) }];
    }
    case 'close': {
      if (!HEX.test(secret ?? '')) return [400, { error: 'bad request' }];
      const room = await get(store, `room/${code}`);
      if (room && room.secret === secret) await forgetRoom(store, code);
      return [200, { ok: true }];
    }
    default:
      return [400, { error: 'unknown call' }];
  }
}

// One request's text in, [status, JSON object] out.
export async function handle(text, store, now = Date.now()) {
  let body;
  try {
    if (typeof text !== 'string' || text.length > MAX_BODY) throw new Error('size');
    body = JSON.parse(text);
    if (!body || typeof body !== 'object' || Array.isArray(body)) throw new Error('shape');
  } catch {
    return [400, { error: 'bad request' }];
  }
  try {
    return await op(body, store, now);
  } catch (e) {
    console.error('coop:', e);
    return [500, { error: 'server' }];
  }
}

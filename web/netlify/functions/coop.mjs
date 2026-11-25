// The room server on the site (docs/WEB.md): web/netlify/coop_core.mjs over Netlify Blobs, at /api/coop. One visitor (address)
// may call it 240 times a minute (a host calls every 2 s, a joiner about once a second while it joins, a join screen every 3 s);
// Netlify refuses more before the function runs, so no one can spend the site's credits on it.
import { getStore } from '@netlify/blobs';
import { handle } from '../coop_core.mjs';

export default async (req) => {
  const reply = (status, body, extra = {}) =>
    new Response(JSON.stringify(body), { status, headers: { 'Content-Type': 'application/json', 'Cache-Control': 'no-store', ...extra } });
  if (req.method !== 'POST') return reply(405, { error: 'POST only' }, { Allow: 'POST' });
  const [status, body] = await handle(await req.text(), getStore({ name: 'coop', consistency: 'strong' }));
  return reply(status, body);
};

export const config = {
  path: '/api/coop',
  rateLimit: { windowLimit: 240, windowSize: 60, aggregateBy: ['ip', 'domain'] },
};

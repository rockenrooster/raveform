// docs/WEB.md: co-op in the browser build. Runs inside raveform.js before the game (emcc --pre-js), beside web/pre.js.
//
// A browser cannot send the game's UDP. Here ENet's datagrams (src/net/wire.cpp hands them over) travel on WebRTC data channels,
// unordered and never resent: a datagram arrives or is lost, as on UDP, and ENet resends what has to arrive. The pages find each
// other through the site's room server (web/netlify/coop_core.mjs: a Netlify function on the site, scripts/serve_web.mjs on the
// PC): a host opens a room and is given its code; its beacon (the 34 bytes a host broadcasts on Wi-Fi, src/net/lobby.cpp) is
// listed for every page with the join screen open; a joiner leaves its offer under the code, the host's next call takes it and
// answers, and the channel opens straight between the two (STUN tells each page its address as the internet sees it). The server
// sees the rooms, the offers and the answers; nothing of the game passes through it.
//
// Addresses: ENet knows its peers by address and port. A joiner's only peer is its host (whatever address its ENet sends to is the
// host's, and what arrives comes from there); a host gives each joiner's channel an address of its own while the page is open.
var RFNet = (() => {
  const API = '/api/coop';
  const ICE = [{ urls: ['stun:stun.l.google.com:19302', 'stun:stun.cloudflare.com:3478'] }];
  const CHANNEL = { negotiated: true, id: 0, ordered: false, maxRetransmits: 0 };
  const ALPHABET = '34679ACDFHJKMPQR';  // src/net/lobby.h kRoomAlphabet: four bits a symbol, the first symbol the highest
  const INBOX_MAX = 1024;      // datagrams waiting for the game (a page in the background stops reading: the newest are lost)
  const BUFFERED_MAX = 32768;  // bytes a channel may hold unsent before a datagram is dropped (a full link loses, as UDP does)
  const GATHER_MS = 2500;      // the page's addresses found by then go in its offer or answer (usually all of them, in 0.2 s)
  const LINGER_MS = 700;       // a closed room's or a left session's channels stay this long: ENet's goodbye gets out first

  const inbox = [];
  let host = null;     // the room this page holds
  let join = null;     // this page's channel to a room's host
  let browser = null;  // the join screen's list
  let nextPeer = 1;

  const codeText = (bits) => [12, 8, 4, 0].map((s) => ALPHABET[(bits >> s) & 15]).join('');
  const codeBits = (text) => [...text].reduce((v, c) => (v << 4) | ALPHABET.indexOf(c), 0);
  const toB64 = (bytes) => btoa(String.fromCharCode(...bytes));
  const fromB64 = (text) => Uint8Array.from(atob(text), (c) => c.charCodeAt(0));
  const say = (text) => console.log('RAVEFORM: co-op: ' + text);
  const closePc = (pc) => { try { pc.close(); } catch (e) { /* closed already */ } };
  const hasRtc = () => typeof RTCPeerConnection === 'function';

  function call(op, body) {
    return fetch(API, {
      method: 'POST',
      cache: 'no-store',
      headers: { 'Content-Type': 'application/json' },
      body: JSON.stringify(Object.assign({ op }, body)),
    }).then((r) => r.json().catch(() => ({ error: 'HTTP ' + r.status })));
  }

  // A peer connection with the game's channel (both sides make it: negotiated, so it opens without a handshake of its own).
  function link(received) {
    const pc = new RTCPeerConnection({ iceServers: ICE });
    const dc = pc.createDataChannel('raveform', CHANNEL);
    dc.binaryType = 'arraybuffer';
    dc.onmessage = (e) => {
      if (e.data instanceof ArrayBuffer && inbox.length < INBOX_MAX) received(new Uint8Array(e.data));
    };
    return { pc, dc };
  }
  // gone() once the connection has failed or closed (one that drops for a moment comes back by itself: ENet waits for it).
  function watch(pc, gone) {
    let done = false;
    const check = () => {
      const state = pc.connectionState || pc.iceConnectionState;
      if (!done && (state === 'failed' || state === 'closed')) {
        done = true;
        gone();
      }
    };
    pc.addEventListener('connectionstatechange', check);
    pc.addEventListener('iceconnectionstatechange', check);
  }
  function gathered(pc) {
    return new Promise((resolve) => {
      if (pc.iceGatheringState === 'complete') return resolve();
      const t = setTimeout(resolve, GATHER_MS);
      pc.addEventListener('icegatheringstatechange', () => {
        if (pc.iceGatheringState === 'complete') {
          clearTimeout(t);
          resolve();
        }
      });
    });
  }

  // ---- hosting: the room on the server (its beacon, every 2 s in the lobby, 10 s while a run is on), the joiners' offers answered

  function hostOpen() {
    joinCancel();
    if (host) {  // (a room still lingering after its close: its channels go now)
      host.closed = true;
      clearTimeout(host.timer);
      host.peers.forEach((p) => closePc(p.pc));
      host = null;
    }
    const h = (host = { code: '', bits: 0, secret: '', failed: false, closed: false, timer: 0, beacon: null, peers: [], seen: new Set() });
    h.noRtc = !hasRtc();
    if (h.noRtc) return say('this browser has no WebRTC: the room is not opened');
    const tick = () => {
      if (h.closed) return;
      const beat = h.code ? call('beat', { code: h.code, secret: h.secret, beacon: h.beacon ? toB64(h.beacon) : '' }) : call('host', {});
      beat
        .then((r) => {
          if (h.closed) return;
          if (r.error) throw new Error(r.error);
          if (!h.code) {
            h.code = r.code;
            h.secret = r.secret;
            h.bits = codeBits(r.code);
            say('room ' + h.code + ' is open');
          }
          (r.offers || []).forEach((o) => accept(h, o));
          h.failed = false;
        })
        .catch((e) => {
          if (!h.failed) say('the room server: ' + e.message);
          h.failed = true;
        })
        .then(() => {
          if (h.closed) return;
          const running = h.beacon && h.beacon[14] === 1;  // (the beacon's state byte: a run is on, nobody can join)
          h.timer = setTimeout(tick, !h.code || h.failed ? 3000 : running ? 10000 : 2000);
        });
    };
    tick();
  }

  function accept(h, offer) {
    if (h.noRtc || h.seen.has(offer.id) || h.peers.length >= 8) return;
    h.seen.add(offer.id);
    const n = nextPeer++;
    const peer = { id: offer.id, addr: (0x0a4e0000 | (n & 0xffff)) >>> 0, port: 40000 + (n % 20000) };
    const forget = () => {
      h.peers = h.peers.filter((p) => p !== peer);
      closePc(peer.pc);
    };
    try {
      Object.assign(peer, link((data) => inbox.push({ addr: peer.addr, port: peer.port, data })));
    } catch (e) {
      say('cannot make a link for a joiner (' + e.message + ')');
      return;
    }
    h.peers.push(peer);
    watch(peer.pc, forget);
    peer.pc
      .setRemoteDescription({ type: 'offer', sdp: offer.sdp })
      .then(() => peer.pc.createAnswer())
      .then((a) => peer.pc.setLocalDescription(a))
      .then(() => gathered(peer.pc))
      .then(() => call('answer', { code: h.code, secret: h.secret, id: offer.id, sdp: peer.pc.localDescription.sdp }))
      .then((r) => {
        if (r.error) throw new Error(r.error);
        say('answered a joiner');
      })
      .catch((e) => {
        say('could not answer a joiner (' + e.message + ')');
        forget();
      });
  }

  function hostClose() {
    const h = host;
    if (!h || h.closed) return;
    h.closed = true;
    clearTimeout(h.timer);
    if (h.code) call('close', { code: h.code, secret: h.secret }).catch(() => {});
    setTimeout(() => {
      h.peers.forEach((p) => closePc(p.pc));
      if (host === h) host = null;
    }, LINGER_MS);
    say('room ' + (h.code || '(no code yet)') + ' closed');
  }

  // The host's tab closed (or another page opened in it): its room leaves the list now, not 30 s later. (Back from the browser's
  // page cache, the next call opens the room again under its code.)
  addEventListener('pagehide', () => {
    const h = host;
    if (h && h.code && !h.closed && navigator.sendBeacon) navigator.sendBeacon(API, JSON.stringify({ op: 'close', code: h.code, secret: h.secret }));
  });

  // The room's code once the server has given it; -1 not yet, -2 the server cannot be reached, -3 no WebRTC (src/net/lobby.h).
  function hostState() {
    const h = host;
    if (!h || h.closed) return -1;
    if (h.noRtc) return -3;
    return h.code ? h.bits : h.failed ? -2 : -1;
  }

  // ---- joining: an offer under the code, the host's answer, the channel open (then the game's session starts over it)

  function joinStart(bits) {
    joinCancel();
    const j = (join = { code: codeText(bits), id: '', state: 0, reason: '', closed: false, timer: 0, deadline: 0, addr: 0, port: 0 });
    const fail = (why) => {
      if (j.closed || j.state !== 0) return;
      j.state = -1;
      j.reason = why;
      clearTimeout(j.timer);
      clearTimeout(j.deadline);
      if (j.pc) closePc(j.pc);
      say('joining ' + j.code + ': ' + why);
    };
    const said = (r) => (r.error === 'no room' ? 'NO ROOM ' + j.code + ' IS OPEN' : 'THE ROOM SERVER SAYS: ' + String(r.error).toUpperCase());
    if (!hasRtc()) return fail('THIS BROWSER HAS NO WEBRTC: CO-OP NEEDS IT');
    try {
      Object.assign(j, link((data) => inbox.push({ addr: j.addr, port: j.port, data })));
    } catch (e) {
      return fail('THIS BROWSER COULD NOT START A LINK');
    }
    j.dc.onopen = () => {
      if (j.closed || j.state !== 0) return;
      j.state = 1;
      clearTimeout(j.timer);
      clearTimeout(j.deadline);
      say('the link to room ' + j.code + ' is open');
    };
    watch(j.pc, () => fail('NO WAY THROUGH TO THE HOST FROM HERE: TRY ANOTHER WI-FI'));
    j.deadline = setTimeout(() => fail('THE HOST DID NOT ANSWER'), 30000);
    const poll = () => {
      if (j.closed || j.state !== 0) return;
      call('poll', { code: j.code, id: j.id })
        .then((r) => {
          if (j.closed || j.state !== 0) return;
          if (r.error) return fail(r.error === 'no room' ? 'ROOM ' + j.code + ' HAS CLOSED' : said(r));
          if (r.sdp) return j.pc.setRemoteDescription({ type: 'answer', sdp: r.sdp }).catch(() => fail('THE HOST ANSWERED IN A WAY THIS BROWSER CANNOT USE'));
          j.timer = setTimeout(poll, 1000);
        })
        .catch(() => {
          if (!j.closed && j.state === 0) j.timer = setTimeout(poll, 2000);
        });
    };
    j.pc
      .createOffer()
      .then((o) => j.pc.setLocalDescription(o))
      .then(() => gathered(j.pc))
      .then(() => call('join', { code: j.code, sdp: j.pc.localDescription.sdp }))
      .then(
        (r) => {
          if (j.closed || j.state !== 0) return;
          if (r.error) return fail(said(r));
          j.id = r.id;
          poll();
        },
        (e) => fail(e instanceof TypeError ? 'NO CONNECTION TO THE ROOM SERVER' : 'THIS BROWSER COULD NOT START A LINK'),
      );
    say('joining room ' + j.code);
  }

  function joinCancel() {
    const j = join;
    if (!j) return;
    join = null;
    j.closed = true;
    clearTimeout(j.timer);
    clearTimeout(j.deadline);
    if (j.pc) closePc(j.pc);
  }

  // The session is over: an open channel closes once ENet's goodbye has gone, one still opening at once.
  function leave() {
    const j = join;
    if (!j) return;
    if (j.state !== 1) return joinCancel();
    j.closed = true;
    setTimeout(() => {
      closePc(j.pc);
      if (join === j) join = null;
    }, LINGER_MS);
  }

  // ---- the join screen's list: the server's open rooms, asked every 3 s while it is up

  function browse(on) {
    if (!on) {
      if (browser) {
        browser.closed = true;
        clearTimeout(browser.timer);
      }
      browser = null;
      return;
    }
    if (browser) return;
    const b = (browser = { rooms: [], closed: false, timer: 0 });
    const tick = () => {
      call('rooms', {})
        .then((r) => {
          if (!b.closed && Array.isArray(r.rooms)) b.rooms = r.rooms.map(fromB64);
        })
        .catch(() => {})
        .then(() => {
          if (!b.closed) b.timer = setTimeout(tick, 3000);
        });
    };
    tick();
  }

  // ---- the datagrams (src/net/wire.cpp)

  function send(addr, port, data) {
    let dc = null;
    if (join && join.state === 1) {
      join.addr = addr;
      join.port = port;
      dc = join.dc;
    } else if (host) {
      const p = host.peers.find((q) => q.addr === addr && q.port === port);
      dc = p ? p.dc : null;
    }
    if (!dc || dc.readyState !== 'open' || dc.bufferedAmount > BUFFERED_MAX) return false;
    try {
      dc.send(data);
      return true;
    } catch (e) {
      return false;
    }
  }

  return {
    send,
    recv: () => inbox.shift(),
    pending: () => inbox.length,
    reset: () => { inbox.length = 0; },
    hostOpen,
    hostClose,
    hostState,
    beacon: (bytes) => { if (host && !host.closed) host.beacon = bytes; },
    joinStart,
    joinCancel,
    leave,
    joinState: () => (join ? join.state : -2),
    joinReason: () => (join ? join.reason : ''),
    browse,
    rooms: () => (browser ? browser.rooms : []),
  };
})();

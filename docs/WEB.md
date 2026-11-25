# RAVEFORM in the browser

The owner, 2026-11-24: "can you port this game to run as a HTML web page on my computer so iPhone users can play the game?" This
page is how the browser build is made and served, how it differs from the apps, and what has not been verified yet.

**Status: built, and played in headless Chrome on this PC (desktop size and an iPhone's, touch emulated), co-op too (two pages); the page reached from a
phone over the Wi-Fi; published 2026-11-25 at https://raveform-game.netlify.app (co-op checked there with two pages); not yet
played on an iPhone.** The checklist at the end is what to look at on one.

## Play it

```powershell
scripts\build-web.ps1            # build\web-release\site\: the whole site (the page, the game, the icons, the sound bank in parts)
scripts\serve-web.ps1            # serves it (and the co-op room server) on port 8080 and prints this PC's addresses
```

A phone on the same network as the PC opens `http://<the PC's address>:8080/` in Safari or Chrome: on 2026-11-24 the phones' Wi-Fi
is `192.168.137.x` and the PC is **http://192.168.137.4:8080/**. On an iPhone, **Share, Add to Home Screen** makes it an app of its
own: full screen, without Safari's bars (Safari cannot put a page in full screen on an iPhone). Turn the phone sideways; the first
tap starts the sound. A phone on another network (mobile data, a friend's house) cannot reach the PC: the site on Netlify,
**https://raveform-game.netlify.app** ("On Netlify", below), is for that.

The server (`scripts/serve_web.mjs`) runs on **Node**, because this PC's firewall already lets Node accept connections (the
owner's own rule, "Node.js JavaScript Runtime"); nothing in the firewall was changed. Python's server was tried first and the
phones timed out: Windows here neither lets Python in nor asks. It listens on the private networks' addresses and on this PC only
(not on the public "Ethernet 3"), serves the build folder's files read only (GET and HEAD, nothing outside the folder), and says
`no-cache` so a rebuild reaches the phones on their next load. `-ThisPcOnly` serves `http://localhost:8080/` alone.

The page's query string passes the game's own arguments: `?tier=low`, `?silent`, `?no-audio`, `?bot` (each `key=value` or `key`
becomes `--key value`). An unknown one stops the game at start (the page says so).

`scripts/web-shot.mjs` plays the build without a window: a headless Chrome (the real GPU, through ANGLE) driven over its DevTools
protocol, muted, with a throwaway profile; it prints the game's console, takes pictures and taps, as a desktop page or as an iPhone
held sideways (`--phone`: 852 x 393 CSS pixels at density 3, touch). For example, the bot playing on a phone for 20 s:

```powershell
node scripts\web-shot.mjs --url "http://localhost:8080/?silent&bot" --out captures\web --phone wait:20000 shot:bot
```

The Emscripten SDK: `git clone https://github.com/emscripten-core/emsdk D:\Stuff\DevFolder\emsdk`, then `emsdk install 7.0.1` and
`emsdk activate 7.0.1` there (not `--permanent`: `build-web.ps1` sets its environment up per build).

## How it is built

| | Android | Browser |
|---|---|---|
| Compiler | the NDK's clang | Emscripten 7.0.1 (`D:\Stuff\DevFolder\emsdk`, shared with GLOWTIDE's web build: read only) |
| Graphics | Vulkan 1.1 | **WebGL2** (OpenGL ES 3.0): `src/gfx/web/renderer_gl.cpp` implements `Renderer` (gfx/renderer.h) with the same passes, targets and shaders |
| Shaders | glslc to SPIR-V | `cmake/GlslToEs.cmake` turns each Vulkan shader into GLSL ES 3.00 at build time (`<name>.es.inc`); a shader's `#ifdef RF_WEB` parts are the browser's alone |
| Threads | the band's bake on a worker, Oboe's callback | **one thread**: no bake at all (below), and the band renders at the start of each frame |
| Baked one-shots | baked at the first launch (1.7 s on the Moto), the later Tracks behind the game, then cached | **baked on the PC**: `scripts\build-web.ps1` runs `raveform_headless --bake-cache` (2.6 s here) and the page brings `baked_audio.bin` (73 MB) with a progress readout (`web/pre.js`); without it the game bakes everything at start |
| Audio | Oboe | **`src/audio/audio_device_web.cpp`**: 1024-frame blocks queued in Web Audio about 100 ms ahead of the speaker (AudioBufferSourceNodes at 48 kHz; up to 300 ms after a gap), exact timestamps from the context's clock; silent by the wall clock until the first tap or key |
| Frames | Swappy | the browser's animation frame (`emscripten_set_main_loop`), 60 Hz on an iPhone |
| Saves | the app's files | SDL's pref path in memory over the page's **IndexedDB** (`web/pre.js` loads it before `main`, waiting 8 s at most; `core/save_file.cpp` writes back after a save). Never the sound bank: the first builds kept its 73 MB there, read back before every start (the owner: "stuck at loading sound at 100%"); `web/pre.js` deletes that entry, unread, before loading the saves |
| Start-up screen | the loading screen | the page's: LOADING SOUND n%, LOADING SAVES, STARTING; anything that goes wrong before the first frame is printed under it (a picture of the phone's screen tells what happened) |
| Tier | the first-launch probe (GPU timers), then the governor | no timers in a browser: Medium on a touch screen, High on a computer, or SETTINGS' choice; **no governor** unless `?governor=1` (the audio is rendered between the frames on the one thread, so frames run late whatever the GPU: in headless Chrome on this PC's RX 9070 XT it fell to Low in seconds, and without GPU timers it never steps back up) |
| Heard clock | snaps past 25 ms, slews 10% a frame | the queue's own timestamps; without them (silent, no tap yet) snaps only past 150 ms and slews 3% a frame |
| Code | NEON | plain WebAssembly: no SIMD (a browser without it, Safari before iOS 16.4, cannot load the module at all; with it on, the owner's phones stopped starting) |
| Canvas | the panel | sized by the page's CSS (not SDL's fill-document mode, which hides every other element of the page: the start-up screen and its log, and the "turn your phone" cover) |
| Co-op | LAN, UDP: beacons on 47777, ENet on 47778 | **WebRTC data channels** carry ENet's datagrams unchanged (unordered, never resent: UDP's terms), found through the site's **room server** (below); any network, not one Wi-Fi; web players with web players only |
| Haptics | the Vibrator | none (Safari has no vibration) |

Why WebGL2 and one thread: the PC serves the page over plain `http` on the local network, which a browser does not treat as a secure
context. WebGPU, shared memory (threads) and AudioWorklet all need one (HTTPS); WebGL2 and plain Web Audio do not, and WebGL2 runs
on every iPhone since iOS 15.

**The first version ran badly and sounded glitchy on phones** (the owner, 2026-11-24, Safari and Chrome). Measured in headless
Chrome as an iPhone with the CPU slowed four times (`web-shot.mjs --phone --cpu 4`, `?scenario=bench_play`): the frames themselves
were cheap (p50 18 ms) but 19 in 20 s took over 50 ms and the slowest 1.25 s: the band baking the later Tracks' risers a piece a
frame on the one thread. And SDL's ScriptProcessor needs that thread every 43 ms, so every such frame was a gap in the sound. Three
changes: the bank baked on the PC and brought by the page (baking all of it in the browser took 15 s there), the audio queued ahead
in Web Audio instead of the ScriptProcessor, and the canvas capped at 1000 pixels in its short side (was 1200). The same benchmark
after: no frame over 50 ms (the slowest 37 ms), p99 22 ms, no gap in the queue, the clock from timestamps. (WebAssembly SIMD was
on for that build too and was taken out after it: the phones then stopped at "LOADING SOUND 100%", then at "STARTING". A module a
browser cannot compile aborts at once, and the page's "RAVEFORM STOPPED" was written over by the sound bank's download still
running; now a failure's message stays, with the errors under it.)

What the WebGL2 renderer does differently from the Vulkan one (all inside `renderer_gl.cpp`):

- The batches are written to CPU memory and uploaded once a frame; a draw's first instance is its attributes' offset (WebGL2 has no
  base instance); one frame in flight; no GPU timers or display timing.
- HDR targets in `R11F_G11F_B10F` (else `RGBA16F`; a browser without `EXT_color_buffer_float` falls back to 8-bit and the light
  clips). No border clamp in WebGL: the bloom's taps clamp to the edge.
- The canvas is 8-bit without sRGB encoding: the composite encodes in the shader (as on an UNORM swapchain), and the passes after it
  (the threat layer, the screens' backings, the HUD) encode their colour in `capsule.frag` (`rfEncode`), blending in encoded space.
- WebGL's clip space has y up: the canvas is drawn turned over by the pre-rotation rows the swapchain passes already carry
  (`kFlipY`); every offscreen target keeps Vulkan's orientation, so the passes that read one another need nothing.

The page (`web/index.html`) caps the canvas at about 1000 pixels in its short side (a phone of density 3 draws at about 2.5, a
tablet or a large monitor fewer), asks for full screen on the first tap where the browser allows it, sets iOS's audio session to
playback (the ring switch does not mute the music), resumes the sound on a tap, and covers a phone held upright with "turn your
phone sideways".

## Co-op in the browser

The owner, 2026-11-25: "Make sure the co-op works with whoever is playing the Web app." A page cannot send UDP, so the game's own
protocol (ENet over `src/net/wire.cpp`'s datagram layer) runs on **WebRTC data channels** instead: `wire.cpp`'s Udp sockets are
the page's in the browser build (`rf_rtc_*`), and `web/net.js` (a second `--pre-js`) holds the channels, unordered and never
resent, so a datagram arrives or is lost as on UDP and ENet resends what must arrive. Nothing above the datagrams changed: the
session, the lobby, the clock sync, the corrections and the shared pause are the apps'.

The players find each other through the site's **room server** (`web/netlify/coop_core.mjs`; a Netlify function on the site, a
Map in `scripts/serve_web.mjs` on the PC; `node tests/coop_server_check.mjs` checks it):

- HOST A ROOM opens a room on the server and gets its code (four symbols, the apps' alphabet); the lobby shows OPENING THE ROOM
  until it comes. The host's page calls every 2 s in the lobby (10 s while a run is on) with its beacon (the 34 bytes a host
  broadcasts on Wi-Fi) and takes the offers waiting for it.
- The join screen lists the rooms heard in the last 30 s (asked every 3 s: OPEN ROOMS); tapping one, or a code on the pad, sends
  this page's offer under the code; the host answers; the channel opens straight between the two pages (STUN, Google's and
  Cloudflare's, tells each page its address as the internet sees it), and only then does the session start over it ("JOINING
  ROOM ..." on the message line until then; a failure says why there).
- The server sees the rooms, the offers and the answers, never the game. A room not heard for 30 s is not listed; after 10
  minutes it is deleted. A host's secret keeps others from its room; each visitor's address may call 240 times a minute.

What it cannot do: **no relay (TURN)**. Two pages connect directly or not at all; behind some mobile networks' NATs neither can
reach the other, and the join says NO WAY THROUGH TO THE HOST FROM HERE: TRY ANOTHER WI-FI. A relay needs an account with a TURN
provider (Cloudflare's and Metered's have free tiers): the owner's call. And web players play with web players only: the apps
speak UDP, a page WebRTC.

## On Netlify

The site is `build\web-release\site\` as `scripts\build-web.ps1` leaves it (the page, the game, the icons, `_headers`, and the
sound bank as `bank.json` and parts under 8 MB, named by the bank's hash so a browser keeps them for good), and the room server's
function, `web\netlify\functions\coop.mjs` (its one dependency, `@netlify/blobs`, from `web\package.json`: `npm install` in `web\`
first). The Netlify CLI deploys both from `web\`, with `--no-build` (without it the CLI runs a build of its own first):

```powershell
npx netlify-cli@27.20.1 deploy --no-build --dir ..\build\web-release\site --functions netlify\functions          # a draft: its own URL, free
npx netlify-cli@27.20.1 deploy --no-build --dir ..\build\web-release\site --functions netlify\functions --prod   # the site itself
```

The site is **raveform-game** (https://raveform-game.netlify.app; "raveform" was taken) on the owner's free account, which also
holds glowtide and another site: the credits are shared. The CLI on this PC is logged in to that account, and `web\` is linked to
the site (`web\.netlify\state.json`, not in git). Published once, 2026-11-25 (3fa6e67's build): a draft first, where two headless
Chromes played co-op through the site's room server (rtt 31 ms, loss 0, census 18/0), then the one production deploy.

The free plan (2026-11): 300 credits a month for the whole account; **a production deploy costs 15**, a draft or a failed one
nothing; bandwidth 20 credits a GB; 2 credits per 10,000 requests; functions 10 a GB-hour. A new player downloads about 42 MB (the
16-bit sound bank, 36 MB, was 73 MB in floats), so 285 credits are about 340 new players a month (a returning one downloads almost
nothing). **When the credits run out, every site of the account is paused** until the month turns.

## Not verified (the first iPhone)

1. **It loads and starts**: "LOADING SOUND" counts to 100% (36 MB on the first visit; the browser keeps it after), then the
   title. Safari's console (a Mac's Safari, Develop menu, the iPhone) shows `renderer: WebGL2 on ...`, the HDR format and
   `audio: the baked one-shots came with the page`.
2. **Sound** starts on the first tap and has no gaps (`audio: the queue ran dry` in the console says when it had one, and the lead
   it took); it keeps time (SETTINGS, SOUND, SYNC calibrates the latency, about 150 ms in all, larger than the app's).
3. **Touch**: the sticks and buttons at their physical sizes; no page scrolling or zooming; the safe area round the notch.
4. **Frame rate** at the Medium tier on an older iPhone (SETTINGS, LOOK, EFFECTS chooses another).
5. **Saves**: a high score and the settings still there after the page is closed and opened again (Safari may clear a site's
   storage after weeks unused; a home-screen app keeps it).
6. **Leaving and coming back** (another app, the lock button): the run paused, the music back on the next tap.

// docs/WEB.md: runs inside raveform.js before the game (emcc --pre-js).
Module.preRun = Module.preRun || [];

// The game's files (SDL_GetPrefPath: the settings and the high scores under /libsdl/raveform/raveform/) live in memory over the
// page's IndexedDB: read from it before main() runs, written back after each save (src/core/save_file.cpp).
Module.preRun.push(function () {
  FS.mkdir('/libsdl');
  FS.mount(IDBFS, {}, '/libsdl');
  addRunDependency('raveform-saves');
  FS.syncfs(true, function (err) {
    if (err) console.warn('RAVEFORM: the saves could not be read from IndexedDB', err);
    removeRunDependency('raveform-saves');
  });
});

// The sound bank, baked on the PC (scripts/build-web.ps1: raveform_headless --bake-cache), so a phone never bakes it (many seconds
// on its one thread): fetched before main() runs, its progress on the page's start-up screen (Module.rfProgress), handed to the game
// as /assets/baked_audio.bin (src/audio/band.cpp reads it, then lets it go). Without it the game bakes the bank itself.
Module.preRun.push(function () {
  addRunDependency('raveform-bank');
  fetch('baked_audio.bin').then(function (response) {
    if (!response.ok || !response.body) throw new Error('HTTP ' + response.status);
    var total = Number(response.headers.get('Content-Length')) || 0;
    var reader = response.body.getReader();
    var whole = total ? new Uint8Array(total) : null;
    var parts = [];
    var got = 0;
    function pump() {
      return reader.read().then(function (step) {
        if (step.done) return;
        var chunk = step.value;
        if (whole && got + chunk.length <= total) whole.set(chunk, got);
        else parts.push(chunk);
        got += chunk.length;
        if (total && typeof Module.rfProgress == 'function') Module.rfProgress(got / total);
        return pump();
      });
    }
    return pump().then(function () {
      if (!whole || got !== total) {  // (no length given, or not the length given: the pieces, joined)
        var joined = new Uint8Array(got);
        var at = 0;
        if (whole) {
          joined.set(whole.subarray(0, Math.min(got, total)), 0);
          at = Math.min(got, total);
        }
        parts.forEach(function (p) { joined.set(p, at); at += p.length; });
        whole = joined;
      }
      try { FS.mkdir('/assets'); } catch (e) { /* there already */ }
      FS.writeFile('/assets/baked_audio.bin', whole, { canOwn: true });
    });
  }).catch(function (err) {
    console.warn('RAVEFORM: no sound bank from the page (' + err.message + '); the game bakes it');
  }).then(function () {
    removeRunDependency('raveform-bank');
  });
});

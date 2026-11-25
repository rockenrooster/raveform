// docs/WEB.md: runs inside raveform.js before the game (emcc --pre-js).
Module.preRun = Module.preRun || [];

// The game's files (SDL_GetPrefPath: the settings and the high scores under /libsdl/raveform/raveform/) live in memory over the
// page's IndexedDB: read from it before main() runs, written back after each save (src/core/save_file.cpp).
// - The first browser builds also kept the baked sound bank there (73 MB): every visit then read it back before the game could
//   start, slowly on a phone (the owner: "stuck at loading sound at 100%"). The page brings the bank now (below), so that entry
//   is deleted from the database first, without reading it (IDBFS's own database: named after the mount, store FILE_DATA, keyed
//   by path; a database that is not there yet is created as IDBFS would).
// - A database that does not answer (some Safari versions, private windows) does not hold the game up: after 8 s it starts
//   without the saves.
Module.preRun.push(function () {
  var waiting = true;
  addRunDependency('raveform-saves');
  function done(why) {
    if (!waiting) return;
    waiting = false;
    if (why) console.warn('RAVEFORM: playing without the saves (' + why + ')');
    if (typeof Module.rfStage == 'function') Module.rfStage('saves');
    removeRunDependency('raveform-saves');
  }
  setTimeout(function () { done('IndexedDB did not answer in 8 s'); }, 8000);
  FS.mkdir('/libsdl');
  FS.mount(IDBFS, {}, '/libsdl');
  function load() {
    FS.syncfs(true, function (err) { done(err ? 'IndexedDB: ' + err : null); });
  }
  if (typeof indexedDB == 'undefined') { done('no IndexedDB'); return; }
  var open;
  try {
    open = indexedDB.open('/libsdl', 21);  // (IDBFS.DB_VERSION)
  } catch (e) {
    load();
    return;
  }
  open.onupgradeneeded = function (e) {
    // Not there yet: created as IDBFS creates it (its store and index), so IDBFS finds what it expects next.
    var db = e.target.result;
    var store = db.objectStoreNames.contains('FILE_DATA') ? e.target.transaction.objectStore('FILE_DATA')
                                                          : db.createObjectStore('FILE_DATA');
    if (!store.indexNames.contains('timestamp')) store.createIndex('timestamp', 'timestamp', { unique: false });
  };
  open.onerror = function (e) { e.preventDefault(); load(); };
  open.onblocked = load;
  open.onsuccess = function () {
    var db = open.result;
    try {
      var tx = db.transaction(['FILE_DATA'], 'readwrite');
      tx.objectStore('FILE_DATA').delete('/libsdl/raveform/raveform/baked_audio.bin');
      tx.oncomplete = tx.onerror = tx.onabort = function () { db.close(); load(); };
    } catch (e) {
      db.close();
      load();
    }
  };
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
    if (typeof Module.rfStage == 'function') Module.rfStage('sound');
    removeRunDependency('raveform-bank');
  });
});

// docs/WEB.md: runs inside raveform.js before the game (emcc --pre-js). The game's files (SDL_GetPrefPath: the settings, the high
// scores, the baked audio under /libsdl/raveform/raveform/) live in memory over the page's IndexedDB: read from it before main()
// runs, written back after each save (src/core/save_file.cpp).
Module.preRun = Module.preRun || [];
Module.preRun.push(function () {
  FS.mkdir('/libsdl');
  FS.mount(IDBFS, {}, '/libsdl');
  addRunDependency('raveform-saves');
  FS.syncfs(true, function (err) {
    if (err) console.warn('RAVEFORM: the saves could not be read from IndexedDB', err);
    removeRunDependency('raveform-saves');
  });
});

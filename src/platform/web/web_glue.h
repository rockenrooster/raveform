#pragma once
// docs/WEB.md: the browser build's glue to its page (web/index.html, web/pre.js).

namespace rf::web {

// A touch screen's browser (a phone or a tablet): no hover, touch hints, the controls at a phone's density. Asked once.
bool touchFirst();

// The page's query string as arguments: "?tier=low&overlay" gives --tier low --overlay (docs/WEB.md). argv[0] is kept; the
// strings live as long as the program.
void pageArgs(int& argc, char**& argv);

// The page's start-up screen goes once the game draws its first frame.
void firstFrameShown();

// The game could not start (no WebGL2, say): the page says so instead of staying on its start-up screen.
void startFailed();

}  // namespace rf::web

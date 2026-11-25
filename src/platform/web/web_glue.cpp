#include "platform/web/web_glue.h"

#include <emscripten.h>

#include <cstdlib>
#include <cstring>

// (JavaScript strings in double quotes: in C++ a single-quoted word is a character constant, and a long one a warning)
EM_JS(int, rf_web_touch_first, (), {
    const coarse = typeof matchMedia == "function" && matchMedia("(pointer: coarse)").matches;
    return (navigator.maxTouchPoints || 0) > 0 && coarse ? 1 : 0;
});

// "a=b&c" -> the words "--a", "b", "--c", each followed by a NUL, then one more NUL (0 when the query has none).
EM_JS(char*, rf_web_page_words, (), {
    const out = [];
    new URLSearchParams(location.search).forEach(function(value, key) {
        if (!/^[a-z0-9-]+$/.test(key)) return;  // (only the game's own flags)
        out.push("--" + key);
        if (value !== "") out.push(value);
    });
    if (!out.length) return 0;
    const nul = String.fromCharCode(0);
    const text = out.join(nul) + nul;
    const bytes = lengthBytesUTF8(text) + 1;
    const ptr = _malloc(bytes);
    stringToUTF8(text, ptr, bytes);
    return ptr;
});

EM_JS(void, rf_web_first_frame, (), {
    if (typeof Module.rfShown == "function") Module.rfShown();
});

EM_JS(void, rf_web_start_failed, (), {
    if (typeof Module.rfFailed == "function") Module.rfFailed();
});

namespace rf::web {

bool touchFirst() {
    static const bool touch = rf_web_touch_first() != 0;
    return touch;
}

void pageArgs(int& argc, char**& argv) {
    char* words = rf_web_page_words();
    if (!words) return;
    int extra = 0;
    for (const char* w = words; *w; w += std::strlen(w) + 1) ++extra;
    char** all = static_cast<char**>(std::malloc(sizeof(char*) * static_cast<size_t>(argc + extra + 1)));
    if (!all) return;
    for (int i = 0; i < argc; ++i) all[i] = argv[i];
    int n = argc;
    for (char* w = words; *w; w += std::strlen(w) + 1) all[n++] = w;
    all[n] = nullptr;
    argc = n;
    argv = all;
}

void firstFrameShown() { rf_web_first_frame(); }

void startFailed() { rf_web_start_failed(); }

}  // namespace rf::web

#include "platform/app.h"

#include "game/settings.h"

#include <SDL3/SDL.h>

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>

#include "core/alloc_counter.h"
#include "core/json.h"
#include "core/log.h"
#include "core/time.h"
#include "net/wire.h"
#include "platform/cpu_affinity.h"
#include "core/platform.h"

#if RF_IOS
#include "platform/ios/ios_glue.h"
#endif
#if RF_WEB
#include <emscripten.h>

#include "platform/web/web_glue.h"
#endif

#if defined(__ANDROID__)
#include "platform/android/android_glue.h"
#if defined(__linux__)
#include <time.h>
#include <unistd.h>
#endif
#endif

namespace rf {

namespace {
constexpr u32 kTitle = rgba(0, 240, 255);
constexpr u32 kText = rgba(235, 240, 255);
constexpr u32 kWarn = rgba(255, 190, 40);
constexpr u32 kDim = rgba(120, 135, 160);
constexpr u64 kOverlayRefreshNs = 500000000ull;

#if defined(RF_DEBUG) && !defined(__ANDROID__)
constexpr bool kValidationDefault = true;  // desktop Debug builds run with validation layers
#else
constexpr bool kValidationDefault = false;
#endif
}  // namespace

int App::run(int argc, char** argv) {
#if RF_WEB
    web::pageArgs(argc, argv);  // docs/WEB.md: the page's query string, "?tier=low&overlay"
#endif
    if (!parseArgs(argc, argv, args_)) {
#if RF_WEB
        web::startFailed();
#endif
        return 2;
    }
    if (!init()) {
        shutdown();
#if RF_WEB
        web::startFailed();
#endif
        return 1;
    }
#if RF_WEB
    // docs/WEB.md: the browser runs the loop, one pass an animation frame (the app is static: it outlives run(), which the
    // browser leaves at once).
    emscripten_set_main_loop_arg([](void* self) { static_cast<App*>(self)->webPass(); }, this, 0, true);
    return 0;
#endif
    while (!quit_) {
        const u64 loopStart = nowNs();
        if (bench_.active()) cpuAtLoopStart_ = FrameProbe::currentCpu();
        SDL_Event e;
        while (SDL_PollEvent(&e)) handleEvent(e);  // Android: blocks here while paused
        eventsDoneNs_ = nowNs();
        if (quit_) break;
        if (minimized_ || backgrounded_) {
            discontinuity_ = true;
            SDL_Delay(16);
            continue;
        }
        frame(loopStart);
    }
    if (bench_.phase() == Bench::Phase::Aborted) exitCode_ = 4;
    const u32 validation = renderer_.gpu().validationMessages();
    if (renderer_.gpu().validationEnabled()) {
        RF_LOG("validation messages: %u (loader messages: %u)", validation, renderer_.gpu().loaderMessages());
        if (validation > 0 && exitCode_ == 0) exitCode_ = 3;
    }
    RF_LOG("exit: %llu frames, code %d", static_cast<unsigned long long>(frames_), exitCode_);
    shutdown();
    return exitCode_;
}

#if RF_WEB
// One pass of run()'s loop, called by the browser every animation frame (docs/WEB.md). A hidden page gets no passes; the game
// closing (a picture taken, a test done) stops the loop and leaves the last frame on the page.
void App::webPass() {
    const u64 loopStart = nowNs();
    SDL_Event e;
    while (SDL_PollEvent(&e)) handleEvent(e);
    eventsDoneNs_ = nowNs();
    if (!quit_ && !minimized_ && !backgrounded_) {
        frame(loopStart);
        if (frames_ == 1) web::firstFrameShown();
    } else {
        discontinuity_ = true;
    }
    if (quit_) {
        RF_LOG("exit: %llu frames, code %d", static_cast<unsigned long long>(frames_), exitCode_);
        emscripten_cancel_main_loop();
        shutdown();
    }
}
#endif

bool App::init() {
    logArgs(args_);
    SDL_SetHint(SDL_HINT_ORIENTATIONS, "LandscapeLeft LandscapeRight");
    SDL_SetHint(SDL_HINT_TOUCH_MOUSE_EVENTS, "0");
    SDL_SetHint(SDL_HINT_MOUSE_TOUCH_EVENTS, "0");
    SDL_SetHint(SDL_HINT_ANDROID_TRAP_BACK_BUTTON, "1");
    SDL_SetHint(SDL_HINT_VIDEO_ALLOW_SCREENSAVER, "0");
#if RF_IOS
    // docs/IOS.md: the home indicator fades away and a first swipe at the bottom edge is the game's; the music is the game, so
    // it plays as playback (other apps' audio stops; the ring/silent switch does not mute it, as music players are not muted).
    SDL_SetHint(SDL_HINT_IOS_HIDE_HOME_INDICATOR, "2");
    SDL_SetHint(SDL_HINT_AUDIO_CATEGORY, "playback");
#endif

    SDL_InitFlags flags = SDL_INIT_VIDEO | SDL_INIT_EVENTS;
#if !defined(__ANDROID__) && !RF_WEB
    flags |= SDL_INIT_AUDIO;  // Android audio goes through Oboe only (the browser's through audio/audio_device_web.cpp)
#endif
    if (!SDL_Init(flags)) {
        RF_ERR("SDL_Init: %s", SDL_GetError());
        return false;
    }
    SDL_AddEventWatch(eventWatch, this);

#if defined(__ANDROID__)
    window_ = SDL_CreateWindow("RAVEFORM", 0, 0, SDL_WINDOW_VULKAN | SDL_WINDOW_FULLSCREEN | SDL_WINDOW_HIGH_PIXEL_DENSITY);
    android::systemProperty("ro.product.model", device_, sizeof device_);
    char release[16] = {};
    android::systemProperty("ro.build.version.release", release, sizeof release);
    std::snprintf(os_, sizeof os_, "Android %s (API %d)", release, SDL_GetAndroidSDKVersion());
#elif RF_IOS
    // docs/IOS.md: full screen at the panel's native pixels (Info.plist's launch screen keeps iOS from scaling it).
    window_ = SDL_CreateWindow("RAVEFORM", 0, 0, SDL_WINDOW_VULKAN | SDL_WINDOW_FULLSCREEN | SDL_WINDOW_HIGH_PIXEL_DENSITY | SDL_WINDOW_BORDERLESS);
    ios::deviceModel(device_, sizeof device_);
    std::snprintf(os_, sizeof os_, "%s", SDL_GetPlatform());
#elif RF_WEB
    // docs/WEB.md: the page's canvas (its CSS fills the page), at the page's pixel ratio (web/index.html caps it), drawn by WebGL2
    // (an OpenGL ES 3.0 context: opaque, no depth, no multisampling; the renderer's targets are its own).
    SDL_GL_SetAttribute(SDL_GL_CONTEXT_PROFILE_MASK, SDL_GL_CONTEXT_PROFILE_ES);
    SDL_GL_SetAttribute(SDL_GL_CONTEXT_MAJOR_VERSION, 3);
    SDL_GL_SetAttribute(SDL_GL_CONTEXT_MINOR_VERSION, 0);
    SDL_GL_SetAttribute(SDL_GL_ALPHA_SIZE, 0);
    SDL_GL_SetAttribute(SDL_GL_DEPTH_SIZE, 0);
    SDL_GL_SetAttribute(SDL_GL_STENCIL_SIZE, 0);
    SDL_GL_SetAttribute(SDL_GL_MULTISAMPLEBUFFERS, 0);
    // (Resizable, sized by the page's CSS: SDL's fill-document mode hides every other element of the page, and with them the page's
    // start-up screen and its log, and the "turn your phone" cover.)
    window_ = SDL_CreateWindow("RAVEFORM", 0, 0, SDL_WINDOW_OPENGL | SDL_WINDOW_HIGH_PIXEL_DENSITY | SDL_WINDOW_RESIZABLE);
    std::snprintf(device_, sizeof device_, "%s", web::touchFirst() ? "browser (touch)" : "browser");
    std::snprintf(os_, sizeof os_, "%s", SDL_GetPlatform());
#else
    // --offscreen (the user's rule: PC test runs stay off screen): created hidden, as a utility window (no taskbar
    // button) that cannot take focus, moved left of every display by its own width and a margin, then shown without
    // being activated, so the surface, the swapchain and the captures behave as on screen and nothing appears.
    const SDL_WindowFlags windowFlags = args_.offscreen ? SDL_WINDOW_VULKAN | SDL_WINDOW_HIGH_PIXEL_DENSITY | SDL_WINDOW_HIDDEN |
                                                              SDL_WINDOW_UTILITY | SDL_WINDOW_NOT_FOCUSABLE
                                                        : SDL_WINDOW_VULKAN | SDL_WINDOW_RESIZABLE | SDL_WINDOW_HIGH_PIXEL_DENSITY;
    window_ = SDL_CreateWindow("RAVEFORM", args_.width, args_.height, windowFlags);
    if (window_ && args_.offscreen) {
        int minX = 0, minY = 0, count = 0;
        if (SDL_DisplayID* displays = SDL_GetDisplays(&count)) {
            for (int k = 0; k < count; ++k) {
                SDL_Rect r;
                if (!SDL_GetDisplayBounds(displays[k], &r)) continue;
                if (r.x < minX) minX = r.x;
                if (r.y < minY) minY = r.y;
            }
            SDL_free(displays);
        }
        SDL_SetHint(SDL_HINT_WINDOW_ACTIVATE_WHEN_SHOWN, "0");
        SDL_SetWindowPosition(window_, minX - args_.width - 400, minY);
        SDL_ShowWindow(window_);
        int x = 0, y = 0;
        SDL_GetWindowPosition(window_, &x, &y);
        RF_LOG("window: off screen at (%d, %d), %dx%d, not focusable (--offscreen)", x, y, args_.width, args_.height);
    }
    std::snprintf(device_, sizeof device_, "desktop");
    std::snprintf(os_, sizeof os_, "%s", SDL_GetPlatform());
#endif
    if (!window_) {
        RF_ERR("SDL_CreateWindow: %s", SDL_GetError());
        return false;
    }
    RF_LOG("RAVEFORM %s build, SDL %d.%d.%d, %s, device '%s'", RF_BUILD_NAME, SDL_VERSIONNUM_MAJOR(SDL_GetVersion()),
           SDL_VERSIONNUM_MINOR(SDL_GetVersion()), SDL_VERSIONNUM_MICRO(SDL_GetVersion()), os_, device_);

    if (!font_.init()) return false;
    if (!loadLook(look_)) return false;
    variant_ = look_.variant(args_.look);
    if (!variant_) {
        RF_ERR("unknown look '%s' (see design/look_variants.json)", args_.look);
        return false;
    }
    lastLook_ = static_cast<u32>(variant_ - look_.variants);
    if (!loadPalettes(palettes_)) return false;
    palette_ = palettes_.find(args_.palette);
    if (!palette_) {
        RF_ERR("unknown palette '%s' (see design/palettes.json)", args_.palette);
        return false;
    }
    if (!glyphs_.load(look_.jointFlatBelowDegrees)) return false;
    // Tier (TECH_SPEC 5.4): --tier, else High for pictures and tests, else the cached first-launch choice
    // for this GPU, else measured now (--tier auto measures again).
    Tier tier = Tier::High;
    const bool probeForced = std::strcmp(args_.tier, "auto") == 0;
    const bool fixedDefault = args_.screenshot[0] || args_.sceneFile[0] || std::strcmp(args_.scenario, "glyph_sheet") == 0 ||
                              std::strcmp(args_.scenario, "lifecycle_test") == 0;
    bool tierFromDevice = false;
    if (args_.tier[0] && !probeForced) {
        if (!parseTier(args_.tier, tier)) {
            RF_ERR("unknown tier '%s' (low, medium, high, ultra, auto)", args_.tier);
            return false;
        }
        tierSource_ = "argument";
    } else if (fixedDefault && !probeForced) {
        tierSource_ = "picture default";
    } else {
        tierFromDevice = true;  // once the GPU is known
    }
    tier_ = tierSettings(tier);
    applyCuts(tier_, args_.cuts);

    // Before the renderer and the audio stream exist, so the threads they start (Swappy, the audio
    // callback) inherit the placement.
    applyAffinity();

    // M3 stage B: the player's settings (frame-rate target, effects) for interactive play.
    Settings playerSettings;
    const bool interactiveGame = !args_.sceneFile[0] && (!args_.scenario[0] || std::strcmp(args_.scenario, "play") == 0) && (!args_.bot || args_.autoplay) &&
                                 !args_.screenshot[0] && !args_.fixedStep && !args_.picture[0];
    if (interactiveGame) loadSettings(playerSettings);

    RendererDesc rd;
    rd.validation = args_.validation >= 0 ? args_.validation == 1 : kValidationDefault;
    rd.swappy = args_.swappy;
    rd.targetHz = args_.fps;
    if (interactiveGame && args_.fps <= 0.0f && playerSettings.frameRate > 0) {
        static const float kHz[4] = {0.0f, 60.0f, 90.0f, 120.0f};
        rd.targetHz = kHz[playerSettings.frameRate < 4 ? playerSettings.frameRate : 0];
    }
    refreshDisplay();
    if (!renderer_.init(window_, rd, look_)) return false;
#if RF_WEB
    if (tierFromDevice) {
        // docs/WEB.md: a browser has no GPU timers to measure a tier with (the first-launch probe): Medium on a phone, High on a
        // computer, or the player's choice in the settings; the governor still trims effects when frames run late.
        tierFromDevice = false;
        autoTier_ = web::touchFirst() ? Tier::Medium : Tier::High;
        tier_ = tierSettings(autoTier_);
        tierSource_ = "browser default";
        if (interactiveGame && playerSettings.effectsTier > 0) {
            tier_ = tierSettings(static_cast<Tier>(playerSettings.effectsTier - 1));
            tierSource_ = "settings";
        }
        applyCuts(tier_, args_.cuts);
    }
#endif
    if (tierFromDevice) {
        char* pref = SDL_GetPrefPath("raveform", "raveform");  // start-up only (allocates)
        std::snprintf(tierCachePath_, sizeof tierCachePath_, "%stier.txt", pref ? pref : "");
        SDL_free(pref);
        const GpuContext& g = renderer_.gpu();
        Tier cached = Tier::High;
        if (!probeForced && readTierCache(tierCachePath_, g.props.deviceName, g.driverVersionText, cached)) {
            tier_ = tierSettings(cached);
            applyCuts(tier_, args_.cuts);
            tierSource_ = "cache";
            autoTier_ = cached;
            if (interactiveGame && playerSettings.effectsTier > 0) {
                tier_ = tierSettings(static_cast<Tier>(playerSettings.effectsTier - 1));
                applyCuts(tier_, args_.cuts);
                tierSource_ = "settings";
            }
            RF_LOG("tier: %s, chosen on an earlier first launch (%s)", tier_.name, tierCachePath_);
        } else {
            tierProbe_.active = true;
            tierSource_ = "probe";
        }
    }
    if (!renderer_.setGlyphs(glyphs_) || !renderer_.setTier(tier_.render)) return false;
    refreshDisplay();
    updateSafeArea();
    if (args_.sceneFile[0]) {
        char path[300];
        resolveOutputPath(args_.sceneFile, path, sizeof path);
        // Canvas pixels are reference pixels on a 1080-high canvas.
        if (!loadRfScene(path, look_.poolMinRadiusRefPx, sceneFile_) || !renderer_.setStaticScene(sceneFile_.view))
            return false;
        sceneLoaded_ = true;
        content_ = Content::SceneFile;
    }

    // PLAN 9 risk 13: OEM game modes may downscale; compare the surface with the display mode.
    const VkExtent2D surface = renderer_.swapchain().logical;
    const int sMax = static_cast<int>(surface.width > surface.height ? surface.width : surface.height);
    const int sMin = static_cast<int>(surface.width > surface.height ? surface.height : surface.width);
    const int dMax = displayW_ > displayH_ ? displayW_ : displayH_;
    const int dMin = displayW_ > displayH_ ? displayH_ : displayW_;
#if defined(__ANDROID__)
    if (sMax != dMax || sMin != dMin) {
        RF_WARN("!!! surface %dx%d differs from the display mode %dx%d: the OS is scaling the game !!!", sMax, sMin,
                dMax, dMin);
    } else {
        RF_LOG("surface %dx%d matches the display mode", sMax, sMin);
    }
#else
    RF_LOG("surface %dx%d, display %dx%d", sMax, sMin, dMax, dMin);
#endif

    // M2 audio begin
    // Pictures (fixed 1/60 s steps) keep the scripted song clock and need no band; benchmarks play the
    // full band on the palette's Track (Reef: Track 3, the stage's 132 BPM).
    // (M4 stage B: a --coop-shot picture is the game in real time, its screens and its band, taken when the moment comes.)
    const bool pictureRun = args_.fixedStep || (args_.screenshot[0] && !args_.coopShot[0]);
    // M3: the game is the default when no scenario (and no scene file) is given.
    const bool gameScenario = !args_.sceneFile[0] && (!args_.scenario[0] || std::strcmp(args_.scenario, "play") == 0 ||
                                                      std::strcmp(args_.scenario, "bench_play") == 0 ||
                                                      std::strcmp(args_.scenario, "bench_stress") == 0);
    BandDefaults bandDefaults;
    bandDefaults.scenario = args_.scenario;
    bandDefaults.pictures = pictureRun;
    bandDefaults.benchTrack = palette_->track;
    bandDefaults.game = gameScenario;
    bandDefaults.waiting = &App::loadingTrampoline;  // the first launch's bake: a loading screen, not a black one
    bandDefaults.waitingUser = this;
#if RF_WEB
    bandDefaults.waiting = nullptr;  // docs/WEB.md: one thread, and a frame drawn inside init() never shows: the page's own screen waits
#endif
    if (!band_.init(args_.audio, bandDefaults, &audio_)) return false;
    if (std::strcmp(args_.scenario, "audio_test") == 0 || std::strcmp(args_.scenario, "sync") == 0) {
        audioScene_.init(std::strcmp(args_.scenario, "sync") == 0 ? AudioScene::Kind::Sync : AudioScene::Kind::AudioTest, band_,
                         font_, palettes_, *palette_, look_);
        audioScene_.setReduceFlashing(args_.reduceFlashing);
        stage_.setReduceFlashing(args_.reduceFlashing);  // the flag's one home (key R, overlay)
        content_ = Content::Audio;
    }
    if (!openAudio()) RF_WARN("audio: no output device; continuing silently");
    // M2 audio end
    tone_.setHold(args_.tone);

    startNs_ = nowNs();
    const bool benchMid = std::strcmp(args_.scenario, "bench_mid") == 0;
    const bool benchEndgame = std::strcmp(args_.scenario, "bench_endgame") == 0;
    if (benchMid || benchEndgame) {
        if (!stage_.init(benchMid ? StageKind::Mid : StageKind::Endgame, look_, palettes_, *palette_, glyphs_, tier_))
            return false;
        stage_.setMute(args_.mute);
        stage_.setReduceFlashing(args_.reduceFlashing);
        if (args_.mute) RF_LOG("stage: muted light 0x%x (analysis picture)", args_.mute);
        // M2 audio begin: in real time the stage runs on the band's heard clock and beat events; pictures
        // keep the scripted 132 BPM clock so they stay repeatable (design/scenes.md §2).
        if (band_.active() && !pictureRun) stage_.setBeat(&band_.view());
        RF_LOG("stage: %s", stage_.followsBand() ? "song clock and beat envelopes from the band (heard time)"
                                                 : "scripted song clock");
        // M2 audio end
        content_ = Content::Stage;
    } else if (std::strcmp(args_.scenario, "glyph_sheet") == 0) {
        sheet_.init(look_, palettes_, *palette_, glyphs_, font_, args_.page);
        content_ = Content::Sheet;
    } else if (gameScenario) {
        // M3: the fight. Its palette is its Track's (Track 1 First Light: Ultraviolet) unless --palette says.
        if (!args_.paletteSet) {
            const u32 track = (band_.active() ? band_.track() : 0u) + 1u;
            for (u32 i = 0; i < palettes_.count; ++i)
                if (palettes_.list[i].track == track) palette_ = &palettes_.list[i];
        }
        PlayOptions po;
        po.kind = std::strcmp(args_.scenario, "bench_stress") == 0
                      ? PlayOptions::Kind::Stress
                      : (std::strcmp(args_.scenario, "bench_play") == 0 ? PlayOptions::Kind::BenchPlay : PlayOptions::Kind::Play);
        playBench_ = po.kind != PlayOptions::Kind::Play;
        playPicture_ = args_.picture[0] != 0;
        po.bot = args_.bot || playBench_;
        po.autoplay = args_.autoplay;
        po.uiScale = args_.uiScale;
        po.recklessAfter = args_.recklessAfter;
        std::snprintf(po.mode, sizeof po.mode, "%s", args_.mode);  // M8
        po.versus = args_.versus;
        po.noHelp = args_.noHelp;
        std::snprintf(po.coopMode, sizeof po.coopMode, "%s", args_.coopMode);
        po.fixedStep = pictureRun;
        po.seed = args_.seed;
        po.fastForwardS = args_.fastForward;
        po.noHits = args_.noHits;
        po.loadoutMax = args_.loadoutMax;
        po.vivid = args_.vivid;
        std::memcpy(po.fight, args_.fight, sizeof po.fight);
        po.fightPhase = args_.fightPhase;
        po.fightHold = args_.fightHold;
        po.jumpTrack = args_.jumpTrack;
        po.jumpCycle = args_.jumpCycle;
        po.holdDrop = args_.holdDrop;
        std::snprintf(po.picture, sizeof po.picture, "%s", args_.picture);
        // M4 stage A: co-op from the command line.
        po.net = args_.net;
        std::snprintf(po.joinIp, sizeof po.joinIp, "%s", args_.joinIp);
        std::snprintf(po.bindIp, sizeof po.bindIp, "%s", args_.bindIp);
        po.port = static_cast<u16>(args_.port);
        po.players = args_.players;
        po.loopbackBots = args_.loopbackBots;
        po.netViewSeat = args_.netViewSeat;
        // M4 stage B: the co-op screens from the command line.
        po.coopAuto = args_.coop;
        std::snprintf(po.coopTarget, sizeof po.coopTarget, "%s", args_.coopTarget);
        po.coopStart = args_.coopStart;
        po.coopAfter = args_.coopAfter;
        std::snprintf(po.coopName, sizeof po.coopName, "%s", args_.coopName);
        po.coopPermissionScreen = args_.coopPermission;
        po.coopDemoRooms = args_.coopDemoRooms;
        po.contentSalt = args_.contentSalt;
        std::snprintf(po.coopShot, sizeof po.coopShot, "%s", args_.coopShot);
        po.coopDownAt = args_.coopDownAt;
        po.coopPauseAt = args_.coopPauseAt;
        po.coopQuitAt = args_.coopQuitAt;
        po.coopBackLobby = args_.coopBackLobby;
        po.flowTest = args_.flowTest;
        if (args_.netsim[0] && !net::parseNetSim(args_.netsim, po.netsim)) {
            RF_ERR("bad --netsim '%s'", args_.netsim);
            return false;
        }
#if defined(__ANDROID__)
        // Touch controls in physical sizes (GAME_DESIGN 2): the display scale is Android's density, 1 dp =
        // 1/160 inch.
        const float density = SDL_GetWindowDisplayScale(window_);
        if (density > 0.0f) po.pxPerMm = density * 160.0f / 25.4f;
#elif RF_IOS
        // iOS: the display scale is pixels a point, and a point is about 1/163 inch on an iPhone (1/132 on an iPad; the controls
        // come out a little smaller there).
        const float density = SDL_GetWindowDisplayScale(window_);
        if (density > 0.0f) po.pxPerMm = density * 163.0f / 25.4f;
#elif RF_WEB
        // docs/WEB.md: on a phone's browser the display scale is canvas pixels a CSS pixel, and a CSS pixel there is about 1/160
        // inch (an iPhone's point is 1/163); a computer's browser keeps the desktop's layout.
        const float density = SDL_GetWindowDisplayScale(window_);
        if (density > 0.0f && web::touchFirst()) po.pxPerMm = density * 160.0f / 25.4f;
#endif
        if (!play_.init(po, look_, palettes_, *palette_, glyphs_, font_, tier_, &band_)) return false;
        play_.setReduceFlashing(args_.reduceFlashing);
        play_.setMute(args_.mute);
        play_.setStrip(args_.strip);
        play_.setPaletteFollowsTrack(!args_.paletteSet);
        stage_.setReduceFlashing(args_.reduceFlashing);  // the flag's one home (key R, overlay)
        content_ = Content::Play;
        if (!playBench_ && !playPicture_) {
            // Gamepads (GAME_DESIGN 2) for interactive play only; benchmarks keep the subsystem off.
            if (!SDL_InitSubSystem(SDL_INIT_GAMEPAD)) RF_WARN("gamepad: %s", SDL_GetError());
        }
    }
    const bool benchScenario = std::strcmp(args_.scenario, "bench_idle") == 0 || benchMid || benchEndgame || playBench_;
    if (benchScenario) {
        // The run starts once the tier is known (after the first-launch probe, if one runs).
        if (tierProbe_.active) {
            benchPending_ = true;
        } else if (!bench_.begin(args_.scenario, args_.warmupSeconds, args_.seconds, startNs_)) {
            return false;
        }
        // Room for every frame of the run at up to 240 Hz (allocated now, before measuring).
        const u32 cap = static_cast<u32>((args_.seconds + 5.0f) * 240.0f) + 1024;
        if (!probe_.init(cap)) return false;
        Series* all[] = {&inView_, &bulletsInView_, &glyphCount_, &sparksLive_, &capsuleCount_, &crowdGain_, &swarmGain_, &load_};
        for (Series* s : all) {
            s->v = static_cast<float*>(std::malloc(sizeof(float) * cap));
            s->cap = s->v ? cap : 0;
        }
        for (Series& s : gpu_) {
            s.v = static_cast<float*>(std::malloc(sizeof(float) * cap));
            s.cap = s.v ? cap : 0;
        }
        renderer_.pacer().enableStats(true);  // Swappy's display-side histograms (Swappy only)
    } else if (std::strcmp(args_.scenario, "lifecycle_test") == 0) {
        RF_LOG("lifecycle_test: %u cycles of surface release/restore and swapchain rebuilds", args_.cycles);
    } else if (args_.scenario[0] && content_ != Content::Sheet && content_ != Content::Audio && content_ != Content::Play &&
               std::strcmp(args_.scenario, "touch_test") != 0) {  // M2 audio: Audio; M3: Play, touch_test (M0's scene)
        RF_ERR("unknown scenario '%s' (known: play, bench_play, bench_stress, bench_idle, bench_mid, bench_endgame, "
               "glyph_sheet, lifecycle_test, touch_test, audio_test, sync)",
               args_.scenario);
        return false;
    }
    if (benchScenario && content_ == Content::Play) {
        // M3: the simulation's numbers over the window, per tick and per frame.
        const u32 cap = static_cast<u32>((args_.seconds + 5.0f) * 240.0f) + 1024;
        Series* sims[] = {&simTickMs_, &simEnemies_, &simBullets_, &simShards_};
        for (Series* s : sims) {
            const u32 c = s == &simTickMs_ ? cap * 4 : cap;
            s->v = static_cast<float*>(std::malloc(sizeof(float) * c));
            s->cap = s->v ? c : 0;
        }
    }
    // Governor v1: on for interactive stages; benchmarks keep the tier fixed (TECH_SPEC 5.4).
    // (docs/WEB.md: not in a browser unless asked, ?governor=1: there the audio is rendered between the frames on the one thread, so
    // frames run late whatever the GPU, and with no GPU timers it could never step back up; the tier stays the default or SETTINGS')
    governorOn_ = (content_ == Content::Stage || content_ == Content::Play) &&
                  (args_.governor == 1 || (args_.governor < 0 && !benchScenario && !pictureRun && !RF_WEB));
    governor_.reset(tier_.tier, static_cast<float>(renderer_.pacer().targetIntervalNs() * 1e-6));
    if (tierProbe_.active) {
        // First launch on this GPU: measure the endgame stage tier by tier (TECH_SPEC 5.4).
        if (!probeStage_.init(StageKind::Endgame, look_, palettes_, *palette_, glyphs_, tierSettings(Tier::Ultra))) return false;
        // Two seconds of the stage first, so bullets, Shards and pools in flight are at their steady load.
        for (u32 k = 0; k < 120; ++k) probeStage_.advance(1.0f / 60.0f);
        if (!renderer_.gpuTimersAvailable()) {
            RF_WARN("tier: no GPU timers to measure with; using medium");
            finishTierProbe(Tier::Medium);
        } else {
            tierProbe_.budgetMs = 0.72f * static_cast<float>(renderer_.pacer().refreshPeriodNs() * 1e-6);
            tierProbe_.startNs = nowNs();
            RF_LOG("tier: first launch on this GPU, measuring (budget %.2f ms of GPU work at the top clock)",
                   tierProbe_.budgetMs);
            setProbeCandidate(static_cast<u32>(Tier::Ultra));
            if (content_ == Content::Play && play_.flows() && !benchPending_) {
                // 2026-11-16 (the owner, on a first launch: "tons of garbage on screen like its in the middle of a mid game fight
                // before the game loads"): the probe's endgame stage ran behind the notice and the title. In the game with its screens
                // it runs here instead, covered by the loading screen (its line full), and the first screen comes after it.
                const u64 probeFrom = nowNs();
                while (tierProbe_.active && !quit_) probeLoadingFrame();
                probeLastNs_ = 0;
                RF_LOG("tier: the probe ran behind the loading screen for %.1f s", nsToSec(nowNs() - probeFrom));
            }
        }
    }
    RF_LOG("tier %s (%s), %u cuts (bloom %u levels, afterglow %s, distortion %s, aberration %s, sparks x%.2f, glass %s, "
           "%u kill pools), governor %s",
           tierProbe_.active ? "to be measured" : tier_.name, tierSource_, tier_.cuts, tier_.render.bloomLevels, tier_.render.afterglowShift == 0 ? "off" : "on",
           tier_.render.distortionShift == 0 ? "off" : (tier_.render.distortionShift == 3 ? "1/8" : "1/4"),
           tier_.render.aberration ? "on" : "off", tier_.particleDensity, tier_.glass ? "on" : "off", tier_.killPools,
           governorOn_ ? "on" : "off");
    if (args_.screenshot[0] && args_.frames == 0 && !playPicture_ && !args_.netCaptureBar && !args_.coopShot[0]) args_.frames = 120;
    overlayOn_ = args_.overlay;
    // M3: interactive play starts without the overlay (it would cover the score); F1 shows it.
    if (content_ == Content::Play && !playBench_ && !playPicture_) overlayOn_ = false;
    // M4: the network page (F2 switches pages; --net-overlay opens on it).
    if (args_.netOverlay && content_ == Content::Play && play_.coop()) {
        overlayOn_ = true;
        overlayPage_ = 1;
    }
    refreshOverlay(startNs_);
    return true;
}

void App::shutdown() {
    audio_.close();
    renderer_.shutdown();
    if (window_) SDL_DestroyWindow(window_);
    window_ = nullptr;
    SDL_RemoveEventWatch(eventWatch, this);
    SDL_Quit();
}

bool SDLCALL App::eventWatch(void* user, SDL_Event* event) {
    auto* app = static_cast<App*>(user);
    switch (event->type) {
        case SDL_EVENT_WILL_ENTER_BACKGROUND: app->enterBackground(); break;
        case SDL_EVENT_DID_ENTER_FOREGROUND: app->enterForeground(); break;
        default: break;
    }
    return true;
}

void App::enterBackground() {
    if (backgrounded_) return;
    backgrounded_ = true;
    ++backgrounds_;
    logTagged("RFLIFE", "background %u", backgrounds_);
    if (bench_.active()) {
        // A paused run is not a measurement: report it now (the pump blocks until resume) and quit then.
        bench_.abort("backgrounded");
        logTagged("RFBENCH", "{\"scenario\":\"%s\",\"aborted\":\"%s\"}", bench_.scenario(), bench_.abortReason());
        quit_ = true;
    }
    if (content_ == Content::Play) play_.appBackground();  // pause-on-leave: a co-op room pauses for this player (main thread, before the pump blocks)
    audio_.close();
    renderer_.releaseSurface();  // the UI thread's surfaceDestroyed() waits for this
}

void App::enterForeground() {
    if (!backgrounded_) return;
    backgrounded_ = false;
    ++foregrounds_;
    discontinuity_ = true;
    awaitingResumePresent_ = true;
    logTagged("RFLIFE", "foreground %u", foregrounds_);
    applyAffinity();  // Android resets thread affinities when the app changes cpuset
    if (!openAudio()) RF_WARN("audio: reopen after foreground failed");  // M2 audio: the band or the tone
    if (content_ == Content::Play) play_.appForeground();  // pause-on-leave: back in the room (its clock or its band first)
    refreshDisplay();  // the swapchain itself is rebuilt by the next beginFrame()
}

void App::handleEvent(const SDL_Event& e) {
    // M2 audio begin
    if (content_ == Content::Audio && (e.type == SDL_EVENT_KEY_DOWN || e.type == SDL_EVENT_KEY_UP) && !e.key.repeat &&
        audioScene_.key(static_cast<int>(e.key.key), e.type == SDL_EVENT_KEY_DOWN))
        return;
    // M2 audio end
    // M3 begin: the game's keyboard, mouse and gamepads (touch goes through touchDown/Move/Up).
    if (content_ == Content::Play) {
        switch (e.type) {
            case SDL_EVENT_KEY_DOWN:
            case SDL_EVENT_KEY_UP:
                if (!e.key.repeat && play_.key(static_cast<int>(e.key.key), e.type == SDL_EVENT_KEY_DOWN)) return;
                break;
            case SDL_EVENT_MOUSE_BUTTON_DOWN:
            case SDL_EVENT_MOUSE_BUTTON_UP:
                if (e.button.which == SDL_TOUCH_MOUSEID) return;
                play_.mouseButton(e.button.button, e.type == SDL_EVENT_MOUSE_BUTTON_DOWN, windowToLogical(e.button.x, e.button.y));
                return;
            case SDL_EVENT_MOUSE_MOTION:
                if (e.motion.which != SDL_TOUCH_MOUSEID) play_.mouseMove(windowToLogical(e.motion.x, e.motion.y));
                return;
            case SDL_EVENT_TEXT_INPUT: play_.textInput(e.text.text); return;
            case SDL_EVENT_GAMEPAD_ADDED: openGamepad(e.gdevice.which); return;
            case SDL_EVENT_GAMEPAD_REMOVED:
                if (SDL_Gamepad* pad = SDL_GetGamepadFromID(e.gdevice.which)) SDL_CloseGamepad(pad);
                play_.padRemoved();
                return;
            case SDL_EVENT_GAMEPAD_AXIS_MOTION:
                play_.padAxis(e.gaxis.axis, static_cast<float>(e.gaxis.value) / 32767.0f);
                return;
            case SDL_EVENT_GAMEPAD_BUTTON_DOWN:
            case SDL_EVENT_GAMEPAD_BUTTON_UP:
                play_.padButton(e.gbutton.button, e.type == SDL_EVENT_GAMEPAD_BUTTON_DOWN);
                return;
            default: break;
        }
    }
    // M3 end
    switch (e.type) {
        case SDL_EVENT_QUIT:
        case SDL_EVENT_TERMINATING:
            quit_ = true;
            break;
        case SDL_EVENT_KEY_DOWN:
            if (e.key.repeat) break;
            if (e.key.key == SDLK_ESCAPE || e.key.key == SDLK_AC_BACK) {
                quit_ = !RF_WEB;  // (docs/WEB.md: a page is closed by its tab, not by a key)
            } else if (e.key.key == SDLK_F1) {
                overlayOn_ = !overlayOn_;
                if (overlayOn_) refreshOverlay(nowNs());
            } else if (e.key.key == SDLK_F2) {  // M4: the overlay's pages (the network's in co-op)
                overlayPage_ = content_ == Content::Play && play_.coop() ? (overlayPage_ + 1) % 2 : 0;
                overlayOn_ = true;
                refreshOverlay(nowNs());
            } else if (e.key.key == SDLK_F12) {
                screenshotRequested_ = true;
            } else if (e.key.key == SDLK_T) {
                tone_.setHold(!tone_.holding());
            } else if (e.key.key == SDLK_L) {
                nextLook();
            } else if (e.key.key == SDLK_P) {
                nextPalette();
            } else if (e.key.key == SDLK_R) {
                stage_.setReduceFlashing(!stage_.reduceFlashing());
                audioScene_.setReduceFlashing(stage_.reduceFlashing());  // M2 audio: the sync screen's ring
                play_.setReduceFlashing(stage_.reduceFlashing());        // M3
                RF_LOG("reduce flashing: %s", stage_.reduceFlashing() ? "on" : "off");
                if (overlayOn_) refreshOverlay(nowNs());
            } else if (e.key.key == SDLK_K && !bench_.active()) {
                applyTier(static_cast<Tier>((static_cast<u32>(tier_.tier) + 1) % 4u));
            }
            break;
        case SDL_EVENT_WINDOW_PIXEL_SIZE_CHANGED: {
            const VkExtent2D l = renderer_.swapchain().logical;
            if (static_cast<u32>(e.window.data1) != l.width || static_cast<u32>(e.window.data2) != l.height)
                renderer_.requestRebuild();
            updateSafeArea();
            break;
        }
        case SDL_EVENT_DISPLAY_ORIENTATION:  // a 180-degree turn keeps the size but changes the transform
            renderer_.requestRebuild();
            updateSafeArea();
            break;
        case SDL_EVENT_WINDOW_SAFE_AREA_CHANGED:
            updateSafeArea();
            break;
        case SDL_EVENT_WINDOW_DISPLAY_CHANGED:
        case SDL_EVENT_DISPLAY_CURRENT_MODE_CHANGED:
            refreshDisplay();
            break;
        case SDL_EVENT_WINDOW_FOCUS_LOST:
            logTagged("RFLIFE", "focus lost%s", bench_.active() ? " during the benchmark: run marked invalid" : "");
            bench_.noteInterruption();
            break;
        case SDL_EVENT_WINDOW_FOCUS_GAINED:
            logTagged("RFLIFE", "focus gained");
            break;
        case SDL_EVENT_WINDOW_MINIMIZED:
            minimized_ = true;
            break;
        case SDL_EVENT_WINDOW_RESTORED:
        case SDL_EVENT_WINDOW_SHOWN:
            minimized_ = false;
            if (RF_WEB && e.type == SDL_EVENT_WINDOW_SHOWN) enterForeground();  // docs/WEB.md: the page visible again
            break;
        case SDL_EVENT_WINDOW_HIDDEN:
            if (RF_WEB) enterBackground();  // docs/WEB.md: another tab or app: the run pauses and the band stops, as on a phone
            break;
        case SDL_EVENT_FINGER_DOWN:
            touchDown(e.tfinger.fingerID, normalizedToLogical(e.tfinger.x, e.tfinger.y));
            break;
        case SDL_EVENT_FINGER_MOTION:
            touchMove(e.tfinger.fingerID, normalizedToLogical(e.tfinger.x, e.tfinger.y));
            break;
        case SDL_EVENT_FINGER_UP:
        case SDL_EVENT_FINGER_CANCELED:
            touchUp(e.tfinger.fingerID);
            break;
        case SDL_EVENT_MOUSE_BUTTON_DOWN:
            if (e.button.which != SDL_TOUCH_MOUSEID && e.button.button == SDL_BUTTON_LEFT)
                touchDown(kMouseId, windowToLogical(e.button.x, e.button.y));
            break;
        case SDL_EVENT_MOUSE_MOTION:
            if (e.motion.which != SDL_TOUCH_MOUSEID && (e.motion.state & SDL_BUTTON_LMASK))
                touchMove(kMouseId, windowToLogical(e.motion.x, e.motion.y));
            break;
        case SDL_EVENT_MOUSE_BUTTON_UP:
            if (e.button.which != SDL_TOUCH_MOUSEID && e.button.button == SDL_BUTTON_LEFT) touchUp(kMouseId);
            break;
        default:
            break;
    }
}

Vec2 App::normalizedToLogical(float nx, float ny) const {
    const VkExtent2D l = renderer_.swapchain().logical;
    return {nx * static_cast<float>(l.width), ny * static_cast<float>(l.height)};
}

Vec2 App::windowToLogical(float wx, float wy) const {
    int ww = 0, wh = 0;
    SDL_GetWindowSize(window_, &ww, &wh);
    if (ww <= 0 || wh <= 0) return {wx, wy};
    return normalizedToLogical(wx / static_cast<float>(ww), wy / static_cast<float>(wh));
}

u32 App::activeTouches() const {
    u32 n = 0;
    for (const TouchPoint& t : touches_) n += t.active ? 1u : 0u;
    return n;
}

void App::openGamepad(u32 id) {
    if (SDL_Gamepad* pad = SDL_OpenGamepad(static_cast<SDL_JoystickID>(id))) {
        RF_LOG("gamepad: %s", SDL_GetGamepadName(pad) ? SDL_GetGamepadName(pad) : "(unnamed)");
    } else {
        RF_WARN("gamepad %u: %s", id, SDL_GetError());
    }
}

void App::touchDown(u64 id, Vec2 pos) {
    if (content_ == Content::Play) {  // M3: the sticks and buttons; no gestures, no tone
        play_.touchDown(id, pos);
        return;
    }
    if (content_ == Content::Audio) audioScene_.touchDown(id, pos);  // M2 audio
    for (TouchPoint& t : touches_) {
        if (t.active) continue;
        t = {id, pos, true};
        break;
    }
    // Pitch follows x: A4 at the left edge to A6 at the right.
    const float w = static_cast<float>(renderer_.swapchain().logical.width);
    const float k = w > 0.0f ? clampf(pos.x / w, 0.0f, 1.0f) : 0.5f;
    tone_.trigger(440.0f * std::exp2(2.0f * k));
    pulseNs_ = nowNs();
    pulseAt_ = pos;
    // Gestures, decided when the last finger lifts: two fingers = next look, three = overlay, four = next
    // palette.
    const u32 n = activeTouches();
    if (n >= 2) twoFingerLatch_ = true;
    if (n >= 3) threeFingerLatch_ = true;
    if (n >= 4) fourFingerLatch_ = true;
}

void App::touchMove(u64 id, Vec2 pos) {
    if (content_ == Content::Play) {  // M3
        play_.touchMove(id, pos);
        return;
    }
    if (content_ == Content::Audio) audioScene_.touchMove(id, pos);  // M2 audio
    for (TouchPoint& t : touches_)
        if (t.active && t.id == id) t.pos = pos;
}

void App::touchUp(u64 id) {
    if (content_ == Content::Play) {  // M3
        play_.touchUp(id);
        return;
    }
    if (content_ == Content::Audio) audioScene_.touchUp(id);  // M2 audio
    for (TouchPoint& t : touches_)
        if (t.active && t.id == id) t.active = false;
    if (activeTouches() == 0) {
        if (fourFingerLatch_) {
            nextPalette();
        } else if (threeFingerLatch_) {
            overlayOn_ = !overlayOn_;
            if (overlayOn_) refreshOverlay(nowNs());
        } else if (twoFingerLatch_) {
            nextLook();
        }
        twoFingerLatch_ = threeFingerLatch_ = fourFingerLatch_ = false;
    }
}

void App::applyAffinity() {
    if (!args_.fastCores) {
        std::snprintf(affinity_, sizeof affinity_, "os");
        return;
    }
    char cpus[sizeof affinity_];
    if (pinToFastCores(cpus, sizeof cpus)) {
        std::snprintf(affinity_, sizeof affinity_, "%s", cpus);
        RF_LOG("cpu: main thread pinned to the fast cores %s", affinity_);
    } else {
        std::snprintf(affinity_, sizeof affinity_, "os");
        RF_LOG("cpu: no faster cores to pin to; the scheduler places the main thread");
    }
}

void App::refreshDisplay() {
    const SDL_DisplayID display = SDL_GetDisplayForWindow(window_);
    if (const SDL_DisplayMode* mode = SDL_GetCurrentDisplayMode(display)) {
        displayHz_ = mode->refresh_rate;
        displayW_ = mode->w;
        displayH_ = mode->h;
    }
#if defined(__ANDROID__)
    const float hz = android::displayRefreshHz();  // the panel's current mode, more current than SDL's copy
    if (hz > 1.0f) displayHz_ = hz;
#endif
    renderer_.pacer().setDisplayRefreshHz(displayHz_);
    RF_LOG("display: %dx%d @ %.2f Hz", displayW_, displayH_, displayHz_);
}

void App::updateSafeArea() {
    SDL_Rect safe{};
    int ww = 0, wh = 0, pw = 0, ph = 0;
    if (!window_ || !SDL_GetWindowSafeArea(window_, &safe)) return;
    SDL_GetWindowSize(window_, &ww, &wh);
    SDL_GetWindowSizeInPixels(window_, &pw, &ph);
    if (ww <= 0 || wh <= 0) return;
    const float sx = static_cast<float>(pw) / static_cast<float>(ww);
    const float sy = static_cast<float>(ph) / static_cast<float>(wh);
    insetMin_ = {safe.x * sx, safe.y * sy};
    insetMax_ = {(ww - safe.x - safe.w) * sx, (wh - safe.y - safe.h) * sy};
}

double App::processAgeMs() {
#if defined(__linux__)
    // /proc/self/stat field 22: the process's start in clock ticks since boot.
    FILE* f = std::fopen("/proc/self/stat", "r");
    if (!f) return -1.0;
    char buf[1024];
    const size_t n = std::fread(buf, 1, sizeof buf - 1, f);
    std::fclose(f);
    buf[n] = 0;
    const char* p = std::strrchr(buf, ')');
    if (!p) return -1.0;
    unsigned long long start = 0;
    int field = 2;
    for (const char* c = p + 1; *c && field < 22; ++c)
        if (*c == ' ') {
            ++field;
            if (field == 22) start = std::strtoull(c + 1, nullptr, 10);
        }
    timespec ts{};
    clock_gettime(CLOCK_BOOTTIME, &ts);
    const double nowS = static_cast<double>(ts.tv_sec) + static_cast<double>(ts.tv_nsec) * 1e-9;
    return (nowS - static_cast<double>(start) / static_cast<double>(sysconf(_SC_CLK_TCK))) * 1000.0;
#else
    return nsToMs(nowNs() - startNs_);
#endif
}

void App::frame(u64 loopStartNs) {
    audio_.update();
    audioDoneNs_ = nowNs();
    FrameDraw draw;
    if (!renderer_.beginFrame(draw)) {
        if (renderer_.fatal() && !quit_) {
            // (audit 2026-11-15) The GPU device is lost or a submit failed: the app closes (the high scores and settings are
            // already saved as they change) rather than hang on a frozen screen; launched again, it starts afresh.
            RF_ERR("renderer: the GPU cannot draw any more (device lost or a failed submit): closing");
            quit_ = true;
        }
        discontinuity_ = true;
        SDL_Delay(2);
        return;
    }
    const VkExtent2D logical = renderer_.swapchain().logical;
    const float w = static_cast<float>(logical.width);
    const float h = static_cast<float>(logical.height);
    const float s = h / 1080.0f;  // reference pixels
    const u64 now = nowNs();
    const float t = static_cast<float>(nsToSec(now - startNs_));
    // Scenes advance by real time, or by exactly 1/60 s per frame when pictures are taken
    // (design/scenes.md: repeatable stills and strips).
    float dt = lastFrameNs_ ? static_cast<float>(nsToSec(now - lastFrameNs_)) : 1.0f / 60.0f;
    if (dt > 0.1f) dt = 0.1f;
    if (args_.fixedStep || args_.screenshot[0]) dt = 1.0f / 60.0f;
    lastFrameNs_ = now;

    FrameParams params;
    params.look = variant_;
    params.bloom = args_.bloom;
    params.vignette = !args_.still;
    params.frameIndex = static_cast<u32>(frames_);
    params.gpuBurn = args_.gpuBurn;
    // M2 audio begin
    // Heard time at the moment this frame reaches the panel (about two refresh periods from now).
    band_.update(static_cast<i64>(2 * renderer_.pacer().refreshPeriodNs()));
    if (content_ == Content::Audio && !tierProbe_.active) {
        audioScene_.render(draw, params, background_, w, h, insetMin_, insetMax_);
        renderer_.setBackground(background_);
        if (audioScene_.quitRequested()) {
            if (syncFromPlay_) {
                // M3 stage B: SYNC was opened from the game's settings; DONE returns there.
                syncFromPlay_ = false;
                audioScene_.clearQuit();
                content_ = Content::Play;
                play_.returnFromSync();
            } else {
                quit_ = true;
            }
        }
    }
    // M2 audio end
    if (tierProbe_.active) {
        // First-launch tier probe: the endgame stage under a saturating GPU load (the GPU at its top clock).
        // Its frames are slow, so the stage takes as many 1/60 s steps as real time passed (the load builds
        // up over its first seconds: sparks, bullets and Shards in flight).
        const float probeDt = probeLastNs_ ? static_cast<float>(nsToSec(now - probeLastNs_)) : 1.0f / 60.0f;
        probeLastNs_ = now;
        const u32 steps = static_cast<u32>(clampf(probeDt * 60.0f + 0.5f, 1.0f, 30.0f));
        for (u32 k = 0; k < steps; ++k) probeStage_.advance(1.0f / 60.0f);
        probeStage_.render(draw, params, background_, w, h);
        renderer_.setBackground(background_);
        params.gpuBurn = 20;  // keeps the GPU saturated, so its governor holds the top clock
        if (content_ == Content::Play && play_.flows()) {
            // M3 stage B: the probe runs behind the title (its stage at a third of its light); the title's
            // controls are live, and PLAY ends the probe early on a safe tier.
            play_.setLayout(w, h, insetMin_, insetMax_);
            play_.frame(dt);
            play_.renderProbeTitle(draw, params, *variant_, w, h, insetMin_, insetMax_);
            if (!firstPlayFrameLogged_) {
                firstPlayFrameLogged_ = true;
                RF_LOG("play: first frame %.0f ms after the process started (%.0f ms after init began; the tier probe runs behind it)", processAgeMs(),
                       nsToMs(nowNs() - startNs_));
            }
            params.exposurePump *= 0.33f;
            if (play_.runStarted() && tierProbe_.active) {
                const u32 c = tierProbe_.candidate;
                RF_LOG("tier probe: a run started; stopping at %s", tierName(static_cast<Tier>(c > 0 ? c - 1 : 0)));
                finishTierProbe(static_cast<Tier>(c > 0 ? c - 1 : 0));
            }
        } else {
            TextStyle label;
            label.capHeight = 30.0f * s;
            label.color = kTitle;
            font_.draw(draw.hud, {insetMin_.x + 60.0f * s, h - insetMax_.y - 80.0f * s}, label, "SETTING UP FOR THIS DEVICE");
        }
    } else if (content_ == Content::Stage) {
        stage_.advance(dt);
        stage_.render(draw, params, background_, w, h);
        // Analysis pictures: whole classes of soft light (core/args.h MuteBits).
        if (args_.mute & kMuteSparkles) draw.sparkles.clear();
        if (args_.mute & kMutePools) draw.pools.clear();
        renderer_.setBackground(background_);
        if (args_.still) {
            params.vignette = false;
            params.afterglow = false;
            params.ringCount = params.wellCount = 0;
            params.aberration = false;
        }
    } else if (content_ == Content::Play) {
        // M3: the fight (game/play.h). It advances on the band's heard clock (or the simulated one).
        play_.setLayout(w, h, insetMin_, insetMax_);
        play_.frame(dt);
        if (play_.wantsTextInput() != textInputOn_) {
            // M4 stage B: the join screen's address is typed on the system keyboard (Android's soft keyboard).
            textInputOn_ = play_.wantsTextInput();
            if (textInputOn_) {
                const SDL_PropertiesID props = SDL_CreateProperties();
                SDL_SetNumberProperty(props, SDL_PROP_TEXTINPUT_TYPE_NUMBER, SDL_TEXTINPUT_TYPE_NUMBER);
                SDL_StartTextInputWithProperties(window_, props);
                SDL_DestroyProperties(props);
            } else {
                SDL_StopTextInput(window_);
            }
        }
        play_.render(draw, params, background_, *variant_, w, h, insetMin_, insetMax_);
        if (!firstPlayFrameLogged_) {
            // M3 stage B (start-up): how long from the process's start to the first frame of the game.
            firstPlayFrameLogged_ = true;
            RF_LOG("play: first frame %.0f ms after the process started (%.0f ms after init began)", processAgeMs(), nsToMs(nowNs() - startNs_));
        }
        if (args_.mute & kMuteSparkles) draw.sparkles.clear();
        if (args_.mute & kMutePools) draw.pools.clear();
        renderer_.setBackground(background_);
        if (play_.pictureDone()) {
            quit_ = true;
            if (play_.flowFailed() && exitCode_ == 0) exitCode_ = 6;  // (M8 part 7: --flow-test found a way in or out that failed)
        }
        // M3 stage B: the settings screen's requests.
        if (play_.takeSyncRequest()) {
            audioScene_.init(AudioScene::Kind::Sync, band_, font_, palettes_, *palette_, look_);
            audioScene_.setReduceFlashing(play_.settings().reduceFlashing || args_.reduceFlashing);
            syncFromPlay_ = true;
            content_ = Content::Audio;
        }
        // TECH_SPEC 5.2 (M6): SETTINGS, LOOK, COLOUR: VIVID presents in Display-P3 where the surface offers it.
        renderer_.setWideColour(play_.wantsVivid());
        play_.setWideColourOffered(renderer_.wideColourOffered());
        const i32 tierReq = play_.takeTierRequest();
        if (tierReq >= 0 && !args_.tier[0]) {
            const Tier t = tierReq == 0 ? autoTier_ : static_cast<Tier>(tierReq - 1);
            governor_.reset(t, static_cast<float>(renderer_.pacer().targetIntervalNs() * 1e-6));  // first: no cuts carried over
            applyTier(t);
            RF_LOG("tier: %s (settings)", tier_.name);
        }
    } else if (content_ == Content::Sheet) {
        sheet_.render(draw, params, background_, w, h);
        renderer_.setBackground(background_);
    } else if (content_ == Content::M0) {
        SceneInput in;
        in.width = w;
        in.height = h;
        in.scale = s;
        in.time = t;
        in.insetMin = insetMin_;
        in.insetMax = insetMax_;
        in.touches = touches_;
        in.touchCount = kMaxTouches;
        in.intervals = &intervals_;
        in.targetMs = static_cast<float>(renderer_.pacer().targetIntervalNs() * 1e-6);
        in.pulseAge = pulseNs_ ? static_cast<float>(nsToSec(now - pulseNs_)) : 1e9f;
        in.pulseAt = pulseAt_;
        in.toneHold = tone_.holding();
        drawM0Scene(draw.scene, font_, in);
    }

    if (overlayOn_) {  // after tone mapping (the HUD batch): never bloomed
        // M4 stage B: in the game the overlay starts under the HUD's top band (the score, the phrase bar).
        const float top = content_ == Content::Play ? 0.22f * h : 30.0f * s;
        const Vec2 origin{insetMin_.x + 36.0f * s, insetMin_.y + top};
        const float y = overlay_.draw(draw.hud, font_, origin, 24.0f * s, 38.0f * s);
        char line[DevOverlay::kLineChars];
        int n = std::snprintf(line, sizeof line, "TOUCH %u", activeTouches());
        for (const TouchPoint& tp : touches_) {
            if (!tp.active || n >= static_cast<int>(sizeof line) - 16) continue;
            n += std::snprintf(line + n, sizeof line - static_cast<size_t>(n), "  %d,%d", static_cast<int>(tp.pos.x),
                               static_cast<int>(tp.pos.y));
        }
        TextStyle style;
        style.capHeight = 24.0f * s;
        style.color = kText;
        font_.draw(draw.hud, {origin.x, y}, style, line);
    }

    const u64 firstShot = args_.frames > args_.strip ? args_.frames - (args_.strip ? args_.strip - 1 : 0) : 1;
    bool capture = screenshotRequested_ || (args_.screenshot[0] && args_.frames && frames_ + 1 >= firstShot);
    if (content_ == Content::Play && playPicture_) capture = screenshotRequested_ || (args_.screenshot[0] && play_.captureNow());  // M3
    if (content_ == Content::Play && args_.netCaptureBar && play_.coop() && !netShotDone_ &&
        (args_.netCaptureRun ? play_.world().phrase().bar >= args_.netCaptureBar
                             : play_.runMusic() >= static_cast<double>(args_.netCaptureBar) * 384.0)) {
        // M4: every peer takes its picture as its run reaches the bar (the same musical moment on each).
        capture = true;
        netShotDone_ = true;
        netShotLeft_ = args_.strip > 1 ? args_.strip : 1;  // M4 net: with --strip N, N frames in a row from the bar on
        char trace[768];
        play_.latticeTrace(trace, sizeof trace);
        RF_LOG("view: %s", trace);
    } else if (content_ == Content::Play && args_.netCaptureBar && netShotLeft_ > 0) {
        capture = true;  // M4 net: the rest of the strip
    }
    if (content_ == Content::Play && args_.coopShot[0] && args_.screenshot[0] && !netShotDone_ && play_.coopShotNow()) {
        // M4 stage B: --coop-shot, the co-op moment it names (a screen, the beacon, the revive, the shared pause).
        capture = true;
        netShotDone_ = true;
    }
    renderer_.endFrame(draw, params, capture);
    lastCapsules_ = renderer_.lastCapsuleCount();
    afterPresent(loopStartNs, nowNs(), capture);
}

void App::captureName(char* out, size_t capacity, u32 stripIndex) const {
    // Strip frames: <name>_<k>.png (k = 0 for the first frame of the strip).
    char base[260];
    std::snprintf(base, sizeof base, "%s", args_.screenshot[0] ? args_.screenshot : "raveform.png");
    if (args_.strip > 1) {
        char* dot = std::strrchr(base, '.');
        char ext[16] = ".png";
        if (dot) {
            std::snprintf(ext, sizeof ext, "%s", dot);
            *dot = '\0';
        }
        char named[300];
        std::snprintf(named, sizeof named, "%s_%u%s", base, stripIndex, ext);
        resolveOutputPath(named, out, capacity);
        return;
    }
    resolveOutputPath(base, out, capacity);
}

void App::nextLook() {
    lastLook_ = (lastLook_ + 1) % (look_.variantCount ? look_.variantCount : 1);
    variant_ = &look_.variants[lastLook_];
    RF_LOG("look: %s", variant_->id);
    if (overlayOn_) refreshOverlay(nowNs());
}

void App::nextPalette() {
    const u32 i = (palettes_.indexOf(palette_) + 1) % palettes_.count;
    palette_ = &palettes_.list[i];
    stage_.setPalette(*palette_);
    sheet_.setPalette(*palette_);
    if (content_ == Content::Play) play_.setPalette(*palette_);  // M3
    RF_LOG("palette: %s", palette_->id);
    if (overlayOn_) refreshOverlay(nowNs());
}

void App::applyTier(Tier t) {
    tier_ = tierSettings(t);
    // --cuts, and below Low the governor's own (Governor::cuts, 2026-11-16).
    const u32 cuts = args_.cuts + (governorOn_ ? governor_.cuts() : 0u);
    applyCuts(tier_, cuts < kMaxCuts ? cuts : kMaxCuts);
    renderer_.setTier(tier_.render);
    if (content_ == Content::Stage) stage_.setTier(tier_);
    if (content_ == Content::Play) play_.setTier(tier_);  // M3
    RF_LOG("tier: %s, %u cuts", tier_.name, tier_.cuts);
    if (overlayOn_) refreshOverlay(nowNs());
}

void App::setProbeCandidate(u32 tierIndex) {
    TierProbe& p = tierProbe_;
    p.candidate = tierIndex;
    p.frames = 0;
    p.count = 0;
    const TierSettings ts = tierSettings(static_cast<Tier>(tierIndex));
    renderer_.setTier(ts.render);
    probeStage_.setTier(ts);
    p.fromFrame = renderer_.frameCount() + 1;  // GPU times of frames at this tier, the first one skipped
    p.candidateNs = nowNs();
}

void App::stepTierProbe() {
    TierProbe& p = tierProbe_;
    ++p.frames;
    // Let the GPU's clock climb under the load (and the sparks reach their steady count) for 0.6 s before
    // sampling.
    if (nsToSec(nowNs() - p.candidateNs) < 0.6) p.fromFrame = renderer_.frameCount() + 1;
    const GpuPassTimes& gt = renderer_.gpuTimes();
    if (gt.valid && gt.frame >= p.fromFrame && gt.frame != gpuFrameSeen_ && p.count < countOf(p.samples)) {
        gpuFrameSeen_ = gt.frame;
        p.samples[p.count++] = gt.ms[GpuPassTimes::Total];
    }
    if (p.count < 5 && p.frames < 90) return;
    float sorted[sizeof(TierProbe::samples) / sizeof(float)];
    for (u32 i = 0; i < p.count; ++i) sorted[i] = p.samples[i];
    std::sort(sorted, sorted + p.count);
    const float median = p.count ? sorted[p.count / 2] : 1e9f;
    p.ms[p.candidate] = median;
    RF_LOG("tier probe: %s, %.2f ms of GPU work at the top clock (median of %u frames)", tierName(static_cast<Tier>(p.candidate)),
           median, p.count);
    if (median <= p.budgetMs || p.candidate == 0) {
        finishTierProbe(static_cast<Tier>(p.candidate));
    } else {
        setProbeCandidate(p.candidate - 1);
    }
}

void App::finishTierProbe(Tier chosen) {
    TierProbe& p = tierProbe_;
    p.active = false;
    autoTier_ = chosen;
    const GpuContext& g = renderer_.gpu();
    if (!writeTierCache(tierCachePath_, g.props.deviceName, g.driverVersionText, chosen, p.ms, p.budgetMs))
        RF_WARN("tier: could not write %s", tierCachePath_);
    RF_LOG("tier probe: chose %s in %.1f s (GPU work at the top clock: low %.2f, medium %.2f, high %.2f, ultra %.2f ms; "
           "budget %.2f ms); cached in %s",
           tierName(chosen), p.startNs ? nsToSec(nowNs() - p.startNs) : 0.0, p.ms[0], p.ms[1], p.ms[2], p.ms[3], p.budgetMs,
           tierCachePath_);
    renderer_.resetParticles();  // the probe's sparks live on the probe's clock
    governor_.reset(chosen, static_cast<float>(renderer_.pacer().targetIntervalNs() * 1e-6));  // first: no cuts carried over
    applyTier(chosen);
    lastFrameNs_ = 0;
    if (benchPending_) {
        benchPending_ = false;
        beginBench();
    }
}

void App::beginBench() {
    if (!bench_.begin(args_.scenario, args_.warmupSeconds, args_.seconds, nowNs())) {
        RF_ERR("bench: could not start %s", args_.scenario);
        exitCode_ = 1;
        quit_ = true;
    }
}

void App::afterPresent(u64 loopStartNs, u64 presentedNs, bool captured) {
    ++frames_;
    // CPU frame time: the loop minus the time blocked in the fence wait, acquire and present.
    const FrameTimings& tm = renderer_.timings();
    const u64 loopNs = presentedNs - loopStartNs;
    const u64 blockedNs = tm.fenceWaitNs + tm.acquireNs + tm.presentNs;
    const float cpuMs = static_cast<float>(nsToMs(loopNs > blockedNs ? loopNs - blockedNs : 0));
    const u64 prevPresentNs = lastPresentNs_;
    float intervalMs = -1.0f;
    if (!discontinuity_ && lastPresentNs_) {
        intervalMs = static_cast<float>(nsToMs(presentedNs - lastPresentNs_));
        intervals_.add(intervalMs);
        cpu_.add(cpuMs);
    }
    lastPresentNs_ = presentedNs;
    discontinuity_ = false;

    if (awaitingResumePresent_ && renderer_.hasSwapchain()) {
        awaitingResumePresent_ = false;
        const Swapchain& sc = renderer_.swapchain();
        logTagged("RFLIFE", "resumed %u: presenting, swapchain %ux%u rotation %d, %s, rebuilds %u", foregrounds_,
                  sc.extent.width, sc.extent.height, sc.rotationDeg, renderer_.pacer().modeName(),
                  renderer_.rebuildCount());
    }

    if (captured) {
        char path[300];
        if (screenshotRequested_ && !args_.screenshot[0]) {
            char name[64];
            std::snprintf(name, sizeof name, "raveform_%llu.png", static_cast<unsigned long long>(frames_));
            resolveOutputPath(name, path, sizeof path);
        } else if (content_ == Content::Play && playPicture_) {
            captureName(path, sizeof path, play_.captureIndex());  // M3: the scripted strip's frame
        } else if (content_ == Content::Play && args_.netCaptureBar && netShotLeft_ > 0) {
            captureName(path, sizeof path, netShotIndex_++);  // M4 net: the bar's strip, 0 = the bar's frame
        } else {
            const u64 firstShot = args_.frames > args_.strip ? args_.frames - (args_.strip ? args_.strip - 1 : 0) : 1;
            captureName(path, sizeof path, static_cast<u32>(frames_ >= firstShot ? frames_ - firstShot : 0));
        }
        if (!renderer_.saveCapture(path) && !screenshotRequested_) exitCode_ = 5;
        screenshotRequested_ = false;
        if (args_.netCaptureBar && netShotLeft_ > 0) {
            if (--netShotLeft_ == 0) quit_ = true;  // M4: --net-capture-bar (and its strip)
        } else if (netShotDone_) {
            quit_ = true;  // M4: --coop-shot
        }
        if (content_ == Content::Play) {  // M3: what the picture holds
            const Play::Stats& ps = play_.stats();
            const ViewStats& vs = play_.viewStats();
            RF_LOG("play: picture %s: tick %llu, %u enemies (%u in view), %u enemy bullets (%u in view), %u Shards, %u shots, "
                   "%u kills, score %llu, Chain %u, load %.0f, crowd gain %.3f, zoom %.3f",
                   path, static_cast<unsigned long long>(ps.ticks), ps.enemies, vs.enemiesInView, ps.bullets, vs.bulletsInView,
                   ps.shards, ps.shots, ps.kills, static_cast<unsigned long long>(ps.score), ps.chain, vs.load, vs.crowdGain, vs.zoom);
        }
        if (content_ == Content::Stage) {  // what the picture holds (outside any measurement that counts)
            const StageStats& st = stage_.stats();
            RF_LOG("stage: song %.3f s, %u enemies in view (%u slots), %u enemy bullets in view (%u alive), %u Shards, "
                   "%u glyph instances, load %.1f, crowd gain %.3f, swarm gain %.3f, %u kills so far",
                   stage_.time(), st.enemiesInView, st.enemies, st.bulletsInView, st.bullets, st.shards, st.glyphInstances,
                   st.load, st.crowdGain, st.swarmGain, st.kills);
            stage_.logCounts();
        }
    }

    if (tierProbe_.active) stepTierProbe();
    if (bench_.active()) {
        // The bench records this interval when it was already measuring before this frame.
        const bool measuring = bench_.phase() == Bench::Phase::Measure && intervalMs >= 0.0f;
        const Bench::Event ev = bench_.onFrame(presentedNs, intervalMs, cpuMs);
        probeFrame(loopStartNs, prevPresentNs, presentedNs, intervalMs, measuring);
        if (measuring) {
            const GpuPassTimes& gt = renderer_.gpuTimes();
            if (gt.valid && gt.frame != gpuFrameSeen_) {
                gpuFrameSeen_ = gt.frame;
                for (u32 k = 0; k < GpuPassTimes::Count; ++k) gpu_[k].add(gt.ms[k]);
            }
            if (content_ == Content::Stage) {
                const StageStats& st = stage_.stats();
                inView_.add(static_cast<float>(st.enemiesInView));
                bulletsInView_.add(static_cast<float>(st.bulletsInView));
                glyphCount_.add(static_cast<float>(st.glyphInstances));
                sparksLive_.add(static_cast<float>(renderer_.liveParticles()));
                capsuleCount_.add(static_cast<float>(lastCapsules_));
                crowdGain_.add(st.crowdGain);
                swarmGain_.add(st.swarmGain);
                load_.add(st.load);
            } else if (content_ == Content::Play) {  // M3
                const Play::Stats& ps = play_.stats();
                const ViewStats& vs = play_.viewStats();
                inView_.add(static_cast<float>(vs.enemiesInView));
                bulletsInView_.add(static_cast<float>(vs.bulletsInView));
                glyphCount_.add(static_cast<float>(vs.glyphs));
                sparksLive_.add(static_cast<float>(renderer_.liveParticles()));
                capsuleCount_.add(static_cast<float>(lastCapsules_));
                crowdGain_.add(vs.crowdGain);
                swarmGain_.add(vs.swarmGain);
                load_.add(vs.load);
                for (u32 k = 0; k < ps.ticksLastFrame && k < countOf(ps.tickMs); ++k) simTickMs_.add(ps.tickMs[k]);
                simEnemies_.add(static_cast<float>(ps.enemies));
                simBullets_.add(static_cast<float>(ps.bullets));
                simShards_.add(static_cast<float>(ps.shards));
            }
        }
        FramePacer& pacer = renderer_.pacer();
        if (ev == Bench::Event::MeasureStarted) {
            if (content_ == Content::Play) play_.resetBotTimes();  // M4: the bot clients' worker, over the window
            netPoolFallbacksAtMeasure_ = net::enetPoolStats().fallbacks;
            audio_.resetPeaks();
            band_.resetMeasurements();  // M2 audio
            underrunsAtMeasure_ = audio_.stats().underruns;
            pacer.clearStats();
            probe_.begin(presentedNs, pacer.displayTimingActive());
            mainAllocsAtMeasure_ = heapAllocCountThisThread();
            pacerAllocsAtMeasure_ = pacer.pacerAllocations();
            allAllocsAtMeasure_ = heapAllocCount();
        } else if (ev == Bench::Event::Finished) {
            mainAllocsMeasured_ = heapAllocCountThisThread() - mainAllocsAtMeasure_;
            pacerAllocsMeasured_ = pacer.pacerAllocations() - pacerAllocsAtMeasure_;
            allAllocsMeasured_ = heapAllocCount() - allAllocsAtMeasure_;
            probe_.finish(static_cast<float>(pacer.targetIntervalNs() * 1e-6),
                          static_cast<float>(pacer.refreshPeriodNs() * 1e-6));
            reportBench();
            quit_ = true;
        }
    }
    if (!displayRechecked_ && presentedNs - startNs_ > 1500000000ull) {
        // The refresh-rate vote switches the panel mode asynchronously; look again during the warm-up.
        displayRechecked_ = true;
        refreshDisplay();
        const FramePacer& pacer = renderer_.pacer();
        if (pacer.votedHz() > displayHz_ + 1.0f) {
            RF_WARN("display: voted %.2f Hz but the panel runs at %.2f Hz: a system or user refresh-rate setting "
                    "overrules the vote",
                    pacer.votedHz(), displayHz_);
        }
    }
    if (governorOn_ && intervalMs >= 0.0f && !tierProbe_.active) {
        // Governor v1 (TECH_SPEC 5.4): the share of the last 120 frames that missed a refresh, and the
        // GPU work per frame.
        if ((frames_ & 15u) == 0) {
            const float limit = 1.5f * static_cast<float>(renderer_.pacer().targetIntervalNs() * 1e-6);
            const u32 n = intervals_.size() < 120 ? intervals_.size() : 120u;
            u32 late = 0;
            for (u32 i = intervals_.size() - n; i < intervals_.size(); ++i) late += intervals_.at(i) > limit ? 1u : 0u;
            governorMissed_ = n ? static_cast<float>(late) / static_cast<float>(n) : 0.0f;
        }
        const GpuPassTimes& gt = renderer_.gpuTimes();
        const Tier before = governor_.tier();
        const u32 cutsBefore = governor_.cuts();
        const bool changed = governor_.update(intervalMs * 0.001f, governorMissed_, gt.valid ? gt.ms[GpuPassTimes::Total] : 0.0f, 0);
        stage_.setDensity(governor_.density());
        play_.setDensity(governor_.density());  // M3
        if (changed && (governor_.tier() != before || governor_.cuts() != cutsBefore)) applyTier(governor_.tier());
    }
    if (std::strcmp(args_.scenario, "lifecycle_test") == 0) stepLifecycleTest();
    if (args_.frames && frames_ >= args_.frames) quit_ = true;
    // The overlay text (and its audio stream queries) is only refreshed while the overlay is shown.
    if (overlayOn_ && presentedNs - lastOverlayNs_ >= kOverlayRefreshNs) refreshOverlay(presentedNs);
}

void App::probeFrame(u64 loopStartNs, u64 prevPresentNs, u64 presentedNs, float intervalMs, bool measuring) {
    // Split the interval since the previous present into the loop's phases (they add up to it).
    const auto span = [](u64 from, u64 to) { return to > from ? to - from : u64{0}; };
    const FrameTimings& tm = renderer_.timings();
    u64 ph[FrameProbe::kPhases] = {};
    const auto at = [&ph](Phase p) -> u64& { return ph[static_cast<u32>(p)]; };
    if (intervalMs >= 0.0f) {
        at(Phase::Post) = span(prevPresentNs, loopStartNs);
        at(Phase::Events) = span(loopStartNs, eventsDoneNs_);
        at(Phase::Audio) = span(eventsDoneNs_, audioDoneNs_);
        at(Phase::Begin) = span(audioDoneNs_, tm.fenceStart) + span(tm.acquireEnd, tm.beginEnd);
        at(Phase::Fence) = span(tm.fenceStart, tm.fenceEnd);
        at(Phase::Acquire) = span(tm.fenceEnd, tm.acquireEnd);
        at(Phase::Scene) = span(tm.beginEnd, tm.recordStart);
        at(Phase::Record) = span(tm.recordStart, tm.recordEnd);
        at(Phase::Submit) = span(tm.recordEnd, tm.submitEnd);
        at(Phase::Present) = span(tm.submitEnd, presentedNs);
    }
    FramePacer& pacer = renderer_.pacer();
    const float targetMs = static_cast<float>(pacer.targetIntervalNs() * 1e-6);
    const float refreshMs = static_cast<float>(pacer.refreshPeriodNs() * 1e-6);
    probe_.onFrame(presentedNs, intervalMs, ph, cpuAtLoopStart_, targetMs, pacer.lastPresentId(), measuring);
    DisplayTiming timings[16];
    const u32 n = pacer.pollDisplayTimings(timings, countOf(timings));
    for (u32 i = 0; i < n; ++i) probe_.onDisplayTiming(timings[i], refreshMs);
}

void App::refreshOverlay(u64 nowNs) {
    lastOverlayNs_ = nowNs;
    const Summary iv = intervals_.summarize();
    const Summary cpu = cpu_.summarize();
    const AudioStats a = audio_.stats();
    const Swapchain& sc = renderer_.swapchain();
    const GpuContext& g = renderer_.gpu();
    const FramePacer& p = renderer_.pacer();
    const float target = static_cast<float>(p.targetIntervalNs() * 1e-6);

    overlay_.clear();
    if (overlayPage_ == 1 && content_ == Content::Play && play_.coop()) {
        // M4: the network page (RTT, loss, bandwidth, corrections, position error, clock and song offsets).
        overlay_.addLine(kTitle, "RAVEFORM M4 NETWORK  %s BUILD  FRAME %llu  (F2: BACK)", RF_BUILD_NAME, static_cast<unsigned long long>(frames_));
        char lines[12][96];
        const u32 n = play_.netOverlayLines(lines, 12);
        for (u32 k = 0; k < n; ++k) overlay_.addLine(kText, "%s", lines[k]);
        overlay_.addLine(kText, "INTERVAL P50 %.2f  P95 %.2f  MAX %.2f MS  SIM TICK %.2f MS", iv.p50, iv.p95, iv.max,
                         play_.stats().ticksLastFrame ? play_.stats().tickMs[0] : 0.0f);
        return;
    }
    overlay_.addLine(kTitle, "RAVEFORM M3  %s BUILD  FRAME %llu", RF_BUILD_NAME, static_cast<unsigned long long>(frames_));
    {
        const GpuPassTimes& gt = renderer_.gpuTimes();
        // The stroke font has capitals only.
        const auto upper = [](char* out, size_t cap, const char* in) {
            size_t i = 0;
            for (; in[i] && i + 1 < cap; ++i) out[i] = (in[i] >= 'a' && in[i] <= 'z') ? static_cast<char>(in[i] - 32) : in[i];
            out[i] = '\0';
        };
        char tierU[16], lookU[16], paletteU[16];
        upper(tierU, sizeof tierU, tier_.name);
        upper(lookU, sizeof lookU, variant_->id);
        upper(paletteU, sizeof paletteU, palette_->id);
        overlay_.addLine(kText, "TIER %s%s  LOOK %s%s  PALETTE %s", tierU, governorOn_ ? " (GOVERNOR)" : "", lookU,
                         stage_.reduceFlashing() ? " (REDUCED FLASHING)" : "", paletteU);
        if (gt.valid) {
            overlay_.addLine(kText, "GPU %.2f MS  SCENE %.2f  POOLS %.2f  AFTERGLOW %.2f  DIST %.2f  BLOOM %.2f  COMP %.2f",
                             gt.ms[GpuPassTimes::Total], gt.ms[GpuPassTimes::Scene], gt.ms[GpuPassTimes::Pools],
                             gt.ms[GpuPassTimes::Afterglow], gt.ms[GpuPassTimes::Distortion], gt.ms[GpuPassTimes::Bloom],
                             gt.ms[GpuPassTimes::Composite]);
        }
        if (content_ == Content::Stage) {
            const StageStats& st = stage_.stats();
            overlay_.addLine(kText, "ENEMIES %u IN VIEW  BULLETS %u  GLYPHS %u  SPARKS %u  SHARDS %u", st.enemiesInView,
                             st.bulletsInView, st.glyphInstances, renderer_.liveParticles(), st.shards);
            overlay_.addLine(kText, "LIGHT BUDGET: LOAD %.0f  CROWD %.2f  SWARM %.2f", st.load, st.crowdGain, st.swarmGain);
        } else if (content_ == Content::Play) {  // M3
            const Play::Stats& ps = play_.stats();
            const ViewStats& vs = play_.viewStats();
            overlay_.addLine(kText, "SIM TICK %.2f MS  ENEMIES %u (%u IN VIEW)  BULLETS %u (%u)  SHARDS %u  SHOTS %u",
                             ps.ticksLastFrame ? ps.tickMs[0] : 0.0f, ps.enemies, vs.enemiesInView, ps.bullets, vs.bulletsInView,
                             ps.shards, ps.shots);
            overlay_.addLine(kText, "KILLS %u  DEATHS %u  CHAIN %u  LOAD %.0f  CROWD %.2f  ZOOM %.2f", ps.kills, ps.deaths, ps.chain,
                             vs.load, vs.crowdGain, vs.zoom);
        }
    }
    // Contract (PLAN 5, changed to P95 on 2026-11-10): warn when the P95 interval is a missed vsync,
    // i.e. more than 5% of the recent frames missed. These are present-call timestamps, which jitter by
    // a millisecond or two around the refresh period, so they are graded in refresh periods.
    overlay_.addLine(iv.p95 > target * 1.5f ? kWarn : kText, "INTERVAL P50 %.2f  P95 %.2f  P99 %.2f  MAX %.2f MS",
                     iv.p50, iv.p95, iv.p99, iv.max);
    overlay_.addLine(kText, "CPU FRAME P50 %.2f  P99 %.2f MS  CAPSULES %u", cpu.p50, cpu.p99, lastCapsules_);
    overlay_.addLine(kText, "SURFACE %uX%u  IMAGE %uX%u  ROTATION %d", sc.logical.width, sc.logical.height,
                     sc.extent.width, sc.extent.height, sc.rotationDeg);
    overlay_.addLine(kText, "DISPLAY %.1f HZ  PACING %s %.2f MS  %u IMAGES", displayHz_, p.modeName(), target,
                     sc.imageCount);
    overlay_.addLine(kText, "GPU %s  VULKAN %s", g.props.deviceName, g.apiVersionText);
    if (a.open) {
        char underruns[16];
        if (a.underruns >= 0) {
            std::snprintf(underruns, sizeof underruns, "%d", a.underruns);
        } else {
            std::snprintf(underruns, sizeof underruns, "N/A");
        }
        overlay_.addLine(a.underruns > 0 ? kWarn : kText, "AUDIO %s %u HZ  BURST %u  BUFFER %u  UNDERRUNS %s", a.api,
                         a.sampleRate, a.framesPerBurst, a.bufferFrames, underruns);
    } else {
        overlay_.addLine(kWarn, "AUDIO CLOSED");
    }
    overlay_.addLine(kText, "AUDIO CALLBACK WORST %.3f MS  NOTES %u", a.worstCallbackMs, tone_.notesStarted());
    // M2 audio begin
    if (band_.active()) {
        char bandLine[DevOverlay::kLineChars];
        band_.overlayLine(bandLine, sizeof bandLine);
        overlay_.addLine(kText, "%s", bandLine);
    }
    // M2 audio end
    if (g.validationEnabled()) {
        overlay_.addLine(g.validationMessages() ? kWarn : kText, "VALIDATION MESSAGES %u", g.validationMessages());
    }
    overlay_.addLine(kDim, "PAUSES %u  RESUMES %u  SWAPCHAIN REBUILDS %u", backgrounds_, foregrounds_,
                     renderer_.rebuildCount());
}

void App::stepLifecycleTest() {
    if (frames_ < cycleFrame_ + 30) return;
    cycleFrame_ = frames_;
    if (cyclesDone_ >= args_.cycles) {
        reportLifecycleTest();
        quit_ = true;
        return;
    }
    if (cyclesDone_ % 2 == 0) {
        // The same path as an Android pause/resume: surface, swapchain and audio go away and come back.
        enterBackground();
        enterForeground();
    } else {
#if defined(__ANDROID__)
        renderer_.requestRebuild();
#else
        const bool small = (cyclesDone_ / 2) % 2 == 0;
        SDL_SetWindowSize(window_, small ? args_.width * 3 / 4 : args_.width, small ? args_.height * 3 / 4 : args_.height);
#endif
    }
    ++cyclesDone_;
}

void App::reportLifecycleTest() {
    char buffer[768];
    JsonWriter j(buffer, sizeof buffer);
    j.beginObject();
    j.str("scenario", "lifecycle_test");
    j.str("build", RF_BUILD_NAME);
    j.str("device", device_);
    j.integer("cycles", cyclesDone_);
    j.integer("frames", static_cast<i64>(frames_));
    j.integer("surface_releases", backgrounds_);
    j.integer("swapchain_rebuilds", renderer_.rebuildCount());
    j.integer("audio_underruns", audio_.stats().underruns);
    j.integer("validation_messages", renderer_.gpu().validationMessages());
    j.integer("loader_messages", renderer_.gpu().loaderMessages());
    j.boolean("validation", renderer_.gpu().validationEnabled());
    j.endObject();
    logTagged("RFBENCH", "%s", j.text());
}

void App::reportBench() {
    const GpuContext& g = renderer_.gpu();
    const Swapchain& sc = renderer_.swapchain();
    const FramePacer& p = renderer_.pacer();
    const double targetMs = p.targetIntervalNs() * 1e-6;
    const double refreshMs = p.refreshPeriodNs() * 1e-6;
    const u32 frames = bench_.intervalCount();
    const u32 missed = bench_.intervalsAbove(static_cast<float>(targetMs * 1.5));
    const u32 over50 = bench_.intervalsAbove(50.0f);
    const Summary iv = bench_.finishIntervals();
    const Summary cpu = bench_.finishCpu();
    const AudioStats a = audio_.stats();
    const PacerStats ps = p.stats();
    float displayHz = displayHz_;
#if defined(__ANDROID__)
    const float hz = android::displayRefreshHz();  // after the run: did the panel hold the requested mode?
    if (hz > 1.0f) displayHz = hz;
#endif

    // GPU pass times and stage counts over the measured window: [p50, p95, max] (sorted in place now
    // that measuring is over).
    struct Pct {
        float p50 = 0, p95 = 0, max = 0, mean = 0, min = 0;
        u32 n = 0;
    };
    const auto pct = [](Series& s) {
        Pct r;
        r.n = s.count;
        if (!s.count) return r;
        double sum = 0.0;
        for (u32 i = 0; i < s.count; ++i) sum += s.v[i];
        std::sort(s.v, s.v + s.count);
        const auto at = [&s](float q) { return s.v[static_cast<u32>(q * static_cast<float>(s.count - 1) + 0.5f)]; };
        r.p50 = at(0.5f);
        r.p95 = at(0.95f);
        r.max = s.v[s.count - 1];
        r.min = s.v[0];
        r.mean = static_cast<float>(sum / s.count);
        return r;
    };
    Pct gpu[GpuPassTimes::Count];
    for (u32 k = 0; k < GpuPassTimes::Count; ++k) gpu[k] = pct(gpu_[k]);
    const Pct inView = pct(inView_), bullets = pct(bulletsInView_), glyphs = pct(glyphCount_), sparks = pct(sparksLive_),
              capsules = pct(capsuleCount_), crowd = pct(crowdGain_), swarm = pct(swarmGain_), load = pct(load_);
    const Pct simTick = pct(simTickMs_), simEnemies = pct(simEnemies_), simBullets = pct(simBullets_), simShards = pct(simShards_);
    const char* const passNames[GpuPassTimes::Count] = {"scene",      "pools",     "background", "bloom", "afterglow",
                                                        "distortion", "composite", "wait",       "total"};

    // The same result twice: a summary that fits one logcat line (4068 bytes) and the full result with
    // the worst-frame table and the per-second timeline (Android: written to the app's files dir).
    const auto write = [&](JsonWriter& j, bool full) {
        j.beginObject();
        j.str("scenario", bench_.scenario());
        // Valid only if the activity kept focus for the whole run (shared test phones).
        j.boolean("valid", bench_.interruptions() == 0 && !bench_.overflowed());
        j.integer("interruptions", bench_.interruptions());
        j.str("build", RF_BUILD_NAME);
        j.str("device", device_);
        j.str("os", os_);
        j.str("gpu", g.props.deviceName);
        j.str("vk", g.apiVersionText);
        j.str("driver", g.driverVersionText);
        j.pair("surface", sc.logical.width, sc.logical.height);
        j.pair("image", sc.extent.width, sc.extent.height);
        j.integer("rotation", sc.rotationDeg);
        j.integer("images", sc.imageCount);
        j.str("present", p.modeName());
        j.num("display_hz", displayHz, 2);
        j.num("voted_hz", p.votedHz(), 2);
        j.integer("vote_result", p.voteResult());
        j.str("vote_api", p.voteApi());
        j.num("refresh_ms", refreshMs, 3);
        j.num("requested_ms", p.requestedIntervalNs() * 1e-6, 3);
        j.num("swap_interval_ms", p.swapIntervalNs() * 1e-6, 3);
        j.num("target_ms", targetMs, 3);
        j.num("warmup_s", bench_.warmupSeconds(), 1);
        j.num("seconds", bench_.measuredSeconds(), 2);
        j.integer("frames", frames);
        j.beginObject("interval_ms");
        j.num("mean", iv.mean);
        j.num("p50", iv.p50);
        j.num("p95", iv.p95);
        j.num("p99", iv.p99);
        j.num("p999", iv.p999);
        j.num("max", iv.max);
        j.endObject();
        j.integer("missed", missed);
        j.num("missed_pct", frames ? 100.0 * missed / frames : 0.0, 2);
        j.integer("over_50ms", over50);
        j.beginObject("cpu_ms");
        j.num("p50", cpu.p50);
        j.num("p95", cpu.p95);
        j.num("p99", cpu.p99);
        j.num("max", cpu.max);
        j.endObject();
        j.beginObject("audio");
        j.str("api", a.api);
        j.integer("rate", a.sampleRate);
        j.integer("burst", a.framesPerBurst);
        j.integer("buffer", a.bufferFrames);
        j.integer("underruns", (a.underruns >= 0 && underrunsAtMeasure_ >= 0) ? a.underruns - underrunsAtMeasure_ : -1);
        j.integer("callbacks", static_cast<i64>(a.callbacks));
        j.num("callback_worst_ms", a.worstCallbackMs);
        j.boolean("tone_hold", tone_.holding());
        j.boolean("mmap", a.mmap);
        j.boolean("exclusive", a.exclusive);
        j.endObject();
        band_.writeJson(j);  // M2 audio: "audio_engine" when the band plays
        // operator new calls in the measured window: our main thread outside Swappy (must be 0), inside
        // Swappy's calls on our thread, and on all other threads (Swappy's, the audio system's, ...).
        j.integer("heap_allocs", static_cast<i64>(mainAllocsMeasured_ - pacerAllocsMeasured_));
        j.integer("heap_allocs_in_pacer", static_cast<i64>(pacerAllocsMeasured_));
        j.integer("heap_allocs_other_threads", static_cast<i64>(allAllocsMeasured_ - mainAllocsMeasured_));
        j.integer("capsules", lastCapsules_);
        j.str("tier", tier_.name);
        j.str("tier_source", tierSource_);
        j.integer("cuts", tier_.cuts);
        j.str("look", variant_->id);
        j.boolean("reduce_flashing", stage_.reduceFlashing());
        j.str("palette", palette_->id);
        j.boolean("governor", governorOn_);
        if (gpu[GpuPassTimes::Total].n) {
            j.beginObject("gpu_ms");  // per pass: [p50, p95, max], timestamp queries (two frames late)
            j.integer("frames", gpu[GpuPassTimes::Total].n);
            for (u32 k = 0; k < GpuPassTimes::Count; ++k) {
                j.beginArray(passNames[k]);
                j.num(nullptr, gpu[k].p50, 2);
                j.num(nullptr, gpu[k].p95, 2);
                j.num(nullptr, gpu[k].max, 2);
                j.endArray();
            }
            j.endObject();
        }
        if (inView.n) {
            j.beginObject("scene_counts");  // per frame: [mean, max]
            const auto pair = [&j](const char* key, const Pct& p) {
                j.beginArray(key);
                j.num(nullptr, p.mean, 0);
                j.num(nullptr, p.max, 0);
                j.endArray();
            };
            pair("enemies_in_view", inView);
            pair("bullets_in_view", bullets);
            pair("glyph_instances", glyphs);
            pair("sparks_live", sparks);
            pair("capsules", capsules);
            pair("load", load);
            // Light budget (look.md v2.1 §3): [mean, min] per frame.
            const auto gain = [&j](const char* key, const Pct& p) {
                j.beginArray(key);
                j.num(nullptr, p.mean, 3);
                j.num(nullptr, p.min, 3);
                j.endArray();
            };
            gain("crowd_gain", crowd);
            gain("swarm_gain", swarm);
            if (content_ == Content::Play) {
                j.integer("kills", play_.stats().kills);
            } else {
                j.integer("kills", stage_.stats().kills);
                j.integer("drops", stage_.stats().drops);
                j.integer("boss_breaks", stage_.stats().bossBreaks);
                j.integer("enemy_slots", stage_.stats().enemies);
            }
            j.endObject();
        }
        if (content_ == Content::Play && simTickMs_.count) {
            // M3: the simulation over the window. tick_ms per 60 Hz tick (main thread wall time); entity
            // counts per frame [mean, max] (alive in the pools, not only in view).
            const Play::Stats& ps = play_.stats();
            j.beginObject("sim");
            j.integer("ticks", simTickMs_.count);
            j.beginArray("tick_ms");
            j.num(nullptr, simTick.p50, 3);
            j.num(nullptr, simTick.p95, 3);
            j.num(nullptr, simTick.max, 3);
            j.endArray();
            const auto pair = [&j](const char* key, const Pct& p) {
                j.beginArray(key);
                j.num(nullptr, p.mean, 0);
                j.num(nullptr, p.max, 0);
                j.endArray();
            };
            pair("enemies", simEnemies);
            pair("enemy_bullets", simBullets);
            pair("shards", simShards);
            j.integer("kills", ps.kills);
            j.integer("deaths", ps.deaths);
            j.integer("restarts", ps.restarts);
            j.integer("score", static_cast<i64>(ps.score));
            j.integer("best_chain", ps.bestChain);
            j.integer("pool_overflow", ps.overflow);
            {
                // M5 part 4: which pool (since the run began, the fast-forward included), and shots a player's hard cap held back.
                const sim::WorldCounters& wc = play_.world().counters();
                j.integer("overflow_enemies", wc.enemiesDropped);
                j.integer("overflow_bullets", wc.bulletsDropped);
                j.integer("overflow_shots", wc.shotsDropped);
                j.integer("overflow_shards", wc.shardsDropped);
                j.integer("overflow_events", wc.eventsDropped);
                j.integer("shots_capped", wc.shotsCapped);
                u32 live = 0;
                for (u32 q = 0; q < sim::kMaxPlayers; ++q) live = play_.world().shotsLive(q) > live ? play_.world().shotsLive(q) : live;
                j.integer("shots_live_now", live);
            }
            j.boolean("finite", play_.world().finite());
            // M3 stage B: where the run was when the window closed (what was on screen).
            const sim::World& pw = play_.world();
            j.integer("track", pw.phrase().track);
            j.integer("cycle", pw.phrase().cycle);
            j.str("section", sim::sectionLabel(pw.phrase().section));
            j.integer("run_bar", pw.phrase().bar);
            j.boolean("boss", pw.boss().active);
            j.integer("upgrades", pw.player(play_.seat()).loadout.taken);
            j.endObject();
        }
        if (content_ == Content::Play && play_.coop()) {
            // M4: the co-op session over the run (this device's side) and the in-process bot clients' worker.
            const net::SessionStats& ns = play_.session()->stats();
            j.beginObject("net");
            j.str("role", play_.session()->host() ? "host" : "client");
            j.integer("seats", play_.session()->seats());
            j.integer("peers", ns.peers);
            j.integer("disconnects", ns.disconnects);
            j.num("up_kbps", ns.upKbps, 1);
            j.num("down_kbps", ns.downKbps, 1);
            j.num("rtt_ms", ns.rttMs, 1);
            j.integer("corrections", ns.corrections);
            j.integer("census_checks", ns.censusChecks);
            j.integer("census_mismatches", ns.censusMismatches);
            j.integer("max_datagram", ns.maxDatagram);
            float p50 = 0.0f, p95 = 0.0f, mx = 0.0f;
            u32 dropped = 0;
            if (play_.botTimes(p50, p95, mx, dropped)) {
                j.beginArray("bots_frame_ms");
                j.num(nullptr, p50, 2);
                j.num(nullptr, p95, 2);
                j.num(nullptr, mx, 2);
                j.endArray();
                j.integer("bots_dropped", dropped);
            }
            const net::EnetPoolStats pool = net::enetPoolStats();
            j.integer("enet_pool_fallbacks", static_cast<i64>(pool.fallbacks - netPoolFallbacksAtMeasure_));  // over the window
            j.endObject();
        }
        j.boolean("overlay", overlayOn_);
        j.str("affinity", affinity_);
        j.integer("swapchain_rebuilds", renderer_.rebuildCount());
        j.boolean("validation", g.validationEnabled());
        j.integer("validation_messages", g.validationMessages());
        j.integer("loader_messages", g.loaderMessages());
        j.boolean("samples_overflowed", bench_.overflowed());
        if (ps.valid) {
            // Swappy's own display-side statistics (it owns VK_GOOGLE_display_timing in this mode).
            // A frame is missed when the panel showed it one or more refresh periods after the time
            // Swappy asked for. (Swappy floors the frame-to-frame offsets, so a 33.2 ms interval lands
            // in bucket 1 of refresh_periods: that histogram cannot count misses.)
            u64 late = 0;
            for (u32 i = 1; i < 6; ++i) late += ps.lateFrames[i];
            j.beginObject("display");
            j.str("source", "swappy_stats");
            j.integer("frames", static_cast<i64>(ps.totalFrames));
            j.integer("missed", static_cast<i64>(late));
            j.num("missed_pct",
                  ps.totalFrames ? 100.0 * static_cast<double>(late) / static_cast<double>(ps.totalFrames) : 0.0, 2);
            const auto hist = [&j](const char* key, const u64* v) {
                j.beginArray(key);  // index = refresh periods (5 = 5 or more)
                for (u32 i = 0; i < 6; ++i) j.integer(nullptr, static_cast<i64>(v[i]));
                j.endArray();
            };
            hist("refresh_periods", ps.offsetFromPrevious);
            hist("late_periods", ps.lateFrames);
            hist("idle_periods", ps.idleFrames);
            hist("latency_periods", ps.latencyFrames);
            j.endObject();
        }
        probe_.write(j, full, static_cast<float>(targetMs), static_cast<float>(refreshMs));
        j.endObject();
    };

    static char fullText[32768];
    JsonWriter jf(fullText, sizeof fullText);
    write(jf, true);
    if (jf.overflowed()) RF_ERR("bench: full JSON buffer too small");
#if defined(__ANDROID__)
    static char summaryText[4000];  // logcat payload limit 4068 bytes, minus priority and tag
    JsonWriter js(summaryText, sizeof summaryText);
    write(js, false);
    if (js.overflowed()) RF_ERR("bench: summary JSON longer than %u bytes", static_cast<unsigned>(sizeof summaryText));
    RF_LOG("bench: result %u bytes (summary line %u bytes)", static_cast<unsigned>(jf.length()),
           static_cast<unsigned>(js.length()));
    logTagged("RFBENCH", "%s", js.text());
    char path[300];
    char name[64];
    std::snprintf(name, sizeof name, "%s.json", bench_.scenario());
    resolveOutputPath(name, path, sizeof path);
    if (FILE* f = std::fopen(path, "wb")) {
        std::fprintf(f, "%s\n", jf.text());
        std::fclose(f);
    }
#else
    logTagged("RFBENCH", "%s", jf.text());  // stdout has no line limit
#endif
}

// M2 audio begin
void App::loadingTrampoline(void* self, float done) { static_cast<App*>(self)->loadingFrame(done); }

void App::loadingFrame(float done) {
    SDL_PumpEvents();  // the event watch keeps the lifecycle (a trip to the background drops the surface: no frame then)
    FrameDraw draw;
    if (!renderer_.beginFrame(draw)) {
        SDL_Delay(16);
        return;
    }
    drawLoading(draw, done, false);
    FrameParams params;
    params.look = variant_;
    params.bloom = args_.bloom;
    params.vignette = true;
    params.dtSeconds = 1.0f / 60.0f;
    renderer_.endFrame(draw, params, false);
}

void App::drawLoading(FrameDraw& draw, float done, bool cover) {
    const u64 now = nowNs();
    if (!loadingStartNs_) loadingStartNs_ = now;
    const float t = static_cast<float>(nsToSec(now - loadingStartNs_));
    const VkExtent2D logical = renderer_.swapchain().logical;
    const float w = static_cast<float>(logical.width), h = static_cast<float>(logical.height), s = h / 1080.0f;
    const Palette* pal = palette_;  // the run starts on Track 1: its palette (First Light, Ultraviolet)
    for (u32 i = 0; i < palettes_.count; ++i)
        if (palettes_.list[i].track == 1) pal = &palettes_.list[i];
    const Vec3 white{1.0f, 1.0f, 1.0f};
    const Vec3 accent = pal->accent;
    if (cover) {
        // The tier probe's stage under it is measured, not seen: one capsule wider and taller than the screen on the layer over the
        // run's priority layer (as Ui::scrim), opaque, about the background's own colour (it is near black).
        const Vec3 veil = (pal->bg0 + pal->bg1) * (0.5f * look_.bgLevel);
        draw.under.line(Vec2{-0.5f * w, 0.5f * h}, Vec2{1.5f * w, 0.5f * h}, h, veil, veil, capsuleOpacity(1.0f));
    } else {
        Background bg;
        bg.edge = pal->bg0 * look_.bgLevel;
        bg.centre = pal->bg1 * look_.bgLevel;
        bg.cx = look_.bgCentre[0];
        bg.cy = look_.bgCentre[1];
        bg.radius = look_.bgRadius;
        bg.power = look_.bgPower;
        renderer_.setBackground(bg);
    }
    // Everything on the HUD layer (display-linear, additive, over the veil): fades in over half a second (a fast bake shows a
    // flicker of it at most).
    const float in = clampf(t / 0.5f, 0.0f, 1.0f);

    // The word, the title's colours (white at the top through the accent to the baseline): a soft halo under a bright core.
    const char* word = "RAVEFORM";
    const float cap = 96.0f * s;
    const float wordW = font_.measure(TextStyle{cap}, word);
    const Vec2 at{0.5f * (w - wordW), 0.5f * h - cap - 34.0f * s};
    const Vec3 mid = mix(white, accent, 0.45f);
    font_.drawField(draw.hud, at, cap, 8.0f * s, white * (0.05f * in), mid * (0.07f * in), accent * (0.09f * in), word);
    font_.drawField(draw.hud, at, cap, 4.2f * s, white * (0.10f * in), mid * (0.13f * in), accent * (0.16f * in), word);
    font_.drawField(draw.hud, at, cap, 2.2f * s, white * (0.95f * in), mid * (0.95f * in), accent * in, word);

    // The line fills with the bake (eased, never backwards); a playhead at its end pulses on a 120 BPM beat.
    loadingShown_ += (clampf(done, 0.0f, 1.0f) - loadingShown_) * 0.12f;
    const float lineW = 600.0f * s, y = 0.5f * h + 46.0f * s, x0 = 0.5f * (w - lineW), head = x0 + lineW * loadingShown_;
    draw.hud.line(Vec2{x0, y}, Vec2{x0 + lineW, y}, 1.0f * s, white * (0.12f * in), white * (0.12f * in), 0);
    if (head > x0 + 0.5f) {
        draw.hud.line(Vec2{x0, y}, Vec2{head, y}, 4.0f * s, accent * (0.08f * in), accent * (0.16f * in), 0);
        draw.hud.line(Vec2{x0, y}, Vec2{head, y}, 1.6f * s, accent * (0.5f * in), accent * (0.95f * in), 0);
    }
    const float beat = std::fmod(t * 2.0f, 1.0f);  // 120 BPM
    const float pulse = std::exp(-beat * 5.0f);
    draw.hud.line(Vec2{head, y}, Vec2{head, y}, (9.0f + 4.0f * pulse) * s, accent * ((0.10f + 0.10f * pulse) * in),
                  accent * ((0.10f + 0.10f * pulse) * in), kDisc);
    draw.hud.line(Vec2{head, y}, Vec2{head, y}, (3.0f + 1.5f * pulse) * s, white * ((0.8f + 0.2f * pulse) * in),
                  white * ((0.8f + 0.2f * pulse) * in), kDisc);

    TextStyle caption;
    caption.capHeight = 18.0f * s;
    caption.intensity = 0.75f * in;
    const char* tuning = "TUNING UP";
    font_.draw(draw.hud, Vec2{0.5f * (w - font_.measure(caption, tuning)), y + 36.0f * s}, caption, tuning);
}

void App::probeLoadingFrame() {
    SDL_PumpEvents();  // the event watch keeps the lifecycle (in the background: no surface, and the probe waits)
    audio_.update();
    band_.update(static_cast<i64>(2 * renderer_.pacer().refreshPeriodNs()));  // (as App::frame: the band plays meanwhile)
    FrameDraw draw;
    if (!renderer_.beginFrame(draw)) {
        SDL_Delay(16);
        return;
    }
    const VkExtent2D logical = renderer_.swapchain().logical;
    const float w = static_cast<float>(logical.width), h = static_cast<float>(logical.height);
    // As App::frame's probe: the stage takes as many 1/60 s steps as real time passed, under a saturating GPU load.
    const u64 now = nowNs();
    const float probeDt = probeLastNs_ ? static_cast<float>(nsToSec(now - probeLastNs_)) : 1.0f / 60.0f;
    probeLastNs_ = now;
    const u32 steps = static_cast<u32>(clampf(probeDt * 60.0f + 0.5f, 1.0f, 30.0f));
    for (u32 k = 0; k < steps; ++k) probeStage_.advance(1.0f / 60.0f);
    FrameParams params;
    params.look = variant_;
    params.bloom = args_.bloom;
    params.vignette = true;
    params.dtSeconds = probeDt;
    probeStage_.render(draw, params, background_, w, h);
    renderer_.setBackground(background_);
    params.gpuBurn = 20;  // keeps the GPU saturated, so its governor holds the top clock
    drawLoading(draw, 1.0f, true);  // over it: the loading screen, its line full (the sounds are baked)
    renderer_.endFrame(draw, params, false);
    stepTierProbe();
}

bool App::openAudio() {
    audio_.setMuted(args_.audio.silent);  // --silent: the PC's runs make no sound (zeroed at the device)
    if (band_.active()) return audio_.open(Band::render, &band_);
    return audio_.open(TestTone::render, &tone_);
}
// M2 audio end

void App::resolveOutputPath(const char* in, char* out, size_t capacity) const {
#if defined(__ANDROID__)
    // Relative paths go to the app's external files dir, which adb can pull.
    if (in[0] != '/') {
        if (const char* dir = SDL_GetAndroidExternalStoragePath()) {
            std::snprintf(out, capacity, "%s/%s", dir, in);
            return;
        }
    }
#elif RF_IOS
    // iOS: relative paths go to the app's Documents folder (Finder and the Files app show it: Info.plist UIFileSharingEnabled).
    if (in[0] != '/') {
        char dir[512];
        ios::documentsPath(dir, sizeof dir);
        if (dir[0]) {
            std::snprintf(out, capacity, "%s%s", dir, in);
            return;
        }
    }
#endif
    std::snprintf(out, capacity, "%s", in);
}

}  // namespace rf

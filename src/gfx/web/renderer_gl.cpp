// The browser build's renderer (docs/WEB.md): gfx/renderer.cpp's frame on WebGL2 (OpenGL ES 3.0 through Emscripten). The same
// passes in the same order, the same targets at the same sizes and the same shaders (shaders/*, turned into GLSL ES 3.00 by
// cmake/GlslToEs.cmake), so a frame looks as it does on a phone. What differs:
// - one frame in flight, and no GPU fences, timers or display timing (gpuTimersAvailable() is false; the tier comes from the
//   settings, not the first-launch probe);
// - the batches are written to CPU memory and uploaded once per frame (WebGL has no persistently mapped buffers); a draw's first
//   instance is its attributes' offset (WebGL2 has no base instance);
// - no border clamp in WebGL: the bloom's taps clamp to the edge, so a light at the very edge blooms a little more there;
// - the canvas is 8-bit without sRGB encoding: the composite encodes (as on an UNORM swapchain) and the passes after it encode
//   their colour in capsule.frag (rfEncode); WebGL's clip space has y up, so the canvas is drawn turned over (kFlipY) by the
//   pre-rotation rows the swapchain passes already carry, while every offscreen target keeps Vulkan's orientation.
// gfx/renderer.cpp is not compiled in this build; the few helpers both need are repeated here (marked "as renderer.cpp").

#include "gfx/renderer.h"

#include <GLES3/gl3.h>
#include <SDL3/SDL.h>

#include <cmath>
#include <cstddef>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <new>

#include "content/glyphs.h"
#include "content/look.h"
#include "core/log.h"
#include "core/time.h"

namespace rf {

namespace {

const char kCapsuleVert[] =
#include "capsule.vert.es.inc"
    ;
const char kCapsuleFrag[] =
#include "capsule.frag.es.inc"
    ;
const char kGlowVert[] =
#include "glow.vert.es.inc"
    ;
const char kGlowFrag[] =
#include "glow.frag.es.inc"
    ;
const char kTriVert[] =
#include "tri.vert.es.inc"
    ;
const char kTriFrag[] =
#include "tri.frag.es.inc"
    ;
const char kFullscreenVert[] =
#include "fullscreen.vert.es.inc"
    ;
const char kBloomDownFrag[] =
#include "bloom_down.frag.es.inc"
    ;
const char kBloomUpFrag[] =
#include "bloom_up.frag.es.inc"
    ;
const char kCompositeFrag[] =
#include "composite.frag.es.inc"
    ;
const char kGlyphVert[] =
#include "glyph.vert.es.inc"
    ;
const char kParticleVert[] =
#include "particle.vert.es.inc"
    ;
const char kAfterglowFrag[] =
#include "afterglow.frag.es.inc"
    ;
const char kDistortFrag[] =
#include "distort.frag.es.inc"
    ;
const char kBackgroundFrag[] =
#include "background.frag.es.inc"
    ;
const char kBloomFinalFrag[] =
#include "bloom_final.frag.es.inc"
    ;

// The uniform blocks (as renderer.cpp: its push constants and its std140 Composite block; cmake/GlslToEs.cmake writes the
// push constants out as the std140 blocks GeoPush and PostPush, every member a vec4, so these bytes are their layout).
struct GeoPush {
    float view[4];
    float rot[4];
    float xform[4];
    float misc[4];
    float extra0[4];
    float extra1[4];
};
struct PostPush {
    float rot[4];
    float p0[4];
    float p1[4];
    float p2[4];
};
struct CompositeUbo {
    float view[4];
    float bgEdge[4];
    float bgCentre[4];
    float bgShape[4];
    float canvas[4];
    float tone[4];
    float tone2[4];
    float vignette[4];
    float nebCount[4];
    float neb[16][4];
    float post[4];
    float post2[4];
    float dcount[4];
    float ring[16][4];
    float well[8][4];
    float grade[4];
};

constexpr float kIdentity[4] = {1.0f, 0.0f, 0.0f, 1.0f};
constexpr float kFlipY[4] = {1.0f, 0.0f, 0.0f, -1.0f};  // the canvas: GL's clip space has y up

// (as renderer.cpp) Variance of the 4-tap blur-and-halve kernel along one axis.
double tapVariance(double a) {
    const double f = (a + 0.5) - std::floor(a + 0.5);
    return a * a + f * (1.0 - f);
}

enum class Blend { None, Add, Over };
enum Prog : u32 {
    kProgCapsule,
    kProgGlow,
    kProgTri,
    kProgGlyph,
    kProgParticle,
    kProgBloomDown,
    kProgBloomUp,
    kProgBloomFinal,
    kProgAfterglow,
    kProgDistort,
    kProgBackground,
    kProgComposite,
    kProgCount
};
enum UboKind : u32 { kUboGeo, kUboPost, kUboComposite, kUboKinds };  // also their binding points
constexpr GLsizeiptr kUboBytes = 64 * 1024;                            // per kind: one frame's blocks, each at its own offset
constexpr u32 kAttribs = 7;

GLuint compileShader(GLenum type, const char* src, const char* name) {
    const GLuint s = glCreateShader(type);
    glShaderSource(s, 1, &src, nullptr);
    glCompileShader(s);
    GLint ok = GL_FALSE;
    glGetShaderiv(s, GL_COMPILE_STATUS, &ok);
    if (!ok) {
        char log[2048] = {};
        glGetShaderInfoLog(s, sizeof log, nullptr, log);
        RF_ERR("renderer: %s %s shader: %s", name, type == GL_VERTEX_SHADER ? "vertex" : "fragment", log);
        glDeleteShader(s);
        return 0;
    }
    return s;
}

GLuint linkProgram(const char* vert, const char* frag, const char* name) {
    const GLuint vs = compileShader(GL_VERTEX_SHADER, vert, name);
    const GLuint fs = compileShader(GL_FRAGMENT_SHADER, frag, name);
    if (!vs || !fs) {
        if (vs) glDeleteShader(vs);
        if (fs) glDeleteShader(fs);
        return 0;
    }
    const GLuint p = glCreateProgram();
    glAttachShader(p, vs);
    glAttachShader(p, fs);
    glLinkProgram(p);
    glDeleteShader(vs);
    glDeleteShader(fs);
    GLint ok = GL_FALSE;
    glGetProgramiv(p, GL_LINK_STATUS, &ok);
    if (!ok) {
        char log[2048] = {};
        glGetProgramInfoLog(p, sizeof log, nullptr, log);
        RF_ERR("renderer: %s program: %s", name, log);
        glDeleteProgram(p);
        return 0;
    }
    glUseProgram(p);
    static const char* const kBlocks[kUboKinds] = {"GeoPush", "PostPush", "Composite"};
    for (u32 k = 0; k < kUboKinds; ++k) {
        const GLuint idx = glGetUniformBlockIndex(p, kBlocks[k]);
        if (idx != GL_INVALID_INDEX) glUniformBlockBinding(p, idx, k);
    }
    // The samplers' units: the "//@binding <name> <unit>" lines cmake/GlslToEs.cmake keeps (the Vulkan bindings).
    for (const char* at = std::strstr(frag, "//@binding "); at; at = std::strstr(at + 1, "//@binding ")) {
        char sampler[32] = {};
        int unit = -1;
        if (std::sscanf(at + 11, "%31s %d", sampler, &unit) == 2) {
            const GLint loc = glGetUniformLocation(p, sampler);
            if (loc >= 0) glUniform1i(loc, unit);
        }
    }
    return p;
}

void setBlend(Blend b) {
    if (b == Blend::None) {
        glDisable(GL_BLEND);
        return;
    }
    glEnable(GL_BLEND);
    glBlendEquation(GL_FUNC_ADD);
    if (b == Blend::Add) glBlendFunc(GL_ONE, GL_ONE);
    else glBlendFunc(GL_ONE, GL_ONE_MINUS_SRC_ALPHA);  // premultiplied over (renderer.cpp Blend::Over)
}

void attrib(GLuint loc, GLint size, GLenum type, bool normalized, GLsizei stride, GLintptr offset, GLuint divisor) {
    glEnableVertexAttribArray(loc);
    glVertexAttribPointer(loc, size, type, normalized ? GL_TRUE : GL_FALSE, stride, reinterpret_cast<const void*>(offset));
    glVertexAttribDivisor(loc, divisor);
}

void attribsOff(u32 from) {
    for (u32 i = from; i < kAttribs; ++i) glDisableVertexAttribArray(i);
}

bool hasExtension(const char* name) {
    const char* all = reinterpret_cast<const char*>(glGetString(GL_EXTENSIONS));
    return all && std::strstr(all, name);
}

}  // namespace

struct Renderer::Gl {
    struct Tex {
        GLuint tex = 0, fbo = 0;
        u32 w = 0, h = 0;
    };
    SDL_GLContext context = nullptr;
    GLuint prog[kProgCount] = {};
    GLint encode[kProgCount] = {};  // capsule.frag's rfEncode (-1 where the program has none)
    GLuint vao = 0;
    GLuint dynamicVbo = 0, particleVbo = 0, glyphVbo = 0, glyphIbo = 0, staticVbo = 0;
    GLuint ubo[kUboKinds] = {};
    GLintptr uboAt[kUboKinds] = {};
    GLint uboAlign = 256;
    GLuint sampler = 0;
    GLenum hdrInternal = GL_RGBA16F;
    bool distortionOk = true;
    u8* staging = nullptr;        // one frame's batches (renderer.cpp: the mapped dynamic buffer)
    ParticleGpu* ring = nullptr;  // the spark ring (renderer.cpp: mapped; here a CPU copy uploaded as sparks are born)
    Tex scene, pools, down[kMaxBloomLevels + 1], up[kMaxBloomLevels + 1], agHistory[2], agExcess, distortion, bg;
    GLuint agFbo[2] = {};

    void push(u32 kind, const void* data, GLsizeiptr bytes) {
        GLintptr at = uboAt[kind];
        if (at + bytes > kUboBytes) at = 0;  // (not within a frame; GL keeps an earlier draw's data correct regardless)
        glBindBuffer(GL_UNIFORM_BUFFER, ubo[kind]);
        glBufferSubData(GL_UNIFORM_BUFFER, at, bytes, data);
        glBindBufferRange(GL_UNIFORM_BUFFER, kind, ubo[kind], at, bytes);
        uboAt[kind] = (at + bytes + uboAlign - 1) / uboAlign * uboAlign;
    }

    static void destroyTex(Tex& t) {
        if (t.fbo) glDeleteFramebuffers(1, &t.fbo);
        if (t.tex) glDeleteTextures(1, &t.tex);
        t = Tex{};
    }

    // A render target: a texture and its framebuffer, cleared to black (a pass that is skipped must still read finite values).
    static bool makeTex(Tex& t, u32 w, u32 h, GLenum internal) {
        destroyTex(t);
        t.w = w ? w : 1u;
        t.h = h ? h : 1u;
        glGenTextures(1, &t.tex);
        glBindTexture(GL_TEXTURE_2D, t.tex);
        glTexStorage2D(GL_TEXTURE_2D, 1, internal, static_cast<GLsizei>(t.w), static_cast<GLsizei>(t.h));
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_LINEAR);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
        glGenFramebuffers(1, &t.fbo);
        glBindFramebuffer(GL_FRAMEBUFFER, t.fbo);
        glFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, t.tex, 0);
        if (glCheckFramebufferStatus(GL_FRAMEBUFFER) != GL_FRAMEBUFFER_COMPLETE) {
            glBindFramebuffer(GL_FRAMEBUFFER, 0);
            destroyTex(t);
            return false;
        }
        glViewport(0, 0, static_cast<GLsizei>(t.w), static_cast<GLsizei>(t.h));
        glClearColor(0.0f, 0.0f, 0.0f, 0.0f);
        glClear(GL_COLOR_BUFFER_BIT);
        return true;
    }

    // Can this format be drawn into (and blended)? A small target tells.
    static bool renderable(GLenum internal) {
        Tex t;
        const bool ok = makeTex(t, 4, 4, internal);
        destroyTex(t);
        glBindFramebuffer(GL_FRAMEBUFFER, 0);
        return ok;
    }

    void bind(u32 unit, const Tex& t) const {
        glActiveTexture(GL_TEXTURE0 + unit);
        glBindTexture(GL_TEXTURE_2D, t.tex);
    }

    // A pass into a target: its framebuffer, its size, cleared or not (renderer.cpp's HDR pass clears; afterglow and distortion
    // write every pixel).
    static void target(const Tex& t, bool clear) {
        glBindFramebuffer(GL_FRAMEBUFFER, t.fbo);
        glViewport(0, 0, static_cast<GLsizei>(t.w), static_cast<GLsizei>(t.h));
        if (clear) {
            glClearColor(0.0f, 0.0f, 0.0f, 0.0f);
            glClear(GL_COLOR_BUFFER_BIT);
        }
    }

    void use(u32 p, Blend b, float encodeOut = 0.0f) const {
        glUseProgram(prog[p]);
        setBlend(b);
        if (encode[p] >= 0) glUniform1f(encode[p], encodeOut);
    }

    void fullscreen() const { glDrawArrays(GL_TRIANGLES, 0, 3); }

    void capsules(GLuint buffer, GLintptr offset, u32 count) const {
        if (!count || !buffer) return;
        glBindBuffer(GL_ARRAY_BUFFER, buffer);
        constexpr GLsizei s = sizeof(CapsuleGpu);
        attrib(0, 4, GL_FLOAT, false, s, offset + offsetof(CapsuleGpu, p0x), 1);
        attrib(1, 4, GL_HALF_FLOAT, false, s, offset + offsetof(CapsuleGpu, c0), 1);
        attrib(2, 4, GL_HALF_FLOAT, false, s, offset + offsetof(CapsuleGpu, c1), 1);
        attribsOff(3);
        glDrawArraysInstanced(GL_TRIANGLE_STRIP, 0, 4, static_cast<GLsizei>(count));
    }

    void glows(GLuint buffer, GLintptr offset, u32 count) const {
        if (!count || !buffer) return;
        glBindBuffer(GL_ARRAY_BUFFER, buffer);
        constexpr GLsizei s = sizeof(GlowGpu);
        attrib(0, 3, GL_FLOAT, false, s, offset + offsetof(GlowGpu, x), 1);
        attrib(1, 4, GL_HALF_FLOAT, false, s, offset + offsetof(GlowGpu, rgb), 1);
        attribsOff(2);
        glDrawArraysInstanced(GL_TRIANGLE_STRIP, 0, 4, static_cast<GLsizei>(count));
    }

    void tris(GLuint buffer, GLintptr offset, u32 vertices) const {
        vertices -= vertices % 3;
        if (!vertices || !buffer) return;
        glBindBuffer(GL_ARRAY_BUFFER, buffer);
        constexpr GLsizei s = sizeof(TriVertexGpu);
        attrib(0, 2, GL_FLOAT, false, s, offset + offsetof(TriVertexGpu, x), 0);
        attrib(1, 4, GL_HALF_FLOAT, false, s, offset + offsetof(TriVertexGpu, rgb), 0);
        attribsOff(2);
        glDrawArrays(GL_TRIANGLES, 0, static_cast<GLsizei>(vertices));
    }

    void sparks(u32 first, u32 count) const {
        if (!count) return;
        glBindBuffer(GL_ARRAY_BUFFER, particleVbo);
        constexpr GLsizei s = sizeof(ParticleGpu);
        const GLintptr base = static_cast<GLintptr>(first) * s;
        attrib(0, 3, GL_FLOAT, false, s, base + offsetof(ParticleGpu, x), 1);
        attrib(1, 4, GL_HALF_FLOAT, false, s, base + offsetof(ParticleGpu, motion), 1);
        attrib(2, 2, GL_HALF_FLOAT, false, s, base + offsetof(ParticleGpu, light), 1);
        attrib(3, 4, GL_UNSIGNED_BYTE, true, s, base + offsetof(ParticleGpu, colour), 1);
        attribsOff(4);
        glDrawArraysInstanced(GL_TRIANGLE_STRIP, 0, 4, static_cast<GLsizei>(count));
    }
};

// ---- The pacer (gfx/frame_pacer.cpp's portable part): the browser presents at its own rate (requestAnimationFrame). ----------

void FramePacer::configure(bool, float targetHz) {
    wantSwappy_ = false;
    targetHz_ = targetHz;
}
void FramePacer::enableStats(bool enabled) { wantStats_ = enabled; }
void FramePacer::clearStats() {}
PacerStats FramePacer::stats() const { return PacerStats{}; }
u32 FramePacer::pollDisplayTimings(DisplayTiming*, u32) { return 0; }
void FramePacer::setDisplayRefreshHz(float hz) { displayHz_ = hz; }
u64 FramePacer::refreshPeriodNs() const { return displayHz_ > 1.0f ? static_cast<u64>(1e9 / displayHz_) : 16666667ull; }
u64 FramePacer::targetIntervalNs() const { return refreshPeriodNs(); }

// ---- The renderer --------------------------------------------------------------------------------------------------------------

bool Renderer::init(SDL_Window* window, const RendererDesc& desc, const Look& look) {
    window_ = window;
    desc_ = desc;
    look_ = &look;
    pacer_.configure(false, desc.targetHz);
    gl_ = new (std::nothrow) Gl;
    if (!gl_) return false;
    Gl& g = *gl_;
    g.context = SDL_GL_CreateContext(window);
    if (!g.context) {
        RF_ERR("renderer: no WebGL2 context: %s", SDL_GetError());
        return false;
    }
    SDL_GL_MakeCurrent(window, g.context);
    const char* glRenderer = reinterpret_cast<const char*>(glGetString(GL_RENDERER));
    const char* glVersion = reinterpret_cast<const char*>(glGetString(GL_VERSION));
    std::snprintf(gpu_.props.deviceName, sizeof gpu_.props.deviceName, "%s", glRenderer ? glRenderer : "WebGL");
    std::snprintf(gpu_.driverVersionText, sizeof gpu_.driverVersionText, "%s", glVersion ? glVersion : "?");
    std::snprintf(gpu_.apiVersionText, sizeof gpu_.apiVersionText, "WebGL 2");

    // HDR targets: R11F_G11F_B10F when it can be drawn into (EXT_color_buffer_float), else RGBA16F, else (an old browser) 8-bit,
    // whose light clips at 1 (a warning; the game still runs).
    const bool floatTargets = hasExtension("EXT_color_buffer_float");
    if (floatTargets && Gl::renderable(GL_R11F_G11F_B10F)) {
        g.hdrInternal = GL_R11F_G11F_B10F;
        hdrFormatName_ = "R11F_G11F_B10F";
    } else if (floatTargets && Gl::renderable(GL_RGBA16F)) {
        g.hdrInternal = GL_RGBA16F;
        hdrFormatName_ = "RGBA16F";
    } else {
        g.hdrInternal = GL_RGBA8;
        hdrFormatName_ = "RGBA8 (no float targets: the light clips)";
        RF_WARN("renderer: this browser cannot draw into float targets (EXT_color_buffer_float); HDR light clips at 1");
    }
    g.distortionOk = floatTargets && Gl::renderable(GL_RG16F);
    if (!g.distortionOk) RF_WARN("renderer: no RG16F target; distortion off");

    // The batches (renderer.cpp's regions, one frame): written to CPU memory, uploaded at the end of the frame.
    VkDeviceSize at = 0;
    const auto region = [&at](Region& r, u32 count, size_t stride) {
        r.offset = at;
        r.capacity = count;
        at = (at + VkDeviceSize(count) * stride + 255) / 256 * 256;
    };
    region(regScene_, desc.maxCapsules, sizeof(CapsuleGpu));
    region(regSparkles_, desc.maxSparkles, sizeof(GlowGpu));
    region(regPools_, desc.maxPools, sizeof(GlowGpu));
    region(regTris_, desc.maxTriVertices, sizeof(TriVertexGpu));
    region(regRims_, desc.maxThreat, sizeof(CapsuleGpu));
    region(regCores_, desc.maxThreat, sizeof(CapsuleGpu));
    region(regHud_, desc.maxHud, sizeof(CapsuleGpu));
    region(regUnder_, kUnderCap, sizeof(CapsuleGpu));
    region(regGlyphs_, desc.maxGlyphs, sizeof(GlyphInstanceGpu));
    region(regThreatGlyphRims_, desc.maxThreatGlyphs, sizeof(GlyphInstanceGpu));
    region(regThreatGlyphCores_, desc.maxThreatGlyphs, sizeof(GlyphInstanceGpu));
    region(regPriorityShips_, 64, sizeof(GlyphInstanceGpu));
    frameBytes_ = at;
    g.staging = static_cast<u8*>(std::malloc(static_cast<size_t>(frameBytes_)));
    g.ring = static_cast<ParticleGpu*>(std::calloc(desc.particleRing, sizeof(ParticleGpu)));
    const u32 glyphCaps[kGlyphBatches] = {desc.maxGlyphs, desc.maxThreatGlyphs, desc.maxThreatGlyphs, 64};
    for (u32 i = 0; i < kGlyphBatches; ++i) {
        glyphStaging_[i] = static_cast<GlyphInstanceGpu*>(std::malloc(sizeof(GlyphInstanceGpu) * glyphCaps[i]));
        glyphKeys_[i] = static_cast<u16*>(std::malloc(sizeof(u16) * glyphCaps[i]));
        if (!glyphStaging_[i] || !glyphKeys_[i]) return false;
    }
    if (!g.staging || !g.ring) return false;
    ring_.mem_ = g.ring;
    ring_.cap_ = desc.particleRing;

    glGenVertexArrays(1, &g.vao);
    glBindVertexArray(g.vao);
    glGenBuffers(1, &g.dynamicVbo);
    glBindBuffer(GL_ARRAY_BUFFER, g.dynamicVbo);
    glBufferData(GL_ARRAY_BUFFER, static_cast<GLsizeiptr>(frameBytes_), nullptr, GL_STREAM_DRAW);
    glGenBuffers(1, &g.particleVbo);
    glBindBuffer(GL_ARRAY_BUFFER, g.particleVbo);
    glBufferData(GL_ARRAY_BUFFER, static_cast<GLsizeiptr>(desc.particleRing) * sizeof(ParticleGpu), g.ring, GL_DYNAMIC_DRAW);
    glGenBuffers(kUboKinds, g.ubo);
    for (u32 k = 0; k < kUboKinds; ++k) {
        glBindBuffer(GL_UNIFORM_BUFFER, g.ubo[k]);
        glBufferData(GL_UNIFORM_BUFFER, kUboBytes, nullptr, GL_DYNAMIC_DRAW);
    }
    glGetIntegerv(GL_UNIFORM_BUFFER_OFFSET_ALIGNMENT, &g.uboAlign);
    if (g.uboAlign < 16) g.uboAlign = 256;
    glGenSamplers(1, &g.sampler);
    glSamplerParameteri(g.sampler, GL_TEXTURE_MIN_FILTER, GL_LINEAR);
    glSamplerParameteri(g.sampler, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
    glSamplerParameteri(g.sampler, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
    glSamplerParameteri(g.sampler, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
    for (u32 unit = 0; unit < 7; ++unit) glBindSampler(unit, g.sampler);

    struct Spec {
        const char* vert;
        const char* frag;
        const char* name;
    };
    const Spec specs[kProgCount] = {
        {kCapsuleVert, kCapsuleFrag, "capsule"},       {kGlowVert, kGlowFrag, "glow"},
        {kTriVert, kTriFrag, "tri"},                   {kGlyphVert, kCapsuleFrag, "glyph"},
        {kParticleVert, kCapsuleFrag, "particle"},     {kFullscreenVert, kBloomDownFrag, "bloom down"},
        {kFullscreenVert, kBloomUpFrag, "bloom up"},   {kFullscreenVert, kBloomFinalFrag, "bloom final"},
        {kFullscreenVert, kAfterglowFrag, "afterglow"}, {kFullscreenVert, kDistortFrag, "distort"},
        {kFullscreenVert, kBackgroundFrag, "background"}, {kFullscreenVert, kCompositeFrag, "composite"},
    };
    for (u32 p = 0; p < kProgCount; ++p) {
        g.prog[p] = linkProgram(specs[p].vert, specs[p].frag, specs[p].name);
        if (!g.prog[p]) return false;
        g.encode[p] = glGetUniformLocation(g.prog[p], "rfEncode");
    }

    // The swapchain the app reads: the canvas, 8-bit, encoded by the shaders (renderer.cpp's UNORM case).
    swapchain_.surface = static_cast<VkSurfaceKHR>(1);
    swapchain_.handle = static_cast<VkSwapchainKHR>(1);
    swapchain_.format = VK_FORMAT_R8G8B8A8_UNORM;
    swapchain_.colorSpace = VK_COLOR_SPACE_SRGB_NONLINEAR_KHR;
    swapchain_.srgbFormat = false;
    swapchain_.canCapture = false;
    swapchain_.imageCount = 2;
    int w = 0, h = 0;
    SDL_GetWindowSizeInPixels(window, &w, &h);
    swapchain_.extent = swapchain_.logical = VkExtent2D{static_cast<u32>(w > 0 ? w : 1), static_cast<u32>(h > 0 ? h : 1)};
    RF_LOG("renderer: WebGL2 on '%s' (%s), HDR targets %s, canvas %dx%d, batches %u KB", gpu_.props.deviceName,
           gpu_.driverVersionText, hdrFormatName_, w, h, static_cast<u32>(frameBytes_ / 1024));
    return createTargetsGl(swapchain_.logical);
}

void Renderer::shutdown() {
    if (!gl_) return;
    Gl& g = *gl_;
    if (g.context) {
        Gl::Tex* all[] = {&g.scene, &g.pools, &g.agHistory[0], &g.agHistory[1], &g.agExcess, &g.distortion, &g.bg};
        for (Gl::Tex* t : all) Gl::destroyTex(*t);
        for (u32 k = 0; k <= kMaxBloomLevels; ++k) {
            Gl::destroyTex(g.down[k]);
            Gl::destroyTex(g.up[k]);
        }
        if (g.agFbo[0]) glDeleteFramebuffers(2, g.agFbo);
        for (GLuint p : g.prog)
            if (p) glDeleteProgram(p);
        const GLuint buffers[] = {g.dynamicVbo, g.particleVbo, g.glyphVbo, g.glyphIbo, g.staticVbo, g.ubo[0], g.ubo[1], g.ubo[2]};
        for (GLuint b : buffers)
            if (b) glDeleteBuffers(1, &b);
        if (g.sampler) glDeleteSamplers(1, &g.sampler);
        if (g.vao) glDeleteVertexArrays(1, &g.vao);
        SDL_GL_DestroyContext(g.context);
    }
    for (u32 i = 0; i < kGlyphBatches; ++i) {
        std::free(glyphStaging_[i]);
        std::free(glyphKeys_[i]);
        glyphStaging_[i] = nullptr;
        glyphKeys_[i] = nullptr;
    }
    std::free(g.staging);
    std::free(g.ring);
    delete gl_;
    gl_ = nullptr;
}

bool Renderer::createTargetsGl(VkExtent2D logical) {
    Gl& g = *gl_;
    targetsFor_ = logical;
    const auto scaled = [&logical](u32 shift) {
        return VkExtent2D{(logical.width + (1u << shift) - 1) >> shift, (logical.height + (1u << shift) - 1) >> shift};
    };
    const auto make = [](Gl::Tex& t, VkExtent2D e, GLenum internal) { return Gl::makeTex(t, e.width, e.height, internal); };
    if (!make(g.scene, logical, g.hdrInternal) || !make(g.pools, scaled(2), g.hdrInternal)) return false;
    bloomLevels_ = look_->bloomScales < kMaxBloomLevels ? look_->bloomScales : kMaxBloomLevels;
    for (u32 k = 0; k <= kMaxBloomLevels; ++k) {
        Gl::destroyTex(g.down[k]);
        Gl::destroyTex(g.up[k]);
    }
    for (u32 k = 1; k <= bloomLevels_; ++k) {
        if (!make(g.down[k], scaled(k), g.hdrInternal)) return false;
        if (k < bloomLevels_ && !make(g.up[k], scaled(k), g.hdrInternal)) return false;
    }
    solveBloom();
    afterglowLevel_ = bloomLevels_ >= 3 ? 3u : bloomLevels_;
    for (u32 k = 1; k <= bloomLevels_; ++k)
        if (std::fabs(look_->bloomSigmasRefPx[k - 1] - look_->afterglowSourceSigmaRefPx) < 0.01f) afterglowLevel_ = k;
    for (Gl::Tex& t : g.agHistory)
        if (!make(t, scaled(afterglowLevel_), g.hdrInternal)) return false;
    if (!make(g.agExcess, scaled(afterglowLevel_), g.hdrInternal)) return false;
    if (g.agFbo[0]) glDeleteFramebuffers(2, g.agFbo);
    glGenFramebuffers(2, g.agFbo);
    const GLenum both[2] = {GL_COLOR_ATTACHMENT0, GL_COLOR_ATTACHMENT1};
    for (u32 i = 0; i < 2; ++i) {
        glBindFramebuffer(GL_FRAMEBUFFER, g.agFbo[i]);
        glFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, g.agHistory[i].tex, 0);
        glFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT1, GL_TEXTURE_2D, g.agExcess.tex, 0);
        glDrawBuffers(2, both);
        if (glCheckFramebufferStatus(GL_FRAMEBUFFER) != GL_FRAMEBUFFER_COMPLETE) {
            RF_ERR("renderer: the afterglow's two targets cannot be drawn together");
            return false;
        }
    }
    const u32 distShift = tier_.distortionShift ? tier_.distortionShift : 3u;
    if (g.distortionOk && !make(g.distortion, scaled(distShift), GL_RG16F)) g.distortionOk = false;
    if (!g.distortionOk && !make(g.distortion, scaled(distShift), GL_RGBA8)) return false;  // (bound, never drawn into)
    if (!make(g.bg, scaled(tier_.backgroundShift ? tier_.backgroundShift : 2u), g.hdrInternal)) return false;
    glBindFramebuffer(GL_FRAMEBUFFER, 0);
    agParity_ = 0;
    RF_LOG("renderer: targets %ux%u (%s), pools %ux%u, %u bloom levels (tier %u), afterglow %ux%u%s, distortion %ux%u%s",
           logical.width, logical.height, hdrFormatName_, g.pools.w, g.pools.h, bloomLevels_, tier_.bloomLevels, g.agExcess.w,
           g.agExcess.h, tier_.afterglowShift ? "" : " (off)", g.distortion.w, g.distortion.h,
           tier_.distortionShift && g.distortionOk ? "" : " (off)");
    return true;
}

// (as renderer.cpp) Each bloom level's tap offset, so the stack of levels reproduces the look's Gaussian sigmas.
void Renderer::solveBloom() {
    const double refPx = static_cast<double>(targetsFor_.height) / 1080.0;
    double chain = 0.0;
    for (u32 k = 1; k <= bloomLevels_; ++k) {
        const double sigma = look_->bloomSigmasRefPx[k - 1] * refPx;
        double up = 0.0;
        for (u32 j = 1; j <= k; ++j) up += 0.1875 * std::pow(4.0, static_cast<double>(j));
        const double wanted = sigma * sigma - up;
        const double texel2 = std::pow(4.0, static_cast<double>(k - 1));
        const double v = (wanted - chain) / texel2;
        double lo = 0.5, hi = 16.0;
        if (v <= tapVariance(lo)) {
            hi = lo;
        } else {
            for (int it = 0; it < 60; ++it) {
                const double mid = 0.5 * (lo + hi);
                (tapVariance(mid) < v ? lo : hi) = mid;
            }
        }
        tapOffset_[k] = static_cast<float>(hi);
        chain += tapVariance(hi) * texel2;
    }
}

bool Renderer::setTier(const RenderTier& tier) {
    RenderTier t = tier;
    if (t.bloomLevels < 1) t.bloomLevels = 1;
    if (t.bloomLevels > bloomLevels_ && bloomLevels_ > 0) t.bloomLevels = bloomLevels_;
    const bool rebuild = t.afterglowShift != tier_.afterglowShift || t.distortionShift != tier_.distortionShift ||
                         t.backgroundShift != tier_.backgroundShift;
    tier_ = t;
    if (rebuild && gl_ && gl_->scene.tex) return createTargetsGl(targetsFor_);
    return true;
}

void Renderer::resetParticles() {
    markFirst_ = markCount_ = 0;
    particleClock_ = 0.0f;
}

bool Renderer::setGlyphs(const GlyphSet& glyphs) {
    Gl& g = *gl_;
    glyphSet_ = &glyphs;
    const u32 segs = glyphs.segmentCount();
    if (segs * 4 > 65535) {
        RF_ERR("renderer: %u glyph segments exceed 16-bit indices", segs);
        return false;
    }
    u16* idx = static_cast<u16*>(std::malloc(sizeof(u16) * 6 * (segs ? segs : 1)));
    if (!idx) return false;
    for (u32 s = 0; s < segs; ++s) {
        const u16 v = static_cast<u16>(s * 4);
        const u16 quad[6] = {v, static_cast<u16>(v + 1), static_cast<u16>(v + 2), static_cast<u16>(v + 2),
                             static_cast<u16>(v + 1), static_cast<u16>(v + 3)};
        std::memcpy(idx + s * 6, quad, sizeof quad);
    }
    if (!g.glyphVbo) glGenBuffers(1, &g.glyphVbo);
    if (!g.glyphIbo) glGenBuffers(1, &g.glyphIbo);
    glBindVertexArray(g.vao);
    glBindBuffer(GL_ARRAY_BUFFER, g.glyphVbo);
    glBufferData(GL_ARRAY_BUFFER, static_cast<GLsizeiptr>(segs) * 4 * sizeof(GlyphVertexGpu), glyphs.vertices(), GL_STATIC_DRAW);
    glBindBuffer(GL_ELEMENT_ARRAY_BUFFER, g.glyphIbo);  // (the vertex array's own: stays bound)
    glBufferData(GL_ELEMENT_ARRAY_BUFFER, static_cast<GLsizeiptr>(segs) * 6 * sizeof(u16), idx, GL_STATIC_DRAW);
    std::free(idx);
    RF_LOG("renderer: glyph meshes uploaded (%u shapes, %u segments)", glyphs.count(), segs);
    return true;
}

// (as renderer.cpp) One glyph batch sorted by shape, and its runs.
u32 Renderer::sortGlyphs(const GlyphBatch& batch, GlyphInstanceGpu* dst, GlyphRun* runs, u32 maxRuns) {
    const u32 n = batch.count();
    if (!n || !glyphSet_) return 0;
    constexpr u32 kKeys = GlyphSet::kMaxGlyphs * 2;
    u32 counts[kKeys] = {};
    const u16* keys = batch.keys();
    for (u32 i = 0; i < n; ++i) ++counts[keys[i] < kKeys ? keys[i] : 0];
    u32 offsets[kKeys];
    u32 at = 0, runCount = 0;
    for (u32 k = 0; k < kKeys; ++k) {
        offsets[k] = at;
        if (counts[k] && runCount < maxRuns) runs[runCount++] = {k, at, counts[k]};
        at += counts[k];
    }
    const GlyphInstanceGpu* src = batch.data();
    for (u32 i = 0; i < n; ++i) {
        const u32 k = keys[i] < kKeys ? keys[i] : 0;
        std::memcpy(dst + offsets[k]++, src + i, sizeof(GlyphInstanceGpu));
    }
    return runCount;
}

void Renderer::releaseSurface() { capture_.pending = false; }
bool Renderer::restoreSurface() { return true; }

bool Renderer::setStaticScene(const StaticScene& s) {
    Gl& g = *gl_;
    staticInfo_ = s;
    VkDeviceSize at = 0;
    const auto place = [&at](VkDeviceSize bytes) {
        const VkDeviceSize o = at;
        at = (at + bytes + 255) / 256 * 256;
        return o;
    };
    staticCaps_ = place(VkDeviceSize(s.capsuleCount) * sizeof(CapsuleGpu));
    staticSparkles_ = place(VkDeviceSize(s.sparkleCount) * sizeof(GlowGpu));
    staticPools_ = place(VkDeviceSize(s.poolCount) * sizeof(GlowGpu));
    staticTris_ = place(VkDeviceSize(s.triVertexCount) * sizeof(TriVertexGpu));
    staticRims_ = place(VkDeviceSize(s.threatCount) * sizeof(CapsuleGpu));
    staticCores_ = place(VkDeviceSize(s.threatCount) * sizeof(CapsuleGpu));
    if (at == 0) at = 256;
    u8* base = static_cast<u8*>(std::calloc(1, static_cast<size_t>(at)));
    if (!base) return false;
    if (s.capsuleCount) std::memcpy(base + staticCaps_, s.capsules, s.capsuleCount * sizeof(CapsuleGpu));
    if (s.sparkleCount) std::memcpy(base + staticSparkles_, s.sparkles, s.sparkleCount * sizeof(GlowGpu));
    if (s.poolCount) std::memcpy(base + staticPools_, s.pools, s.poolCount * sizeof(GlowGpu));
    if (s.triVertexCount) std::memcpy(base + staticTris_, s.triVertices, s.triVertexCount * sizeof(TriVertexGpu));
    if (s.threatCount) {
        std::memcpy(base + staticRims_, s.threatRims, s.threatCount * sizeof(CapsuleGpu));
        std::memcpy(base + staticCores_, s.threatCores, s.threatCount * sizeof(CapsuleGpu));
    }
    if (!g.staticVbo) glGenBuffers(1, &g.staticVbo);
    glBindBuffer(GL_ARRAY_BUFFER, g.staticVbo);
    glBufferData(GL_ARRAY_BUFFER, static_cast<GLsizeiptr>(at), base, GL_STATIC_DRAW);
    std::free(base);
    if (s.hasBackground) background_ = s.background;
    RF_LOG("renderer: scene file uploaded (%u capsules, %u sparkles, %u pools, %u triangles, %u threat)", s.capsuleCount,
           s.sparkleCount, s.poolCount, s.triVertexCount / 3, s.threatCount);
    return true;
}

bool Renderer::beginFrame(FrameDraw& draw) {
    if (fatal_ || !gl_) return false;
    const u64 t0 = nowNs();
    int w = 0, h = 0;
    SDL_GetWindowSizeInPixels(window_, &w, &h);
    if (w <= 0 || h <= 0) return false;
    if (rebuildPending_ || static_cast<u32>(w) != targetsFor_.width || static_cast<u32>(h) != targetsFor_.height) {
        swapchain_.extent = swapchain_.logical = VkExtent2D{static_cast<u32>(w), static_cast<u32>(h)};
        if (static_cast<u32>(w) != targetsFor_.width || static_cast<u32>(h) != targetsFor_.height) {
            if (!createTargetsGl(swapchain_.logical)) {
                fatal_ = true;
                return false;
            }
        }
        rebuildPending_ = false;
        ++rebuilds_;
    }
    timings_.fenceStart = timings_.fenceEnd = timings_.acquireEnd = t0;
    timings_.fenceWaitNs = timings_.acquireNs = 0;

    u8* base = gl_->staging;
    draw.scene.begin(reinterpret_cast<CapsuleGpu*>(base + regScene_.offset), regScene_.capacity);
    draw.sparkles.begin(reinterpret_cast<GlowGpu*>(base + regSparkles_.offset), regSparkles_.capacity);
    draw.pools.begin(reinterpret_cast<GlowGpu*>(base + regPools_.offset), regPools_.capacity);
    draw.glass.begin(reinterpret_cast<TriVertexGpu*>(base + regTris_.offset), regTris_.capacity);
    draw.threatRims.begin(reinterpret_cast<CapsuleGpu*>(base + regRims_.offset), regRims_.capacity);
    draw.threatCores.begin(reinterpret_cast<CapsuleGpu*>(base + regCores_.offset), regCores_.capacity);
    draw.hud.begin(reinterpret_cast<CapsuleGpu*>(base + regHud_.offset), regHud_.capacity);
    draw.under.begin(reinterpret_cast<CapsuleGpu*>(base + regUnder_.offset), regUnder_.capacity);
    draw.glyphs.begin(glyphStaging_[0], glyphKeys_[0], regGlyphs_.capacity);
    draw.threatGlyphRims.begin(glyphStaging_[1], glyphKeys_[1], regThreatGlyphRims_.capacity);
    draw.threatGlyphCores.begin(glyphStaging_[2], glyphKeys_[2], regThreatGlyphCores_.capacity);
    draw.priorityShipCores.begin(glyphStaging_[3], glyphKeys_[3], regPriorityShips_.capacity);

    // (as renderer.cpp) Spark ring: slots born more than a life (plus a margin) ago may be reused.
    while (markCount_ > 0 && (spawnMarks_[markFirst_].time < particleClock_ - (particleLife_ + 0.25f) || markCount_ >= kSpawnMarks)) {
        markFirst_ = (markFirst_ + 1) % kSpawnMarks;
        --markCount_;
    }
    const u64 oldestTotal = markCount_ ? spawnMarks_[markFirst_].total : spawnedTotal_;
    const u64 inUse = spawnedTotal_ - oldestTotal;
    ring_.free_ = inUse + 1 < ring_.cap_ ? static_cast<u32>(ring_.cap_ - 1 - inUse) : 0u;
    ring_.count_ = 0;
    ring_.dropped_ = 0;
    frameStartHead_ = ring_.head_;
    draw.particles = &ring_;
    timings_.beginEnd = nowNs();
    return true;
}

bool Renderer::endFrame(const FrameDraw& draw, const FrameParams& params, bool capture) {
    timings_.recordStart = nowNs();
    Gl& g = *gl_;
    if (capture) RF_WARN("renderer: no screenshots in the browser build");
    const VkExtent2D extent = swapchain_.extent;
    const VkExtent2D logical = swapchain_.logical;
    const LookVariant& lv = *params.look;
    const float W = float(logical.width), H = float(logical.height);
    const float cs = H / staticInfo_.canvasH;
    const float cox = 0.5f * (W - staticInfo_.canvasW * cs);
    const float refPx = H / 1080.0f;

    // (as renderer.cpp) Sparks: where this frame's births start; the live range is everything born within a life.
    if (markCount_ >= kSpawnMarks) {
        markFirst_ = (markFirst_ + 1) % kSpawnMarks;
        --markCount_;
    }
    spawnMarks_[(markFirst_ + markCount_) % kSpawnMarks] = {frameStartHead_, params.particleTime, spawnedTotal_};
    ++markCount_;
    spawnedTotal_ += ring_.count_;
    particleClock_ = params.particleTime;
    particleLife_ = params.particleMaxLife;
    u32 liveFirst = ring_.head_, liveCount = 0;
    for (u32 i = 0; i < markCount_; ++i) {
        const SpawnMark& m = spawnMarks_[(markFirst_ + i) % kSpawnMarks];
        if (m.time >= params.particleTime - params.particleMaxLife) {
            liveFirst = m.head;
            liveCount = static_cast<u32>(spawnedTotal_ - m.total);
            break;
        }
    }
    lastLiveParticles_ = liveCount;

    // Glyph instances grouped by shape into the frame's memory, then every batch's used part uploaded.
    u8* frameMem = g.staging;
    glyphRunCount_[0] = sortGlyphs(draw.glyphs, reinterpret_cast<GlyphInstanceGpu*>(frameMem + regGlyphs_.offset), glyphRuns_[0],
                                   kMaxGlyphRuns);
    glyphRunCount_[1] = sortGlyphs(draw.threatGlyphRims, reinterpret_cast<GlyphInstanceGpu*>(frameMem + regThreatGlyphRims_.offset),
                                   glyphRuns_[1], kMaxGlyphRuns);
    glyphRunCount_[2] = sortGlyphs(draw.threatGlyphCores,
                                   reinterpret_cast<GlyphInstanceGpu*>(frameMem + regThreatGlyphCores_.offset), glyphRuns_[2],
                                   kMaxGlyphRuns);
    glyphRunCount_[3] = sortGlyphs(draw.priorityShipCores, reinterpret_cast<GlyphInstanceGpu*>(frameMem + regPriorityShips_.offset),
                                   glyphRuns_[3], kMaxGlyphRuns);
    lastGlyphs_ = draw.glyphs.count();

    glBindVertexArray(g.vao);
    glBindBuffer(GL_ARRAY_BUFFER, g.dynamicVbo);
    glBufferData(GL_ARRAY_BUFFER, static_cast<GLsizeiptr>(frameBytes_), nullptr, GL_STREAM_DRAW);  // (a fresh store each frame)
    const auto upload = [&](const Region& r, u32 count, size_t stride) {
        if (count) glBufferSubData(GL_ARRAY_BUFFER, static_cast<GLintptr>(r.offset), static_cast<GLsizeiptr>(count * stride), frameMem + r.offset);
    };
    upload(regScene_, draw.scene.count(), sizeof(CapsuleGpu));
    upload(regSparkles_, draw.sparkles.count(), sizeof(GlowGpu));
    upload(regPools_, draw.pools.count(), sizeof(GlowGpu));
    upload(regTris_, draw.glass.count(), sizeof(TriVertexGpu));
    upload(regRims_, draw.threatRims.count(), sizeof(CapsuleGpu));
    upload(regCores_, draw.threatCores.count(), sizeof(CapsuleGpu));
    upload(regHud_, draw.hud.count(), sizeof(CapsuleGpu));
    upload(regUnder_, draw.under.count(), sizeof(CapsuleGpu));
    upload(regGlyphs_, draw.glyphs.count(), sizeof(GlyphInstanceGpu));
    upload(regThreatGlyphRims_, draw.threatGlyphRims.count(), sizeof(GlyphInstanceGpu));
    upload(regThreatGlyphCores_, draw.threatGlyphCores.count(), sizeof(GlyphInstanceGpu));
    upload(regPriorityShips_, draw.priorityShipCores.count(), sizeof(GlyphInstanceGpu));
    // This frame's sparks (born from frameStartHead_ on, the ring wrapping at its end).
    if (ring_.count_) {
        glBindBuffer(GL_ARRAY_BUFFER, g.particleVbo);
        const u32 first = frameStartHead_, n = ring_.count_;
        const u32 run = first + n <= ring_.cap_ ? n : ring_.cap_ - first;
        glBufferSubData(GL_ARRAY_BUFFER, static_cast<GLintptr>(first) * sizeof(ParticleGpu), run * sizeof(ParticleGpu), g.ring + first);
        if (run < n) glBufferSubData(GL_ARRAY_BUFFER, 0, (n - run) * sizeof(ParticleGpu), g.ring);
    }
    for (u32 k = 0; k < kUboKinds; ++k) {
        glBindBuffer(GL_UNIFORM_BUFFER, g.ubo[k]);
        glBufferData(GL_UNIFORM_BUFFER, kUboBytes, nullptr, GL_DYNAMIC_DRAW);  // (a fresh store each frame)
        g.uboAt[k] = 0;
    }

    GeoPush geo{};
    geo.view[0] = W;
    geo.view[1] = H;
    geo.view[2] = 2.0f / W;
    geo.view[3] = 2.0f / H;
    std::memcpy(geo.rot, kIdentity, sizeof geo.rot);
    const auto pushRaw = [&]() { g.push(kUboGeo, &geo, sizeof geo); };
    const auto glowMisc = [&](float poolLevel, float poolThreshold) {
        geo.misc[0] = look_->glowCutoffRadii;
        geo.misc[1] = look_->glowRadiusOverSigma;
        geo.misc[2] = poolLevel;
        geo.misc[3] = poolThreshold;
    };
    glowMisc(1.0f, 1e9f);
    const auto pushGeo = [&](bool content, float lineWidth) {
        geo.xform[0] = content ? cs : 1.0f;
        geo.xform[1] = content ? cox : 0.0f;
        geo.xform[2] = 0.0f;
        geo.xform[3] = lineWidth;
        pushRaw();
    };
    const auto pushWorld = [&](const WorldView& v, float lineWidth) {
        geo.xform[0] = v.scale;
        geo.xform[1] = v.offsetX;
        geo.xform[2] = v.offsetY;
        geo.xform[3] = refPx * lineWidth;
        pushRaw();
    };
    const auto glyphMisc = [&]() {
        geo.misc[0] = 0.5f * look_->enemy.ornamentWidth;
        geo.misc[1] = 0.5f * look_->enemy.coreWidth;
        geo.misc[2] = look_->enemy.ornamentIntensityOfHull;
        geo.misc[3] = look_->enemy.coreIntensityOfHull;
        geo.extra0[0] = params.accent.x;
        geo.extra0[1] = params.accent.y;
        geo.extra0[2] = params.accent.z;
        geo.extra0[3] = params.enemySwell;
    };
    const GLintptr dyn = 0;  // (the dynamic buffer holds one frame: its regions start at their offsets)
    const auto glyphRuns = [&](u32 batch, VkDeviceSize regionOffset) {
        const u32 runCount = glyphRunCount_[batch];
        if (!runCount || !glyphSet_) return;
        for (u32 r = 0; r < runCount; ++r) {
            const GlyphRun& run = glyphRuns_[batch][r];
            const GlyphDef& def = glyphSet_->def(run.key / 2);
            const u32 segs = (run.key & 1u) ? def.hullCount : def.segmentCount;
            if (!segs) continue;
            glBindBuffer(GL_ARRAY_BUFFER, g.glyphVbo);
            constexpr GLsizei vs = sizeof(GlyphVertexGpu);
            attrib(0, 4, GL_FLOAT, false, vs, offsetof(GlyphVertexGpu, x0), 0);
            attrib(1, 4, GL_HALF_FLOAT, false, vs, offsetof(GlyphVertexGpu, info), 0);
            glBindBuffer(GL_ARRAY_BUFFER, g.dynamicVbo);
            constexpr GLsizei is = sizeof(GlyphInstanceGpu);
            const GLintptr base = dyn + static_cast<GLintptr>(regionOffset) + static_cast<GLintptr>(run.first) * is;
            attrib(2, 2, GL_FLOAT, false, is, base + offsetof(GlyphInstanceGpu, x), 1);
            attrib(3, 4, GL_HALF_FLOAT, false, is, base + offsetof(GlyphInstanceGpu, rot), 1);
            attrib(4, 4, GL_HALF_FLOAT, false, is, base + offsetof(GlyphInstanceGpu, shape), 1);
            attrib(5, 4, GL_UNSIGNED_BYTE, true, is, base + offsetof(GlyphInstanceGpu, a), 1);
            attrib(6, 4, GL_UNSIGNED_BYTE, true, is, base + offsetof(GlyphInstanceGpu, b), 1);
            glDrawElementsInstanced(GL_TRIANGLES, static_cast<GLsizei>(segs * 6), GL_UNSIGNED_SHORT,
                                    reinterpret_cast<const void*>(static_cast<uintptr_t>(def.firstSegment) * 6 * sizeof(u16)),
                                    static_cast<GLsizei>(run.count));
        }
    };

    // ---- Scene: lines, glyphs, sparks, sparkles, glass (additive HDR, full resolution)
    Gl::target(g.scene, true);
    g.use(kProgCapsule, Blend::Add);
    pushGeo(true, lv.lineWidth);
    g.capsules(g.staticVbo, static_cast<GLintptr>(staticCaps_), staticInfo_.capsuleCount);
    pushGeo(false, lv.lineWidth);
    g.capsules(g.dynamicVbo, dyn + static_cast<GLintptr>(regScene_.offset), draw.scene.count());
    if (glyphRunCount_[0]) {
        g.use(kProgGlyph, Blend::Add);
        glyphMisc();
        pushWorld(params.world, lv.lineWidth);
        glyphRuns(0, regGlyphs_.offset);
    }
    if (liveCount) {
        g.use(kProgParticle, Blend::Add);
        geo.misc[0] = params.particleTime;
        geo.misc[1] = look_->boom.streakSeconds;
        geo.misc[2] = look_->boom.streakMaxWu;
        geo.misc[3] = look_->flareFadeExponent;
        geo.extra0[0] = params.dimAt.x;
        geo.extra0[1] = params.dimAt.y;
        geo.extra0[2] = params.dimRadius;
        geo.extra0[3] = params.dimFactor;
        pushWorld(params.world, lv.lineWidth);
        const u32 firstRun = liveFirst + liveCount <= ring_.cap_ ? liveCount : ring_.cap_ - liveFirst;
        g.sparks(liveFirst, firstRun);
        if (firstRun < liveCount) g.sparks(0, liveCount - firstRun);
    }
    g.use(kProgGlow, Blend::Add);
    glowMisc(1.0f, 1e9f);
    pushGeo(true, 1.0f);
    g.glows(g.staticVbo, static_cast<GLintptr>(staticSparkles_), staticInfo_.sparkleCount);
    pushGeo(false, 1.0f);
    g.glows(g.dynamicVbo, dyn + static_cast<GLintptr>(regSparkles_.offset), draw.sparkles.count());
    g.use(kProgTri, Blend::Add);
    pushGeo(true, 1.0f);
    g.tris(g.staticVbo, static_cast<GLintptr>(staticTris_), staticInfo_.triVertexCount);
    pushGeo(false, 1.0f);
    g.tris(g.dynamicVbo, dyn + static_cast<GLintptr>(regTris_.offset), draw.glass.count());
    lastCapsules_ = staticInfo_.capsuleCount + draw.scene.count();

    // ---- Pools: soft light of 16 ref px and up at quarter resolution
    Gl::target(g.pools, true);
    g.use(kProgGlow, Blend::Add);
    glowMisc(lv.poolLevel, 0.0f);
    pushGeo(true, 1.0f);
    g.glows(g.staticVbo, static_cast<GLintptr>(staticPools_), staticInfo_.poolCount);
    pushGeo(false, 1.0f);
    g.glows(g.dynamicVbo, dyn + static_cast<GLintptr>(regPools_.offset), draw.pools.count());
    attribsOff(0);

    // ---- Composite constants (renderer.cpp writes them before its submission; here before the passes that read them)
    CompositeUbo ubo{};
    ubo.view[0] = W;
    ubo.view[1] = H;
    ubo.view[2] = 1.0f / W;
    ubo.view[3] = 1.0f / H;
    const Background& bg = background_;
    const bool canvas = staticInfo_.hasBackground;
    ubo.bgEdge[0] = bg.edge.x;
    ubo.bgEdge[1] = bg.edge.y;
    ubo.bgEdge[2] = bg.edge.z;
    ubo.bgEdge[3] = lv.bgLevel;
    ubo.bgCentre[0] = bg.centre.x;
    ubo.bgCentre[1] = bg.centre.y;
    ubo.bgCentre[2] = bg.centre.z;
    ubo.bgCentre[3] = bg.power;
    ubo.bgShape[0] = bg.cx;
    ubo.bgShape[1] = bg.cy;
    ubo.bgShape[2] = bg.radius;
    ubo.bgShape[3] = canvas ? staticInfo_.canvasW / staticInfo_.canvasH : W / H;
    ubo.canvas[0] = canvas ? cs : 1.0f;
    ubo.canvas[1] = canvas ? cox : 0.0f;
    ubo.canvas[2] = 0.0f;
    ubo.canvas[3] = canvas ? staticInfo_.canvasH : H;
    ubo.tone[0] = lv.exposure * params.exposurePump;
    ubo.tone[1] = 1.0f / (lv.whitePoint * lv.whitePoint);
    ubo.tone[2] = lv.bleed;
    ubo.tone[3] = look_->bleedStart;
    ubo.tone2[0] = 1.0f / (look_->bleedEnd - look_->bleedStart);
    const u32 levels = tier_.bloomLevels < bloomLevels_ ? tier_.bloomLevels : bloomLevels_;
    const bool bloomOn = params.bloom && levels >= 2;
    const float bloomStrength = bloomOn ? lv.bloom * params.bloomPump : 0.0f;
    const bool gather = bloomStrength > 1e-4f;
    const float compositeBloom = gather ? bloomStrength : 1.0f;
    const bool afterglowOn = params.afterglow && bloomOn && levels >= afterglowLevel_ && tier_.afterglowShift > 0 && lv.afterglowMs > 0.0f;
    const bool distortionOn = g.distortionOk && tier_.distortionShift > 0 && (params.ringCount > 0 || params.wellCount > 0);
    ubo.tone2[1] = compositeBloom;
    ubo.tone2[2] = 1.0f;  // the canvas does not encode: the shader does
    ubo.tone2[3] = params.dither ? 1.0f : 0.0f;
    ubo.vignette[0] = params.vignetteAmount >= 0.0f ? params.vignetteAmount : look_->vignetteAmount;
    ubo.vignette[1] = look_->vignetteInner;
    ubo.vignette[2] = look_->vignetteOuter;
    ubo.vignette[3] = params.vignette ? 1.0f : 0.0f;
    ubo.post[0] = afterglowOn ? lv.afterglowStrength * params.afterglowGain : 0.0f;
    ubo.post[1] = params.aberration && tier_.aberration ? 1.0f : 0.0f;
    ubo.post[2] = look_->aberrationOfDistortion;
    ubo.post[3] = distortionOn ? 1.0f : 0.0f;
    ubo.post2[0] = look_->aberrationCornerRefPx * refPx;
    ubo.post2[1] = params.aberrationSnarePx;
    ubo.post2[2] = clampf(params.drain, 0.0f, 1.0f);
    ubo.grade[0] = look_->gradeSaturation;
    ubo.grade[1] = look_->gradeVibrance;
    ubo.grade[2] = look_->gradeContrast;
    ubo.grade[3] = (look_->gradeSaturation != 1.0f || look_->gradeVibrance != 0.0f || look_->gradeContrast != 0.0f) ? 1.0f : 0.0f;
    const u32 rings = params.ringCount < 8 ? params.ringCount : 8;
    const u32 wells = params.wellCount < 4 ? params.wellCount : 4;
    ubo.dcount[0] = static_cast<float>(rings);
    ubo.dcount[1] = static_cast<float>(wells);
    for (u32 i = 0; i < rings; ++i) {
        const DistortionRing& r = params.rings[i];
        ubo.ring[2 * i][0] = r.x;
        ubo.ring[2 * i][1] = r.y;
        ubo.ring[2 * i][2] = r.radius;
        ubo.ring[2 * i][3] = r.width > 0.0f ? r.width / 2.3548f : 1.0f;
        ubo.ring[2 * i + 1][0] = r.amount;
    }
    for (u32 i = 0; i < wells; ++i) {
        const DistortionWell& w = params.wells[i];
        ubo.well[2 * i][0] = w.x;
        ubo.well[2 * i][1] = w.y;
        ubo.well[2 * i][2] = w.peakRadius;
        ubo.well[2 * i][3] = w.goneRadius > w.peakRadius ? w.goneRadius : w.peakRadius + 1.0f;
        ubo.well[2 * i + 1][0] = w.amount;
    }
    ubo.nebCount[0] = static_cast<float>(bg.cloudCount);
    ubo.nebCount[1] = static_cast<float>(params.frameIndex & 0xFFFFu);
    for (u32 i = 0; i < bg.cloudCount && i < 8; ++i) {
        const Background::Cloud& c = bg.clouds[i];
        const float sigma = c.radius * look_->nebulaSigmaOverRadius;
        ubo.neb[2 * i][0] = c.x;
        ubo.neb[2 * i][1] = c.y;
        ubo.neb[2 * i][2] = sigma;
        ubo.neb[2 * i][3] = c.radius * 1.3f;
        ubo.neb[2 * i + 1][0] = c.colour.x;
        ubo.neb[2 * i + 1][1] = c.colour.y;
        ubo.neb[2 * i + 1][2] = c.colour.z;
    }
    g.push(kUboComposite, &ubo, sizeof ubo);

    PostPush post{};
    std::memcpy(post.rot, kIdentity, sizeof post.rot);
    const auto pushPost = [&]() { g.push(kUboPost, &post, sizeof post); };

    // ---- Background: gradient and clouds at low resolution
    Gl::target(g.bg, true);
    g.use(kProgBackground, Blend::None);
    pushPost();
    g.fullscreen();

    // ---- Bloom pyramid: blur-and-halve down to W/2^L
    float weights[kMaxBloomLevels + 1] = {};
    float weightSum = 0.0f;
    for (u32 k = 1; k <= levels; ++k) weightSum += lv.bloomWeights[k - 1];
    for (u32 k = 1; k <= levels; ++k) weights[k] = weightSum > 0.0f ? lv.bloomWeights[k - 1] / weightSum : 0.0f;
    if (bloomOn) {
        g.use(kProgBloomDown, Blend::None);
        for (u32 k = 1; k <= levels; ++k) {
            const Gl::Tex& src = k == 1 ? g.scene : g.down[k - 1];
            Gl::target(g.down[k], true);
            g.bind(0, src);
            g.bind(1, g.pools);
            post.p0[0] = tapOffset_[k] / float(src.w);
            post.p0[1] = tapOffset_[k] / float(src.h);
            post.p0[2] = k == 1 ? 1.0f : 0.0f;
            post.p0[3] = 0.0f;
            pushPost();
            g.fullscreen();
        }
    }

    // ---- Afterglow: history = max(source, previous x decay), re-aimed by the camera; the excess the composite adds
    if (afterglowOn) {
        glBindFramebuffer(GL_FRAMEBUFFER, g.agFbo[agParity_]);
        glViewport(0, 0, static_cast<GLsizei>(g.agExcess.w), static_cast<GLsizei>(g.agExcess.h));
        g.use(kProgAfterglow, Blend::None);
        g.bind(0, g.down[afterglowLevel_]);
        g.bind(1, g.agHistory[1 - agParity_]);
        post.p0[0] = params.cameraScale > 1e-6f ? params.cameraScale : 1.0f;
        post.p0[1] = params.cameraShiftX;
        post.p0[2] = params.cameraShiftY;
        post.p0[3] = std::exp(-params.dtSeconds * 1000.0f / lv.afterglowMs);
        post.p1[0] = W;
        post.p1[1] = H;
        post.p1[2] = 1.0f / W;
        post.p1[3] = 1.0f / H;
        post.p2[0] = look_->afterglowKnee;
        pushPost();
        g.fullscreen();
        std::memset(post.p1, 0, sizeof post.p1);
        std::memset(post.p2, 0, sizeof post.p2);
    }

    // ---- Bloom up, ending in the pass that gathers the pools, the afterglow excess and the background
    if (bloomOn) {
        g.use(kProgBloomUp, Blend::None);
        for (u32 k = levels - 1; k >= 2; --k) {
            const bool first = k + 1 == levels;
            Gl::target(g.up[k], true);
            g.bind(0, first ? g.down[levels] : g.up[k + 1]);
            g.bind(1, g.down[k]);
            post.p0[0] = first ? weights[k + 1] : 1.0f;
            post.p0[1] = weights[k];
            post.p0[2] = 0.0f;
            post.p0[3] = 0.0f;
            pushPost();
            g.fullscreen();
        }
    }
    Gl::target(g.up[1], true);
    g.use(kProgBloomFinal, Blend::None);
    g.bind(0, levels <= 2 ? g.down[2] : g.up[2]);
    g.bind(1, g.down[1]);
    g.bind(2, g.pools);
    g.bind(4, g.agExcess);
    g.bind(6, g.bg);
    post.p0[0] = gather ? (levels <= 2 ? weights[2] : 1.0f) : 0.0f;
    post.p0[1] = gather ? weights[1] : 0.0f;
    post.p0[2] = 1.0f / compositeBloom;
    post.p0[3] = afterglowOn ? lv.afterglowStrength * params.afterglowGain / compositeBloom : 0.0f;
    post.p1[0] = lv.bgLevel / compositeBloom;
    post.p1[1] = post.p1[2] = post.p1[3] = 0.0f;
    pushPost();
    g.fullscreen();

    // ---- Distortion field at W/8 or W/4
    if (distortionOn) {
        Gl::target(g.distortion, false);
        g.use(kProgDistort, Blend::None);
        pushPost();
        g.fullscreen();
    }

    // ---- Composite into the canvas (turned over: kFlipY), then the threat layer and the HUD after tone mapping
    glBindFramebuffer(GL_FRAMEBUFFER, 0);
    glViewport(0, 0, static_cast<GLsizei>(extent.width), static_cast<GLsizei>(extent.height));
    g.use(kProgComposite, Blend::None);
    g.bind(0, g.scene);
    g.bind(1, g.pools);
    g.bind(2, bloomLevels_ > 1 ? g.up[1] : g.down[1]);
    g.bind(4, g.agExcess);
    g.bind(5, g.distortion);
    g.bind(6, g.bg);
    std::memcpy(post.rot, kFlipY, sizeof post.rot);
    pushPost();
    g.fullscreen();

    std::memcpy(geo.rot, kFlipY, sizeof geo.rot);
    geo.extra1[3] = params.threatLevel < 0.999f ? std::fmax(params.threatLevel, 0.01f) : 0.0f;
    const auto threatGlyphs = [&](u32 batch, VkDeviceSize offset) {
        if (!glyphRunCount_[batch]) return;
        g.use(kProgGlyph, Blend::Over, 1.0f);
        glyphMisc();
        pushWorld(params.worldThreat, 1.0f);
        glyphRuns(batch, offset);
    };
    g.use(kProgCapsule, Blend::Over, 1.0f);
    pushGeo(true, 1.0f);
    g.capsules(g.staticVbo, static_cast<GLintptr>(staticRims_), staticInfo_.threatCount);
    pushGeo(false, 1.0f);
    g.capsules(g.dynamicVbo, dyn + static_cast<GLintptr>(regRims_.offset), draw.threatRims.count());
    threatGlyphs(1, regThreatGlyphRims_.offset);
    threatGlyphs(3, regPriorityShips_.offset);  // ships' cores before the threats' (look.md §9)
    g.use(kProgCapsule, Blend::Over, 1.0f);
    pushGeo(true, 1.0f);
    g.capsules(g.staticVbo, static_cast<GLintptr>(staticCores_), staticInfo_.threatCount);
    pushGeo(false, 1.0f);
    g.capsules(g.dynamicVbo, dyn + static_cast<GLintptr>(regCores_.offset), draw.threatCores.count());
    threatGlyphs(2, regThreatGlyphCores_.offset);
    geo.extra1[3] = 0.0f;
    if (draw.under.count()) {
        g.use(kProgCapsule, Blend::Over, 1.0f);
        pushGeo(false, 1.0f);
        g.capsules(g.dynamicVbo, dyn + static_cast<GLintptr>(regUnder_.offset), draw.under.count());
    }
    g.use(kProgCapsule, Blend::Add, 1.0f);
    pushGeo(false, 1.0f);
    g.capsules(g.dynamicVbo, dyn + static_cast<GLintptr>(regHud_.offset), draw.hud.count());
    attribsOff(0);
    if (afterglowOn) agParity_ ^= 1u;

    // The browser shows the canvas when this frame's callback returns.
    timings_.recordEnd = timings_.submitEnd = timings_.presentStart = timings_.presentEnd = nowNs();
    timings_.presentNs = 0;
    ++frameCounter_;
    return true;
}

bool Renderer::saveCapture(const char*) {
    RF_WARN("renderer: no screenshots in the browser build");
    return false;
}

}  // namespace rf

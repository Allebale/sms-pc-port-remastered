// OpenGL 3.3 backend: EFB as an FBO, batched primitive submission, GL state
// derived from the BP/XF registers, EFB copies (display and texture) and XFB
// presentation.
#include "gx_internal.h"
#include "gl_funcs.h"
#include "gx_glcache.h"
#include "gx_glthread.h"
#include "gx_nis_coef.h"
#include "sms_gx/gx_pc.h"

#include <math.h>
#include <algorithm>
#include <chrono>
#include <stdio.h>
#include <stdlib.h>
#include <time.h>
#include <string.h>
#include <atomic>
#include <unordered_map>

namespace gx {

uint32_t g_statTexUploads, g_statShaderCompiles;
uint64_t g_statTexHashBytes, g_statTexInvalidates;
namespace gl {
extern uint64_t g_statGlCalls;
void logTopCalls(uint32_t frames);
}
extern double g_decodeSeconds;
static GXPCStats s_stats;
void shaderShutdown();
void invalidateOverlay();

// SMS_GX_STATS=n: every n display frames, log draws, uploads and the wall time
// spent inside sms_gx (flushes, texture decode, copies) against the frame time.
static double s_gxSeconds = 0, s_texSeconds = 0, s_copySeconds = 0, s_peekSeconds = 0;
double g_flushSeconds = 0;  // in flushBatch (read by the vertex loader timer)
static double s_waitSeconds = 0;  // blocked on the GPU
double g_presentSeconds = 0, g_swapSeconds = 0;  // GXPC_Present (gx_platform.cpp)
// GXPC_Present's waits for the GL thread, and the part of them that was the
// frame's queued work rather than presenting
double g_presentWaited = 0, g_presentDrain = 0;
static double (*s_idleClock)(void) = nullptr;
static double nowSeconds() { return monoSeconds(); }
// The breakdown timers (textures, draws, copies, peeks, GPU waits, the vertex
// loader) run with SMS_GX_STATS or SMS_GX_HITCH_MS or while the overlay is
// open (GXPC_SetDetailedTimers). Otherwise only the overall sms_gx time is
// measured; the others cost a clock read per texture bind and per primitive.
static bool statsEnv() {
    const char* e = getenv("SMS_GX_STATS");
    return (e && atoi(e) > 0) || getenv("SMS_GX_HITCH_MS");
}
bool g_gxStats = statsEnv();
struct GxTimer {
    double* acc;
    double t0;
    explicit GxTimer(double* a = &s_gxSeconds) : acc(a == &s_gxSeconds || g_gxStats ? a : nullptr),
                                                 t0(acc ? nowSeconds() : 0) {}
    ~GxTimer() {
        if (acc) *acc += nowSeconds() - t0;
    }
};

enum { EFB_W = 640, EFB_H = 528 };

// The internal resolution: the EFB is s_scale times the GameCube's. FSR 1's
// modes make it fractional; EFB rectangles map through scaled() edge by edge,
// so pieces that meet on the GameCube still meet.
static float s_scale = 1;
static int scaled(int v) { return int(lroundf(float(v) * s_scale)); }
float efbScale() { return s_scale; }

// Widescreen (GXPC_SetWidescreen): the EFB is s_efbW = 640 * s_wide wide,
// rounded up to an even width, while the game keeps working in 640-wide
// coordinates, which each draw, copy and peek maps into it (XMap: x' = a * x
// + b, clip x scaled by clip):
//   stretched (a = s_stretch, s_efbW / 640, so the whole EFB and not a column
//     short of it): the game camera, which the widescreen patch
//     widens itself, 2D that spans the whole width (fades, screen copies
//     drawn back), full-width copies and clears, peeks;
//   centred (b = s_ox): 2D and 3D that cover part of the screen (the HUD).
// A full-screen perspective draw whose projection the game did not widen
// (title, file select, cutscene overlays) is stretched with its clip x
// scaled by 1 / s_stretch: its field of view widens, and what the game placed
// at x lands on x + s_ox, beside the centred HUD.
static float s_wide = 1.0f, s_stretch = 1.0f;
static int s_efbW = EFB_W, s_ox = 0;
struct XMap {
    float a = 1, b = 0, clip = 1;
};
static XMap s_xmap;
// Draw Shadows Together (GXPC_ShadowTogether): solid batches' casts into the sun's maps are kept
// and drawn in one go (shadowReplay), not each right after its batch: the framebuffer, program and
// state are then switched once, not twice a batch. Each needs only what its vertex shader reads:
// the batch's XF block and vertices (in the stream or the arena, drawn before either starts over)
// and its default matrices.
struct CastRange {
    GLuint vao;
    size_t iOff;
    GLsizei count;
    GLint base;
};
struct CastRec {
    const struct ShaderProgram* csp;
    size_t xfOffset;
    uint32_t mtx[3];
    uint32_t first, count;  // its ranges in s_castRanges
    bool vtxMtx, nearOnly;
};
static std::vector<CastRec> s_castRecs;
static std::vector<CastRange> s_castRanges;
static bool s_castTogether, s_castReplay;
static void shadowReplay();
static const size_t kXfBlockWords = 736;
static size_t s_xfOffset = 0;                         // the stream's XF block bound now
static uint32_t s_defMtxSet[3] = {~0u, ~0u, ~0u};     // attribute 14's constant, as set
// GXPC_SetSplitView (split-screen co-op): while on, everything drawn lands in
// a part of the frame, as if that part were the whole: viewports, scissors,
// EFB copies and their clears, and peeks are moved and scaled into it, after
// the widescreen mapping. x, y in widened-EFB pixels; sx, sy the part's share
// of the frame's width and height.
struct SplitView {
    bool on = false;
    float x = 0, y = 0, sx = 1, sy = 1;
};
static SplitView s_split;
static float splitX(float x) { return s_split.on ? s_split.x + x * s_split.sx : x; }
static float splitY(float y) { return s_split.on ? s_split.y + y * s_split.sy : y; }
// A scissor's columns (game x and width) in the EFB: into a draw's widescreen
// mapping (the whole width stays whole), then a split view's part of the
// frame, each rounded out to whole EFB pixels.
static void scissorColumns(int& left, int& sw, const XMap& m) {
    if (s_efbW != EFB_W) {
        if (left <= 0 && left + sw >= EFB_W) {
            left = 0;
            sw = s_efbW;
        } else {
            int l = int(floorf(float(left) * m.a + m.b)), r = int(ceilf(float(left + sw) * m.a + m.b));
            left = l;
            sw = r - l;
        }
    }
    if (s_split.on) {
        int l = int(floorf(splitX(float(left)))), r = int(ceilf(splitX(float(left + sw))));
        left = l;
        sw = r - l;
    }
}
static bool s_stretch2D = false;  // GXPC_SetStretch2D: the game's faders
static bool s_wide2D = false;     // GXPC_SetWide2D: 2D the game laid out past the 4:3 edges (the map)
// SMS_WIDESCREEN_HUD=edges: while the game draws its gameplay HUD
// (GXPC_SetHud), a piece in the left third of the 4:3 frame goes to the left
// edge of the wide one and one in the right third to the right edge; the
// middle stays centred. A piece is the outermost J2D pane being drawn that
// is narrower than three quarters of the screen (wider ones are the HUD's
// screen-sized containers), with everything in it (GXPC_HudPaneBegin), or
// else a draw on its own.
// SMS_WIDESCREEN_HUD=edges, or the settings menu's Screen Icons At Edges, is s_hudWanted; it
// applies only in widescreen, and s_hudEdges is what is in force.
static bool s_hudWanted = false, s_hudEdges = false, s_hud = false;
struct HudPane {
    float x1, x2;
};
static std::vector<HudPane> s_hudPanes;  // the J2D panes being drawn, outermost first
static float s_hudAnchor = -1.0f;        // the piece's centre (game x), -1 for none

static float hudOffset(float at) {
    if (at < float(EFB_W) / 3) return 0.0f;
    if (at > float(EFB_W) * 2 / 3) return float(2 * s_ox);
    return float(s_ox);
}
// the offset of a centred draw whose own centre is at game x `at`
static float centredOffset(float at) {
    if (!s_hud) return float(s_ox);
    return hudOffset(s_hudAnchor >= 0.0f ? s_hudAnchor : at);
}
// the game camera's aspect (TMarDirector: video width 660 * 0.91346 / 448)
static const float kCamAspect = 660.0f * 0.91346145f / 448.0f;
static GLuint s_efbFbo, s_efbColor, s_efbDepth;
// SMS_MSAA=n: the game draws into s_efbFbo, built from multisampled
// renderbuffers; every read of the EFB (copies, peeks) first resolves it into
// s_efbResolveFbo, which holds s_efbColor and s_efbDepth.
static int s_msaa = 0;
static GLuint s_efbResolveFbo, s_efbMsColor, s_efbMsDepth;
static GLuint s_vao;
static GLuint s_copyProg, s_copyVao;
static GLint s_copyUMode, s_copyURect, s_copyUAlphaOne, s_copyUSrc;
static GLuint s_tmpFbo;
static GLuint s_overlayTex[OVERLAY_SLOTS];
static int s_overlayW[OVERLAY_SLOTS], s_overlayH[OVERLAY_SLOTS];
static GLuint s_overlayProg;
static GLint s_overlayRect, s_overlayWindow;
static GXPCStats s_lastFrameStats;
static bool s_ready = false;
static bool s_xfDirty = true;

// Append-only stream of per-draw data (vertices, indices, the XF block) in
// one GL buffer, a batch's pieces written through one unsynchronized map. The
// buffer is split into four segments; a fence marks the end of each one's use,
// and a segment is only written again once its fence has passed, so a write
// never touches data a queued draw still reads. Replaces a glBufferData
// reallocation (or a glBufferSubData into a buffer every queued draw uses) per
// batch, and a map per piece (map/unmap were half of all GL calls).
struct StreamPiece {
    const void* data;
    size_t bytes, align;
    size_t at;  // out: offset written at, a multiple of align
};
struct StreamBuffer {
    enum { kSegments = 4 };
    GLuint buf = 0;
    size_t size = 0, pos = 0;
    GLsync fence[kSegments] = {};

    // With ARB_buffer_storage (GL 4.4; not macOS) the buffer stays mapped:
    // writes go straight into it, without a map/unmap pair per batch.
    uint8_t* persistent = nullptr;

    // `bytes` of ring, then `extra` bytes the ring does not use (the
    // display-list arena), in the same buffer so draws from both share VAOs.
    void init(size_t bytes, size_t extra) {
        size = bytes;
        const size_t total = bytes + extra;
        glGenBuffers(1, &buf);
        glcBindArrayBuffer(buf);
        const char* e = getenv("SMS_GX_PERSISTENT_MAP");
        if (glBufferStorage && !(e && e[0] == '0')) {
            const GLbitfield flags = GL_MAP_WRITE_BIT | GL_MAP_PERSISTENT_BIT | GL_MAP_COHERENT_BIT;
            glBufferStorage(GL_ARRAY_BUFFER, GLsizeiptr(total), nullptr, flags);
            persistent = static_cast<uint8_t*>(glMapBufferRange(GL_ARRAY_BUFFER, 0, GLsizeiptr(total), flags));
            if (persistent) return;
            glDeleteBuffers(1, &buf);  // immutable storage: start over with a plain buffer
            glGenBuffers(1, &buf);
            glcBindArrayBuffer(buf);
        }
        glBufferData(GL_ARRAY_BUFFER, GLsizeiptr(total), nullptr, GL_STREAM_DRAW);
    }
    // Writes bytes the GPU does not read now (nothing queued draws from them).
    void writeAt(size_t at, const void* data, size_t n) {
        if (!n) return;
        if (persistent) {
            memcpy(persistent + at, data, n);
            return;
        }
        glcBindArrayBuffer(buf);
        glt::postData(data, n, [at, n](const uint8_t* d) {
            void* dst = glMapBufferRange(GL_ARRAY_BUFFER, GLintptr(at), GLsizeiptr(n),
                                         GL_MAP_WRITE_BIT | GL_MAP_UNSYNCHRONIZED_BIT | GL_MAP_INVALIDATE_RANGE_BIT);
            if (dst) {
                memcpy(dst, d, n);
                glUnmapBuffer(GL_ARRAY_BUFFER);
            }
        });
    }
    size_t unfenced = 0;  // first segment written since the last fence

    size_t segOf(size_t p) const { return p * kSegments / size; }
    // Every draw reading what was written so far has been issued: fence the
    // segments from `unfenced` through `last`.
    void fenceThrough(size_t last) {
        for (size_t sg = unfenced; sg <= last && sg < kSegments; sg++)
            if (!fence[sg]) fence[sg] = glFenceSync(GL_SYNC_GPU_COMMANDS_COMPLETE, 0);
    }
    // Draws just issued read data written before the fences there are (Draw Shadows Together):
    // those fences made again, after them
    void fenceAgain() {
        for (size_t sg = 0; sg < kSegments; sg++)
            if (fence[sg]) {
                glDeleteSync(fence[sg]);
                fence[sg] = glFenceSync(GL_SYNC_GPU_COMMANDS_COMPLETE, 0);
            }
    }
    void waitSegment(size_t seg) {
        if (!fence[seg]) return;
        GxTimer tw(&s_waitSeconds);
        glClientWaitSync(fence[seg], GL_SYNC_FLUSH_COMMANDS_BIT, 1000000000ull);
        glDeleteSync(fence[seg]);
        fence[seg] = 0;
    }
    static size_t worstCase(const StreamPiece* pc, int n) {
        size_t w = 0;
        for (int i = 0; i < n; i++) w += pc[i].bytes + pc[i].align;
        return w;
    }
    // appendAll of pieces this large starts over at the buffer's beginning
    bool wouldWrap(size_t worst) const { return pos + worst > size; }
    // Writes the pieces one after another (each at a multiple of its
    // alignment) and sets their offsets. Called before the draw that reads
    // them, after the previous one.
    void appendAll(StreamPiece* pc, int n) {
        size_t start = wouldWrap(worstCase(pc, n)) ? 0 : pos;
        size_t end = start;
        for (int i = 0; i < n; i++) {
            pc[i].at = (end + pc[i].align - 1) / pc[i].align * pc[i].align;
            end = pc[i].at + pc[i].bytes;
        }
        size_t first = pc[0].at;
        size_t cur = segOf(pos ? pos - 1 : 0);
        if (start == 0 && pos != 0) {  // wrap
            fenceThrough(kSegments - 1);
            unfenced = 0;
        } else if (segOf(first) != cur) {
            fenceThrough(segOf(first) - 1);
            unfenced = segOf(first);
        }
        for (size_t sg = segOf(first), last = segOf(end - 1); sg <= last; sg++) waitSegment(sg);
        pos = end;
        if (persistent) {
            for (int i = 0; i < n; i++) memcpy(persistent + pc[i].at, pc[i].data, pc[i].bytes);
            return;
        }
        glcBindArrayBuffer(buf);
        if (glt::active()) {  // the GL thread maps and writes a copy of the pieces
            static std::vector<uint8_t> block;
            block.resize(end - first);
            for (int i = 0; i < n; i++) memcpy(block.data() + (pc[i].at - first), pc[i].data, pc[i].bytes);
            const size_t bytes = block.size();
            glt::postData(block.data(), bytes, [first, bytes](const uint8_t* d) {
                void* dst = glMapBufferRange(GL_ARRAY_BUFFER, GLintptr(first), GLsizeiptr(bytes),
                                             GL_MAP_WRITE_BIT | GL_MAP_UNSYNCHRONIZED_BIT | GL_MAP_INVALIDATE_RANGE_BIT);
                if (dst) {
                    memcpy(dst, d, bytes);
                    glUnmapBuffer(GL_ARRAY_BUFFER);
                }
            });
            return;
        }
        uint8_t* dst = static_cast<uint8_t*>(
            glMapBufferRange(GL_ARRAY_BUFFER, GLintptr(first), GLsizeiptr(end - first),
                             GL_MAP_WRITE_BIT | GL_MAP_UNSYNCHRONIZED_BIT | GL_MAP_INVALIDATE_RANGE_BIT));
        if (dst) {
            for (int i = 0; i < n; i++) memcpy(dst + (pc[i].at - first), pc[i].data, pc[i].bytes);
            glUnmapBuffer(GL_ARRAY_BUFFER);
        }
    }
};
static StreamBuffer s_stream;
static const size_t kArenaBytes = size_t(64) << 20;  // the display-list arena after the ring
static GLint s_uboAlign = 256;

// One VAO per packed vertex format: attribute pointers into the vertex stream
// for the attributes the format holds; the others read the constant values
// set in rendererInit (matrix indices: set per batch in flushBatch).
static std::unordered_map<uint32_t, GLuint> s_fmtVaos;

static GLuint makeVao(uint32_t fmt, GLuint buf) {
    GLuint vao;
    const VtxFmtLayout& l = vtxFmtLayout(fmt);
    glGenVertexArrays(1, &vao);
    glcBindVertexArray(vao);
    glBindBuffer(GL_ELEMENT_ARRAY_BUFFER, buf);
    glcBindArrayBuffer(buf);
    const GLsizei st = l.stride;
    auto off = [](size_t o) { return reinterpret_cast<const void*>(o); };
    auto attr = [&](GLuint i, bool on, GLint n, GLenum type, GLboolean norm, size_t o) {
        if (!on) return;
        glVertexAttribPointer(i, n, type, norm, st, off(o));
        glEnableVertexAttribArray(i);
    };
    attr(0, true, 3, GL_FLOAT, GL_FALSE, 0);
    attr(1, fmt & VF_NRM, 3, GL_FLOAT, GL_FALSE, l.nrm);
    attr(2, (fmt & VF_NRM) && (fmt & VF_NBT), 3, GL_FLOAT, GL_FALSE, l.nrm + 12);
    attr(3, (fmt & VF_NRM) && (fmt & VF_NBT), 3, GL_FLOAT, GL_FALSE, l.nrm + 24);
    attr(4, fmt & VF_CLR0, 4, GL_UNSIGNED_BYTE, GL_TRUE, l.clr[0]);
    attr(5, fmt & (VF_CLR0 << 1), 4, GL_UNSIGNED_BYTE, GL_TRUE, l.clr[1]);
    for (int t = 0; t < 8; t++) attr(GLuint(6 + t), fmt & (VF_TEX0 << t), 2, GL_FLOAT, GL_FALSE, l.tex[t]);
    if (fmt & VF_MTX) {
        glVertexAttribIPointer(14, 3, GL_UNSIGNED_INT, st, off(l.mtx));
        glEnableVertexAttribArray(14);
    }
    return vao;
}

static GLuint vaoForFormat(uint32_t fmt) {
    GLuint& vao = s_fmtVaos[fmt];
    if (!vao) vao = makeVao(fmt, s_stream.buf);
    return vao;
}

// The batch: packed vertices and their indices. Plain growable arrays rather
// than vectors, so growing does not zero-fill and an index is one store.
template <typename T> struct GrowBuf {
    T* data = nullptr;
    size_t size = 0, cap = 0;
    T* reserve(size_t more) {  // room for `more` past size; returns the end
        if (size + more > cap) {
            size_t c = cap ? cap : 4096;
            while (c < size + more) c *= 2;
            T* d = static_cast<T*>(realloc(data, c * sizeof(T)));
            if (!d) fatal("out of memory growing a draw batch");
            data = d;
            cap = c;
        }
        return data + size;
    }
};
static GrowBuf<uint8_t> s_bdata;  // the batch's packed vertices
static uint32_t s_bcount = 0, s_bfmt = 0, s_bstride = 12;
static GrowBuf<uint32_t> s_bidx;
static PrimClass s_bclass = PRIM_TRIS;
static bool s_bwidened = false;  // a line batch made into quads on the CPU (widenLines)
// A batch that draws display-list runs from the arena is a sequence of
// segments, drawn in order: index ranges of s_bidx (over s_bdata's vertices)
// and arena runs. A batch without arena runs keeps s_segs empty.
struct BatchSeg {
    bool arena;
    uint32_t first, count;  // stream: index range in s_bidx; arena: count
    size_t iOff;            // arena: byte offset of the indices
    GLint baseVertex;       // arena
    const uint8_t* verts;   // arena: CPU copy of the vertices
    uint32_t nverts;        // arena
};
static std::vector<BatchSeg> s_segs;
static uint32_t s_barenaVerts = 0, s_barenaIdx = 0;  // arena vertices and indices in the batch

static inline bool batchHasVertices() { return s_bcount || s_barenaVerts; }
static inline void noteStreamIndices(size_t first, size_t count) {
    if (s_segs.empty() || !count) return;
    BatchSeg& b = s_segs.back();
    if (!b.arena) b.count += uint32_t(count);
    else s_segs.push_back(BatchSeg{false, uint32_t(first), uint32_t(count), 0, 0, nullptr, 0});
}
bool batchUsesArena() { return s_barenaIdx != 0; }

struct Xfb {
    GLuint tex;
    int w, h;
};
static std::unordered_map<const void*, Xfb> s_xfbs;
static const void* s_lastXfb = nullptr;

void markXfMemDirty() { s_xfDirty = true; }
FILE* traceFile();
void traceFrameAdvance();
void traceDraw(int prim, uint32_t nverts, uint32_t nidx, const HostVertex* v, int progId);
void traceCopy(bool disp, int x, int y, int w, int h, const void* dest, uint32_t ctrl);
void traceProbe();
void (*g_displayCopyHook)(const void* xfb) = nullptr;
bool rendererReady() { return s_ready; }

static GLuint compileProgram(const char* vs, const char* fs, const char* const* attribs = nullptr) {
    auto sh = [](GLenum t, const char* src) {
        GLuint s = glCreateShader(t);
        glShaderSource(s, 1, &src, nullptr);
        glCompileShader(s);
        GLint ok = 0;
        glGetShaderiv(s, GL_COMPILE_STATUS, &ok);
        if (!ok) {
            char log[2048];
            glGetShaderInfoLog(s, sizeof log, nullptr, log);
            logmsg("internal shader failed: %s", log);
        }
        return s;
    };
    GLuint v = sh(GL_VERTEX_SHADER, vs), f = sh(GL_FRAGMENT_SHADER, fs);
    GLuint p = glCreateProgram();
    glAttachShader(p, v);
    glAttachShader(p, f);
    glBindFragDataLocation(p, 0, "o_color");
    // the vertex inputs' places by name: the Vulkan renderer's GL (glvk) takes them only so, not from the
    // shader's layout(location = N), and fails the link of any input not given one
    for (GLuint i = 0; attribs && attribs[i]; i++) glBindAttribLocation(p, i, attribs[i]);
    glLinkProgram(p);
    glDeleteShader(v);
    glDeleteShader(f);
    return p;
}
unsigned compileInternalProgram(const char* vs, const char* fs, const char* const* attribs) {
    return compileProgram(vs, fs, attribs);
}

// EFB -> texture conversion.  The output is what sampling the GX texture of
// the copy's format would return, so later draws can use it directly.
static const char* kCopyVs = R"(#version 330 core
uniform vec4 u_rect; // x, y, w, h in EFB texture coordinates (0..1)
out vec2 v_uv;
void main() {
  vec2 p = vec2(float(gl_VertexID & 1), float(gl_VertexID >> 1));
  v_uv = u_rect.xy + p * u_rect.zw;
  gl_Position = vec4(p * 2.0 - 1.0, 0.0, 1.0);
}
)";
static const char* kCopyFs = R"(#version 330 core
uniform sampler2D u_color;
uniform sampler2D u_depth;
uniform int u_mode;     // bit 5: depth copy, bit 4: intensity (YUV) conversion, bits 0-3: format
uniform int u_alphaOne; // EFB pixel format has no alpha
uniform vec4 u_src;     // a full-size copy (z > 0): its left and top edges and EFB pixels per texel, in EFB pixels
in vec2 v_uv;
out vec4 o_color;
float q(float v, float bits) { float m = exp2(bits) - 1.0; return floor(v * m + 0.5) / m; }
// A full-size copy's texel is the EFB pixel under its centre, as a draw of the copy over the
// same rectangle takes the texel under each pixel's centre; at a fractional internal resolution
// filtering there blended in the next pixel, and Delfino's goop, which is drawn and copied back
// into its own texture every frame, smeared a pixel further each frame. A half-size copy keeps
// the filtered read, which averages each 2x2 block of pixels as the GameCube does.
ivec2 srcPixel(ivec2 size) {
  vec2 at = u_src.xy + (floor(gl_FragCoord.xy) + 0.5) * u_src.zw;
  return clamp(ivec2(floor(at)), ivec2(0), size - 1);
}
vec4 colourAt() { return u_src.z > 0.0 ? texelFetch(u_color, srcPixel(textureSize(u_color, 0)), 0) : texture(u_color, v_uv); }
float depthAt() { return u_src.z > 0.0 ? texelFetch(u_depth, srcPixel(textureSize(u_depth, 0)), 0).r : texture(u_depth, v_uv).r; }
void main() {
  int f = u_mode & 15;
  if ((u_mode & 32) != 0) {
    uint z = uint(clamp(depthAt(), 0.0, 1.0) * 16777215.0);
    float hi = float((z >> 16) & 255u) / 255.0, mid = float((z >> 8) & 255u) / 255.0, lo = float(z & 255u) / 255.0;
    if (f == 1) o_color = vec4(hi);                        // Z8
    else if (f == 11 || f == 3) o_color = vec4(mid, mid, mid, hi); // Z16 (IA8 layout)
    else if (f == 6) o_color = vec4(hi, mid, lo, 1.0);     // Z24X8
    else if (f == 0) o_color = vec4(q(hi, 4.0));           // Z4
    else if (f == 9) o_color = vec4(mid);                  // Z8M
    else if (f == 10) o_color = vec4(lo);                  // Z8L
    else if (f == 12) o_color = vec4(lo, lo, lo, mid);     // Z16L
    else o_color = vec4(hi);
    return;
  }
  vec4 c = colourAt();
  if (u_alphaOne != 0) c.a = 1.0;
  if ((u_mode & 16) != 0) {
    float y = clamp(0.257 * c.r + 0.504 * c.g + 0.098 * c.b + 16.0 / 255.0, 0.0, 1.0);
    if (f == 0) o_color = vec4(q(y, 4.0));
    else if (f == 1) o_color = vec4(y);
    else if (f == 2) o_color = vec4(vec3(q(y, 4.0)), q(c.a, 4.0));
    else if (f == 3) o_color = vec4(vec3(y), c.a);
    else o_color = c;
    return;
  }
  if (f == 0) o_color = vec4(q(c.r, 4.0));                                // R4
  else if (f == 2) o_color = vec4(vec3(q(c.r, 4.0)), q(c.a, 4.0));        // RA4
  else if (f == 3) o_color = vec4(c.rrr, c.a);                            // RA8
  else if (f == 4) o_color = vec4(q(c.r, 5.0), q(c.g, 6.0), q(c.b, 5.0), 1.0); // RGB565
  else if (f == 5) o_color = c.a > 0.99 ? vec4(q(c.r, 5.0), q(c.g, 5.0), q(c.b, 5.0), 1.0)
                                        : vec4(q(c.r, 4.0), q(c.g, 4.0), q(c.b, 4.0), q(c.a, 3.0)); // RGB5A3
  else if (f == 7) o_color = vec4(c.a);                                   // A8
  else if (f == 8) o_color = vec4(c.r);                                   // R8
  else if (f == 9) o_color = vec4(c.g);                                   // G8
  else if (f == 10) o_color = vec4(c.b);                                  // B8
  else if (f == 11) o_color = vec4(c.ggg, c.r);                           // RG8 read as IA8
  else if (f == 12) o_color = vec4(c.bbb, c.g);                           // GB8 read as IA8
  else o_color = c;                                                       // RGBA8 / YUVA8
}
)";

// EFB copy write-back, encoded on the GPU: each output pixel holds 4 bytes of
// the copy's GX tile layout (byte k in pixel k / 4 of rows 256 pixels wide),
// so what is read back is the bytes to store. The game sees tw x th texels of
// a copy that may be larger: a texel is the copy's one that a draw of it over
// the copied rectangle shows at the EFB pixel under the texel's centre
// (copyTexelFor; at a whole internal resolution, the middle pixel of the
// texel's block). Tiles past the edges hold zeros: the encoding
// encodeTexture does on the CPU (SMS_GX_COPY_VERIFY=1 compares the two).
static const char* kEncodeFs = R"(#version 330 core
uniform sampler2D u_src;
uniform ivec4 u_size;  // tw, th (the texels the game sees), ow, oh (the copy texture)
uniform vec4 u_map;    // CopyMap: where the copy's left and top edges fall in their EFB pixels, EFB pixels per texel
uniform vec2 u_step;   // and EFB pixels per copy texel
uniform int u_layout;  // copyLayout: 0 I4, 1 I8, 2 IA4, 3 IA8, 4 RGB565, 5 RGB5A3, 6 RGBA8
uniform int u_bytes;
out vec4 o_color;
uvec4 texel(int x, int y) {
  if (x >= u_size.x || y >= u_size.y) return uvec4(0u);
  vec2 at = floor(u_map.xy + (vec2(x, y) + 0.5) * u_map.zw);  // the pixel under the texel's centre
  ivec2 s = clamp(ivec2(floor((at + 0.5 - u_map.xy) / u_step)), ivec2(0), u_size.zw - 1);
  return uvec4(texelFetch(u_src, s, 0) * 255.0 + 0.5);
}
uint enc4(uint v) { return (v * 15u + 127u) / 255u; }
uint byteAt(int b) {
  if (b >= u_bytes) return 0u;
  int L = u_layout;
  int tileW = L <= 2 ? 8 : 4, tileH = L == 0 ? 8 : 4, tileBytes = L == 6 ? 64 : 32;
  int cols = (u_size.x + tileW - 1) / tileW;
  int tile = b / tileBytes, off = b - tile * tileBytes;
  int tx = (tile % cols) * tileW, ty = (tile / cols) * tileH;
  if (L == 0) {
    int i = off * 2;
    return enc4(texel(tx + i % 8, ty + i / 8).r) << 4 | enc4(texel(tx + (i + 1) % 8, ty + (i + 1) / 8).r);
  }
  if (L == 1) return texel(tx + off % 8, ty + off / 8).r;
  if (L == 2) {
    uvec4 t = texel(tx + off % 8, ty + off / 8);
    return enc4(t.a) << 4 | enc4(t.r);
  }
  int i = (off & 31) / 2;
  bool lo = (off & 1) != 0;
  uvec4 t = texel(tx + i % 4, ty + i / 4);
  if (L == 3) return lo ? t.r : t.a;
  if (L == 4) {
    uint v = (t.r >> 3) << 11 | (t.g >> 2) << 5 | (t.b >> 3);
    return lo ? (v & 255u) : (v >> 8);
  }
  if (L == 5) {
    uint v = t.a >= 224u ? (0x8000u | (t.r >> 3) << 10 | (t.g >> 3) << 5 | (t.b >> 3))
                         : ((t.a >> 5) << 12 | (t.r >> 4) << 8 | (t.g >> 4) << 4 | (t.b >> 4));
    return lo ? (v & 255u) : (v >> 8);
  }
  if (off < 32) return lo ? t.r : t.a;  // RGBA8: the AR plane, then the GB one
  return lo ? t.b : t.g;
}
void main() {
  int k = (int(gl_FragCoord.y) * 256 + int(gl_FragCoord.x)) * 4;
  o_color = vec4(float(byteAt(k)), float(byteAt(k + 1)), float(byteAt(k + 2)), float(byteAt(k + 3))) / 255.0;
}
)";
static GLuint s_encProg, s_encFbo, s_encTex;
static GLint s_encUMap, s_encUStep;
static GLint s_encUSize, s_encULayout, s_encUBytes;
static int s_encRows = 0;

// ------------------------------------------------------------ post-processing
// The XFB reaches the window through up to two passes: FXAA at the XFB's own
// size (SMS_FXAA), then a scaling pass into the letterboxed viewport that also
// sharpens (SMS_SHARPEN) and applies the brightness curve (SMS_GAMMA).
// SMS_PRESENT_FILTER picks the scaler: bilinear (an area average when the
// XFB is larger than the window, so a high internal resolution supersamples),
// nearest, sharp (bilinear only between texels: crisp pixels at any size), or
// fsr: AMD FidelityFX Super Resolution 1, an edge-adaptive upscale (EASU) to
// the viewport's size and then its sharpening (RCAS, as strong as
// SMS_SHARPEN asks), for a low internal resolution on a large window; or nis:
// NVIDIA Image Scaling, a directional 6-tap upscale with adaptive sharpening
// in one pass (SMS_SHARPEN raises it from NVIDIA's default). When the XFB is
// no smaller than the viewport there is nothing to upscale, and both scale as
// bilinear does.
// SMS_ASPECT=stretch fills the window; integer keeps whole multiples of 640x528.
//
// Colour correction, as Dolphin's (Graphics > Enhancements > Color Correction),
// is the last step of the pass that draws into the window, before the
// brightness curve. SMS_COLOR_SPACE=ntsc-m, ntsc-j or pal takes the picture's
// colours as the primaries of the TVs the game was made for (SMPTE 170M, the
// same with Japan's 9300K+27MPCD white, EBU) and converts them to BT.709, the
// sRGB display's: in linear light, decoded with the game's gamma. SMS_GAME_GAMMA
// (2.2 to 2.8; 2.35 is an NTSC CRT's, PAL's nearer 2.8) is the CRT's gamma the
// picture was made for: with it set, the linear light is encoded for today's
// display, SMS_DISPLAY_GAMMA (srgb, the default, or 1.8 to 2.8), which darkens
// the midtones as the CRT did; without it the picture is encoded back with the
// gamma it was decoded with (2.35), so only its colours change. With HDR the
// display is Direct3D's expansion, which decodes with 2.2, so 2.2 it is.
// Both are off by default, and then the picture is drawn as before.
// Plain strings, not a raw string: GCC 11 (Ubuntu 22.04, where sms-server
// builds) ends a #define at the line's end even inside a raw string.
#define SMS_COLOR_CORRECT_GLSL \
  "\n" \
  "uniform vec4 u_cc[4];  // rows 0-2: the matrix to BT.709; 3: x the game's gamma (0: off), y the display's (0: sRGB)\n" \
  "vec3 colorCorrect(vec3 c) {\n" \
  "  if (u_cc[3].x == 0.0) return c;\n" \
  "  c = pow(clamp(c, 0.0, 1.0), vec3(u_cc[3].x));\n" \
  "  c = clamp(vec3(dot(u_cc[0].xyz, c), dot(u_cc[1].xyz, c), dot(u_cc[2].xyz, c)), 0.0, 1.0);\n" \
  "  if (u_cc[3].y > 0.0) return pow(c, vec3(1.0 / u_cc[3].y));\n" \
  "  return mix(c * 12.92, 1.055 * pow(c, vec3(1.0 / 2.4)) - 0.055, step(0.0031308, c));\n" \
  "}\n"
static const char* kPostVs = R"(#version 330 core
uniform int u_flip;
out vec2 v_uv;
void main() {
  vec2 p = vec2(float(gl_VertexID & 1), float(gl_VertexID >> 1));
  v_uv = u_flip != 0 ? vec2(p.x, 1.0 - p.y) : p;
  gl_Position = vec4(p * 2.0 - 1.0, 0.0, 1.0);
}
)";
static const char* kFxaaFs = R"(#version 330 core
uniform sampler2D u_tex;
uniform vec2 u_rcp;  // 1 / texture size
in vec2 v_uv;
out vec4 o_color;
float luma(vec3 c) { return dot(c, vec3(0.299, 0.587, 0.114)); }
void main() {
  vec3 nw = texture(u_tex, v_uv + vec2(-1.0, -1.0) * u_rcp).rgb;
  vec3 ne = texture(u_tex, v_uv + vec2( 1.0, -1.0) * u_rcp).rgb;
  vec3 sw = texture(u_tex, v_uv + vec2(-1.0,  1.0) * u_rcp).rgb;
  vec3 se = texture(u_tex, v_uv + vec2( 1.0,  1.0) * u_rcp).rgb;
  vec3 m  = texture(u_tex, v_uv).rgb;
  float lNW = luma(nw), lNE = luma(ne), lSW = luma(sw), lSE = luma(se), lM = luma(m);
  float lMin = min(lM, min(min(lNW, lNE), min(lSW, lSE)));
  float lMax = max(lM, max(max(lNW, lNE), max(lSW, lSE)));
  vec2 dir = vec2(-((lNW + lNE) - (lSW + lSE)), (lNW + lSW) - (lNE + lSE));
  float reduce = max((lNW + lNE + lSW + lSE) * (0.25 / 8.0), 1.0 / 128.0);
  float rcpMin = 1.0 / (min(abs(dir.x), abs(dir.y)) + reduce);
  dir = clamp(dir * rcpMin, vec2(-8.0), vec2(8.0)) * u_rcp;
  vec3 a = 0.5 * (texture(u_tex, v_uv + dir * (1.0 / 3.0 - 0.5)).rgb +
                  texture(u_tex, v_uv + dir * (2.0 / 3.0 - 0.5)).rgb);
  vec3 b = a * 0.5 + 0.25 * (texture(u_tex, v_uv - dir * 0.5).rgb + texture(u_tex, v_uv + dir * 0.5).rgb);
  float lB = luma(b);
  o_color = vec4((lB < lMin || lB > lMax) ? a : b, 1.0);
}
)";
static const char* kScaleFs = R"(#version 330 core
uniform sampler2D u_tex;
uniform vec2 u_src;      // texture size in texels
uniform vec2 u_dst;      // viewport size in pixels
uniform int u_filter;    // 0 bilinear/area, 1 nearest, 2 sharp
uniform float u_sharpen; // 0..1
uniform float u_gamma;   // 1: unchanged; above 1 brightens
in vec2 v_uv;
out vec4 o_color;
)" SMS_COLOR_CORRECT_GLSL R"(
vec3 areaSample(vec2 uv) {
  vec2 ratio = u_src / u_dst;  // texels per pixel
  if (ratio.x <= 1.0 && ratio.y <= 1.0) return texture(u_tex, uv).rgb;
  ivec2 n = ivec2(clamp(ceil(ratio), vec2(1.0), vec2(8.0)));
  vec2 stepUv = ratio / vec2(n) / u_src;
  vec2 start = uv - 0.5 * ratio / u_src + 0.5 * stepUv;
  vec3 acc = vec3(0.0);
  for (int j = 0; j < n.y; j++)
    for (int i = 0; i < n.x; i++) acc += texture(u_tex, start + vec2(i, j) * stepUv).rgb;
  return acc / float(n.x * n.y);
}
vec3 fetch(vec2 uv) {
  if (u_filter == 1) return texelFetch(u_tex, clamp(ivec2(uv * u_src), ivec2(0), ivec2(u_src) - 1), 0).rgb;
  if (u_filter == 2 && u_dst.x >= u_src.x) {
    vec2 scale = max(floor(u_dst / u_src), vec2(1.0));
    vec2 texel = uv * u_src;
    vec2 base = floor(texel - 0.5) + 0.5;
    vec2 f = texel - base;
    vec2 region = 0.5 - 0.5 / scale;
    vec2 d = f - 0.5;
    f = (d - clamp(d, -region, region)) * scale + 0.5;
    return texture(u_tex, (base + f) / u_src).rgb;
  }
  return areaSample(uv);
}
void main() {
  vec3 c = fetch(v_uv);
  if (u_sharpen > 0.0) {
    // contrast-adaptive: sharpen less where the neighbourhood already has contrast
    vec2 d = max(1.0 / u_src, 1.0 / u_dst);
    vec3 n = texture(u_tex, v_uv + vec2(0.0, -d.y)).rgb, s = texture(u_tex, v_uv + vec2(0.0, d.y)).rgb;
    vec3 w = texture(u_tex, v_uv + vec2(-d.x, 0.0)).rgb, e = texture(u_tex, v_uv + vec2(d.x, 0.0)).rgb;
    vec3 mn = min(c, min(min(n, s), min(w, e))), mx = max(c, max(max(n, s), max(w, e)));
    vec3 amp = sqrt(clamp(min(mn, 1.0 - mx) / max(mx, 1e-4), 0.0, 1.0));
    vec3 wgt = -amp * mix(0.125, 0.2, u_sharpen);
    c = clamp((c + (n + s + w + e) * wgt) / (1.0 + 4.0 * wgt), 0.0, 1.0);
  }
  c = colorCorrect(c);
  if (u_gamma != 1.0) c = pow(max(c, vec3(0.0)), vec3(1.0 / u_gamma));
  o_color = vec4(c, 1.0);
}
)";

// FSR 1's two passes, after AMD's FidelityFX Super Resolution 1.0
// (ffx_fsr1.h, MIT licence, Copyright (c) 2021 Advanced Micro Devices, Inc.),
// in plain GLSL 3.30: texel fetches in place of gathers, one pixel at a time.
//
// Copyright (c) 2021 Advanced Micro Devices, Inc. All rights reserved.
// Permission is hereby granted, free of charge, to any person obtaining a copy
// of this software and associated documentation files (the "Software"), to deal
// in the Software without restriction, including without limitation the rights
// to use, copy, modify, merge, publish, distribute, sublicense, and/or sell
// copies of the Software, and to permit persons to whom the Software is
// furnished to do so, subject to the following conditions: The above copyright
// notice and this permission notice shall be included in all copies or
// substantial portions of the Software. THE SOFTWARE IS PROVIDED "AS IS",
// WITHOUT WARRANTY OF ANY KIND, EXPRESS OR IMPLIED, INCLUDING BUT NOT LIMITED TO
// THE WARRANTIES OF MERCHANTABILITY, FITNESS FOR A PARTICULAR PURPOSE AND
// NONINFRINGEMENT. IN NO EVENT SHALL THE AUTHORS OR COPYRIGHT HOLDERS BE LIABLE
// FOR ANY CLAIM, DAMAGES OR OTHER LIABILITY, WHETHER IN AN ACTION OF CONTRACT,
// TORT OR OTHERWISE, ARISING FROM, OUT OF OR IN CONNECTION WITH THE SOFTWARE OR
// THE USE OR OTHER DEALINGS IN THE SOFTWARE.
//
// EASU: 12 taps around the sample, the local edge direction and length from
// their luma, then a Lanczos-like lobe stretched along the edge, clamped to the
// nearest four taps so it does not ring.
static const char* kEasuFs = R"(#version 330 core
uniform sampler2D u_tex;
uniform vec2 u_src;  // texture size in texels
in vec2 v_uv;
out vec4 o_color;
vec3 tap(ivec2 p) { return texelFetch(u_tex, clamp(p, ivec2(0), ivec2(u_src) - 1), 0).rgb; }
float luma(vec3 c) { return c.b * 0.5 + (c.r * 0.5 + c.g); }
// one quadrant's direction and edge length, weighted by its bilinear share
void easuSet(inout vec2 dir, inout float len, float w, float lA, float lB, float lC, float lD, float lE) {
  float lenX = max(abs(lD - lC), abs(lC - lB));
  float dirX = lD - lB;
  dir.x += dirX * w;
  lenX = clamp(abs(dirX) / max(lenX, 1e-5), 0.0, 1.0);
  len += lenX * lenX * w;
  float lenY = max(abs(lE - lC), abs(lC - lA));
  float dirY = lE - lA;
  dir.y += dirY * w;
  lenY = clamp(abs(dirY) / max(lenY, 1e-5), 0.0, 1.0);
  len += lenY * lenY * w;
}
void easuTap(inout vec3 aC, inout float aW, vec2 off, vec2 dir, vec2 len, float lob, float clp, vec3 c) {
  vec2 v = vec2(off.x * dir.x + off.y * dir.y, off.x * -dir.y + off.y * dir.x) * len;
  float d2 = min(dot(v, v), clp);
  float wB = 2.0 / 5.0 * d2 - 1.0;
  float wA = lob * d2 - 1.0;
  wB *= wB;
  wA *= wA;
  wB = 25.0 / 16.0 * wB - (25.0 / 16.0 - 1.0);
  float w = wB * wA;
  aC += c * w;
  aW += w;
}
void main() {
  vec2 pp = v_uv * u_src - 0.5;
  vec2 fp = floor(pp);
  pp -= fp;
  ivec2 p = ivec2(fp);
  //    b c
  //  e f g h
  //  i j k l
  //    n o
  vec3 b = tap(p + ivec2(0, -1)), c = tap(p + ivec2(1, -1));
  vec3 e = tap(p + ivec2(-1, 0)), f = tap(p), g = tap(p + ivec2(1, 0)), h = tap(p + ivec2(2, 0));
  vec3 i = tap(p + ivec2(-1, 1)), j = tap(p + ivec2(0, 1)), k = tap(p + ivec2(1, 1)), l = tap(p + ivec2(2, 1));
  vec3 n = tap(p + ivec2(0, 2)), o = tap(p + ivec2(1, 2));
  float bL = luma(b), cL = luma(c), eL = luma(e), fL = luma(f), gL = luma(g), hL = luma(h);
  float iL = luma(i), jL = luma(j), kL = luma(k), lL = luma(l), nL = luma(n), oL = luma(o);
  vec2 dir = vec2(0.0);
  float len = 0.0;
  easuSet(dir, len, (1.0 - pp.x) * (1.0 - pp.y), bL, eL, fL, gL, jL);
  easuSet(dir, len, pp.x * (1.0 - pp.y), cL, fL, gL, hL, kL);
  easuSet(dir, len, (1.0 - pp.x) * pp.y, fL, iL, jL, kL, nL);
  easuSet(dir, len, pp.x * pp.y, gL, jL, kL, lL, oL);
  float dirR = dot(dir, dir);
  bool zro = dirR < 1.0 / 32768.0;
  dir = zro ? vec2(1.0, 0.0) : dir * inversesqrt(dirR);
  len = len * 0.5;
  len *= len;
  float stretch = 1.0 / max(abs(dir.x), abs(dir.y));
  vec2 len2 = vec2(1.0 + (stretch - 1.0) * len, 1.0 - 0.5 * len);
  float lob = 0.5 + ((1.0 / 4.0 - 0.04) - 0.5) * len;
  float clp = 1.0 / lob;
  vec3 aC = vec3(0.0);
  float aW = 0.0;
  easuTap(aC, aW, vec2(0.0, -1.0) - pp, dir, len2, lob, clp, b);
  easuTap(aC, aW, vec2(1.0, -1.0) - pp, dir, len2, lob, clp, c);
  easuTap(aC, aW, vec2(-1.0, 1.0) - pp, dir, len2, lob, clp, i);
  easuTap(aC, aW, vec2(0.0, 1.0) - pp, dir, len2, lob, clp, j);
  easuTap(aC, aW, vec2(0.0, 0.0) - pp, dir, len2, lob, clp, f);
  easuTap(aC, aW, vec2(-1.0, 0.0) - pp, dir, len2, lob, clp, e);
  easuTap(aC, aW, vec2(1.0, 1.0) - pp, dir, len2, lob, clp, k);
  easuTap(aC, aW, vec2(2.0, 1.0) - pp, dir, len2, lob, clp, l);
  easuTap(aC, aW, vec2(2.0, 0.0) - pp, dir, len2, lob, clp, h);
  easuTap(aC, aW, vec2(1.0, 0.0) - pp, dir, len2, lob, clp, g);
  easuTap(aC, aW, vec2(1.0, 2.0) - pp, dir, len2, lob, clp, o);
  easuTap(aC, aW, vec2(0.0, 2.0) - pp, dir, len2, lob, clp, n);
  vec3 mn = min(min(f, g), min(j, k)), mx = max(max(f, g), max(j, k));
  o_color = vec4(clamp(aC / aW, mn, mx), 1.0);
}
)";
// RCAS: sharpens each pixel against its four neighbours by as much as it can
// without clipping (u_con = 2^-stops: 1 is the most), then the brightness curve.
static const char* kRcasFs = R"(#version 330 core
uniform sampler2D u_tex;
uniform vec2 u_dst;     // viewport size: the texture's size too
uniform float u_con;
uniform float u_gamma;  // 1: unchanged; above 1 brightens
in vec2 v_uv;
out vec4 o_color;
)" SMS_COLOR_CORRECT_GLSL R"(
vec3 tap(ivec2 p) { return texelFetch(u_tex, clamp(p, ivec2(0), ivec2(u_dst) - 1), 0).rgb; }
void main() {
  ivec2 ip = ivec2(v_uv * u_dst);
  //    b
  //  d e f
  //    h
  vec3 b = tap(ip + ivec2(0, -1)), d = tap(ip + ivec2(-1, 0)), e = tap(ip);
  vec3 f = tap(ip + ivec2(1, 0)), h = tap(ip + ivec2(0, 1));
  vec3 mn4 = min(min(b, d), min(f, h)), mx4 = max(max(b, d), max(f, h));
  vec3 hitMin = min(mn4, e) / max(4.0 * mx4, vec3(1e-5));
  vec3 hitMax = (1.0 - max(mx4, e)) / min(4.0 * min(mn4, e) - 4.0, vec3(-1e-5));
  vec3 lobes = max(-hitMin, hitMax);
  float lobe = max(-(0.25 - 1.0 / 16.0), min(max(lobes.r, max(lobes.g, lobes.b)), 0.0)) * u_con;
  vec3 c = colorCorrect((lobe * (b + d + f + h) + e) / (4.0 * lobe + 1.0));
  if (u_gamma != 1.0) c = pow(max(c, vec3(0.0)), vec3(1.0 / u_gamma));
  o_color = vec4(clamp(c, 0.0, 1.0), 1.0);
}
)";


// NIS: NVIDIA Image Scaling's NVScaler (NIS_Scaler.h, SDK v1.0.3, MIT licence,
// Copyright (c) 2022 NVIDIA CORPORATION & AFFILIATES; the notice and the filter
// banks are in gx_nis_coef.h), ported from its compute shader to a fragment
// shader for GL 3.30: each pixel loads the 6x6 source texels' luma around its
// sample and derives the edge map of the four nearest itself, in place of the
// tile in shared memory. As in NVScaler: a 6-tap polyphase filter blended with
// 0, 45, 90 and 135 degree directional filters by the interpolated edge map,
// each with luma-ramped unsharp masking and anti-ringing (LTI); the result
// replaces the luma of a bilinear tap, which keeps its chroma. NVIDIA tuned it
// for up to 2x; with no tiles here, larger ratios work the same way.
static const char* kNisFs = R"(#version 330 core
uniform sampler2D u_tex;   // the picture, filtered linearly
uniform sampler2D u_coef;  // 4 x 64: texels 0-1 the scaler's 6 taps, 2-3 the USM's, one row per phase
uniform vec2 u_src;        // texture size in texels
uniform vec4 u_sharp;      // sharp strength min, its scale, sharp limit min, its scale
uniform float u_gamma;     // 1: unchanged; above 1 brightens
in vec2 v_uv;
out vec4 o_color;
)" SMS_COLOR_CORRECT_GLSL R"(
const float kDetectRatio = 2.0 * 1127.0 / 1024.0;
const float kDetectThres = 64.0 / 1024.0;
const float kMinContrastRatio = 2.0;
const float kRatioNorm = 1.0 / (10.0 - 2.0);
const float kEps = 1.0 / 255.0;
const float kSharpStartY = 0.45;
const float kSharpScaleY = 1.0 / (0.9 - 0.45);
float P[36];  // luma of the 6x6 source texels around the sample, row by row
float getY(vec3 c) { return 0.2126 * c.r + 0.7152 * c.g + 0.0722 * c.b; }
#define PP(i, j) P[(i) * 6 + (j)]
// the edge weights (0, 90, 45, 135 degrees) of the 3x3 texels from row r, column c
vec4 edgeMap(int r, int c) {
  float g0 = abs(PP(r, c) + PP(r, c + 1) + PP(r, c + 2) - PP(r + 2, c) - PP(r + 2, c + 1) - PP(r + 2, c + 2));
  float g45 = abs(PP(r + 1, c) + PP(r, c) + PP(r, c + 1) - PP(r + 2, c + 1) - PP(r + 2, c + 2) - PP(r + 1, c + 2));
  float g90 = abs(PP(r, c) + PP(r + 1, c) + PP(r + 2, c) - PP(r, c + 2) - PP(r + 1, c + 2) - PP(r + 2, c + 2));
  float g135 = abs(PP(r + 1, c) + PP(r + 2, c) + PP(r + 2, c + 1) - PP(r, c + 1) - PP(r, c + 2) - PP(r + 1, c + 2));
  float max090 = max(g0, g90), min090 = min(g0, g90), max45135 = max(g45, g135), min45135 = min(g45, g135);
  if (max090 + max45135 == 0.0) return vec4(0.0);
  float e090 = min(max090 / (max090 + max45135), 1.0), e45135 = 1.0 - e090;
  bool c090 = max090 > min090 * kDetectRatio && max090 > kDetectThres && max090 > min45135;
  bool c45135 = max45135 > min45135 * kDetectRatio && max45135 > kDetectThres && max45135 > min090;
  bool is0 = max090 == g0, is45 = max45135 == g45;
  float f090 = c090 && c45135 ? e090 : 1.0, f45135 = c090 && c45135 ? e45135 : 1.0;
  return vec4(c090 && is0 ? f090 : 0.0, c090 && !is0 ? f090 : 0.0, c45135 && is45 ? f45135 : 0.0,
              c45135 && !is45 ? f45135 : 0.0);
}
void taps(int phase, int column, out float k[6]) {
  vec4 a = texelFetch(u_coef, ivec2(column, phase), 0), b = texelFetch(u_coef, ivec2(column + 1, phase), 0);
  k[0] = a.x; k[1] = a.y; k[2] = a.z; k[3] = a.w; k[4] = b.x; k[5] = b.y;
}
float calcLTI(float p0, float p1, float p2, float p3, float p4, float p5, int phase) {
  bool selector = phase <= 32;
  float sel = selector ? p0 : p3;
  float aMin = min(min(p1, p2), sel), aMax = max(max(p1, p2), sel);
  sel = selector ? p2 : p5;
  float bMin = min(min(p3, p4), sel), bMax = max(max(p3, p4), sel);
  float aCont = aMax - aMin, bCont = bMax - bMin;
  float ratio = max(aCont, bCont) / (min(aCont, bCont) + kEps);
  return 1.0 - clamp((ratio - kMinContrastRatio) * kRatioNorm, 0.0, 1.0);
}
float evalPoly6(float px[6], int phase) {
  float ks[6], ku[6];
  taps(phase, 0, ks);
  taps(phase, 2, ku);
  float y = 0.0, usm = 0.0;
  for (int i = 0; i < 6; i++) {
    y += ks[i] * px[i];
    usm += ku[i] * px[i];
  }
  float ramp = 1.0 - clamp((y - kSharpStartY) * kSharpScaleY, 0.0, 1.0);
  usm *= ramp * u_sharp.y + u_sharp.x;
  float limit = (ramp * u_sharp.w + u_sharp.z) * y;
  usm = min(limit, max(-limit, usm));
  return y + usm * calcLTI(px[0], px[1], px[2], px[3], px[4], px[5], phase);
}
float filterNormal(int phaseX, int phaseY) {
  float kx[6], ky[6];
  taps(phaseX, 0, kx);
  taps(phaseY, 0, ky);
  float h = 0.0;
  for (int j = 0; j < 6; j++) {
    float v = 0.0;
    for (int i = 0; i < 6; i++) v += PP(i, j) * ky[i];
    h += v * kx[j];
  }
  return h;
}
float addDirFilters(float fx, float fy, int phaseX, int phaseY, vec4 w) {
  float f = 0.0, t[6], s[7];
  if (w.x > 0.0) {  // 0 degrees
    for (int i = 0; i < 6; i++) t[i] = mix(PP(i, 2), PP(i, 3), fx);
    f += evalPoly6(t, phaseY) * w.x;
  }
  if (w.y > 0.0) {  // 90 degrees
    for (int i = 0; i < 6; i++) t[i] = mix(PP(2, i), PP(3, i), fy);
    f += evalPoly6(t, phaseX) * w.y;
  }
  if (w.z > 0.0) {  // 45 degrees
    float b = 0.5 + 0.5 * (fx - fy);
    s[1] = mix(PP(2, 1), PP(1, 2), b);
    s[3] = mix(PP(3, 2), PP(2, 3), b);
    s[5] = mix(PP(4, 3), PP(3, 4), b);
    b -= 0.5;
    bool up = b >= 0.0;
    s[0] = mix(PP(1, 1), up ? PP(0, 2) : PP(2, 0), abs(b));
    s[2] = mix(PP(2, 2), up ? PP(1, 3) : PP(3, 1), abs(b));
    s[4] = mix(PP(3, 3), up ? PP(2, 4) : PP(4, 2), abs(b));
    s[6] = mix(PP(4, 4), up ? PP(3, 5) : PP(5, 3), abs(b));
    float p = fx + fy;
    int o = p >= 1.0 ? 1 : 0;
    for (int i = 0; i < 6; i++) t[i] = s[i + o];
    f += evalPoly6(t, int((p - float(o)) * 64.0)) * w.z;
  }
  if (w.w > 0.0) {  // 135 degrees
    float b = 0.5 * (fx + fy);
    s[1] = mix(PP(3, 1), PP(4, 2), b);
    s[3] = mix(PP(2, 2), PP(3, 3), b);
    s[5] = mix(PP(1, 3), PP(2, 4), b);
    b -= 0.5;
    bool up = b >= 0.0;
    s[0] = mix(PP(4, 1), up ? PP(5, 2) : PP(3, 0), abs(b));
    s[2] = mix(PP(3, 2), up ? PP(4, 3) : PP(2, 1), abs(b));
    s[4] = mix(PP(2, 3), up ? PP(3, 4) : PP(1, 2), abs(b));
    s[6] = mix(PP(1, 4), up ? PP(2, 5) : PP(0, 3), abs(b));
    float p = 1.0 + fx - fy;
    int o = p >= 1.0 ? 1 : 0;
    for (int i = 0; i < 6; i++) t[i] = s[i + o];
    f += evalPoly6(t, int((p - float(o)) * 64.0)) * w.w;
  }
  return f;
}
void main() {
  vec2 src = v_uv * u_src - 0.5;
  vec2 base = floor(src), frac = src - base;
  ivec2 b = ivec2(base), hi = ivec2(u_src) - 1;
  for (int i = 0; i < 6; i++)
    for (int j = 0; j < 6; j++) P[i * 6 + j] = getY(texelFetch(u_tex, clamp(b + ivec2(j - 2, i - 2), ivec2(0), hi), 0).rgb);
  // the four nearest texels' edge maps (each from its 3x3), interpolated to the sample
  vec4 w = mix(mix(edgeMap(1, 1), edgeMap(1, 2), frac.x), mix(edgeMap(2, 1), edgeMap(2, 2), frac.x), frac.y);
  int phaseX = int(frac.x * 64.0), phaseY = int(frac.y * 64.0);
  float y = filterNormal(phaseX, phaseY) * (1.0 - w.x - w.y - w.z - w.w) + addDirFilters(frac.x, frac.y, phaseX, phaseY, w);
  vec3 c = texture(u_tex, (src + 0.5) / u_src).rgb;
  c = colorCorrect(clamp(c + (y - getY(c)), 0.0, 1.0));
  if (u_gamma != 1.0) c = pow(c, vec3(1.0 / u_gamma));
  o_color = vec4(c, 1.0);
}
)";

static PostSettings s_post;
static GLuint s_fxaaProg, s_scaleProg, s_postTex, s_postFbo;
static GLint s_fxaaURcp, s_fxaaUFlip, s_scaleUSrc, s_scaleUDst, s_scaleUFilter, s_scaleUSharpen, s_scaleUGamma,
    s_scaleUFlip, s_scaleUCc;
static int s_postW, s_postH;
static GLuint s_easuProg, s_rcasProg, s_fsrTex, s_fsrFbo;
static GLint s_easuUSrc, s_easuUFlip, s_rcasUDst, s_rcasUCon, s_rcasUGamma, s_rcasUFlip, s_rcasUCc;
static int s_fsrW, s_fsrH;
static GLuint s_nisProg, s_nisCoef;
static GLint s_nisUSrc, s_nisUSharp, s_nisUGamma, s_nisUFlip, s_nisUCc;

// The colour correction's uniform (u_cc) for the settings: the matrix from the
// game's colour space to BT.709 in rows 0-2, then the gammas. The matrices take
// linear RGB in each space's primaries to BT.709's, computed from their
// chromaticities: SMPTE 170M (0.630, 0.340 / 0.310, 0.595 / 0.155, 0.070) and
// EBU (0.640, 0.330 / 0.290, 0.600 / 0.150, 0.060), both with D65's white, so
// white stays white; NTSC-J is SMPTE 170M's primaries with 9300K+27MPCD's white
// (0.281, 0.311), not adapted to D65 (the bluer white is what the TVs showed),
// scaled so that white's blue is 1, as it is the most of the three: white is
// 0.598, 0.855, 1 (linear), not clipped into cyan.
static void colorCorrectUniform(const PostSettings& p, float out[16]) {
    static const float kMatrices[4][9] = {
        {1, 0, 0, 0, 1, 0, 0, 0, 1},
        {0.939542064f, 0.050181357f, 0.010276579f, 0.017772223f, 0.965792862f, 0.016434914f, -0.001621600f, -0.004369750f,
         1.005991350f},
        {0.544300424f, 0.043061576f, 0.010263277f, 0.010295897f, 0.828765217f, 0.016413641f, -0.000939434f, -0.003749765f,
         1.004689199f},
        {1.044043209f, -0.044043209f, 0.0f, 0.0f, 1.0f, 0.0f, 0.0f, 0.011793378f, 0.988206622f},
    };
    const int space = p.colorSpace >= 0 && p.colorSpace <= 3 ? p.colorSpace : 0;
    for (int r = 0; r < 3; r++) {
        for (int c = 0; c < 3; c++) out[r * 4 + c] = kMatrices[space][r * 3 + c];
        out[r * 4 + 3] = 0.0f;
    }
    const bool on = space != 0 || p.gameGamma > 0.0f;
    const float decode = p.gameGamma > 0.0f ? p.gameGamma : 2.35f;
    // the game's gamma off: back as it was decoded; HDR: the 2.2 Direct3D decodes with
    const float encode = p.gameGamma <= 0.0f ? decode : hdrActive() ? 2.2f : p.displayGamma;
    out[12] = on ? decode : 0.0f;
    out[13] = encode;
    out[14] = out[15] = 0.0f;
}

// FSR 1's and NIS's programs, made when the scaler is first set to them (at start by
// SMS_PRESENT_FILTER, or later from the settings menu), on the GL thread.
static void postInitFsr() {
    if (s_easuProg) return;
    s_easuProg = compileProgram(kPostVs, kEasuFs);
    glUseProgram(s_easuProg);
    glUniform1i(glGetUniformLocation(s_easuProg, "u_tex"), 0);
    s_easuUSrc = glGetUniformLocation(s_easuProg, "u_src");
    s_easuUFlip = glGetUniformLocation(s_easuProg, "u_flip");
    s_rcasProg = compileProgram(kPostVs, kRcasFs);
    glUseProgram(s_rcasProg);
    glUniform1i(glGetUniformLocation(s_rcasProg, "u_tex"), 0);
    s_rcasUDst = glGetUniformLocation(s_rcasProg, "u_dst");
    s_rcasUCon = glGetUniformLocation(s_rcasProg, "u_con");
    s_rcasUGamma = glGetUniformLocation(s_rcasProg, "u_gamma");
    s_rcasUFlip = glGetUniformLocation(s_rcasProg, "u_flip");
    s_rcasUCc = glGetUniformLocation(s_rcasProg, "u_cc");
}

static void postInitNis() {
    if (s_nisProg) return;
    s_nisProg = compileProgram(kPostVs, kNisFs);
    glUseProgram(s_nisProg);
    glUniform1i(glGetUniformLocation(s_nisProg, "u_tex"), 0);
    glUniform1i(glGetUniformLocation(s_nisProg, "u_coef"), 1);
    s_nisUSrc = glGetUniformLocation(s_nisProg, "u_src");
    s_nisUSharp = glGetUniformLocation(s_nisProg, "u_sharp");
    s_nisUGamma = glGetUniformLocation(s_nisProg, "u_gamma");
    s_nisUFlip = glGetUniformLocation(s_nisProg, "u_flip");
    s_nisUCc = glGetUniformLocation(s_nisProg, "u_cc");
    // the filter banks as NVScaler reads them: per phase, 8 taps of the scaler then 8 of the USM
    float coef[64][16] = {};
    for (int p = 0; p < 64; p++)
        for (int i = 0; i < 6; i++) {
            coef[p][i] = kNisCoefScale[p][i];
            coef[p][8 + i] = kNisCoefUsm[p][i];
        }
    glGenTextures(1, &s_nisCoef);
    glBindTexture(GL_TEXTURE_2D, s_nisCoef);
    glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA32F, 4, 64, 0, GL_RGBA, GL_FLOAT, coef);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_NEAREST);
}

PostSettings postSettings() { return s_post; }

// Changes the post-processing while the game runs (the GL thread; the settings menu).
void postApply(const PostSettings& p) {
    if (p.filter == 3) postInitFsr();
    if (p.filter == 4) postInitNis();
    s_post = p;
    glcInvalidate();  // the programs' set-up left GL state of its own
}

static void postInit() {
    if (const char* e = getenv("SMS_FXAA")) s_post.fxaa = atoi(e) != 0;
    if (const char* e = getenv("SMS_PRESENT_FILTER"))
        s_post.filter = !strcmp(e, "nearest") ? 1 : !strcmp(e, "sharp") ? 2 : !strcmp(e, "fsr") ? 3 : !strcmp(e, "nis") ? 4 : 0;
    if (const char* e = getenv("SMS_SHARPEN")) s_post.sharpen = std::max(0.0f, std::min(1.0f, float(atof(e)) / 100.0f));
    if (const char* e = getenv("SMS_GAMMA")) {
        float v = float(atof(e));
        if (v >= 0.3f && v <= 3.0f) s_post.gamma = v;
    }
    if (const char* e = getenv("SMS_ASPECT")) s_post.aspect = !strcmp(e, "stretch") ? 1 : !strcmp(e, "integer") ? 2 : 0;
    if (const char* e = getenv("SMS_COLOR_SPACE"))
        s_post.colorSpace = !strcmp(e, "ntsc-m") ? 1 : !strcmp(e, "ntsc-j") ? 2 : !strcmp(e, "pal") ? 3 : 0;
    if (const char* e = getenv("SMS_GAME_GAMMA")) {
        float v = float(atof(e));
        if (v >= 2.2f && v <= 2.8f) s_post.gameGamma = v;
    }
    if (const char* e = getenv("SMS_DISPLAY_GAMMA")) {
        float v = float(atof(e));
        if (v >= 1.8f && v <= 2.8f) s_post.displayGamma = v;
    }
    s_fxaaProg = compileProgram(kPostVs, kFxaaFs);
    glUseProgram(s_fxaaProg);
    glUniform1i(glGetUniformLocation(s_fxaaProg, "u_tex"), 0);
    s_fxaaURcp = glGetUniformLocation(s_fxaaProg, "u_rcp");
    s_fxaaUFlip = glGetUniformLocation(s_fxaaProg, "u_flip");
    s_scaleProg = compileProgram(kPostVs, kScaleFs);
    glUseProgram(s_scaleProg);
    glUniform1i(glGetUniformLocation(s_scaleProg, "u_tex"), 0);
    s_scaleUSrc = glGetUniformLocation(s_scaleProg, "u_src");
    s_scaleUDst = glGetUniformLocation(s_scaleProg, "u_dst");
    s_scaleUFilter = glGetUniformLocation(s_scaleProg, "u_filter");
    s_scaleUSharpen = glGetUniformLocation(s_scaleProg, "u_sharpen");
    s_scaleUGamma = glGetUniformLocation(s_scaleProg, "u_gamma");
    s_scaleUFlip = glGetUniformLocation(s_scaleProg, "u_flip");
    s_scaleUCc = glGetUniformLocation(s_scaleProg, "u_cc");
    if (s_post.filter == 3) postInitFsr();
    if (s_post.filter == 4) postInitNis();
    static const char* const kFilters[] = {"bilinear", "nearest", "sharp", "FSR 1", "NIS"};
    static const char* const kAspects[] = {"keep", "stretch", "integer"};
    logmsg("post-processing: FXAA %s, scaler %s, sharpen %d%%, brightness %.2f, aspect %s", s_post.fxaa ? "on" : "off",
           kFilters[s_post.filter], int(s_post.sharpen * 100.0f + 0.5f), double(s_post.gamma), kAspects[s_post.aspect]);
    if (s_post.colorSpace || s_post.gameGamma > 0.0f) {
        static const char* const kSpaces[] = {"off", "NTSC-M", "NTSC-J", "PAL"};
        char display[16];
        snprintf(display, sizeof display, "%.2f", double(s_post.displayGamma));
        logmsg("colour correction: colour space %s, game gamma %.2f, display gamma %s", kSpaces[s_post.colorSpace],
               double(s_post.gameGamma > 0.0f ? s_post.gameGamma : 2.35f),
               s_post.gameGamma <= 0.0f ? "as the game's" : s_post.displayGamma > 0.0f ? display : "sRGB");
    }
}

// Draws `tex` (w x h, row 0 at the top) into the viewport (ox, oy, vw, vh) of
// framebuffer 0, through FXAA when it is on.
static void postPresent(GLuint tex, int w, int h, int ox, int oy, int vw, int vh) {
    glDisable(GL_BLEND);
    glDisable(GL_DEPTH_TEST);
    glDisable(GL_CULL_FACE);
    glDisable(GL_COLOR_LOGIC_OP);
    glDisable(GL_CLIP_DISTANCE0);
    glDisable(GL_CLIP_DISTANCE0 + 1);
    glDisable(GL_CLIP_DISTANCE0 + 2);
    glDisable(GL_SCISSOR_TEST);
    glBindSampler(0, 0);
    glActiveTexture(GL_TEXTURE0);
    glBindVertexArray(s_copyVao);
    float cc[16];
    colorCorrectUniform(s_post, cc);
    if (s_post.fxaa) {
        if (!s_postTex || s_postW != w || s_postH != h) {
            if (!s_postTex) glGenTextures(1, &s_postTex);
            glBindTexture(GL_TEXTURE_2D, s_postTex);
            glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA8, w, h, 0, GL_RGBA, GL_UNSIGNED_BYTE, nullptr);
            glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_LINEAR);
            glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
            glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
            glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
            if (!s_postFbo) glGenFramebuffers(1, &s_postFbo);
            glBindFramebuffer(GL_FRAMEBUFFER, s_postFbo);
            glFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, s_postTex, 0);
            s_postW = w;
            s_postH = h;
        }
        glBindFramebuffer(GL_FRAMEBUFFER, s_postFbo);
        glViewport(0, 0, w, h);
        glUseProgram(s_fxaaProg);
        glUniform2f(s_fxaaURcp, 1.0f / float(w), 1.0f / float(h));
        glUniform1i(s_fxaaUFlip, 0);
        glBindTexture(GL_TEXTURE_2D, tex);
        glDrawArrays(GL_TRIANGLE_STRIP, 0, 4);
        tex = s_postTex;
    }
    if (s_post.filter == 4 && (vw > w || vh > h)) {
        // NIS: one pass into the present framebuffer (the window, or HDR's
        // SDR texture). NVScalerUpdateConfig's SDR sharpness ramps, with
        // Sharpening 0..100% as NIS's 50 to 100% sharpness (50% is NVIDIA's
        // default)
        const float slider = 0.5f * s_post.sharpen;
        const float maxScale = 1.25f, minScale = 1.25f, limitScale = 1.25f;
        const float strengthMin = std::max(0.0f, 0.4f + slider * minScale * 1.2f), strengthMax = 1.6f + slider * maxScale * 1.8f;
        const float limitMin = std::max(0.1f, 0.14f + slider * limitScale * 0.32f), limitMax = 0.5f + slider * limitScale * 0.6f;
        glBindFramebuffer(GL_FRAMEBUFFER, g_presentFbo);
        glViewport(ox, oy, vw, vh);
        glUseProgram(s_nisProg);
        glUniform2f(s_nisUSrc, float(w), float(h));
        const float sharp[4] = {strengthMin, strengthMax - strengthMin, limitMin, limitMax - limitMin};
        glUniform4fv(s_nisUSharp, 1, sharp);
        glUniform1f(s_nisUGamma, s_post.gamma);
        glUniform4fv(s_nisUCc, 4, cc);
        glUniform1i(s_nisUFlip, 1);  // XFB row 0 is the top; the window's row 0 is its bottom
        glActiveTexture(GL_TEXTURE1);
        glBindSampler(1, 0);
        glBindTexture(GL_TEXTURE_2D, s_nisCoef);
        glActiveTexture(GL_TEXTURE0);
        glBindTexture(GL_TEXTURE_2D, tex);
        glDrawArrays(GL_TRIANGLE_STRIP, 0, 4);
        glBindVertexArray(s_vao);
        return;
    }
    if (s_post.filter == 3 && (vw > w || vh > h)) {
        // FSR 1: EASU upscales into a viewport-sized texture (turned the
        // window's way up), then RCAS sharpens it into the window
        if (!s_fsrTex || s_fsrW != vw || s_fsrH != vh) {
            if (!s_fsrTex) glGenTextures(1, &s_fsrTex);
            glBindTexture(GL_TEXTURE_2D, s_fsrTex);
            glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA8, vw, vh, 0, GL_RGBA, GL_UNSIGNED_BYTE, nullptr);
            glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
            glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_NEAREST);
            glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
            glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
            if (!s_fsrFbo) glGenFramebuffers(1, &s_fsrFbo);
            glBindFramebuffer(GL_FRAMEBUFFER, s_fsrFbo);
            glFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, s_fsrTex, 0);
            s_fsrW = vw;
            s_fsrH = vh;
        }
        glBindFramebuffer(GL_FRAMEBUFFER, s_fsrFbo);
        glViewport(0, 0, vw, vh);
        glUseProgram(s_easuProg);
        glUniform2f(s_easuUSrc, float(w), float(h));
        glUniform1i(s_easuUFlip, 1);  // XFB row 0 is the top; the window's row 0 is its bottom
        glBindTexture(GL_TEXTURE_2D, tex);
        glDrawArrays(GL_TRIANGLE_STRIP, 0, 4);
        glBindFramebuffer(GL_FRAMEBUFFER, g_presentFbo);
        glViewport(ox, oy, vw, vh);
        glUseProgram(s_rcasProg);
        glUniform2f(s_rcasUDst, float(vw), float(vh));
        // Sharpening 0..100% is RCAS's 1 to 0 stops below its strongest
        glUniform1f(s_rcasUCon, exp2f(-(1.0f - s_post.sharpen)));
        glUniform1f(s_rcasUGamma, s_post.gamma);
        glUniform4fv(s_rcasUCc, 4, cc);
        glUniform1i(s_rcasUFlip, 0);
        glBindTexture(GL_TEXTURE_2D, s_fsrTex);
        glDrawArrays(GL_TRIANGLE_STRIP, 0, 4);
        glBindVertexArray(s_vao);
        return;
    }
    glBindFramebuffer(GL_FRAMEBUFFER, g_presentFbo);
    glViewport(ox, oy, vw, vh);
    glUseProgram(s_scaleProg);
    glUniform2f(s_scaleUSrc, float(w), float(h));
    glUniform2f(s_scaleUDst, float(vw), float(vh));
    glUniform1i(s_scaleUFilter, s_post.filter >= 3 ? 0 : s_post.filter);  // FSR or NIS not upscaling: bilinear
    glUniform1f(s_scaleUSharpen, s_post.sharpen);
    glUniform1f(s_scaleUGamma, s_post.gamma);
    glUniform4fv(s_scaleUCc, 4, cc);
    glUniform1i(s_scaleUFlip, 1);  // XFB row 0 is the top; the window's row 0 is its bottom
    glBindTexture(GL_TEXTURE_2D, tex);
    glDrawArrays(GL_TRIANGLE_STRIP, 0, 4);
    glBindVertexArray(s_vao);
}

// The EFB at the internal resolution s_scale, with s_msaa samples (0: none): the colour and depth
// textures, and with MSAA the multisampled buffers the game draws into, which are resolved into
// those. False when the buffers do not fit in the GPU's memory or a framebuffer is incomplete; the
// caller then frees what is left (efbFree) and builds the last size again. MSAA the driver cannot
// make a framebuffer of falls back to none, and s_msaa says so.
static bool efbBuild() {
    const int W = scaled(s_efbW), H = scaled(EFB_H);
    while (glGetError() != GL_NO_ERROR) {}
    glGenTextures(1, &s_efbColor);
    glBindTexture(GL_TEXTURE_2D, s_efbColor);
    glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA8, W, H, 0, GL_RGBA, GL_UNSIGNED_BYTE, nullptr);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_LINEAR);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
    glGenTextures(1, &s_efbDepth);
    glBindTexture(GL_TEXTURE_2D, s_efbDepth);
    glTexImage2D(GL_TEXTURE_2D, 0, GL_DEPTH_COMPONENT24, W, H, 0, GL_DEPTH_COMPONENT, GL_UNSIGNED_INT, nullptr);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_NEAREST);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
    glGenFramebuffers(1, &s_efbFbo);
    if (s_msaa) {
        glGenRenderbuffers(1, &s_efbMsColor);
        glBindRenderbuffer(GL_RENDERBUFFER, s_efbMsColor);
        glRenderbufferStorageMultisample(GL_RENDERBUFFER, s_msaa, GL_RGBA8, W, H);
        glGenRenderbuffers(1, &s_efbMsDepth);
        glBindRenderbuffer(GL_RENDERBUFFER, s_efbMsDepth);
        glRenderbufferStorageMultisample(GL_RENDERBUFFER, s_msaa, GL_DEPTH_COMPONENT24, W, H);
        glBindRenderbuffer(GL_RENDERBUFFER, 0);
        glGenFramebuffers(1, &s_efbResolveFbo);
        glBindFramebuffer(GL_FRAMEBUFFER, s_efbResolveFbo);
        glFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, s_efbColor, 0);
        glFramebufferTexture2D(GL_FRAMEBUFFER, GL_DEPTH_ATTACHMENT, GL_TEXTURE_2D, s_efbDepth, 0);
        if (glCheckFramebufferStatus(GL_FRAMEBUFFER) != GL_FRAMEBUFFER_COMPLETE) logmsg("EFB resolve framebuffer incomplete");
        glBindFramebuffer(GL_FRAMEBUFFER, s_efbFbo);
        glFramebufferRenderbuffer(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_RENDERBUFFER, s_efbMsColor);
        glFramebufferRenderbuffer(GL_FRAMEBUFFER, GL_DEPTH_ATTACHMENT, GL_RENDERBUFFER, s_efbMsDepth);
        if (glCheckFramebufferStatus(GL_FRAMEBUFFER) == GL_FRAMEBUFFER_COMPLETE) {
            logmsg("anti-aliasing: %dx MSAA", s_msaa);
        } else {  // fall back to the plain EFB
            logmsg("anti-aliasing: %dx MSAA framebuffer incomplete, MSAA off", s_msaa);
            s_msaa = 0;
        }
    }
    if (!s_msaa) {
        glBindFramebuffer(GL_FRAMEBUFFER, s_efbFbo);
        glFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, s_efbColor, 0);
        glFramebufferTexture2D(GL_FRAMEBUFFER, GL_DEPTH_ATTACHMENT, GL_TEXTURE_2D, s_efbDepth, 0);
    }
    const bool complete = glCheckFramebufferStatus(GL_FRAMEBUFFER) == GL_FRAMEBUFFER_COMPLETE;
    if (!complete) logmsg("EFB framebuffer incomplete");
    glClearColor(0, 0, 0, 1);
    glClearDepth(1.0);
    glClear(GL_COLOR_BUFFER_BIT | GL_DEPTH_BUFFER_BIT);
    // a driver that allocates on first use reports a buffer that does not fit here
    return complete && glGetError() != GL_OUT_OF_MEMORY;
}

static void efbFree() {
    const GLuint textures[] = {s_efbColor, s_efbDepth};
    const GLuint renderbuffers[] = {s_efbMsColor, s_efbMsDepth};
    const GLuint framebuffers[] = {s_efbFbo, s_efbResolveFbo};
    glBindFramebuffer(GL_FRAMEBUFFER, 0);
    glDeleteTextures(2, textures);
    glDeleteRenderbuffers(2, renderbuffers);
    glDeleteFramebuffers(2, framebuffers);
    s_efbColor = s_efbDepth = s_efbMsColor = s_efbMsDepth = s_efbFbo = s_efbResolveFbo = 0;
}

static int s_maxSamples = 0;
static void forgetResolvedEfb();  // after the EFB's buffers are replaced
static void peekReset();          // after the EFB's width changed

// The EFB's width in game x for a width over 4:3 (a multiple of 2).
static int efbWidthFor(float wide) { return wide > 1.0f ? (int(float(EFB_W) * wide + 1.0f) & ~1) : EFB_W; }

// Everything the widescreen mapping derives from the width over 4:3. What was drawn under the old
// mapping is flushed or gone by now, so the per-draw mapping starts over.
static void setWide(float wide) {
    s_wide = wide;
    s_efbW = efbWidthFor(wide);
    s_ox = (s_efbW - EFB_W) / 2;
    s_stretch = float(s_efbW) / float(EFB_W);
    s_hudEdges = s_hudWanted && s_efbW != EFB_W;
    s_xmap = XMap();
    s_stretch2D = false;  // the game's faders set it again when they draw
    s_hud = false;
    s_hudPanes.clear();
    s_hudAnchor = -1.0f;
}

// Changes the internal resolution, the MSAA sample count and the width over 4:3 while the game
// runs (the GL thread, between frames, which the settings menu is). What the game drew into the old
// buffers is gone: the next frame draws the picture again. False, with the old buffers back, when
// the new ones do not fit or the driver cannot make them.
static bool efbRebuild(float scale, int msaa, float wide) {
    scale = std::max(1.0f, std::min(8.0f, scale));
    msaa = msaa > 1 ? std::min(msaa, s_maxSamples) : 0;
    wide = wide > 1.0f ? wide : 1.0f;
    if (scale == s_scale && msaa == s_msaa && wide == s_wide) return true;
    flushBatch();  // what the game queued for the old buffers
    const float oldScale = s_scale, oldWide = s_wide;
    const int oldMsaa = s_msaa, oldWidth = s_efbW;
    efbFree();
    s_scale = scale;
    s_msaa = msaa;
    if (wide != s_wide) setWide(wide);
    const bool ok = efbBuild() && s_msaa == msaa;
    if (!ok) {
        logmsg("internal resolution %gx with %d samples, %d wide did not fit; back to %gx with %d, %d wide",
               double(scale), msaa, s_efbW, double(oldScale), oldMsaa, efbWidthFor(oldWide));
        efbFree();
        s_scale = oldScale;
        s_msaa = oldMsaa;
        if (oldWide != s_wide) setWide(oldWide);
        if (!efbBuild()) logmsg("the EFB could not be built again");
    } else {
        logmsg("internal resolution %gx (%dx%d), %d samples", double(s_scale), scaled(s_efbW), scaled(EFB_H), s_msaa);
    }
    glcInvalidate();
    forgetResolvedEfb();
    if (s_efbW != oldWidth) peekReset();
    return ok;
}

bool rendererResize(float scale, int msaa) { return efbRebuild(scale, msaa, s_wide); }

// The screen format changed (the settings menu, at an area load): the EFB is rebuilt as wide as
// the format needs. False, with the old one back, when it does not fit.
bool rendererSetWide(float wide) { return efbRebuild(s_scale, s_msaa, wide); }

// Screen Icons At Edges (GXPC_SetHud): with the gameplay HUD not being drawn, which it is not
// while the menu runs.
void rendererSetHudEdges(bool on) {
    flushBatch();
    s_hudWanted = on;
    s_hudEdges = on && s_efbW != EFB_W;
    s_hud = false;
    s_hudPanes.clear();
    s_hudAnchor = -1.0f;
}
bool rendererHudEdges() { return s_hudWanted; }
int rendererMsaa() { return s_msaa; }
int rendererMaxSamples() { return s_maxSamples; }
void rendererEfbSize(int* w, int* h) {
    *w = scaled(s_efbW);
    *h = scaled(EFB_H);
}

void rendererInit(float efbScale) {
    s_scale = efbScale < 1.0f ? 1.0f : efbScale;
    g_gxStats = g_gxStats || statsEnv();  // settings.txt is read after static initialisation
    const char* renderer = (const char*)glGetString(GL_RENDERER);
    logmsg("OpenGL %s, renderer %s (%s)", (const char*)glGetString(GL_VERSION), renderer,
           (const char*)glGetString(GL_VENDOR));
    if (renderer && (strstr(renderer, "llvmpipe") || strstr(renderer, "softpipe") || strstr(renderer, "Software")))
        logmsg("WARNING: %s renders on the CPU and cannot keep the game at full speed. On Linux the 32-bit build "
               "gets a GPU driver only if its 32-bit GL libraries are installed; the 64-bit build "
               "(SMS_ARCH=64 ./build.sh) uses the system's driver.", renderer);
    if (const char* e = getenv("SMS_WIDESCREEN_HUD")) s_hudWanted = !strcmp(e, "edges");
    setWide(s_wide);
    if (s_efbW != EFB_W) logmsg("widescreen: EFB %dx%d", s_efbW, EFB_H);
    {
        GLint maxSamples = 0;
        glGetIntegerv(GL_MAX_SAMPLES, &maxSamples);
        s_maxSamples = int(maxSamples);
    }
    if (const char* e = getenv("SMS_MSAA")) s_msaa = atoi(e);
    if (s_msaa > 1) s_msaa = std::min(s_msaa, s_maxSamples);
    if (s_msaa < 2) s_msaa = 0;
    efbBuild();
    glGenFramebuffers(1, &s_tmpFbo);

    glcInvalidate();
    glGenVertexArrays(1, &s_vao);
    glcBindVertexArray(s_vao);
    s_stream.init(128u << 20, kArenaBytes);
    // Values of the attributes a packed format leaves out (see vaoForFormat):
    // the same defaults the loader used to write into every vertex.
    glVertexAttrib4f(1, 0.0f, 0.0f, 1.0f, 1.0f);  // normal
    glVertexAttrib4f(2, 0.0f, 0.0f, 0.0f, 1.0f);  // binormal
    glVertexAttrib4f(3, 0.0f, 0.0f, 0.0f, 1.0f);  // tangent
    glVertexAttrib4f(4, 1.0f, 1.0f, 1.0f, 1.0f);  // colour 0
    glVertexAttrib4f(5, 1.0f, 1.0f, 1.0f, 1.0f);  // colour 1
    for (GLuint i = 6; i < 14; i++) glVertexAttrib4f(i, 0.0f, 0.0f, 0.0f, 1.0f);  // texcoords

    glGetIntegerv(GL_UNIFORM_BUFFER_OFFSET_ALIGNMENT, &s_uboAlign);
    if (s_uboAlign < 16) s_uboAlign = 16;

    s_copyProg = compileProgram(kCopyVs, kCopyFs);
    glUseProgram(s_copyProg);
    glUniform1i(glGetUniformLocation(s_copyProg, "u_color"), 0);
    glUniform1i(glGetUniformLocation(s_copyProg, "u_depth"), 1);
    s_copyUMode = glGetUniformLocation(s_copyProg, "u_mode");
    s_copyURect = glGetUniformLocation(s_copyProg, "u_rect");
    s_copyUAlphaOne = glGetUniformLocation(s_copyProg, "u_alphaOne");
    s_copyUSrc = glGetUniformLocation(s_copyProg, "u_src");
    s_encProg = compileProgram(kCopyVs, kEncodeFs);
    glUseProgram(s_encProg);
    glUniform1i(glGetUniformLocation(s_encProg, "u_src"), 0);
    const GLfloat wholeRect[4] = {0.0f, 0.0f, 1.0f, 1.0f};
    glUniform4fv(glGetUniformLocation(s_encProg, "u_rect"), 1, wholeRect);
    s_encUSize = glGetUniformLocation(s_encProg, "u_size");
    s_encUMap = glGetUniformLocation(s_encProg, "u_map");
    s_encUStep = glGetUniformLocation(s_encProg, "u_step");
    s_encULayout = glGetUniformLocation(s_encProg, "u_layout");
    s_encUBytes = glGetUniformLocation(s_encProg, "u_bytes");
    glGenFramebuffers(1, &s_encFbo);
    glGenVertexArrays(1, &s_copyVao);
    postInit();
    glcInvalidate();
    s_ready = true;
}

// ------------------------------------------------------------------ batching
void onStateChange() {
    if (s_bidx.size || s_barenaIdx) flushBatch();
}

PrimClass primClass(uint8_t op) { return op >= 0xB8 ? PRIM_POINTS : op >= 0xA8 ? PRIM_LINES : PRIM_TRIS; }

uint8_t* primitiveBegin(uint8_t op, uint32_t n, uint32_t fmt, uint32_t stride) {
    PrimClass cls = primClass(op);
    if (batchHasVertices() && (cls != s_bclass || fmt != s_bfmt)) flushBatch();
    s_bclass = cls;
    s_bfmt = fmt;
    s_bstride = stride;
    s_bdata.size = size_t(s_bcount) * stride;
    return s_bdata.reserve(size_t(n) * stride);
}

uint32_t primitiveIndices(uint8_t op, uint32_t n, uint32_t base, uint32_t* w) {
    uint32_t* const w0 = w;
    auto tri = [&](uint32_t a, uint32_t b, uint32_t c) {
        w[0] = base + a;
        w[1] = base + b;
        w[2] = base + c;
        w += 3;
    };
    switch (op & 0xF8) {
    case 0x80:
    case 0x88:  // quads
        for (uint32_t i = 0; i + 3 < n; i += 4) {
            tri(i, i + 1, i + 2);
            tri(i, i + 2, i + 3);
        }
        break;
    case 0x90:
        for (uint32_t i = 0; i + 2 < n; i += 3) tri(i, i + 1, i + 2);
        break;
    case 0x98:
        for (uint32_t i = 2; i < n; i++) {
            if (i & 1) tri(i - 1, i - 2, i);
            else tri(i - 2, i - 1, i);
        }
        break;
    case 0xA0:
        for (uint32_t i = 2; i < n; i++) tri(0, i - 1, i);
        break;
    case 0xA8:
        for (uint32_t i = 0; i + 1 < n; i += 2) {
            *w++ = base + i;
            *w++ = base + i + 1;
        }
        break;
    case 0xB0:
        for (uint32_t i = 1; i < n; i++) {
            *w++ = base + i - 1;
            *w++ = base + i;
        }
        break;
    default:
        for (uint32_t i = 0; i < n; i++) *w++ = base + i;
        break;
    }
    return uint32_t(w - w0);
}

void primitiveEnd(uint8_t op, uint32_t n) {
    if (!s_ready || n == 0) return;
    uint32_t base = s_bcount;
    s_bcount += n;
    s_bdata.size = size_t(s_bcount) * s_bstride;
    uint32_t* w = s_bidx.reserve(size_t(n) * 3);  // no primitive makes more than 3 per vertex
    uint32_t k = primitiveIndices(op, n, base, w);
    noteStreamIndices(s_bidx.size, k);
    s_bidx.size += k;
    s_stats.vertices += n;
}

void appendDecoded(PrimClass cls, uint32_t fmt, uint32_t stride, const uint8_t* verts, uint32_t n, const uint32_t* idx,
                   uint32_t nidx) {
    if (batchHasVertices() && (cls != s_bclass || fmt != s_bfmt)) flushBatch();
    s_bclass = cls;
    s_bfmt = fmt;
    s_bstride = stride;
    s_bdata.size = size_t(s_bcount) * stride;
    if (!s_ready || n == 0) return;
    memcpy(s_bdata.reserve(size_t(n) * stride), verts, size_t(n) * stride);
    uint32_t base = s_bcount;
    s_bcount += n;
    s_bdata.size = size_t(s_bcount) * stride;
    uint32_t* w = s_bidx.reserve(nidx);
    for (uint32_t i = 0; i < nidx; i++) w[i] = idx[i] + base;
    noteStreamIndices(s_bidx.size, nidx);
    s_bidx.size += nidx;
    s_stats.vertices += n;
}

// ------------------------------------------------------------------ display-list arena
// Cached display-list runs (gx_fifo.cpp) are stored once in the arena, the
// part of the stream buffer after its ring (so batches draw them through the
// same VAOs), bump allocated. When it fills up it starts over once the GPU
// is done with it, and the runs are stored again as they are drawn.
// SMS_GX_DL_ARENA=0 copies them into each batch instead.
static size_t s_arenaPos = 0;  // from the arena's start
static uint32_t s_arenaGen = 1;

bool arenaEnabled() {
    static int on = -1;
    if (on < 0) {
        const char* e = getenv("SMS_GX_DL_ARENA");
        on = !(e && e[0] == '0');
    }
    return on != 0;
}
uint32_t arenaGeneration() { return s_arenaGen; }

bool arenaUpload(const uint8_t* verts, uint32_t n, uint32_t stride, const uint32_t* idx, uint32_t nidx, ArenaRef& out) {
    const size_t vbytes = size_t(n) * stride, ibytes = size_t(nidx) * 4, need = vbytes + stride + ibytes + 4;
    if (!s_ready || need > kArenaBytes / 8) return false;
    if (s_arenaPos + need > kArenaBytes) {  // start over, once nothing drawn from the arena is pending
        flushBatch();
        shadowReplay();  // Draw Shadows Together: the casts kept may read the arena
        GLsync done = glFenceSync(GL_SYNC_GPU_COMMANDS_COMPLETE, 0);
        glClientWaitSync(done, GL_SYNC_FLUSH_COMMANDS_BIT, 1000000000ull);
        glDeleteSync(done);
        s_arenaPos = 0;
        s_arenaGen++;
    }
    const size_t base = s_stream.size;
    const size_t vOff = (base + s_arenaPos + stride - 1) / stride * stride;
    const size_t iOff = (vOff + vbytes + 3) & ~size_t(3);
    s_stream.writeAt(vOff, verts, vbytes);
    s_stream.writeAt(iOff, idx, ibytes);
    s_arenaPos = iOff + ibytes - base;
    out.gen = s_arenaGen;
    out.baseVertex = int32_t(vOff / stride);
    out.iOff = iOff;
    return true;
}

void appendArena(PrimClass cls, uint32_t fmt, uint32_t stride, const ArenaRef& ref, uint32_t n, uint32_t nidx,
                 const uint8_t* verts) {
    if (batchHasVertices() && (cls != s_bclass || fmt != s_bfmt)) flushBatch();
    s_bclass = cls;
    s_bfmt = fmt;
    s_bstride = stride;
    s_bdata.size = size_t(s_bcount) * stride;
    if (!s_ready || n == 0 || nidx == 0) return;
    if (s_segs.empty() && s_bidx.size) s_segs.push_back(BatchSeg{false, 0, uint32_t(s_bidx.size), 0, 0, nullptr, 0});
    s_segs.push_back(BatchSeg{true, 0, nidx, ref.iOff, GLint(ref.baseVertex), verts, n});
    s_barenaVerts += n;
    s_barenaIdx += nidx;
    s_stats.vertices += n;
}

static inline int sext11(uint32_t v) { return int32_t(v << 21) >> 21; }
static inline float xff(uint32_t r) {
    float f;
    memcpy(&f, &g.xfReg[r], 4);
    return f;
}

GlCache g_glc;

void glcInvalidate() {
    // raw paths sample with the textures' own parameters: drop the samplers
    for (int u = 0; u < 8; u++)
        if (g_glc.sampler[u] != 0 && g_glc.sampler[u] != ~0u) glBindSampler(GLuint(u), 0);
    memset(&g_glc, 0xFF, sizeof(g_glc));  // ~0 names/enums, -1 flags, NaN floats
}

void glcForgetTexture(GLuint tex) {
    for (int u = 0; u < 8; u++)
        if (g_glc.tex[u] == tex) g_glc.tex[u] = ~0u;
}

static void applyGlState() {
    GlCache& c = g_glc;
    int W = scaled(s_efbW), H = scaled(EFB_H);
    if (c.fbo != s_efbFbo) {
        c.fbo = s_efbFbo;
        glBindFramebuffer(GL_FRAMEBUFFER, s_efbFbo);
    }
    if (c.vp[0] != 0 || c.vp[1] != 0 || c.vp[2] != W || c.vp[3] != H) {
        c.vp[0] = c.vp[1] = 0;
        c.vp[2] = W;
        c.vp[3] = H;
        glViewport(0, 0, W, H);
    }

    // scissor (registers hold coordinates + 342)
    uint32_t tl = g.bp[BP_SCISSOR_TL], br = g.bp[BP_SCISSOR_BR];
    int top = int(tl & 0x7FF) - 342, left = int((tl >> 12) & 0x7FF) - 342;
    int bottom = int(br & 0x7FF) - 342, right = int((br >> 12) & 0x7FF) - 342;
    int sw = right - left + 1, sh = bottom - top + 1;
    if (sw < 0) sw = 0;
    if (sh < 0) sh = 0;
    glcCap(GL_SCISSOR_TEST, c.scissor, true);
    scissorColumns(left, sw, s_xmap);
    if (s_split.on) {  // into the split view's part of the frame
        int t = int(floorf(splitY(float(top)))), b = int(ceilf(splitY(float(top + sh))));
        top = t;
        sh = b - t;
    }
    GLint sc[4] = {scaled(left), scaled(top), scaled(left + sw) - scaled(left), scaled(top + sh) - scaled(top)};
    if (memcmp(sc, c.sc, sizeof sc) != 0) {
        memcpy(c.sc, sc, sizeof sc);
        glScissor(sc[0], sc[1], sc[2], sc[3]);
    }

    // culling: GX front faces are clockwise on screen, which is counter-clockwise
    // in this framebuffer's (y-down) window coordinates
    uint32_t cull = (g.bp[BP_GENMODE] >> 14) & 3;
    if (c.frontFace != GL_CCW) {
        c.frontFace = GL_CCW;
        glFrontFace(GL_CCW);
    }
    if (cull == 0 || s_bclass != PRIM_TRIS || s_bwidened) glcCap(GL_CULL_FACE, c.cull, false);
    else {
        glcCap(GL_CULL_FACE, c.cull, true);
        GLenum cf = cull == 1 ? GL_BACK : cull == 2 ? GL_FRONT : GL_FRONT_AND_BACK;
        if (c.cullFace != cf) {
            c.cullFace = cf;
            glCullFace(cf);
        }
    }

    static const GLenum cmp[8] = {GL_NEVER, GL_LESS, GL_EQUAL, GL_LEQUAL, GL_GREATER, GL_NOTEQUAL, GL_GEQUAL, GL_ALWAYS};
    uint32_t z = g.bp[BP_ZMODE];
    GLboolean dmask = GL_FALSE;
    if (z & 1) {
        glcCap(GL_DEPTH_TEST, c.depth, true);
        GLenum df = cmp[(z >> 1) & 7];
        if (c.depthFunc != df) {
            c.depthFunc = df;
            glDepthFunc(df);
        }
        dmask = (z >> 4) & 1 ? GL_TRUE : GL_FALSE;
    } else {
        glcCap(GL_DEPTH_TEST, c.depth, false);
    }
    if (c.depthMask != dmask) {
        c.depthMask = dmask;
        glDepthMask(dmask);
    }

    uint32_t pix = g.bp[BP_PE_CONTROL] & 7;
    bool hasAlpha = pix == 1;  // GX_PF_RGBA6_Z24
    uint32_t cm = g.bp[BP_CMODE0], cm1 = g.bp[BP_CMODE1];
    bool colorUpd = (cm >> 3) & 1, alphaUpd = ((cm >> 4) & 1) && hasAlpha;
    GLboolean mask[4] = {GLboolean(colorUpd), GLboolean(colorUpd), GLboolean(colorUpd),
                         GLboolean(alphaUpd || ((cm1 >> 8) & 1 && hasAlpha))};
    if (memcmp(mask, c.cmask, sizeof mask) != 0) {
        memcpy(c.cmask, mask, sizeof mask);
        glColorMask(mask[0], mask[1], mask[2], mask[3]);
    }

    static const GLenum srcF[8] = {GL_ZERO, GL_ONE, GL_DST_COLOR, GL_ONE_MINUS_DST_COLOR,
                                   GL_SRC_ALPHA, GL_ONE_MINUS_SRC_ALPHA, GL_DST_ALPHA, GL_ONE_MINUS_DST_ALPHA};
    static const GLenum dstF[8] = {GL_ZERO, GL_ONE, GL_SRC_COLOR, GL_ONE_MINUS_SRC_COLOR,
                                   GL_SRC_ALPHA, GL_ONE_MINUS_SRC_ALPHA, GL_DST_ALPHA, GL_ONE_MINUS_DST_ALPHA};
    auto noDstAlpha = [&](GLenum f) {
        if (hasAlpha) return f;
        return f == GL_DST_ALPHA ? GLenum(GL_ONE) : f == GL_ONE_MINUS_DST_ALPHA ? GLenum(GL_ZERO) : f;
    };
    auto blendEq = [&](GLenum rgb, GLenum a) {
        if (c.beq[0] != rgb || c.beq[1] != a) {
            c.beq[0] = rgb;
            c.beq[1] = a;
            glBlendEquationSeparate(rgb, a);
        }
    };
    auto blendFunc = [&](GLenum s0, GLenum d0, GLenum s1, GLenum d1) {
        if (c.bf[0] != s0 || c.bf[1] != d0 || c.bf[2] != s1 || c.bf[3] != d1) {
            c.bf[0] = s0;
            c.bf[1] = d0;
            c.bf[2] = s1;
            c.bf[3] = d1;
            glBlendFuncSeparate(s0, d0, s1, d1);
        }
    };
    bool dstAlpha = ((cm1 >> 8) & 1) != 0;
    GLenum aSrc = GL_ONE, aDst = GL_ZERO;
    if (dstAlpha) {
        float bc = float(cm1 & 0xFF) / 255.0f;
        if (!(c.blendColor[3] == bc) || !(c.blendColor[0] == 0.0f)) {
            c.blendColor[0] = c.blendColor[1] = c.blendColor[2] = 0.0f;
            c.blendColor[3] = bc;
            glBlendColor(0, 0, 0, bc);
        }
        aSrc = GL_CONSTANT_ALPHA;
        aDst = GL_ZERO;
    }
    if (cm & 1) {
        glcCap(GL_COLOR_LOGIC_OP, c.logic, false);
        glcCap(GL_BLEND, c.blend, true);
        if ((cm >> 11) & 1) {
            blendEq(GL_FUNC_REVERSE_SUBTRACT, dstAlpha ? GL_FUNC_ADD : GL_FUNC_REVERSE_SUBTRACT);
            blendFunc(GL_ONE, GL_ONE, dstAlpha ? aSrc : GL_ONE, dstAlpha ? aDst : GL_ONE);
        } else {
            GLenum s = noDstAlpha(srcF[(cm >> 8) & 7]), d = noDstAlpha(dstF[(cm >> 5) & 7]);
            blendEq(GL_FUNC_ADD, GL_FUNC_ADD);
            blendFunc(s, d, dstAlpha ? aSrc : s, dstAlpha ? aDst : d);
        }
    } else if ((cm >> 1) & 1) {
        static const GLenum lop[16] = {GL_CLEAR, GL_AND, GL_AND_REVERSE, GL_COPY, GL_AND_INVERTED, GL_NOOP,
                                       GL_XOR, GL_OR, GL_NOR, GL_EQUIV, GL_INVERT, GL_OR_REVERSE,
                                       GL_COPY_INVERTED, GL_OR_INVERTED, GL_NAND, GL_SET};
        glcCap(GL_BLEND, c.blend, false);
        glcCap(GL_COLOR_LOGIC_OP, c.logic, true);
        GLenum op = lop[(cm >> 12) & 15];
        if (c.logicOp != op) {
            c.logicOp = op;
            glLogicOp(op);
        }
    } else if (dstAlpha) {
        glcCap(GL_COLOR_LOGIC_OP, c.logic, false);
        glcCap(GL_BLEND, c.blend, true);
        blendEq(GL_FUNC_ADD, GL_FUNC_ADD);
        blendFunc(GL_ONE, GL_ZERO, aSrc, aDst);
    } else {
        glcCap(GL_COLOR_LOGIC_OP, c.logic, false);
        glcCap(GL_BLEND, c.blend, false);
    }

    // GX's near and far clipping is the two clip distances. GL's own depth
    // clip repeats it, but rounding can put a vertex exactly on the far plane
    // just past it (the episode select's background quad, clipped away whole),
    // so it is off while they clip; draws with GX clipping off keep it.
    bool clipOn = g.xfReg[0x05] == 0;
    glcCap(GL_CLIP_DISTANCE0, c.clip0, clipOn);
    glcCap(GL_CLIP_DISTANCE0 + 1, c.clip1, clipOn);
    glcCap(GL_CLIP_DISTANCE0 + 2, c.clip2, g.userClipOn);
    glcCap(GL_DEPTH_CLAMP, c.depthClamp, clipOn);
    uint32_t lp = g.bp[BP_LPSIZE];
    float pt = float((lp >> 8) & 0xFF) / 6.0f * float(s_scale);
    if (pt < 1.0f) pt = 1.0f;
    if (!(c.pointSize == pt)) {
        c.pointSize = pt;
        glPointSize(pt);
    }
    if (!(c.lineWidth == 1.0f)) {
        c.lineWidth = 1.0f;
        glLineWidth(1.0f);
    }
}

// The draw's viewport as the vertex shader's u_vp: scale (x, y, z), then centre
// (x, y, z), in EFB pixels.
static void drawViewport(float vp[8]) {
    const float v[8] = {xff(XFR_VIEWPORT), xff(XFR_VIEWPORT + 1), xff(XFR_VIEWPORT + 2), 0.0f,
                        xff(XFR_VIEWPORT + 3), xff(XFR_VIEWPORT + 4), xff(XFR_VIEWPORT + 5), 0.0f};
    memcpy(vp, v, sizeof v);
    if (s_efbW != EFB_W) {  // the draw's widescreen mapping (centre and half-width, clip x scale)
        vp[4] = (vp[4] - 342.0f) * s_xmap.a + s_xmap.b + 342.0f;
        vp[0] *= s_xmap.a * s_xmap.clip;
    }
    if (s_split.on) {  // the split view's part of the frame
        vp[4] = splitX(vp[4] - 342.0f) + 342.0f;
        vp[0] *= s_split.sx;
        vp[5] = splitY(vp[5] - 342.0f) + 342.0f;
        vp[1] *= s_split.sy;
    }
}

static void uploadUniforms(const ShaderProgram* sp, float texW[8], float texH[8]) {
    UniformCache& uc = sp->uc;
    // uploads `value` (same size as the cached copy) only when it changed
#define UNI(loc, field, value, call)                                               \
    if (!uc.init || memcmp(uc.field, value, sizeof uc.field) != 0) {                \
        memcpy(uc.field, value, sizeof uc.field);                                   \
        if (sp->loc >= 0) call;                                                     \
    }
    GLint iv[16];
    for (int i = 0; i < 4; i++) {
        uint32_t ra = g.bp[BP_TEV_REG + 2 * i], bg = g.bp[BP_TEV_REG + 2 * i + 1];
        iv[4 * i + 0] = sext11(ra & 0x7FF);
        iv[4 * i + 1] = sext11((bg >> 12) & 0x7FF);
        iv[4 * i + 2] = sext11(bg & 0x7FF);
        iv[4 * i + 3] = sext11((ra >> 12) & 0x7FF);
    }
    UNI(uTevReg, tevreg, iv, glUniform4iv(sp->uTevReg, 4, iv));
    for (int i = 0; i < 4; i++) {
        uint32_t ra = g.kreg[2 * i], bg = g.kreg[2 * i + 1];
        iv[4 * i + 0] = int(ra & 0xFF);
        iv[4 * i + 1] = int((bg >> 12) & 0xFF);
        iv[4 * i + 2] = int(bg & 0xFF);
        iv[4 * i + 3] = int((ra >> 12) & 0xFF);
    }
    UNI(uKonst, konst, iv, glUniform4iv(sp->uKonst, 4, iv));

    // manual texcoord scaling: coordinates are in units of the given size
    float ts[16];
    for (int c = 0; c < 8; c++) ts[2 * c] = ts[2 * c + 1] = 1.0f;
    uint32_t nst = ((g.bp[BP_GENMODE] >> 10) & 15) + 1;
    for (uint32_t s = 0; s < nst; s++) {
        uint32_t ord = (g.bp[BP_TREF + (s >> 1)] >> ((s & 1) * 12)) & 0x3FF;
        uint32_t map = ord & 7, coord = (ord >> 3) & 7;
        if (g.tcManual[coord] && texW[map] > 0) {
            ts[2 * coord] = float((g.bp[BP_SU_SSIZE + 2 * coord] & 0xFFFF) + 1) / texW[map];
            ts[2 * coord + 1] = float((g.bp[BP_SU_SSIZE + 2 * coord + 1] & 0xFFFF) + 1) / texH[map];
        }
    }
    UNI(uTexScale, texscale, ts, glUniform2fv(sp->uTexScale, 8, ts));
    float tsz[16];
    for (int m = 0; m < 8; m++) {
        tsz[2 * m] = texW[m] > 0 ? texW[m] : 1.0f;
        tsz[2 * m + 1] = texH[m] > 0 ? texH[m] : 1.0f;
    }
    UNI(uTexSize, texsize, tsz, glUniform2fv(sp->uTexSize, 8, tsz));
    uint32_t ac = g.bp[BP_ALPHACOMPARE];
    GLint ar[2] = {GLint(ac & 0xFF), GLint((ac >> 8) & 0xFF)};
    UNI(uAlphaRef, alpharef, ar, glUniform2iv(sp->uAlphaRef, 1, ar));

    // fog
    uint32_t f0 = g.bp[BP_FOG0], f1 = g.bp[BP_FOG1], f2 = g.bp[BP_FOG2], f3 = g.bp[BP_FOG3];
    auto fogFloat = [](uint32_t r) {
        uint32_t bits = ((r >> 19) & 1) << 31 | ((r >> 11) & 0xFF) << 23 | (r & 0x7FF) << 12;
        float f;
        memcpy(&f, &bits, 4);
        return f;
    };
    float a = fogFloat(f0), c = fogFloat(f3);
    int bs = int(f2 & 31);
    float A = ldexpf(a, bs);
    float B = ldexpf(float(f1 & 0xFFFFFF) / 8388638.0f, bs - 1);
    float fog[4] = {A, B, c, float((f3 >> 20) & 1)};
    UNI(uFog, fog, fog, glUniform4fv(sp->uFog, 1, fog));
    uint32_t fc = g.bp[BP_FOG_COLOR];
    float fcol[4] = {float((fc >> 16) & 255) / 255.0f, float((fc >> 8) & 255) / 255.0f, float(fc & 255) / 255.0f, 1.0f};
    UNI(uFogColor, fogcolor, fcol, glUniform4fv(sp->uFogColor, 1, fcol));

    float im[24];
    for (int m = 0; m < 3; m++) {
        uint32_t r0 = g.bp[BP_IND_MTX + 3 * m], r1 = g.bp[BP_IND_MTX + 3 * m + 1], r2 = g.bp[BP_IND_MTX + 3 * m + 2];
        int sc = int(((r0 >> 22) & 3) | ((r1 >> 22) & 3) << 2 | ((r2 >> 22) & 3) << 4) - 17;
        float* row0 = &im[8 * m];
        float* row1 = &im[8 * m + 4];
        row0[0] = sext11(r0 & 0x7FF) / 1024.0f;
        row1[0] = sext11((r0 >> 11) & 0x7FF) / 1024.0f;
        row0[1] = sext11(r1 & 0x7FF) / 1024.0f;
        row1[1] = sext11((r1 >> 11) & 0x7FF) / 1024.0f;
        row0[2] = sext11(r2 & 0x7FF) / 1024.0f;
        row1[2] = sext11((r2 >> 11) & 0x7FF) / 1024.0f;
        row0[3] = float(sc);  // the scale's exponent: the shader shifts by it
        row1[3] = 0.0f;
    }
    UNI(uIndMtx, indmtx, im, glUniform4fv(sp->uIndMtx, 6, im));

    float efb[2] = {float(s_efbW), float(EFB_H)};
    UNI(uEfb, efb, efb, glUniform2fv(sp->uEfb, 1, efb));
    float lw[1] = {float(g.bp[BP_LPSIZE] & 0xFF) / 6.0f};  // line programs: GXSetLineWidth's sixths of a pixel
    UNI(uLineWidth, linewidth, lw, glUniform1fv(sp->uLineWidth, 1, lw));
    float proj[8] = {xff(XFR_PROJ), xff(XFR_PROJ + 1), xff(XFR_PROJ + 2), xff(XFR_PROJ + 3),
                     xff(XFR_PROJ + 4), xff(XFR_PROJ + 5), float(g.xfReg[XFR_PROJ + 6] & 1), 0.0f};
    UNI(uProj, proj, proj, glUniform4fv(sp->uProj, 2, proj));
    float vp[8];
    drawViewport(vp);
    UNI(uViewport, vp, vp, glUniform4fv(sp->uViewport, 2, vp));
    float ch[16];
    const int regs[4] = {XFR_AMB0, XFR_AMB0 + 1, XFR_MAT0, XFR_MAT0 + 1};
    for (int i = 0; i < 4; i++) {
        uint32_t v = g.xfReg[regs[i]];
        ch[4 * i + 0] = float((v >> 24) & 255) / 255.0f;
        ch[4 * i + 1] = float((v >> 16) & 255) / 255.0f;
        ch[4 * i + 2] = float((v >> 8) & 255) / 255.0f;
        ch[4 * i + 3] = float(v & 255) / 255.0f;
    }
    UNI(uAmbMat, ambmat, ch, glUniform4fv(sp->uAmbMat, 4, ch));
    float uclip[4] = {0.0f, 0.0f, 0.0f, 1.0f};
    if (g.userClipOn) memcpy(uclip, g.userClip, sizeof uclip);
    UNI(uUserClip, uclip, uclip, glUniform4fv(sp->uUserClip, 1, uclip));
    float wet[8] = {g.wet, g.wetLook[0], g.wetLook[1], g.smoothDraw ? 1.0f : 0.0f,  // [3]: Smooth Characters' draw
                    g.wetLine[0], g.wetLine[1], g.wetLine[2], g.wetLine[3]};
    UNI(uWet, wet, wet, glUniform4fv(sp->uWet, 2, wet));
    if (sp->uShell >= 0) {  // only a ladder layer's program has it
        UNI(uShell, shell, g.shell, glUniform4fv(sp->uShell, 2, g.shell));
    }
    if (sp->uWetc >= 0) {  // only a wet character's program has it
        UNI(uWetc, wetc, g.wetChars, glUniform4fv(sp->uWetc, 18, g.wetChars));
    }
    float shadow[48];
    memcpy(shadow, g.shadow, sizeof shadow);
    static const float kMarioSelfShadowSkip = 45.0f;  // units toward the sun (his cap to his chin)
    // received only in the main camera's view, and not on see-through surfaces that write no depth
    // (water, glass): the shadow falls through them onto what is under them (else it shows twice,
    // on the water's surface and on the sand below)
    const uint32_t scm = g.bp[BP_CMODE0];
    const bool seeThrough = (scm & 1) && !((g.bp[BP_ZMODE] >> 4) & 1);
    // nor on what is drawn through indirect texturing: the game's sea draws a copy of what is under
    // it (the sea floor, its shadow already on it) warped by its ripples, solid, on its surface
    const bool warped = ((g.bp[BP_GENMODE] >> 16) & 7) != 0;
    shadow[43] = g.shadowMain && !seeThrough && !warped && !g.shadowNoReceive ? 1.0f : 0.0f;
    // blended: what is drawn see-through (its alpha under 0.9: water) neither receives nor casts
    shadow[45] = (scm & 1) ? 1.0f : 0.0f;
    // a cast-only draw (Water Shadows' drops): its alpha is how much of the sun it takes, drawn into
    // the map as a fine scatter of points (the soft edges' filtering makes it a lighter shadow)
    if (g.shadowCastOnly) shadow[45] = 2.0f;
    if (s_castReplay) shadow[45] = 0.0f;  // Draw Shadows Together: a solid batch's cast, drawn later
    // Mario's own draw: looked up from a little toward the sun, so that he takes no shadow of
    // himself (his cap's on his nose) but still the world's (a tree's, a building's) on him
    shadow[46] = g.shadowTag ? kMarioSelfShadowSkip : 0.0f;
    UNI(uShadow, shadow, shadow, glUniform4fv(sp->uShadow, 12, shadow));
    float plight[68];
    memcpy(plight, g.plight, sizeof plight);
    // Only on what stands in the world: drawn depth tested, solid or see-through (source alpha
    // over what is behind). Not on glows (the fire itself: it is the light), nor on what darkens
    // or tints what is behind it (a stage's night shade, drawn over it multiplied: lit, it would
    // darken everything), nor on logic ops.
    const uint32_t pcm = g.bp[BP_CMODE0];
    const bool blend = pcm & 1, logic = (pcm >> 1) & 1, sub = (pcm >> 11) & 1;
    const uint32_t srcf = (pcm >> 8) & 7, dstf = (pcm >> 5) & 7;
    // see-through over what is behind (water, glass): any blend that neither adds onto it (dst
    // ONE: a glow) nor multiplies it (by a colour: shades and tints)
    const bool plain = !logic && !sub
                       && (!blend || (srcf != 0 && srcf != 2 && srcf != 3 && dstf != 1 && dstf != 2 && dstf != 3));
    const bool tested = g.bp[BP_ZMODE] & 1;
    plight[64] = g.plightActive && plain && tested ? float(g.plightShown) : 0.0f;
    if (g.plightActive && !(plain && tested)) {  // for the log: each kind left unlit, once
        static uint32_t s_told[24];
        static int s_toldCount;
        const uint32_t kind = (pcm & 0xFFF) | (tested ? 0x1000u : 0u);
        bool told = false;
        for (int i = 0; i < s_toldCount && !told; i++) told = s_told[i] == kind;
        if (!told && s_toldCount < 24) {
            s_told[s_toldCount++] = kind;
            fprintf(stderr, "[lights] left unlit: blend %s (source %u, destination %u)%s%s%s\n", blend ? "on" : "off",
                    unsigned(srcf), unsigned(dstf), sub ? ", subtract" : "", logic ? ", logic op" : "",
                    tested ? "" : ", no depth test");
        }
    }
    UNI(uPlight, plight, plight, glUniform4fv(sp->uPlight, 17, plight));
    UNI(uPshadow, pshadow, g.pshadow, glUniform4fv(sp->uPshadow, 10, g.pshadow));
    float sway[44];
    memcpy(sway, g.sway, sizeof sway);
    sway[3] = g.swayDraw && g.swayActive && !s_castReplay ? 1.0f : 0.0f;
    sway[8] = g.swayShape[0];
    sway[9] = g.swayShape[1];
    UNI(uSway, sway, sway, glUniform4fv(sp->uSway, 11, sway));
    UNI(uSand, sand, g.sand, glUniform4fv(sp->uSand, 3, g.sand));
#undef UNI
    uc.init = true;
}

static uint32_t s_syncReads = 0;  // reads that made the CPU wait for the GPU
static uint64_t s_flushes = 0;    // flushBatch calls that drew
static void statsFrame() {
    static int every = -1;
    static uint32_t frames = 0, draws = 0, verts = 0, compiles0 = 0, uploads0 = 0, sync0 = 0;
    static double t0 = 0, gx0 = 0, tex0 = 0, draw0 = 0, copy0 = 0, peek0 = 0, wait0 = 0;
    if (every < 0) {
        const char* e = getenv("SMS_GX_STATS");
        every = e ? atoi(e) : 0;
        t0 = nowSeconds();
    }
    if (every <= 0) return;
    static double last = 0, worst = 0;  // the slowest frame of the window
    const double now = nowSeconds();
    if (last > 0 && now - last > worst) worst = now - last;
    last = now;
    frames++;
    draws += s_stats.draws;
    verts += s_stats.vertices;
    if (frames < uint32_t(every)) return;
    double t = nowSeconds();
    logmsg("stats: %u frames, %.1f draws/frame, %.0f vertices/frame, %u shader compiles, %u texture uploads, "
           "%.1f ms/frame total (slowest %.1f), %.1f ms/frame in sms_gx (textures %.1f, batches %.1f, copies %.1f, peeks %.1f, "
           "GPU waits %.1f), %.1f synchronous GPU reads/frame",
           frames, double(draws) / frames, double(verts) / frames, g_statShaderCompiles - compiles0,
           g_statTexUploads - uploads0, (t - t0) * 1000.0 / frames, worst * 1000.0,
           (s_gxSeconds + g_decodeSeconds - gx0) * 1000.0 / frames,
           (s_texSeconds - tex0) * 1000.0 / frames, (g_flushSeconds - s_texSeconds - draw0) * 1000.0 / frames,
           (s_copySeconds - copy0) * 1000.0 / frames, (s_peekSeconds - peek0) * 1000.0 / frames,
           (s_waitSeconds - wait0) * 1000.0 / frames, double(s_syncReads - sync0) / frames);
    static uint64_t gl0 = 0, hash0 = 0, inv0 = 0, flush0 = 0;
    static double dec0 = 0, idle0 = 0;
    logmsg("stats: %.0f GL calls/frame, %.0f batch flushes/frame, %.0f KiB texture data hashed/frame, "
           "%.1f texture invalidations/frame, %.2f ms/frame decoding vertices, %.1f ms/frame idle",
           double(gl::g_statGlCalls - gl0) / frames, double(s_flushes - flush0) / frames,
           double(g_statTexHashBytes - hash0) / 1024.0 / frames, double(g_statTexInvalidates - inv0) / frames,
           (g_decodeSeconds - dec0) * 1000.0 / frames, ((s_idleClock ? s_idleClock() : 0) - idle0) * 1000.0 / frames);
    gl::logTopCalls(frames);
    dec0 = g_decodeSeconds;
    idle0 = s_idleClock ? s_idleClock() : 0;
    gl0 = gl::g_statGlCalls;
    hash0 = g_statTexHashBytes;
    inv0 = g_statTexInvalidates;
    flush0 = s_flushes;
    sync0 = s_syncReads;
    tex0 = s_texSeconds;
    draw0 = g_flushSeconds - s_texSeconds;
    wait0 = s_waitSeconds;
    copy0 = s_copySeconds;
    peek0 = s_peekSeconds;
    frames = draws = verts = 0;
    worst = 0;
    compiles0 = g_statShaderCompiles;
    uploads0 = g_statTexUploads;
    t0 = t;
    gx0 = s_gxSeconds + g_decodeSeconds;
}

// SMS_GX_HITCH_MS=n: logs each display frame longer than n ms with what it
// spent: draw-time shader compiles, texture uploads (and texture pack bytes
// sent), time making batches (where compiles fall), and waiting for the GL
// thread. Without it, frames of 45 ms and more (stutters), the first 300.
static void hitchFrame() {
    static double limit = -1, last = 0, flush0 = 0, wait0 = 0;
    static uint32_t compiles0 = 0, uploads0 = 0;
    static uint64_t hires0 = 0;
    static uint32_t warm0 = 0;
    if (limit < 0) {
        const char* e = getenv("SMS_GX_HITCH_MS");
        limit = e ? atof(e) / 1000.0 : 0.045;  // by default, frames of 45 ms and more (stutters)
    }
    if (limit <= 0) return;
    const double now = nowSeconds(), waited = glt::waitedSeconds();
    static int told = 0;
    if (last > 0 && now - last > limit && (getenv("SMS_GX_HITCH_MS") || told++ < 300))
        logmsg("hitch: frame %u took %.1f ms: %u shader compiles, %u texture uploads (%.1f MiB from the texture pack), "
               "%.1f ms in batches, %.1f ms waiting for the GL thread, %u programs from the background",
               g_displayFrames, (now - last) * 1000.0, g_statShaderCompiles - compiles0, g_statTexUploads - uploads0,
               double(g_statHiresBytes - hires0) / (1 << 20), (g_flushSeconds - flush0) * 1000.0,
               (waited - wait0) * 1000.0, g_statWarmBackground - warm0);
    warm0 = g_statWarmBackground;
    last = now;
    flush0 = g_flushSeconds;
    wait0 = waited;
    compiles0 = g_statShaderCompiles;
    uploads0 = g_statTexUploads;
    hires0 = g_statHiresBytes;
}

// Asynchronous GPU reads. Every synchronous read (glReadPixels into client
// memory, a query result) makes the CPU wait for all queued GPU work, which on
// a real GPU serialises the two. Reads the game makes every frame are answered
// from the same read one frame earlier instead (as Dolphin does), which the
// game cannot tell apart; SMS_GX_SYNC_READS=1 goes back to synchronous reads.
static uint32_t s_frameNo = 0;   // display copies so far
uint32_t g_displayFrames = 0;    // the same, for the rest of sms_gx
static uint32_t s_drawGen = 0;   // bumped by anything that changes the EFB
static bool asyncReads() {
    static int on = -1;
    if (on < 0) {
        const char* e = getenv("SMS_GX_SYNC_READS");
        on = !(e && e[0] == '1');
    }
    return on != 0;
}

// Pixel metrics (GXClearPixMetric/GXReadPixMetric). Delfino's pollution
// counters draw each goop layer with an alpha test and read how many pixels
// reached the colour unit; the game subtracts 4 per polygon of what it drew,
// so the count is the samples that passed plus 4 per triangle. Copy passes
// in between are left out: they end the running query, which is summed at
// the read. Each clear/read pair of a frame is a slot; a slot that drew the
// same number of triangles one frame earlier, in one query, is answered from
// that frame's query, otherwise the queries are waited for.
// After a read the count goes on (as the counter does) until the frame is
// shown; then it stops, so that a count the game no longer clears or reads
// (a stage without goop after one with it) does not keep a query running
// and gather the queries of every copy after it. A count cleared but not
// read also stops once it has run through a whole frame.
enum { kMetricSlots = 32, kMaxPooledQueries = 64 };
static GLuint s_mq[2][kMetricSlots];
static uint32_t s_mqTris[2][kMetricSlots], s_mqFrame[2][kMetricSlots];
// With the GL thread, the results of a frame's queries are read once it is
// shown (prefetchMetrics), so the next frame's reads do not wait for them.
static uint32_t s_mqResult[2][kMetricSlots];
static std::atomic<int> s_mqReady[2][kMetricSlots];
static bool s_mqFetching[2][kMetricSlots];

static uint32_t takeFetchedMetric(int par, int slot) {
    {
        GxTimer tw(&s_waitSeconds);
        glt::waitFlag(s_mqReady[par][slot]);
    }
    s_mqFetching[par][slot] = false;
    return s_mqResult[par][slot];
}
static bool s_mqUsed[2][kMetricSlots];
static int s_mqSlot = -1;
static uint32_t s_mqSlotFrame = ~0u;
static bool s_pixActive = false, s_pixTaint = false;
static bool s_pixStopped = false;   // the count has stopped: s_pixSamples plus the pending queries
static bool s_pixReadSince = false; // read since the clear
static uint32_t s_pixClearFrame = 0;
static uint32_t s_pixTris = 0;
static uint64_t s_pixSamples = 0;  // counted before the pending queries
static GLuint s_pixCur = 0;
static bool s_pixCurPooled = false;
static std::vector<GLuint> s_queryPool;
static std::vector<std::pair<GLuint, bool>> s_pixPending;  // ended queries of this count, pooled?

static GLuint poolQuery() {
    if (s_queryPool.empty()) {
        GLuint q;
        glGenQueries(1, &q);
        return q;
    }
    GLuint q = s_queryPool.back();
    s_queryPool.pop_back();
    return q;
}
static void releaseQuery(GLuint q) {
    if (s_queryPool.size() < kMaxPooledQueries) s_queryPool.push_back(q);
    else glDeleteQueries(1, &q);
}
static void pixReleasePending() {
    for (auto& q : s_pixPending)
        if (q.second) releaseQuery(q.first);
    s_pixPending.clear();
}
static uint64_t queryResult(GLuint q) {
    GxTimer tw(&s_waitSeconds);
    GLuint n = 0;
    glGetQueryObjectuiv(q, GL_QUERY_RESULT, &n);
    return n;
}

void pixMetricClear() {
    flushBatch();
    if (!s_ready) return;
    if (s_pixActive) {
        glEndQuery(GL_SAMPLES_PASSED);
        if (s_pixCurPooled) releaseQuery(s_pixCur);
    }
    pixReleasePending();
    s_pixStopped = false;
    s_pixReadSince = false;
    s_pixClearFrame = s_frameNo;
    if (s_mqSlotFrame != s_frameNo) {
        s_mqSlotFrame = s_frameNo;
        s_mqSlot = -1;
    }
    s_mqSlot++;
    int cur = s_frameNo & 1;
    if (s_mqSlot < kMetricSlots) {
        if (s_mqFetching[cur][s_mqSlot]) takeFetchedMetric(cur, s_mqSlot);  // its last result was never asked for
        if (!s_mq[cur][s_mqSlot]) glGenQueries(1, &s_mq[cur][s_mqSlot]);
        s_pixCur = s_mq[cur][s_mqSlot];
        s_pixCurPooled = false;
    } else {
        s_pixCur = poolQuery();
        s_pixCurPooled = true;
    }
    s_pixSamples = 0;
    s_pixTris = 0;
    s_pixTaint = !asyncReads() || s_mqSlot >= kMetricSlots;
    glBeginQuery(GL_SAMPLES_PASSED, s_pixCur);
    s_pixActive = true;
}

uint32_t pixMetricRead() {
    flushBatch();
    if (!s_ready || (!s_pixActive && !s_pixStopped)) return 0;
    if (s_pixStopped) {  // read again after the count stopped: what it had counted
        s_syncReads++;
        uint64_t samples = s_pixSamples;
        for (auto& q : s_pixPending) samples += queryResult(q.first);
        pixReleasePending();
        s_pixSamples = samples;
        uint64_t v = uint64_t(double(samples) / (double(s_scale) * double(s_scale))) + uint64_t(s_pixTris) * 4;
        return v > 0xFFFFFFFFu ? 0xFFFFFFFFu : uint32_t(v);
    }
    glEndQuery(GL_SAMPLES_PASSED);
    uint64_t samples = 0;
    int cur = s_frameNo & 1, slot = s_mqSlot;
    bool fromPrev = false;
    if (!s_pixTaint) {
        s_mqUsed[cur][slot] = true;
        s_mqTris[cur][slot] = s_pixTris;
        s_mqFrame[cur][slot] = s_frameNo;
        int prev = cur ^ 1;
        if (s_mqUsed[prev][slot] && s_mqFrame[prev][slot] + 1 == s_frameNo && s_mqTris[prev][slot] == s_pixTris) {
            samples = s_mqFetching[prev][slot] ? takeFetchedMetric(prev, slot) : queryResult(s_mq[prev][slot]);
            fromPrev = true;
        }
    }
    if (!fromPrev) {
        s_syncReads++;
        samples = s_pixSamples + queryResult(s_pixCur);
        for (auto& q : s_pixPending) samples += queryResult(q.first);
    }
    pixReleasePending();
    if (s_pixCurPooled) releaseQuery(s_pixCur);
    // reading does not reset the hardware counter: keep counting (a second
    // read before the next clear waits for its queries), until the frame is shown
    s_pixSamples = samples;
    s_pixTaint = true;
    s_pixReadSince = true;
    s_pixCur = poolQuery();
    s_pixCurPooled = true;
    glBeginQuery(GL_SAMPLES_PASSED, s_pixCur);
    uint64_t v = uint64_t(double(samples) / (double(s_scale) * double(s_scale))) + uint64_t(s_pixTris) * 4;
    return v > 0xFFFFFFFFu ? 0xFFFFFFFFu : uint32_t(v);
}

static void prefetchMetrics() {
    const uint32_t frame = s_frameNo - 1;
    const int par = int(frame & 1);
    for (int slot = 0; slot < kMetricSlots; slot++) {
        if (!s_mqUsed[par][slot] || s_mqFrame[par][slot] != frame || s_mqFetching[par][slot]) continue;
        s_mqFetching[par][slot] = true;
        s_mqReady[par][slot].store(0);
        const GLuint q = s_mq[par][slot];
        uint32_t* out = &s_mqResult[par][slot];
        std::atomic<int>* ready = &s_mqReady[par][slot];
        glt::post([=] {
            GLuint n = 0;
            glGetQueryObjectuiv(q, GL_QUERY_RESULT, &n);
            *out = n;
            glt::signalFlag(*ready);
        });
    }
}

static void pixMetricPause() {
    if (s_pixActive) {
        glEndQuery(GL_SAMPLES_PASSED);
        s_pixPending.emplace_back(s_pixCur, s_pixCurPooled);
        s_pixTaint = true;  // this count now spans several queries
    }
}
// The frame is being shown (its copy has paused the count): a count read
// since its clear, or running since before the previous frame, stops.
static void pixMetricFrameShown() {
    if (s_pixActive && (s_pixReadSince || s_frameNo - s_pixClearFrame >= 2)) {
        s_pixActive = false;
        s_pixStopped = true;
    }
}
static void pixMetricResume() {
    if (s_pixActive) {
        s_pixCur = poolQuery();
        s_pixCurPooled = true;
        glBeginQuery(GL_SAMPLES_PASSED, s_pixCur);
    }
}

// A batch's horizontal extent on screen (game coordinates), from its
// positions, position matrices and the projection and viewport.
static void screenExtent(float sx, float cx, float* outLo, float* outHi) {
    const VtxFmtLayout& l = vtxFmtLayout(s_bfmt);
    float p0 = xff(XFR_PROJ), p1 = xff(XFR_PROJ + 1);
    bool ortho = g.xfReg[XFR_PROJ + 6] & 1;
    uint32_t defIdx = g.xfReg[XFR_MATIDX_A] & 63;
    float lo = 1e30f, hi = -1e30f;
    auto vertexAt = [](uint32_t v) -> const uint8_t* {  // the batch's v-th vertex: streamed ones, then arena runs
        if (v < s_bcount) return s_bdata.data + size_t(v) * s_bstride;
        v -= s_bcount;
        for (const BatchSeg& sg : s_segs) {
            if (!sg.arena) continue;
            if (v < sg.nverts) return sg.verts + size_t(v) * s_bstride;
            v -= sg.nverts;
        }
        return nullptr;
    };
    for (uint32_t v = 0; v < s_bcount + s_barenaVerts; v++) {
        const uint8_t* vx = vertexAt(v);
        float pos[3];
        memcpy(pos, vx, 12);
        uint32_t idx = (s_bfmt & VF_MTX) ? (vx[l.mtx] & 63) : defIdx;
        float m[12];
        memcpy(m, &g.xfMem[idx * 4], 48);
        float x = m[0] * pos[0] + m[1] * pos[1] + m[2] * pos[2] + m[3];
        float X;
        if (ortho) {
            X = cx + sx * (p0 * x + p1);
        } else {
            float z = m[8] * pos[0] + m[9] * pos[1] + m[10] * pos[2] + m[11];
            if (z > -1e-6f) continue;  // behind the eye
            X = cx + sx * (p0 * x + p1 * z) / -z;
        }
        lo = std::min(lo, X);
        hi = std::max(hi, X);
    }
    *outLo = lo;
    *outHi = hi;
}

// The grab log (GXPC_GrabProbe, from port_grab.cpp): as Mario takes hold of something (a fence, a
// ladder, a bar), the next frame's draws whose box (in the camera's view) reaches within `radius`
// of his hands are logged with their textures (as the texture pack names them), so that a ladder's
// texture can be known.
static bool s_probeArmed;
static float s_probe[4];  // view space, radius
static int s_probeTold;
static uint32_t s_probeFrame;
static int s_probeChecked;
static void probeFrameEnd() {  // the frame's draws only (the camera may be set the frame before they are drawn)
    if (s_probeArmed && GXPC_FrameCount() > s_probeFrame + 1) {
        s_probeArmed = false;
        logmsg("grab: %d draws there, of %d 3D draws looked at (end of the list)", s_probeTold, s_probeChecked);
    }
}
extern "C" void GXPC_GrabProbe(const float* at, float radius) {
    if (!at) return;
    memcpy(s_probe, at, 3 * sizeof(float));
    s_probe[3] = radius;
    s_probeArmed = true;
    s_probeTold = 0;
    s_probeChecked = 0;
    s_probeFrame = GXPC_FrameCount();
}
static void probeBatch() {
    probeFrameEnd();
    if (!s_probeArmed) return;
    if (s_probeTold >= 24 || (g.xfReg[XFR_PROJ + 6] & 1) || g.userClipOn) return;  // the 3D view's own draws
    s_probeChecked++;
    const VtxFmtLayout& l = vtxFmtLayout(s_bfmt);
    const uint32_t defIdx = g.xfReg[XFR_MATIDX_A] & 63;
    auto vertexAt = [](uint32_t v) -> const uint8_t* {
        if (v < s_bcount) return s_bdata.data + size_t(v) * s_bstride;
        v -= s_bcount;
        for (const BatchSeg& sg : s_segs) {
            if (!sg.arena) continue;
            if (v < sg.nverts) return sg.verts + size_t(v) * s_bstride;
            v -= sg.nverts;
        }
        return nullptr;
    };
    float lo[3] = {1e30f, 1e30f, 1e30f}, hi[3] = {-1e30f, -1e30f, -1e30f};
    float nearest = 1e30f;  // the nearest vertex to his hands
    const uint32_t n = s_bcount + s_barenaVerts;
    for (uint32_t v = 0; v < n; v++) {
        const uint8_t* vx = vertexAt(v);
        if (!vx) break;
        float pos[3];
        memcpy(pos, vx, 12);
        const uint32_t idx = (s_bfmt & VF_MTX) ? (vx[l.mtx] & 63) : defIdx;
        float m[12];
        memcpy(m, &g.xfMem[idx * 4], 48);
        float d2 = 0.0f;
        for (int r = 0; r < 3; r++) {
            const float c = m[r * 4] * pos[0] + m[r * 4 + 1] * pos[1] + m[r * 4 + 2] * pos[2] + m[r * 4 + 3];
            lo[r] = std::min(lo[r], c);
            hi[r] = std::max(hi[r], c);
            d2 += (c - s_probe[r]) * (c - s_probe[r]);
        }
        nearest = std::min(nearest, d2);
    }
    nearest = std::sqrt(nearest);
    if (nearest > s_probe[3]) return;  // no corner of it near his hands
    char tex[2][160] = {"none", "none"};
    for (int map = 0; map < 2; map++) {
        const uint8_t* ptr = g.texImage[map];
        if (!ptr) continue;
        const uint32_t img0 = g.bp[bpTexReg(BP_TX_IMAGE0, map)], mode0 = g.bp[bpTexReg(BP_TX_MODE0, map)];
        const uint32_t w = (img0 & 0x3FF) + 1, h = ((img0 >> 10) & 0x3FF) + 1, fmt = (img0 >> 20) & 15;
        int cw, ch;
        if (efbCopyLookup(ptr, &cw, &ch)) {
            snprintf(tex[map], sizeof tex[map], "a copy of the picture");
            continue;
        }
        const std::string name = hiresName(ptr, fmt, w, h, ((mode0 >> 5) & 3) != 0, nullptr, 0, false);
        snprintf(tex[map], sizeof tex[map], "%s (format %u)", name.c_str(), fmt);
    }
    const uint32_t ac = g.bp[BP_ALPHACOMPARE];
    const bool cutout = !(((ac >> 16) & 7) == 7 && ((ac >> 19) & 7) == 7);  // an alpha test: see-through holes
    logmsg("grab: drawn there: nearest corner %.0f away, %.0f x %.0f x %.0f, %u vertices, %s%s, texture 0 %s, texture 1 %s%s",
           nearest, hi[0] - lo[0], hi[1] - lo[1], hi[2] - lo[2], n,
           (g.bp[BP_CMODE0] & 1) ? "blended" : "solid", cutout ? " with see-through holes" : "", tex[0], tex[1],
           g.charDraw ? ", a character's" : g.shadowTag ? ", Mario's" : "");
    s_probeTold++;
}

// ------------------------------------------------------------------ Interior Lights
// The rooms' lamps and windows light them (Interior Lights, Graphics page). They are known by their
// material's name, found with the Texture Log (kRoomLights). A named display list (GXPC_NameList)
// whose material is listed is measured the first time the main camera draws it: its corners in the
// world, grouped (one material holds every lamp of a room), each group a light where it is (a
// window's moved off the glass into the room). They join Global Illumination's eight point lights
// (GXPC_LightsView), the nearest the camera first.
enum { kRoomLamp = 0, kRoomWindow = 1 };
struct RoomLightKind {
    const char* material;  // the start of the material's name
    int kind;
};
static const RoomLightKind kRoomLights[] = {
    {"_3kasa", kRoomLamp},     // Super Mario Eclipse's Hotel Lacrima: the lampshades (_3kasa_16)
    {"_1Fmado", kRoomWindow},  // ...its windows (_1Fmado_12)
    {"_GYAKKO", kRoomWindow},  // ...the daylight in its windows ("gyakkou": backlight; _GYAKKO_4(2), the big arched one)
    {nullptr, 0},
};
struct RoomLight {
    float p[3];
    int kind;
    float size;
};
static std::vector<RoomLight> s_roomLights;
static std::unordered_map<const void*, int> s_roomLists;  // a light's display list: its kind (+0x100 measured)
static int s_roomMode;
static bool s_roomInvOk;
static bool s_roomViewOk;
static float s_roomInv[12], s_roomProj[7];
static const void* s_roomMeasuring;
static int s_roomMeasureKind;
struct RoomGroup {
    float lo[3], hi[3], sum[3];
    int n;
};
static std::vector<RoomGroup> s_roomGroups;

static void roomName(const void* list, const char* name) {
    // the material's own name: up to " (its owner)"
    const char* end = strstr(name, " (");
    const size_t len = end ? size_t(end - name) : strlen(name);
    for (const RoomLightKind* k = kRoomLights; k->material; k++) {
        const size_t kl = strlen(k->material);
        if (len >= kl && strncmp(name, k->material, kl) == 0) {
            s_roomLists[list] = k->kind;
            return;
        }
    }
}
// Each frame, from the main camera as it sets its projection: the setting and its view
extern "C" void GXPC_RoomLightsView(int mode, const float view[3][4]) {
    s_roomMode = mode;
    s_roomViewOk = s_roomMode && view;
    s_roomInvOk = view != nullptr;  // the camera, for Fire Shadows too
    if (!view) return;
    for (int r = 0; r < 3; r++) {
        s_roomInv[r * 4 + 0] = view[0][r], s_roomInv[r * 4 + 1] = view[1][r], s_roomInv[r * 4 + 2] = view[2][r];
        s_roomInv[r * 4 + 3] = -(view[0][r] * view[0][3] + view[1][r] * view[1][3] + view[2][r] * view[2][3]);
    }
    memcpy(s_roomProj, g.projection, sizeof s_roomProj);
}
// A light's display list about to be drawn by the main camera, not yet measured: drawn from its
// commands this once (gx_fifo.cpp), its corners taken (roomMeasure)
bool roomMeasureBegin(const void* list) {
    if (!s_roomViewOk || s_roomLists.empty()) return false;
    auto it = s_roomLists.find(list);
    if (it == s_roomLists.end() || it->second >= 0x100) return false;
    if ((g.xfReg[XFR_PROJ + 6] & 1) || g.userClipOn || memcmp(g.projection, s_roomProj, sizeof s_roomProj) != 0) return false;
    s_roomMeasuring = list;
    s_roomMeasureKind = it->second;
    s_roomGroups.clear();
    return true;
}
void roomMeasure(const uint8_t* out, uint32_t count, uint32_t fmt, uint32_t stride) {
    const VtxFmtLayout& l = vtxFmtLayout(fmt);
    const uint32_t defIdx = g.xfReg[XFR_MATIDX_A] & 63;
    for (uint32_t v = 0; v < count; v++) {
        const uint8_t* vx = out + size_t(v) * stride;
        float pos[3], m[12], c[3], w[3];
        memcpy(pos, vx, 12);
        memcpy(m, &g.xfMem[((fmt & VF_MTX) ? (vx[l.mtx] & 63) : defIdx) * 4], sizeof m);
        for (int r = 0; r < 3; r++) c[r] = m[r * 4] * pos[0] + m[r * 4 + 1] * pos[1] + m[r * 4 + 2] * pos[2] + m[r * 4 + 3];
        for (int r = 0; r < 3; r++) w[r] = s_roomInv[r * 4] * c[0] + s_roomInv[r * 4 + 1] * c[1] + s_roomInv[r * 4 + 2] * c[2] + s_roomInv[r * 4 + 3];
        RoomGroup* at = nullptr;
        for (RoomGroup& gr : s_roomGroups) {
            const float dx = w[0] - gr.sum[0] / gr.n, dy = w[1] - gr.sum[1] / gr.n, dz = w[2] - gr.sum[2] / gr.n;
            if (dx * dx + dy * dy + dz * dz < 250.0f * 250.0f) {
                at = &gr;
                break;
            }
        }
        if (!at) {
            if (s_roomGroups.size() >= 64) continue;
            s_roomGroups.push_back(RoomGroup{{w[0], w[1], w[2]}, {w[0], w[1], w[2]}, {0, 0, 0}, 0});
            at = &s_roomGroups.back();
        }
        for (int k = 0; k < 3; k++) {
            at->lo[k] = std::min(at->lo[k], w[k]);
            at->hi[k] = std::max(at->hi[k], w[k]);
            at->sum[k] += w[k];
        }
        at->n++;
    }
}
void roomMeasureEnd() {
    const void* list = s_roomMeasuring;
    s_roomMeasuring = nullptr;
    if (!list) return;
    s_roomLists[list] = s_roomMeasureKind + 0x100;
    const float cam[3] = {s_roomInv[3], s_roomInv[7], s_roomInv[11]};
    int made = 0;
    for (const RoomGroup& gr : s_roomGroups) {
        if (gr.n < 3) continue;
        RoomLight l;
        l.kind = s_roomMeasureKind;
        float ext[3];
        for (int k = 0; k < 3; k++) l.p[k] = (gr.lo[k] + gr.hi[k]) * 0.5f, ext[k] = gr.hi[k] - gr.lo[k];
        l.size = std::max(ext[0], std::max(ext[1], ext[2]));
        if (l.kind == kRoomWindow) {  // off the glass, into the room: the side the camera is on
            int thin = 0;
            for (int k = 1; k < 3; k++)
                if (ext[k] < ext[thin]) thin = k;
            l.p[thin] += cam[thin] >= l.p[thin] ? 140.0f : -140.0f;
        }
        s_roomLights.push_back(l);
        made++;
        logmsg("interior lights: %s at %.0f %.0f %.0f, %.0f across", l.kind == kRoomWindow ? "a window" : "a lamp",
               l.p[0], l.p[1], l.p[2], l.size);
    }
    if (!made) logmsg("interior lights: a light's material drawn, but no light found in it");
}
// The rooms' lights nearest the camera, after the game's (Global Illumination's) in `world` (8 floats
// each, as GXPC_SetLights); returns the count
// The room lights roomAdd gave last, nearest first (two at most), for their shadows: where, how far
// they reach, and their near plane (a lamp's: past its own shade, which would hide all else)
struct RoomAdded {
    float p[3], fr, n;
};
static RoomAdded s_roomAdded[2];
static int s_roomAddedN;
// Interior Lights Strength, Shadow Strength, Distance (GXPC_RoomLightsLook, from port_shadows.cpp each frame)
static float s_roomStrength = 1.0f, s_roomShadowAmt = 1.0f, s_roomDist = 5000.0f;
extern "C" void GXPC_RoomLightsLook(float strength, float shadow, float distance) {
    s_roomStrength  = strength > 0.0f ? strength : 0.0f;
    s_roomShadowAmt = shadow < 0.0f ? 0.0f : shadow > 1.0f ? 1.0f : shadow;
    s_roomDist      = distance > 500.0f ? distance : 500.0f;
}
// No light comes or goes all at once: the room lights in use (s_roomActive, kRoomSlots of the eight)
// change over time. One no longer among the nearest fades out (kRoomFade seconds) and gives up its
// slot only then; a new one fades in. The two that cast shadows change the same way: a light's shadow
// fades out before another light's fades in. Near the edge of Distance, lights fade with distance.
static const int kRoomSlots = 4;
static const float kRoomFade = 0.6f;
struct RoomActive {
    int idx;    // into s_roomLights
    float w;    // how much of its light (0 to 1)
    bool want;  // among the nearest
};
static std::vector<RoomActive> s_roomActive;
// Mario, in the world (GXPC_ShadowFrame's focus, each frame Real Shadows are on): the lights are
// picked by how near they are to him, not to the camera (else a near camera takes the lights near
// itself, and the lamp over Mario goes without a shadow); a lamp counts as half as far as a window
static float s_roomFocus[3];
static uint32_t s_roomFocusFrame = ~0u;
static std::chrono::steady_clock::time_point s_roomLast;
static int roomAdd(float* world, int count) {
    if (!s_roomMode || !s_roomViewOk || s_roomLights.empty() || count >= 8) {
        s_roomActive.clear();
        return count;
    }
    const auto now = std::chrono::steady_clock::now();
    float dt = std::chrono::duration<float>(now - s_roomLast).count();
    s_roomLast = now;
    dt = dt < 0.0f ? 0.0f : dt > 0.1f ? 0.1f : dt;
    const float step = dt / kRoomFade;
    const float cam[3] = {s_roomInv[3], s_roomInv[7], s_roomInv[11]};
    static const float kRadius[2] = {700.0f, 1000.0f};
    static const float kColour[2][4] = {
        {1.0f, 0.82f, 0.58f, 0.8f},  // a lamp: warm
        {0.85f, 0.92f, 1.0f, 0.7f},  // a window: daylight
    };
    const uint32_t frame = GXPC_FrameCount();
    const float* ref = s_roomFocusFrame != ~0u && frame - s_roomFocusFrame < 4 ? s_roomFocus : cam;
    std::vector<std::pair<float, int>> byDist;
    for (size_t i = 0; i < s_roomLights.size(); i++) {
        const RoomLight& l = s_roomLights[i];
        const float dx = l.p[0] - cam[0], dy = l.p[1] - cam[1], dz = l.p[2] - cam[2];
        if (dx * dx + dy * dy + dz * dz >= s_roomDist * s_roomDist) continue;  // Distance: from the camera
        const float fx = l.p[0] - ref[0], fy = l.p[1] - ref[1], fz = l.p[2] - ref[2];
        const float d2 = (fx * fx + fy * fy + fz * fz) * (l.kind == kRoomLamp ? 0.25f : 1.0f);
        byDist.push_back(std::make_pair(d2, int(i)));
    }
    std::sort(byDist.begin(), byDist.end());
    const size_t slots = std::min(size_t(8 - count), size_t(kRoomSlots));
    if (byDist.size() > slots) byDist.resize(slots);
    // which are wanted: the nearest; the two nearest of those cast
    for (RoomActive& a : s_roomActive) a.want = false;
    for (size_t k = 0; k < byDist.size(); k++) {
        bool have = false;
        for (RoomActive& a : s_roomActive)
            if (a.idx == byDist[k].second) a.want = have = true;
        if (!have && s_roomActive.size() < slots) s_roomActive.push_back(RoomActive{byDist[k].second, 0.0f, true});
    }
    for (RoomActive& a : s_roomActive) a.w = a.want ? std::min(1.0f, a.w + step) : a.w - step;
    s_roomActive.erase(std::remove_if(s_roomActive.begin(), s_roomActive.end(),
                                      [](const RoomActive& a) { return a.w <= 0.0f && !a.want; }),
                       s_roomActive.end());
    for (const RoomActive& a : s_roomActive) {
        if (count >= 8) break;
        const RoomLight& l = s_roomLights[a.idx];
        const float dx = l.p[0] - cam[0], dy = l.p[1] - cam[1], dz = l.p[2] - cam[2];
        const float edge = (s_roomDist - sqrtf(dx * dx + dy * dy + dz * dz)) / (s_roomDist * 0.25f);
        float* o = world + count * 8;
        memcpy(o, l.p, sizeof l.p);
        o[3] = kRadius[l.kind];
        memcpy(o + 4, kColour[l.kind], 4 * sizeof(float));
        o[7] *= s_roomStrength * std::max(0.0f, a.w) * (edge < 0.0f ? 0.0f : edge > 1.0f ? 1.0f : edge);
        count++;
    }
    return count;
}
// The two lights that cast shadows (Interior Lights' Lights and Shadows: the room lights in use;
// Fire Shadows: the fires of Global Illumination, not the Shine Sprites), the nearest to Mario (a
// lamp or a fire counted as half as far as a window). They change as the room lights do: one no
// longer among the two fades its shadow out (kRoomFade) before another's fades in. Found again each
// frame by where they are (a fire may move a little).
struct Caster {
    float p[3], fr, n;
    float sw, amt;  // how much of its shadow shows (0 to 1), and how dark it is at most
    bool want;
};
static std::vector<Caster> s_casters;
static std::chrono::steady_clock::time_point s_castLast;
static bool s_fireShadows;
extern "C" void GXPC_FireShadows(int on) { s_fireShadows = on != 0; }
static bool samePlace(const float* a, const float* b) {
    const float dx = a[0] - b[0], dy = a[1] - b[1], dz = a[2] - b[2];
    return dx * dx + dy * dy + dz * dz < 60.0f * 60.0f;
}
// world: the lights given the shader, `game` of them the game's (fires, Shine Sprites), then the rooms'
static void roomCasters(const float* world, int count, int game) {
    s_roomAddedN = 0;
    const bool rooms = s_roomMode >= 2 && s_roomViewOk, fires = s_fireShadows && s_roomInvOk;
    if (!rooms && !fires) {
        s_casters.clear();
        return;
    }
    const auto now = std::chrono::steady_clock::now();
    float dt = std::chrono::duration<float>(now - s_castLast).count();
    s_castLast = now;
    dt = dt < 0.0f ? 0.0f : dt > 0.1f ? 0.1f : dt;
    const float step = dt / kRoomFade;
    const float cam[3] = {s_roomInv[3], s_roomInv[7], s_roomInv[11]};
    const uint32_t frame = GXPC_FrameCount();
    const float* ref = s_roomFocusFrame != ~0u && frame - s_roomFocusFrame < 4 ? s_roomFocus : cam;
    struct Cand {
        float score;
        Caster c;
    };
    std::vector<Cand> cands;
    auto score = [&](const float* p, float k) {
        const float dx = p[0] - ref[0], dy = p[1] - ref[1], dz = p[2] - ref[2];
        return (dx * dx + dy * dy + dz * dz) * k;
    };
    if (fires)
        for (int i = 0; i < game; i++) {
            const float* w = world + i * 8;
            if (w[5] > 0.7f) continue;  // a Shine Sprite's (golden; a fire's is orange): its own model would hide it
            cands.push_back(Cand{score(w, 0.25f), Caster{{w[0], w[1], w[2]}, w[3], 30.0f, 0.0f, 1.0f, true}});
        }
    if (rooms)  // the room lights in use come after the game's, in s_roomActive's order
        for (size_t k = 0; k < s_roomActive.size() && game + int(k) < count; k++) {
            const RoomActive& a = s_roomActive[k];
            if (!a.want) continue;
            const RoomLight& l = s_roomLights[a.idx];
            const float* w = world + (game + int(k)) * 8;
            const float nl = l.size * 0.75f;
            const float n = l.kind == kRoomLamp ? (nl < 10.0f ? 10.0f : nl > 200.0f ? 200.0f : nl) : 20.0f;
            cands.push_back(Cand{score(w, l.kind == kRoomLamp ? 0.25f : 1.0f),
                                 Caster{{w[0], w[1], w[2]}, w[3], n, 0.0f, s_roomShadowAmt, true}});
        }
    std::sort(cands.begin(), cands.end(), [](const Cand& a, const Cand& b) { return a.score < b.score; });
    if (cands.size() > 2) cands.resize(2);
    for (Caster& c : s_casters) {
        c.want = false;
        for (const Cand& d : cands)
            if (samePlace(c.p, d.c.p)) {
                memcpy(c.p, d.c.p, sizeof c.p);
                c.fr = d.c.fr, c.n = d.c.n, c.amt = d.c.amt, c.want = true;
            }
        c.sw = c.want ? std::min(1.0f, c.sw + step) : c.sw - step;
    }
    s_casters.erase(std::remove_if(s_casters.begin(), s_casters.end(), [](const Caster& c) { return c.sw <= 0.0f && !c.want; }),
                    s_casters.end());
    for (const Cand& d : cands) {
        bool have = false;
        for (const Caster& c : s_casters) have = have || samePlace(c.p, d.c.p);
        if (!have && s_casters.size() < 2) s_casters.push_back(d.c);
    }
    for (const Caster& c : s_casters) {
        RoomAdded& r = s_roomAdded[s_roomAddedN++];
        memcpy(r.p, c.p, sizeof r.p);
        r.fr = c.fr, r.n = c.n;
    }
}
// How much of a light's shadow shows now (by where it is): 0 when it casts none
static float casterAmount(const float p[3]) {
    for (const Caster& c : s_casters)
        if (samePlace(c.p, p)) return std::max(0.0f, c.sw) * c.amt;
    return 0.0f;
}

// The Texture Log (Graphics page; GXPC_TextureLog from port_shadows.cpp, with the main camera's view
// each frame): every four seconds, one frame's draws are decoded afresh (not from the display-list
// cache) and each triangle of the main camera's view under the middle of the screen is found; the
// draws they belong to are logged, nearest first, with the material's name (each model's display
// lists are named by the game as stages load: GXPC_NameList) and both textures (as the texture pack
// names them). Point the camera, or the first person crosshair, at a lamp or a window.
bool g_pickArmed;
static float s_pickProj[7];
static uint32_t s_pickFrame;
struct PickHit {
    float depth;
    const void* list;
    char tex[2][96];
};
static std::vector<PickHit> s_pickHits;
static std::unordered_map<const void*, std::string> s_listNames;
extern "C" void GXPC_NameList(const void* list, const char* name) {
    if (!list || !name) return;
    s_listNames[list] = name;
    roomName(list, name);  // Interior Lights: a lamp's or a window's
}
extern "C" void GXPC_NameClear(void) {  // a new stage
    s_listNames.clear();
    s_roomLists.clear();
    s_roomLights.clear();
    s_roomActive.clear();
}
extern "C" void GXPC_TextureLog(int on) {
    if (g_pickArmed) {  // last frame's, told
        g_pickArmed = false;
        std::sort(s_pickHits.begin(), s_pickHits.end(), [](const PickHit& a, const PickHit& b) { return a.depth < b.depth; });
        logmsg("texture log: %zu draws under the middle of the screen, nearest first", s_pickHits.size());
        for (size_t i = 0; i < s_pickHits.size() && i < 10; i++) {
            const PickHit& h = s_pickHits[i];
            auto it = s_listNames.find(h.list);
            logmsg("texture log:   %zu. %.0f away: %s, texture 0 %s, texture 1 %s", i + 1, h.depth,
                   it != s_listNames.end() ? it->second.c_str() : "(no name: not a model's)", h.tex[0], h.tex[1]);
        }
    }
    const uint32_t frame = GXPC_FrameCount();
    if (!on || frame - s_pickFrame < 240) return;
    s_pickFrame = frame;
    g_pickArmed = true;
    s_pickHits.clear();
    memcpy(s_pickProj, g.projection, sizeof s_pickProj);
}
// A primitive just decoded (gx_fifo.cpp): its triangles under the middle of the screen
void pickTriangles(uint8_t op, const uint8_t* out, uint32_t count, uint32_t fmt, uint32_t stride, const void* list) {
    if ((g.xfReg[XFR_PROJ + 6] & 1) || g.userClipOn || primClass(op) != PRIM_TRIS) return;
    if (memcmp(g.projection, s_pickProj, sizeof s_pickProj) != 0) return;  // the main camera's view only
    const VtxFmtLayout& l = vtxFmtLayout(fmt);
    const uint32_t defIdx = g.xfReg[XFR_MATIDX_A] & 63;
    const float p0 = g.projection[1], p1 = g.projection[2], p2 = g.projection[3], p3 = g.projection[4];
    // each corner on the screen (-1 to 1) and its depth
    static std::vector<float> scr;
    scr.resize(size_t(count) * 3);
    for (uint32_t v = 0; v < count; v++) {
        const uint8_t* vx = out + size_t(v) * stride;
        float pos[3], m[12];
        memcpy(pos, vx, 12);
        memcpy(m, &g.xfMem[((fmt & VF_MTX) ? (vx[l.mtx] & 63) : defIdx) * 4], sizeof m);
        float c[3];
        for (int r = 0; r < 3; r++) c[r] = m[r * 4] * pos[0] + m[r * 4 + 1] * pos[1] + m[r * 4 + 2] * pos[2] + m[r * 4 + 3];
        float* o = &scr[size_t(v) * 3];
        if (c[2] > -1.0f) {
            o[2] = -1.0f;  // behind the camera
            continue;
        }
        o[0] = p0 * c[0] / -c[2] - p1;
        o[1] = p2 * c[1] / -c[2] - p3;
        o[2] = -c[2];
    }
    float best = 1e30f;
    auto tri = [&](uint32_t a, uint32_t b, uint32_t c) {
        const float *A = &scr[a * 3], *B = &scr[b * 3], *C = &scr[c * 3];
        if (A[2] < 0.0f || B[2] < 0.0f || C[2] < 0.0f) return;
        const float d = (B[1] - C[1]) * (A[0] - C[0]) + (C[0] - B[0]) * (A[1] - C[1]);
        if (std::fabs(d) < 1e-12f) return;
        const float wa = ((B[1] - C[1]) * (0.0f - C[0]) + (C[0] - B[0]) * (0.0f - C[1])) / d;
        const float wb = ((C[1] - A[1]) * (0.0f - C[0]) + (A[0] - C[0]) * (0.0f - C[1])) / d;
        const float wc = 1.0f - wa - wb;
        if (wa < 0.0f || wb < 0.0f || wc < 0.0f) return;
        best = std::min(best, wa * A[2] + wb * B[2] + wc * C[2]);
    };
    switch (op & 0xF8) {
    case 0x80:
    case 0x88:
        for (uint32_t i = 0; i + 3 < count; i += 4) tri(i, i + 1, i + 2), tri(i, i + 2, i + 3);
        break;
    case 0x90:
        for (uint32_t i = 0; i + 2 < count; i += 3) tri(i, i + 1, i + 2);
        break;
    case 0x98:
        for (uint32_t i = 2; i < count; i++) tri(i - 2, i - 1, i);
        break;
    case 0xA0:
        for (uint32_t i = 2; i < count; i++) tri(0, i - 1, i);
        break;
    }
    if (best > 1e29f) return;
    for (PickHit& h : s_pickHits)
        if (h.list == list) {
            h.depth = std::min(h.depth, best);
            return;
        }
    if (s_pickHits.size() >= 64) return;
    PickHit h;
    h.depth = best;
    h.list = list;
    for (int map = 0; map < 2; map++) {
        snprintf(h.tex[map], sizeof h.tex[map], "none");
        const uint8_t* ptr = g.texImage[map];
        if (!ptr) continue;
        const uint32_t img0 = g.bp[bpTexReg(BP_TX_IMAGE0, map)], mode0 = g.bp[bpTexReg(BP_TX_MODE0, map)];
        const uint32_t w = (img0 & 0x3FF) + 1, ht = ((img0 >> 10) & 0x3FF) + 1, tfmt = (img0 >> 20) & 15;
        int cw, ch;
        if (efbCopyLookup(ptr, &cw, &ch)) {
            snprintf(h.tex[map], sizeof h.tex[map], "a copy of the picture");
            continue;
        }
        snprintf(h.tex[map], sizeof h.tex[map], "%s", hiresName(ptr, tfmt, w, ht, ((mode0 >> 5) & 3) != 0, nullptr, 0, false).c_str());
    }
    s_pickHits.push_back(h);
}

// A centring offset (game x) moved to the nearest whole pixel of the scaled EFB. At a fractional
// internal resolution s_ox alone can put a centred draw's edges on pixel centres (107 x 1.5 =
// 160.5 at 16:9 with FSR 1 Performance at 1440p), where which pixels it covers and which texel
// each shows are a coin toss; texture copies of such draws (Delfino's goop, copied back into
// itself every frame) then crept a pixel a frame.
static float pixelAligned(float b) {
    if (b == 0.0f) return b;
    const float px = float(scaled(s_efbW)) / float(s_efbW);
    return roundf(b * px) / px;
}

// How the current batch's game coordinates map into the widened EFB.
static XMap drawXMapExact() {
    XMap m;
    if (s_efbW == EFB_W) return m;
    if (s_stretch2D && (g.xfReg[XFR_PROJ + 6] & 1)) {  // a fade or wipe: all of it across the frame
        m.a = s_stretch;
        return m;
    }
    if (s_wide2D && (g.xfReg[XFR_PROJ + 6] & 1)) {  // laid out wide: the 4:3 scale, centred
        m.b = float(s_ox);
        return m;
    }
    float sx = xff(XFR_VIEWPORT), cx = xff(XFR_VIEWPORT + 3) - 342.0f;
    bool fullWidth = fabsf(fabsf(sx) * 2.0f - float(EFB_W)) < 2.0f && fabsf(cx - float(EFB_W) / 2) < 2.0f;
    if (!fullWidth) {
        m.b = centredOffset(cx);
        return m;
    }
    if ((g.xfReg[XFR_PROJ + 6] & 1) == 0) {  // perspective
        if (s_hud) {  // a 3D part of the HUD (the water tank): moved like the rest
            float lo, hi;
            screenExtent(sx, cx, &lo, &hi);
            if (lo <= hi) m.b = centredOffset((lo + hi) / 2);
            return m;
        }
        m.a = s_stretch;
        float p00 = xff(XFR_PROJ), p11 = xff(XFR_PROJ + 2);
        float aspect = p00 != 0.0f ? fabsf(p11 / p00) : 0.0f;
        float wideAspect = kCamAspect * sqrtf(s_wide);
        if (s_split.on) wideAspect *= s_split.sx / s_split.sy;  // a split view's camera is narrower or wider
        if (aspect < wideAspect) m.clip = 1.0f / s_stretch;  // not widened by the game
        return m;
    }
    // 2D across the whole width: artwork (menus, the map, movies: colour
    // from an image) stays centred; fades, masks and passes over the frame
    // (untextured, a tiny utility texture, alpha only, or drawing screen
    // copies back) are stretched
    bool artwork = false;
    bool colour = (g.bp[BP_CMODE0] >> 3) & 1;  // colour update
    uint32_t gen = g.bp[BP_GENMODE];
    uint32_t nst = ((gen >> 10) & 15) + 1;
    for (uint32_t st = 0; colour && st < nst && !artwork; st++) {
        uint32_t ord = (g.bp[BP_TREF + (st >> 1)] >> ((st & 1) * 12)) & 0x3FF;
        if (!((ord >> 6) & 1)) continue;
        int map = int(ord & 7);
        const uint8_t* ptr = g.texImage[map];
        uint32_t img0 = g.bp[bpTexReg(BP_TX_IMAGE0, map)];
        uint32_t tw = (img0 & 0x3FF) + 1, th = ((img0 >> 10) & 0x3FF) + 1;
        int cw, ch;
        if (ptr && tw >= 32 && th >= 32 && !efbCopyLookup(ptr, &cw, &ch)) artwork = true;
    }
    float lo, hi;
    screenExtent(sx, cx, &lo, &hi);
    bool spans = lo <= 2.0f && hi >= float(EFB_W) - 2.0f;
    if (spans && !artwork) m.a = s_stretch;
    else m.b = spans ? float(s_ox) : centredOffset((lo + hi) / 2);
    return m;
}

static XMap drawXMap() {
    XMap m = drawXMapExact();
    m.b = pixelAligned(m.b);
    return m;
}

static void resetBatch() {
    s_bidx.size = s_bdata.size = 0;
    s_bcount = 0;
    s_bwidened = false;
    s_segs.clear();
    s_barenaVerts = s_barenaIdx = 0;
}

// ------------------------------------------------------------------ 3D Grass
// The blades of grass (ext/core/game/port_grass.cpp) drawn on the GPU: each tile's blades in a
// buffer of their own (GXPC_GrassBuffer, 8 floats a blade), drawn as instances of one blade
// (GXPC_GrassDraw) by the grass program (gx_shader.cpp), with the GX state the game set (depth,
// culling, the main camera's projection and viewport) and the grass's own uniforms
// (GXPC_GrassBegin: the view, the kind, what presses the blades).
static GLuint s_grassVao;
static float s_grassMario[3];  // Mario's place as the grass is drawn (the AO map from above follows him)
// AO Near Grass: the tiles drawn this frame, drawn again as the ground's map (grassMask)
static std::vector<std::pair<unsigned, int>> s_grassDrawn;
static GrassUniforms s_grassU;
static const ShaderProgram* s_grassSp;
// What is drawn so far (the ground the blades stand on), copied each frame the grass is drawn: the
// blades take the ground's own colour under them (its texture, its light, the time of day), and
// grow only where it is green. Colour with its mipmaps (the smallest, the picture's average, for
// a blade whose ground is hidden), and depth (to tell when it is).
static GLuint s_grassCopyFbo, s_grassCopyColor, s_grassCopyDepth;
static GLuint s_grassFlatTex;          // the flattened grass's map (GXPC_GrassFlatMap)
static int s_grassFlatSize;
static float s_grassFlatArea[4];
static int s_grassCopyW, s_grassCopyH;
static uint32_t s_grassCopyFrame = ~0u;  // the frame the ground's copy was last made (Ambient Occlusion)
extern "C" uint32_t GXPC_FrameCount(void);
static GLuint efbReadFbo(int x0, int y0, int x1, int y1, GLbitfield bits);

static void grassCopyGround() {
    const int W = scaled(s_efbW), H = scaled(EFB_H);
    if (W != s_grassCopyW || H != s_grassCopyH) {
        if (s_grassCopyFbo) {
            glDeleteFramebuffers(1, &s_grassCopyFbo);
            glDeleteTextures(1, &s_grassCopyColor);
            glDeleteTextures(1, &s_grassCopyDepth);
        }
        s_grassCopyW = W, s_grassCopyH = H;
        glGenTextures(1, &s_grassCopyColor);
        glGenTextures(1, &s_grassCopyDepth);
        glGenFramebuffers(1, &s_grassCopyFbo);
        glActiveTexture(GL_TEXTURE0 + kGrassColorUnit);
        glBindTexture(GL_TEXTURE_2D, s_grassCopyColor);
        glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA8, W, H, 0, GL_RGBA, GL_UNSIGNED_BYTE, nullptr);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_LINEAR_MIPMAP_LINEAR);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
        glGenerateMipmap(GL_TEXTURE_2D);
        glActiveTexture(GL_TEXTURE0 + kGrassDepthUnit);
        glBindTexture(GL_TEXTURE_2D, s_grassCopyDepth);
        glTexImage2D(GL_TEXTURE_2D, 0, GL_DEPTH_COMPONENT24, W, H, 0, GL_DEPTH_COMPONENT, GL_UNSIGNED_INT, nullptr);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_NEAREST);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
        glBindFramebuffer(GL_FRAMEBUFFER, s_grassCopyFbo);
        glFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, s_grassCopyColor, 0);
        glFramebufferTexture2D(GL_FRAMEBUFFER, GL_DEPTH_ATTACHMENT, GL_TEXTURE_2D, s_grassCopyDepth, 0);
        GLenum st = glCheckFramebufferStatus(GL_FRAMEBUFFER);
        if (st != GL_FRAMEBUFFER_COMPLETE) logmsg("grass: the ground's copy is not complete (0x%x)", st);
        logmsg("grass: the ground's copy made (%dx%d)", W, H);
    }
    const GLuint src = efbReadFbo(0, 0, W, H, GL_COLOR_BUFFER_BIT | GL_DEPTH_BUFFER_BIT);
    glDisable(GL_SCISSOR_TEST);
    glBindFramebuffer(GL_READ_FRAMEBUFFER, src);
    glBindFramebuffer(GL_DRAW_FRAMEBUFFER, s_grassCopyFbo);
    glBlitFramebuffer(0, 0, W, H, 0, 0, W, H, GL_COLOR_BUFFER_BIT | GL_DEPTH_BUFFER_BIT, GL_NEAREST);
    s_grassCopyFrame = GXPC_FrameCount();
    glActiveTexture(GL_TEXTURE0 + kGrassColorUnit);
    glBindTexture(GL_TEXTURE_2D, s_grassCopyColor);
    glGenerateMipmap(GL_TEXTURE_2D);
    glActiveTexture(GL_TEXTURE0 + kGrassDepthUnit);
    glBindTexture(GL_TEXTURE_2D, s_grassCopyDepth);
    // the cache's framebuffer, scissor and texture unit are not what GL has now: applyGlState
    // and the next binds set them again
    glBindFramebuffer(GL_FRAMEBUFFER, s_efbFbo);
    g_glc.fbo        = s_efbFbo;
    g_glc.scissor    = 0;
    g_glc.activeUnit = -1;
}

extern "C" unsigned GXPC_GrassBuffer(unsigned buf, const float* data, int blades) {
    if (blades <= 0 || !data) {
        if (buf) {
            GLuint b = buf;
            glDeleteBuffers(1, &b);
            if (g_glc.arrayBuffer == b) g_glc.arrayBuffer = ~0u;
        }
        return 0;
    }
    GLuint b = buf;
    if (!b) glGenBuffers(1, &b);
    glBindBuffer(GL_ARRAY_BUFFER, b);
    g_glc.arrayBuffer = b;
    glBufferData(GL_ARRAY_BUFFER, GLsizeiptr(size_t(blades) * 8 * sizeof(float)), data, GL_STATIC_DRAW);
    return b;
}

// params: 24 floats (u_g, 6 vec4s): time, wind, width, 0; base rgb, whole; tip rgb, reach; Mario
// x y z, 0; wind x z, stripes, clumps; fog type (set here), press count, 0, 0.
// press: count x (x, y, z, radius); strength: count.
extern "C" void GXPC_GrassBegin(const float view[3][4], const float* params, const float* press,
                                const float* strength, int count) {
    flushBatch();
    grassCopyGround();
    s_grassSp = grassProgram(&s_grassU);
    s_grassDrawn.clear();
    s_grassMario[0] = params[12], s_grassMario[1] = params[13], s_grassMario[2] = params[14];
    s_xmap    = drawXMap();
    s_bclass  = PRIM_TRIS;
    glcUseProgram(s_grassSp->prog);
    applyGlState();
    float texW[8] = {0}, texH[8] = {0};
    uploadUniforms(s_grassSp, texW, texH);
    float g6[24];
    memcpy(g6, params, sizeof g6);
    g6[20] = float((g.bp[BP_FOG3] >> 21) & 7);
    count = count < 0 ? 0 : count > 64 ? 64 : count;
    g6[21] = float(count);
    float v[12];
    memcpy(v, view, sizeof v);
    float pr[256] = {0}, st[64] = {0};
    if (count) {
        memcpy(pr, press, size_t(count) * 4 * sizeof(float));
        memcpy(st, strength, size_t(count) * sizeof(float));
    }
    if (s_grassU.view >= 0) glUniform4fv(s_grassU.view, 3, v);
    if (s_grassU.params >= 0) glUniform4fv(s_grassU.params, 6, g6);
    if (s_grassU.press >= 0) glUniform4fv(s_grassU.press, 64, pr);
    if (s_grassU.strength >= 0) glUniform4fv(s_grassU.strength, 16, st);
    if (s_grassU.flatArea >= 0) glUniform4fv(s_grassU.flatArea, 1, s_grassFlatArea);
    if (s_grassFlatTex) {
        glActiveTexture(GL_TEXTURE0 + kGrassFlatUnit);
        glBindTexture(GL_TEXTURE_2D, s_grassFlatTex);
        g_glc.activeUnit = -1;
    }
    if (!s_grassVao) {
        glGenVertexArrays(1, &s_grassVao);
        glcBindVertexArray(s_grassVao);
        glEnableVertexAttribArray(0);
        glEnableVertexAttribArray(1);
        glVertexAttribDivisor(0, 1);
        glVertexAttribDivisor(1, 1);
    }
    glcBindVertexArray(s_grassVao);
}

extern "C" void GXPC_GrassDraw(unsigned buf, int blades, int segments, int pressed) {
    if (!buf || blades <= 0 || !s_grassSp) return;
    s_grassDrawn.push_back(std::make_pair(buf, blades));
    float tile[4] = {pressed ? 1.0f : 0.0f, float(segments), 0.0f, 0.0f};
    if (s_grassU.tile >= 0) glUniform4fv(s_grassU.tile, 1, tile);
    glBindBuffer(GL_ARRAY_BUFFER, buf);
    g_glc.arrayBuffer = buf;
    glVertexAttribPointer(0, 4, GL_FLOAT, GL_FALSE, 32, reinterpret_cast<const void*>(0));
    glVertexAttribPointer(1, 4, GL_FLOAT, GL_FALSE, 32, reinterpret_cast<const void*>(16));
    glDrawArraysInstanced(GL_TRIANGLES, 0, segments > 1 ? 9 : 3, blades);
    s_stats.draws++;
    s_drawGen++;
}

static void grassCopyAfter();
static void grassMask();
extern "C" void GXPC_GrassEnd(void) {
    flushBatch();
    grassCopyAfter();  // Ambient Occlusion: where the blades are
    grassMask();       // AO Near Grass: the ground round them
    s_grassSp = nullptr;
    s_grassDrawn.clear();
}

// The flattened grass (ext/core/game/port_grass.cpp): a map round Mario, how flat each cell is and
// which way it lies, read by the blades (u_gflat, on kGrassFlatUnit). rgba null: none.
extern "C" void GXPC_GrassFlatMap(const unsigned char* rgba, int size, float x0, float z0, float span) {
    if (!rgba || size <= 0 || span <= 0.0f) {
        s_grassFlatArea[2] = 0.0f;
        return;
    }
    glActiveTexture(GL_TEXTURE0 + kGrassFlatUnit);
    if (!s_grassFlatTex || size != s_grassFlatSize) {
        if (!s_grassFlatTex) glGenTextures(1, &s_grassFlatTex);
        glBindTexture(GL_TEXTURE_2D, s_grassFlatTex);
        glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA8, size, size, 0, GL_RGBA, GL_UNSIGNED_BYTE, nullptr);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_LINEAR);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
        s_grassFlatSize = size;
        logmsg("grass: the flattened grass's map made (%dx%d)", size, size);
    }
    glBindTexture(GL_TEXTURE_2D, s_grassFlatTex);
    glPixelStorei(GL_UNPACK_ALIGNMENT, 4);
    glTexSubImage2D(GL_TEXTURE_2D, 0, 0, 0, size, size, GL_RGBA, GL_UNSIGNED_BYTE, rgba);
    g_glc.activeUnit = -1;
    s_grassFlatArea[0] = x0;
    s_grassFlatArea[1] = z0;
    s_grassFlatArea[2] = 1.0f;
    s_grassFlatArea[3] = 1.0f / span;
}

// ------------------------------------------------------------------ Ambient Occlusion
// Screen-space ambient occlusion (the port's own): where surfaces close in on a point (a corner,
// a crease, the ground under a character, a doorway), less of the sky's light reaches it, so it is
// darker. Once a frame, as the main camera's 3D scene is done (the first orthographic projection
// after it, before the HUD: gx_api.cpp), from the scene's depth:
//   1. the depth copied (resolved) into a texture of its own;
//   2. at half size, each point's position and face (from the depth around it), and how much of
//      a hemisphere over it is taken by what is in front: within 40 units (fine: creases, contact)
//      and within 200 (large: walls, overhangs, the space under things), 8 samples each, turned
//      for each pixel of a 4 by 4 tile;
//   3. at full size, the 4 by 4 around each pixel averaged (by depth, edges kept: the tile's
//      turns cancel out) and multiplied onto the scene. It fades out with distance (Ambient
//      Occlusion Distance) and is never on the sky.
// 3D Grass's blades take none (on them it only looks wrong): which pixels are blades is known from
// the depth before the blades (the grass's own copy of the ground) and right after them (copied
// as the grass is done, GXPC_GrassEnd): a pixel the blades drew nearer, that nothing drew over
// since. They neither shade nor are shaded; the ground among them is shaded as ground.
// Depth Buffer View (for troubleshooting, as ReShade's DisplayDepth): the depth as the effect sees
// it (near black, far white), the faces' directions from it (colours), both side by side, or the
// shade alone (white, with 3D Grass's blades green: those it leaves alone).
static const char* kAoTraceFs = R"(#version 330 core
uniform sampler2D u_depth;
uniform vec4 u_lin;  // view z = x / (depth * y + z)
uniform vec4 u_f;    // z, w: a texel
uniform vec4 u_pm;   // the projection: x scale, x offset, y scale, y offset (as gx_shader.cpp's)
uniform vec4 u_vm;   // the viewport: x scale, y scale, x centre, y centre (EFB pixels); and
uniform vec2 u_es;   // the EFB's size: the picture's own mapping, widescreen and all
uniform vec4 u_ao;   // fine strength, large strength, fade start, fade end (units from the camera)
uniform vec4 u_q;    // x: samples for each (4 to 8: Ambient Occlusion Quality)
uniform vec4 u_gr;   // AO Near Grass: x 1 the ground (u_gmask is this frame's), 2 all but characters
                     // (u_gtop's map and u_gchar are); y how near the ground
uniform sampler2D u_gmask;  // the ground under and round 3D Grass's blades: its view z (0: none)
uniform sampler2D u_gtopmap;  // All But Characters: the ground round the blades from above, its height
uniform vec4 u_gtop;          // ...its corner (x, z), 1 / its span
uniform sampler2D u_gchar;    // ...Mario's and the characters' depth (1: none)
uniform vec4 u_inv[3];        // the camera's view to the world
uniform vec4 u_mario[2];  // Mario: from his feet (xyz, w how far round him) to over his cap (view
                          // space; w how much of his shade is kept: Mario Ambient Occlusion)
// whether a point is within Mario (FLUDD and all): what is there shades only as much as kept
bool inMario(vec3 q) {
  if (u_mario[0].w <= 0.0) return false;
  vec3 a = u_mario[0].xyz, ab = u_mario[1].xyz - a;
  float h = clamp(dot(q - a, ab) / dot(ab, ab), 0.0, 1.0);
  vec3 d = q - (a + ab * h);
  return dot(d, d) < u_mario[0].w * u_mario[0].w;
}
uniform sampler2D u_ground;  // 3D Grass: the depth before the blades and right after them
uniform sampler2D u_after;   // (u_g.x 1 while both are this frame's)
uniform vec4 u_g;
in vec2 v_uv;
out vec4 o_color;
float viewZ(float d) { return u_lin.x / (d * u_lin.y + u_lin.z); }
// The depth with the grass's blades left out: where a blade is (drawn nearer than the ground was,
// nothing over it since), the ground's
float sceneDepth(vec2 uv) {
  float d = textureLod(u_depth, uv, 0.0).r;
  if (u_g.x > 0.5) {
    float g = textureLod(u_ground, uv, 0.0).r, a = textureLod(u_after, uv, 0.0).r;
    if (a < g && abs(d - a) < 1e-7) d = g;
  }
  return d;
}
vec3 posAt(vec2 uv, float d) {
  float z = viewZ(d);
  vec2 ndc = (uv * u_es - u_vm.zw) / u_vm.xy;
  return vec3((ndc.x + u_pm.y) / u_pm.x * -z, (ndc.y + u_pm.w) / u_pm.z * -z, z);
}
vec3 posUV(vec2 uv) { return posAt(uv, sceneDepth(uv)); }
vec2 toUV(vec3 p) {
  vec2 ndc = vec2(u_pm.x * p.x / -p.z - u_pm.y, u_pm.z * p.y / -p.z - u_pm.w);
  return (u_vm.zw + u_vm.xy * ndc) / u_es;
}
const vec3 K[8] = vec3[8](
  vec3( 0.36,  0.00, 0.21), vec3(-0.17,  0.38, 0.27), vec3(-0.30, -0.36, 0.33),
  vec3( 0.47, -0.37, 0.40), vec3( 0.12,  0.68, 0.37), vec3(-0.71,  0.10, 0.45),
  vec3(-0.05, -0.79, 0.45), vec3( 0.73,  0.33, 0.55));
// jit (0 to 1, each pixel of the 4 by 4 tile its own): how far out each sample reaches, so that
// the 8 samples' fixed reaches do not draw rings
// Each sample looks up what is really drawn there (Q, from the depth) and asks how much it rises
// over the point's face, and how near it is: a wall beside the point closes in on it fully, the
// same wall farther off less and less, smoothly, to nothing at R. (Asking only whether the depth
// there is in front of the sample, as before, made a second band: a character or a pillar in
// front of the ground behind it counted at some distances and not at others.) A flat floor's own
// samples land on the floor itself, which does not rise over it: no shade.
// ez: how far one step of the stored depth moves a point (along its ray); tilt: how far the face
// worked out from those steps can lean (the depth is stored in steps: without these, a floor reads
// as slightly bumpy and shades itself in bands)
float occlusion(vec3 P, vec3 N, vec3 T, vec3 B, float R, float jit, float ez, float tilt) {
  float sum = 0.0;
  float graze = 1.0 - abs(dot(N, normalize(-P)));
  float bias = 0.1 + 0.25 * graze * graze + tilt;
  float slack = -P.z * 0.002 + 3.0 * ez;
  int n = int(u_q.x + 0.5);
  for (int i = 0; i < 8; i++) {
    if (i >= n) break;
    float f = fract(float(i) * 0.618034 + jit);
    vec3 s = P + normalize(T * K[i].x + B * K[i].y + N * K[i].z) * (R * (0.15 + 0.85 * f * f));
    if (s.z > -1.0) continue;
    vec2 uv = toUV(s);
    if (any(lessThan(uv, vec2(0.0))) || any(greaterThan(uv, vec2(1.0)))) continue;
    float d = sceneDepth(uv);
    if (d >= 0.999999) continue;
    vec3 Q = posAt(uv, d);
    float keep = inMario(Q) ? u_mario[1].w : 1.0;
    if (keep <= 0.0) continue;
    vec3 v = Q - P;
    float len = length(v);
    if (len >= R || len < 1e-3) continue;
    float rise = (dot(v, N) - slack) / len;   // 0 along the face, 1 straight over it
    float near = 1.0 - len / R;
    // eased in from the threshold (no hard line where a faint shade starts)
    float r = clamp((rise - bias) / max(1.0 - bias, 0.2), 0.0, 1.0);
    sum += r * r * (3.0 - 2.0 * r) * near * near * keep;
  }
  return min(sum / float(n) * 2.2, 1.0);
}
void main() {
  float d = sceneDepth(v_uv);
  if (d >= 0.999999) { o_color = vec4(1.0); return; }
  vec3 P = posAt(v_uv, d);
  float dist = -P.z;
  if (dist <= 0.0 || dist >= u_ao.w) { o_color = vec4(1.0); return; }
  // AO Near Grass: none on the ground under and round the blades (the grass's own map of that
  // ground, drawn with the blades). What stands there (Mario, a character, a wall) is nearer the
  // camera than that ground: it keeps its shade
  if (u_gr.x > 0.5 && u_gr.x < 1.5) {
    float gz = textureLod(u_gmask, v_uv, 0.0).r;
    if (gz < -1.0 && abs(P.z - gz) < u_gr.y + dist * 0.01) { o_color = vec4(1.0); return; }
  }
  // All But Characters: how much of the shade is taken off here: all of it near the ground round the
  // blades (within 70 units of one, seen from above), less and less up to 180 units over it (the foot
  // of a wall, a rock, a trunk); none on Mario and the characters (their depth is the picture's here)
  float clear = 0.0;
  if (u_gr.x > 1.5) {
    float cd = textureLod(u_gchar, v_uv, 0.0).r;
    bool character = cd < 0.999999 && abs(viewZ(cd) - viewZ(textureLod(u_depth, v_uv, 0.0).r)) < 3.0 + dist * 0.004;
    if (!character) {
      vec4 p4 = vec4(P, 1.0);
      vec3 W = vec3(dot(u_inv[0], p4), dot(u_inv[1], p4), dot(u_inv[2], p4));
      vec2 t = (W.xz - u_gtop.xy) * u_gtop.z;
      if (all(greaterThan(t, vec2(0.0))) && all(lessThan(t, vec2(1.0)))) {
        float gy = textureLod(u_gtopmap, t, 0.0).r;
        float h = W.y - gy;
        if (gy > -1.0e20 && h > -60.0) clear = 1.0 - smoothstep(70.0, 180.0, h);
      }
    }
    if (clear > 0.999) { o_color = vec4(1.0); return; }
  }
  // the face from the depth 3 pixels away (the depth is stored in steps: from the next pixel, a
  // surface turned away from the view reads as flat, then a step, in columns)
  vec2 t = u_f.zw * 3.0;
  vec3 px = posUV(v_uv + vec2(t.x, 0.0)), nx = posUV(v_uv - vec2(t.x, 0.0));
  vec3 py = posUV(v_uv + vec2(0.0, t.y)), ny = posUV(v_uv - vec2(0.0, t.y));
  vec3 dx = abs(px.z - P.z) < abs(P.z - nx.z) ? px - P : P - nx;
  vec3 dy = abs(py.z - P.z) < abs(P.z - ny.z) ? py - P : P - ny;
  vec3 N = cross(dx, dy);
  if (dot(N, N) < 1e-12) { o_color = vec4(1.0); return; }
  N = normalize(N);
  if (dot(N, P) > 0.0) N = -N;
  // a turn for each pixel of a 4 by 4 tile (the blur's 4 by 4 averages them out)
  ivec2 ip = ivec2(gl_FragCoord.xy) & 3;
  const float bayer[16] = float[16](0.0, 8.0, 2.0, 10.0, 12.0, 4.0, 14.0, 6.0,
                                    3.0, 11.0, 1.0, 9.0, 15.0, 7.0, 13.0, 5.0);
  float ang = (bayer[ip.y * 4 + ip.x] + 0.5) / 16.0 * 6.2831853;
  float jit = fract((bayer[ip.y * 4 + ip.x] + 0.5) * 0.3125 + 0.17);
  vec3 rv = vec3(cos(ang), sin(ang), 0.37);
  vec3 T = rv - N * dot(rv, N);
  T = dot(T, T) > 1e-6 ? normalize(T) : normalize(cross(N, vec3(0.0, 1.0, 0.0)));
  vec3 B = cross(N, T);
  float ao = 1.0;
  // one step of the depth here, in units along the ray (z^2 / x, from viewZ), and so how far the
  // face (from points 3 pixels apart) can lean
  float ez = P.z * P.z / abs(u_lin.x) * length(P) / max(-P.z, 1e-3);
  float span = max(min(length(dx), length(dy)), 1e-3);
  float tilt = clamp(3.0 * ez / span, 0.0, 0.6);
  if (u_ao.x > 0.0) ao *= 1.0 - u_ao.x * occlusion(P, N, T, B, 40.0, jit, ez, tilt);
  if (u_ao.y > 0.0) ao *= 1.0 - u_ao.y * occlusion(P, N, T, B, 200.0, jit, ez, tilt);
  float fade = (1.0 - smoothstep(u_ao.z, u_ao.w, dist)) * (1.0 - clear);
  o_color = vec4(clamp(mix(1.0, ao, fade), 0.0, 1.0));
}
)";
static const char* kAoApplyFs = R"(#version 330 core
uniform sampler2D u_depth;
uniform sampler2D u_occ;
uniform sampler2D u_ground;
uniform sampler2D u_after;
uniform vec4 u_lin;
uniform vec4 u_half;  // x, y: a half-size texel; z, w: a full-size one
uniform vec4 u_g;
in vec2 v_uv;
out vec4 o_color;
float viewZ(float d) { return u_lin.x / (d * u_lin.y + u_lin.z); }
bool blade(vec2 uv, float d) {
  if (u_g.x < 0.5) return false;
  float g = textureLod(u_ground, uv, 0.0).r, a = textureLod(u_after, uv, 0.0).r;
  return a < g && abs(d - a) < 1e-7;
}
float sceneZ(vec2 uv) {
  float d = textureLod(u_depth, uv, 0.0).r;
  if (blade(uv, d)) d = textureLod(u_ground, uv, 0.0).r;
  return d >= 0.999999 ? 1e9 : viewZ(d);
}
void main() {
  // 3D Grass's blades: none
  if (blade(v_uv, textureLod(u_depth, v_uv, 0.0).r)) { o_color = vec4(1.0); return; }
  float z0 = sceneZ(v_uv);
  if (z0 > 1e8) { o_color = vec4(1.0); return; }
  // the surface's slope across the screen (the side nearer in depth, so as not to cross an edge):
  // the samples are weighed by how far each is from that plane, not from the centre's depth, so
  // that surfaces seen at a slant (walls along the view) are averaged as smoothly as any other
  // (over 3 pixels: the depth is stored in steps, so from the next pixel a slope reads as flat or
  // as a jump, and the average would follow the columns)
  float zr = (sceneZ(v_uv + vec2(u_half.z * 3.0, 0.0)) - z0) / 3.0, zl = (z0 - sceneZ(v_uv - vec2(u_half.z * 3.0, 0.0))) / 3.0;
  float zu = (sceneZ(v_uv + vec2(0.0, u_half.w * 3.0)) - z0) / 3.0, zd = (z0 - sceneZ(v_uv - vec2(0.0, u_half.w * 3.0))) / 3.0;
  float gx = abs(zr) < abs(zl) ? zr : zl, gy = abs(zu) < abs(zd) ? zu : zd;
  float sum = 0.0, wsum = 0.0;
  for (int y = -2; y < 2; y++)
    for (int x = -2; x < 2; x++) {
      vec2 o = vec2(x, y) + 0.5;
      vec2 uv = v_uv + o * u_half.xy;
      vec2 px = o * u_half.xy / u_half.zw;  // in full-size pixels
      float dn = textureLod(u_depth, uv, 0.0).r;
      float z = dn >= 0.999999 ? 1e9 : viewZ(dn);
      float off = abs(z - (z0 + gx * px.x + gy * px.y));
      float w = 1.0 / (1.0 + off / (abs(z0) * 0.01 + 2.0));
      w *= w;
      sum += textureLod(u_occ, uv, 0.0).r * w;
      wsum += w;
    }
  float ao = wsum > 1e-4 ? sum / wsum : 1.0;
  // dithered (the picture keeps 256 steps of each colour: a slow fade would show them as bands)
  float n = fract(52.9829189 * fract(dot(gl_FragCoord.xy, vec2(0.06711056, 0.00583715))));
  ao = clamp(ao + (n - 0.5) / 255.0 * step(ao, 0.999), 0.0, 1.0);
  o_color = vec4(ao, ao, ao, 1.0);
}
)";
// Depth Buffer View: u_view.x 1 the depth, 2 the faces, 3 both (faces left, depth right), 4 the
// shade alone (drawn white here, the shade multiplied on after; blades green), 5 the depth's edges
// (where it jumps: red across, green up and down)
static const char* kAoViewFs = R"(#version 330 core
uniform sampler2D u_depth;
uniform sampler2D u_ground;
uniform sampler2D u_after;
uniform vec4 u_lin;
uniform vec4 u_f;     // as the trace's
uniform vec4 u_pm;
uniform vec4 u_vm;
uniform vec2 u_es;
uniform vec4 u_view;  // which; the far end (units)
uniform vec4 u_g;
in vec2 v_uv;
out vec4 o_color;
float viewZ(float d) { return u_lin.x / (d * u_lin.y + u_lin.z); }
vec3 posUV(vec2 uv) {
  float z = viewZ(textureLod(u_depth, uv, 0.0).r);
  vec2 ndc = (uv * u_es - u_vm.zw) / u_vm.xy;
  return vec3((ndc.x + u_pm.y) / u_pm.x * -z, (ndc.y + u_pm.w) / u_pm.z * -z, z);
}
void main() {
  float d = textureLod(u_depth, v_uv, 0.0).r;
  bool sky = d >= 0.999999;
  bool isBlade = false;
  if (u_g.x > 0.5) {
    float g = textureLod(u_ground, v_uv, 0.0).r, a = textureLod(u_after, v_uv, 0.0).r;
    isBlade = a < g && abs(d - a) < 1e-7;
  }
  int mode = int(u_view.x + 0.5);
  if (mode == 4) { o_color = vec4(isBlade ? vec3(0.55, 1.0, 0.55) : vec3(1.0), 1.0); return; }
  if (mode == 3) mode = v_uv.x < 0.5 ? 2 : 1;
  if (mode == 5) {
    // depth edges: how much the distance jumps to the next pixel, past what the surface's own slope
    // gives (a layer just in front of another shows as lines; flat or sloped surfaces stay black)
    if (sky) { o_color = vec4(0.0, 0.0, 0.2, 1.0); return; }
    vec2 t = u_f.zw;
    float z0 = viewZ(d);
    float zl = viewZ(textureLod(u_depth, v_uv - vec2(t.x, 0.0), 0.0).r), zr = viewZ(textureLod(u_depth, v_uv + vec2(t.x, 0.0), 0.0).r);
    float zd = viewZ(textureLod(u_depth, v_uv - vec2(0.0, t.y), 0.0).r), zu = viewZ(textureLod(u_depth, v_uv + vec2(0.0, t.y), 0.0).r);
    float ex = abs(zl + zr - 2.0 * z0), ey = abs(zd + zu - 2.0 * z0);  // the change in slope
    // fine: a tenth of a percent of the distance lights it fully (the depth's own steps show too)
    float k = max(-z0 * 0.0002, 0.01);
    float e = max(ex, ey) / k;
    o_color = vec4(clamp(vec3(ex, ey, 0.0) / k, 0.0, 1.0) + vec3(0.0, 0.0, clamp(e * 0.02, 0.0, 1.0)), 1.0);
    return;
  }
  if (mode == 1) {
    // near black, far white (spread evenly by the log of the distance)
    float dist = sky ? u_view.y : -viewZ(d);
    float v = clamp(log(1.0 + dist / 40.0) / log(1.0 + u_view.y / 40.0), 0.0, 1.0);
    o_color = vec4(vec3(v), 1.0);
    return;
  }
  if (sky) { o_color = vec4(0.5, 0.5, 1.0, 1.0); return; }
  vec2 t = u_f.zw * 3.0;  // as the trace's
  vec3 P = posUV(v_uv);
  vec3 px = posUV(v_uv + vec2(t.x, 0.0)), nx = posUV(v_uv - vec2(t.x, 0.0));
  vec3 py = posUV(v_uv + vec2(0.0, t.y)), ny = posUV(v_uv - vec2(0.0, t.y));
  vec3 dx = abs(px.z - P.z) < abs(P.z - nx.z) ? px - P : P - nx;
  vec3 dy = abs(py.z - P.z) < abs(P.z - ny.z) ? py - P : P - ny;
  vec3 N = cross(dx, dy);
  N = dot(N, N) > 1e-12 ? normalize(N) : vec3(0.0, 0.0, 1.0);
  if (dot(N, P) > 0.0) N = -N;
  o_color = vec4(N * 0.5 + 0.5, 1.0);
}
)";
static GLuint s_aoTraceProg, s_aoApplyProg, s_aoViewProg, s_aoVao;
static GLint s_aoTLin, s_aoTF, s_aoTAo, s_aoTG, s_aoALin, s_aoAHalf, s_aoAG, s_aoVLin, s_aoVF, s_aoVView, s_aoVG;
static GLint s_aoTPm, s_aoTVm, s_aoTEs, s_aoVPm, s_aoVVm, s_aoVEs, s_aoTQ, s_aoTMario, s_aoTGr, s_aoTTop, s_aoTInv;
// All But Characters' maps, bound for the shade's pass only (the game's units: it binds its own after)
static const int kAoTopUnit = 6, kAoCharUnit = 7;

static GLuint s_aoDepthTex, s_aoDepthFbo, s_aoTex, s_aoFbo;
static int s_aoW, s_aoH, s_aoDiv;
static const int kAoDepthUnit = 14, kAoOccUnit = 15;

// The settings for this frame (GXPC_AOFrame, from the main camera's view: port_shadows.cpp).
static int s_aoMode;  // 0 off, 1 fine, 2 large, 3 both
static int s_aoView;  // Depth Buffer View: 0 off, 1 depth, 2 faces, 3 both, 4 the shade alone
static float s_aoStrength = 0.75f, s_aoDistance = 4000.0f;
static float s_aoMario[8];  // Mario's place (GXPC_AOMario): feet xyz, radius; over his cap xyz, kept
static int s_aoQuality = 1;  // Ambient Occlusion Quality: 0 low, 1 medium, 2 high
// for each quality: the shade worked out at 1 in this many pixels each way, from this many samples
static const int kAoDivs[3] = {4, 3, 2}, kAoSamples[3] = {4, 6, 8};

static bool s_aoHalfRate;          // Ambient Occlusion Update Rate: every other frame
static uint32_t s_aoTracedFrame = ~0u;  // the frame the shade was last worked out in

extern "C" void GXPC_AOMario(const float* bottom, const float* top, float radius, float keep) {
    memset(s_aoMario, 0, sizeof s_aoMario);
    if (!bottom || !top || radius <= 0.0f || keep >= 1.0f) return;
    memcpy(s_aoMario, bottom, 3 * sizeof(float));
    s_aoMario[3] = radius;
    memcpy(s_aoMario + 4, top, 3 * sizeof(float));
    s_aoMario[7] = keep > 0.0f ? keep : 0.0f;
}

// All But Characters: Mario's and the characters' depth this frame (charCast)
static GLuint s_charDepth, s_charFbo;
static int s_charW, s_charH;
static uint32_t s_charFrame = ~0u;
// ...and in its place, when none is drawn this frame: 1x1, nothing there
static GLuint s_aoNoChar() {
    static GLuint tex;
    if (!tex) {
        const float one = 1.0f;
        glGenTextures(1, &tex);
        glActiveTexture(GL_TEXTURE0 + kGrassMaskUnit);
        glBindTexture(GL_TEXTURE_2D, tex);
        glTexImage2D(GL_TEXTURE_2D, 0, GL_R32F, 1, 1, 0, GL_RED, GL_FLOAT, &one);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_NEAREST);
    }
    return tex;
}
static int s_aoGrassOn;  // Ambient Occlusion Near Grass (GXPC_AOGrass): 0 kept, 1 the ground, 2 all but characters
static float s_aoInv[12];  // the main camera's view to the world (rows)
extern "C" void GXPC_AOGrass(int mode, const float (*view)[4]) {
    s_aoGrassOn = mode < 0 ? 0 : mode > 2 ? 2 : mode;
    if (s_aoGrassOn == 2 && !view) s_aoGrassOn = 1;
    if (view)
        for (int r = 0; r < 3; r++) {
            s_aoInv[r * 4 + 0] = view[0][r], s_aoInv[r * 4 + 1] = view[1][r], s_aoInv[r * 4 + 2] = view[2][r];
            s_aoInv[r * 4 + 3] = -(view[0][r] * view[0][3] + view[1][r] * view[1][3] + view[2][r] * view[2][3]);
        }
    g.charMask = s_aoGrassOn == 2;
}

extern "C" void GXPC_AOFrame(int mode, float strength, float distance, int view, int quality, int halfRate) {
    s_aoHalfRate = halfRate != 0;
    s_aoQuality  = quality < 0 ? 0 : quality > 2 ? 2 : quality;
    s_aoMode     = mode;
    s_aoView     = view;
    s_aoStrength = strength;
    s_aoDistance = distance;
    g.aoArmed    = (mode > 0 || view > 0) && s_ready;
    if (g.aoArmed) memcpy(g.aoProj, g.projection, sizeof g.aoProj);
}

// 3D Grass, as its blades are done: the depth right after them (Ambient Occlusion leaves blades
// alone: where they are is where this is nearer than the ground was)
static GLuint s_grassAfterTex, s_grassAfterFbo;
static int s_grassAfterW, s_grassAfterH;
static uint32_t s_grassAfterFrame = ~0u;
static const int kGrassAfterUnit = 9;
static void grassCopyAfter() {
    if (s_aoMode <= 0 && s_aoView <= 0) return;
    const int W = scaled(s_efbW), H = scaled(EFB_H);
    if (W != s_grassAfterW || H != s_grassAfterH) {
        if (s_grassAfterFbo) {
            glDeleteFramebuffers(1, &s_grassAfterFbo);
            glDeleteTextures(1, &s_grassAfterTex);
        }
        s_grassAfterW = W, s_grassAfterH = H;
        glGenTextures(1, &s_grassAfterTex);
        glGenFramebuffers(1, &s_grassAfterFbo);
        glActiveTexture(GL_TEXTURE0 + kGrassAfterUnit);
        glBindTexture(GL_TEXTURE_2D, s_grassAfterTex);
        glTexImage2D(GL_TEXTURE_2D, 0, GL_DEPTH_COMPONENT24, W, H, 0, GL_DEPTH_COMPONENT, GL_UNSIGNED_INT, nullptr);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_NEAREST);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_COMPARE_MODE, GL_NONE);
        glBindFramebuffer(GL_FRAMEBUFFER, s_grassAfterFbo);
        glFramebufferTexture2D(GL_FRAMEBUFFER, GL_DEPTH_ATTACHMENT, GL_TEXTURE_2D, s_grassAfterTex, 0);
        glDrawBuffer(GL_NONE);
        glReadBuffer(GL_NONE);
    }
    const GLuint src = efbReadFbo(0, 0, W, H, GL_DEPTH_BUFFER_BIT);
    glDisable(GL_SCISSOR_TEST);
    glBindFramebuffer(GL_READ_FRAMEBUFFER, src);
    glBindFramebuffer(GL_DRAW_FRAMEBUFFER, s_grassAfterFbo);
    glBlitFramebuffer(0, 0, W, H, 0, 0, W, H, GL_DEPTH_BUFFER_BIT, GL_NEAREST);
    s_grassAfterFrame = GXPC_FrameCount();
    glcInvalidate();
}

// AO Near Grass: the ground under and round 3D Grass's blades, as a map of the picture (each pixel the
// view z of that ground, 0 where there is none). The blades drawn this frame are drawn again by the
// grass program as flat discs round their roots (u_gtile.z 1, u_gtile.w across), into a texture of
// their own, as and where the blades were drawn. Ambient Occlusion leaves a pixel alone whose depth
// is that ground's: what stands on it (nearer the camera) keeps its shade.
static GLuint s_grassMaskTex, s_grassMaskDepth, s_grassMaskFbo;
static int s_grassMaskW, s_grassMaskH;
static uint32_t s_grassMaskFrame = ~0u;
static const float kGrassMaskReach = 26.0f;  // how far round each blade's root, in units
// All But Characters: the ground round the blades seen from above (each texel the ground's height,
// round each blade's root kGrassTopReach across), a square kGrassTopSpan across round Mario
static GLuint s_grassTopTex, s_grassTopDepth, s_grassTopFbo;
static uint32_t s_grassTopFrame = ~0u;
static float s_grassTop[4];  // its corner (x, z), 1 / its span, 1 made
static const int kGrassTopSize = 1024;
static const float kGrassTopSpan = 6144.0f, kGrassTopReach = 70.0f;
static void grassTop() {
    if (!s_grassTopFbo) {
        glGenTextures(1, &s_grassTopTex);
        glGenRenderbuffers(1, &s_grassTopDepth);
        glGenFramebuffers(1, &s_grassTopFbo);
        glActiveTexture(GL_TEXTURE0 + kGrassMaskUnit);
        glBindTexture(GL_TEXTURE_2D, s_grassTopTex);
        glTexImage2D(GL_TEXTURE_2D, 0, GL_R32F, kGrassTopSize, kGrassTopSize, 0, GL_RED, GL_FLOAT, nullptr);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_NEAREST);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
        glBindRenderbuffer(GL_RENDERBUFFER, s_grassTopDepth);
        glRenderbufferStorage(GL_RENDERBUFFER, GL_DEPTH_COMPONENT24, kGrassTopSize, kGrassTopSize);
        glBindFramebuffer(GL_FRAMEBUFFER, s_grassTopFbo);
        glFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, s_grassTopTex, 0);
        glFramebufferRenderbuffer(GL_FRAMEBUFFER, GL_DEPTH_ATTACHMENT, GL_RENDERBUFFER, s_grassTopDepth);
        GLenum st = glCheckFramebufferStatus(GL_FRAMEBUFFER);
        if (st != GL_FRAMEBUFFER_COMPLETE) logmsg("ambient occlusion: the grass map from above is not complete (0x%x)", st);
    }
    // its corner on whole texels (no crawling as Mario moves)
    const float texel = kGrassTopSpan / float(kGrassTopSize);
    s_grassTop[0] = floorf((s_grassMario[0] - kGrassTopSpan * 0.5f) / texel) * texel;
    s_grassTop[1] = floorf((s_grassMario[2] - kGrassTopSpan * 0.5f) / texel) * texel;
    s_grassTop[2] = 1.0f / kGrassTopSpan;
    s_grassTop[3] = 1.0f;
    glBindFramebuffer(GL_FRAMEBUFFER, s_grassTopFbo);
    glViewport(0, 0, kGrassTopSize, kGrassTopSize);
    glClearColor(-1.0e30f, 0.0f, 0.0f, 0.0f);
    glClearDepth(1.0);
    glClear(GL_COLOR_BUFFER_BIT | GL_DEPTH_BUFFER_BIT);
    if (s_grassU.top >= 0) glUniform4fv(s_grassU.top, 1, s_grassTop);
    const float tile[4] = {0.0f, 1.0f, 2.0f, kGrassTopReach};
    if (s_grassU.tile >= 0) glUniform4fv(s_grassU.tile, 1, tile);
    for (size_t i = 0; i < s_grassDrawn.size(); i++) {
        glBindBuffer(GL_ARRAY_BUFFER, s_grassDrawn[i].first);
        glVertexAttribPointer(0, 4, GL_FLOAT, GL_FALSE, 32, reinterpret_cast<const void*>(0));
        glVertexAttribPointer(1, 4, GL_FLOAT, GL_FALSE, 32, reinterpret_cast<const void*>(16));
        glDrawArraysInstanced(GL_TRIANGLES, 0, 6, s_grassDrawn[i].second);
    }
    s_stats.draws += uint32_t(s_grassDrawn.size());
    s_grassTopFrame = GXPC_FrameCount();
}

static void grassMask() {
    if (!s_aoGrassOn || s_aoMode <= 0 || !g.aoArmed || !s_grassSp || s_grassDrawn.empty()) return;
    if (s_aoGrassOn == 2) {
        // All But Characters: the map from above instead
        glDisable(GL_SCISSOR_TEST);
        glDisable(GL_BLEND);
        glDisable(GL_CULL_FACE);
        glDisable(GL_COLOR_LOGIC_OP);
        glColorMask(GL_TRUE, GL_TRUE, GL_TRUE, GL_TRUE);
        glDepthMask(GL_TRUE);
        glEnable(GL_DEPTH_TEST);
        glDepthFunc(GL_LESS);
        glUseProgram(s_grassSp->prog);
        glBindVertexArray(s_grassVao);
        grassTop();
        glBindFramebuffer(GL_FRAMEBUFFER, s_efbFbo);
        glcInvalidate();
        return;
    }
    const int W = scaled(s_efbW), H = scaled(EFB_H);
    if (W != s_grassMaskW || H != s_grassMaskH) {
        if (s_grassMaskFbo) {
            glDeleteFramebuffers(1, &s_grassMaskFbo);
            glDeleteTextures(1, &s_grassMaskTex);
            glDeleteRenderbuffers(1, &s_grassMaskDepth);
        }
        s_grassMaskW = W, s_grassMaskH = H;
        glGenTextures(1, &s_grassMaskTex);
        glGenRenderbuffers(1, &s_grassMaskDepth);
        glGenFramebuffers(1, &s_grassMaskFbo);
        glActiveTexture(GL_TEXTURE0 + kGrassMaskUnit);
        glBindTexture(GL_TEXTURE_2D, s_grassMaskTex);
        glTexImage2D(GL_TEXTURE_2D, 0, GL_R16F, W, H, 0, GL_RED, GL_HALF_FLOAT, nullptr);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_NEAREST);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
        glBindRenderbuffer(GL_RENDERBUFFER, s_grassMaskDepth);
        glRenderbufferStorage(GL_RENDERBUFFER, GL_DEPTH_COMPONENT24, W, H);
        glBindFramebuffer(GL_FRAMEBUFFER, s_grassMaskFbo);
        glFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, s_grassMaskTex, 0);
        glFramebufferRenderbuffer(GL_FRAMEBUFFER, GL_DEPTH_ATTACHMENT, GL_RENDERBUFFER, s_grassMaskDepth);
        GLenum st = glCheckFramebufferStatus(GL_FRAMEBUFFER);
        if (st != GL_FRAMEBUFFER_COMPLETE) logmsg("ambient occlusion: the grass map is not complete (0x%x)", st);
        logmsg("ambient occlusion: the grass map made (%dx%d)", W, H);
    }
    glBindFramebuffer(GL_FRAMEBUFFER, s_grassMaskFbo);
    glViewport(0, 0, W, H);  // as the EFB's draws (the GX viewport is in the shader)
    glDisable(GL_SCISSOR_TEST);
    glDisable(GL_BLEND);
    glDisable(GL_CULL_FACE);
    glDisable(GL_COLOR_LOGIC_OP);
    glColorMask(GL_TRUE, GL_TRUE, GL_TRUE, GL_TRUE);
    glDepthMask(GL_TRUE);
    glClearColor(0.0f, 0.0f, 0.0f, 0.0f);
    glClearDepth(1.0);
    glClear(GL_COLOR_BUFFER_BIT | GL_DEPTH_BUFFER_BIT);
    glEnable(GL_DEPTH_TEST);
    glDepthFunc(GL_LESS);
    glUseProgram(s_grassSp->prog);
    glBindVertexArray(s_grassVao);
    const float tile[4] = {0.0f, 1.0f, 1.0f, kGrassMaskReach};
    if (s_grassU.tile >= 0) glUniform4fv(s_grassU.tile, 1, tile);
    for (size_t i = 0; i < s_grassDrawn.size(); i++) {
        glBindBuffer(GL_ARRAY_BUFFER, s_grassDrawn[i].first);
        glVertexAttribPointer(0, 4, GL_FLOAT, GL_FALSE, 32, reinterpret_cast<const void*>(0));
        glVertexAttribPointer(1, 4, GL_FLOAT, GL_FALSE, 32, reinterpret_cast<const void*>(16));
        glDrawArraysInstanced(GL_TRIANGLES, 0, 6, s_grassDrawn[i].second);
    }
    s_stats.draws += uint32_t(s_grassDrawn.size());
    glBindFramebuffer(GL_FRAMEBUFFER, s_efbFbo);
    s_grassMaskFrame = GXPC_FrameCount();
    glcInvalidate();
}

void aoApply() {
    if (!s_ready || (s_aoMode <= 0 && s_aoView <= 0)) return;
    // the main view's projection and depth range (the XF's, still the main camera's)
    if (g.xfReg[XFR_PROJ + 6] & 1) return;  // orthographic: not a 3D view
    const float fy = xff(XFR_PROJ + 2), A = xff(XFR_PROJ + 4), B = xff(XFR_PROJ + 5);
    const float vz0 = xff(XFR_VIEWPORT + 2), vz1 = xff(XFR_VIEWPORT + 5);
    if (fy == 0.0f || vz0 == 0.0f) return;
    const int W = scaled(s_efbW), H = scaled(EFB_H);
    if (!s_aoTraceProg) {
        s_aoTraceProg = compileProgram(kPostVs, kAoTraceFs);
        s_aoApplyProg = compileProgram(kPostVs, kAoApplyFs);
        glUseProgram(s_aoTraceProg);
        glUniform1i(glGetUniformLocation(s_aoTraceProg, "u_flip"), 0);
        glUniform1i(glGetUniformLocation(s_aoTraceProg, "u_depth"), kAoDepthUnit);
        s_aoTLin = glGetUniformLocation(s_aoTraceProg, "u_lin");
        s_aoTF   = glGetUniformLocation(s_aoTraceProg, "u_f");
        s_aoTAo  = glGetUniformLocation(s_aoTraceProg, "u_ao");
        s_aoTG   = glGetUniformLocation(s_aoTraceProg, "u_g");
        s_aoTPm  = glGetUniformLocation(s_aoTraceProg, "u_pm");
        s_aoTVm  = glGetUniformLocation(s_aoTraceProg, "u_vm");
        s_aoTEs  = glGetUniformLocation(s_aoTraceProg, "u_es");
        s_aoTQ   = glGetUniformLocation(s_aoTraceProg, "u_q");
        s_aoTMario = glGetUniformLocation(s_aoTraceProg, "u_mario");
        s_aoTGr    = glGetUniformLocation(s_aoTraceProg, "u_gr");
        glUniform1i(glGetUniformLocation(s_aoTraceProg, "u_gmask"), kGrassMaskUnit);
        glUniform1i(glGetUniformLocation(s_aoTraceProg, "u_gtopmap"), kAoTopUnit);
        glUniform1i(glGetUniformLocation(s_aoTraceProg, "u_gchar"), kAoCharUnit);
        s_aoTTop = glGetUniformLocation(s_aoTraceProg, "u_gtop");
        s_aoTInv = glGetUniformLocation(s_aoTraceProg, "u_inv");
        glUniform1i(glGetUniformLocation(s_aoTraceProg, "u_ground"), kGrassDepthUnit);
        glUniform1i(glGetUniformLocation(s_aoTraceProg, "u_after"), kGrassAfterUnit);
        glUseProgram(s_aoApplyProg);
        glUniform1i(glGetUniformLocation(s_aoApplyProg, "u_flip"), 0);
        glUniform1i(glGetUniformLocation(s_aoApplyProg, "u_depth"), kAoDepthUnit);
        glUniform1i(glGetUniformLocation(s_aoApplyProg, "u_occ"), kAoOccUnit);
        s_aoALin  = glGetUniformLocation(s_aoApplyProg, "u_lin");
        s_aoAHalf = glGetUniformLocation(s_aoApplyProg, "u_half");
        s_aoAG    = glGetUniformLocation(s_aoApplyProg, "u_g");
        glUniform1i(glGetUniformLocation(s_aoApplyProg, "u_ground"), kGrassDepthUnit);
        glUniform1i(glGetUniformLocation(s_aoApplyProg, "u_after"), kGrassAfterUnit);
        s_aoViewProg = compileProgram(kPostVs, kAoViewFs);
        glUseProgram(s_aoViewProg);
        glUniform1i(glGetUniformLocation(s_aoViewProg, "u_flip"), 0);
        glUniform1i(glGetUniformLocation(s_aoViewProg, "u_depth"), kAoDepthUnit);
        glUniform1i(glGetUniformLocation(s_aoViewProg, "u_ground"), kGrassDepthUnit);
        glUniform1i(glGetUniformLocation(s_aoViewProg, "u_after"), kGrassAfterUnit);
        s_aoVLin  = glGetUniformLocation(s_aoViewProg, "u_lin");
        s_aoVF    = glGetUniformLocation(s_aoViewProg, "u_f");
        s_aoVView = glGetUniformLocation(s_aoViewProg, "u_view");
        s_aoVG    = glGetUniformLocation(s_aoViewProg, "u_g");
        s_aoVPm   = glGetUniformLocation(s_aoViewProg, "u_pm");
        s_aoVVm   = glGetUniformLocation(s_aoViewProg, "u_vm");
        s_aoVEs   = glGetUniformLocation(s_aoViewProg, "u_es");
        glGenVertexArrays(1, &s_aoVao);
        g_glc.prog = ~0u;
    }
    const int div = kAoDivs[s_aoQuality];
    const int aw = (W + div - 1) / div, ah = (H + div - 1) / div;
    if (W != s_aoW || H != s_aoH || div != s_aoDiv) {
        if (s_aoDepthFbo) {
            glDeleteFramebuffers(1, &s_aoDepthFbo);
            glDeleteFramebuffers(1, &s_aoFbo);
            glDeleteTextures(1, &s_aoDepthTex);
            glDeleteTextures(1, &s_aoTex);
        }
        s_aoW = W, s_aoH = H, s_aoDiv = div;
        s_aoTracedFrame = ~0u;
        glGenTextures(1, &s_aoDepthTex);
        glGenTextures(1, &s_aoTex);
        glGenFramebuffers(1, &s_aoDepthFbo);
        glGenFramebuffers(1, &s_aoFbo);
        glActiveTexture(GL_TEXTURE0 + kAoDepthUnit);
        glBindTexture(GL_TEXTURE_2D, s_aoDepthTex);
        glTexImage2D(GL_TEXTURE_2D, 0, GL_DEPTH_COMPONENT24, W, H, 0, GL_DEPTH_COMPONENT, GL_UNSIGNED_INT, nullptr);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_NEAREST);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_COMPARE_MODE, GL_NONE);
        glActiveTexture(GL_TEXTURE0 + kAoOccUnit);
        glBindTexture(GL_TEXTURE_2D, s_aoTex);
        // 16-bit: a faint shade fading over a wide floor in 256 steps showed each step as a band
        glTexImage2D(GL_TEXTURE_2D, 0, GL_R16F, aw, ah, 0, GL_RED, GL_HALF_FLOAT, nullptr);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_NEAREST);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
        glBindFramebuffer(GL_FRAMEBUFFER, s_aoDepthFbo);
        glFramebufferTexture2D(GL_FRAMEBUFFER, GL_DEPTH_ATTACHMENT, GL_TEXTURE_2D, s_aoDepthTex, 0);
        glDrawBuffer(GL_NONE);
        glReadBuffer(GL_NONE);
        GLenum st1 = glCheckFramebufferStatus(GL_FRAMEBUFFER);
        glBindFramebuffer(GL_FRAMEBUFFER, s_aoFbo);
        glFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, s_aoTex, 0);
        GLenum st2 = glCheckFramebufferStatus(GL_FRAMEBUFFER);
        if (st1 != GL_FRAMEBUFFER_COMPLETE || st2 != GL_FRAMEBUFFER_COMPLETE)
            logmsg("ambient occlusion: its buffers are not complete (0x%x, 0x%x)", st1, st2);
        logmsg("ambient occlusion: buffers made (%dx%d, worked at %dx%d)", W, H, aw, ah);
    }
    // 1. the depth, resolved
    const GLuint src = efbReadFbo(0, 0, W, H, GL_DEPTH_BUFFER_BIT);
    glDisable(GL_SCISSOR_TEST);
    glBindFramebuffer(GL_READ_FRAMEBUFFER, src);
    glBindFramebuffer(GL_DRAW_FRAMEBUFFER, s_aoDepthFbo);
    glBlitFramebuffer(0, 0, W, H, 0, 0, W, H, GL_DEPTH_BUFFER_BIT, GL_NEAREST);

    // what both passes share: no tests, no blending, no clip planes, all colour
    glDisable(GL_DEPTH_TEST);
    glDisable(GL_CULL_FACE);
    glDisable(GL_COLOR_LOGIC_OP);
    glDisable(GL_CLIP_DISTANCE0);
    glDisable(GL_CLIP_DISTANCE0 + 1);
    glDisable(GL_CLIP_DISTANCE0 + 2);
    glDepthMask(GL_FALSE);
    glActiveTexture(GL_TEXTURE0 + kAoDepthUnit);
    glBindTexture(GL_TEXTURE_2D, s_aoDepthTex);
    glBindSampler(kAoDepthUnit, 0);
    glActiveTexture(GL_TEXTURE0 + kAoOccUnit);
    glBindTexture(GL_TEXTURE_2D, s_aoTex);
    glBindSampler(kAoOccUnit, 0);
    // 3D Grass's depth before the blades and right after them, when both made this frame at this size
    const uint32_t frame = GXPC_FrameCount();
    const bool grass = s_grassCopyFrame == frame && s_grassAfterFrame == frame && s_grassCopyW == W &&
                       s_grassCopyH == H && s_grassAfterW == W && s_grassAfterH == H;
    glActiveTexture(GL_TEXTURE0 + kGrassDepthUnit);
    glBindTexture(GL_TEXTURE_2D, s_grassCopyDepth);
    glBindSampler(kGrassDepthUnit, 0);
    glActiveTexture(GL_TEXTURE0 + kGrassAfterUnit);
    glBindTexture(GL_TEXTURE_2D, s_grassAfterTex);
    glBindSampler(kGrassAfterUnit, 0);
    const float gu[4] = {grass ? 1.0f : 0.0f, 0.0f, 0.0f, 0.0f};
    glBindVertexArray(s_aoVao);
    // view z from the depth: d * 16777215 = vz1 - vz0 * A - vz0 * B / z (gx_shader.cpp's mapping)
    const float lin[4] = {-vz0 * B, 16777215.0f, vz0 * A - vz1, 0.0f};
    const float hw = float(aw), hh = float(ah);

    const float f[4] = {0.0f, 0.0f, 1.0f / float(W), 1.0f / float(H)};
    // the picture's own mapping from the view (the projection, the viewport, widescreen's), as the
    // shaders that drew it place points (gx_shader.cpp)
    s_xmap = drawXMap();
    float vpm[8];
    drawViewport(vpm);
    const float pm[4] = {xff(XFR_PROJ), xff(XFR_PROJ + 1), xff(XFR_PROJ + 2), xff(XFR_PROJ + 3)};
    const float vm[4] = {vpm[0], vpm[1], vpm[4] - 342.0f, vpm[5] - 342.0f};
    const float es[2] = {float(s_efbW), float(EFB_H)};
    // Depth Buffer View: the depth or the faces over the whole picture (no shade), or white for
    // the shade alone, multiplied on below
    if (s_aoView > 0) {
        glBindFramebuffer(GL_FRAMEBUFFER, s_efbFbo);
        glViewport(0, 0, W, H);
        glDisable(GL_BLEND);
        glColorMask(GL_TRUE, GL_TRUE, GL_TRUE, GL_FALSE);
        glUseProgram(s_aoViewProg);
        const float view[4] = {float(s_aoView), 20000.0f, 0.0f, 0.0f};
        glUniform4fv(s_aoVLin, 1, lin);
        glUniform4fv(s_aoVF, 1, f);
        glUniform4fv(s_aoVPm, 1, pm);
        glUniform4fv(s_aoVVm, 1, vm);
        glUniform2fv(s_aoVEs, 1, es);
        glUniform4fv(s_aoVView, 1, view);
        glUniform4fv(s_aoVG, 1, gu);
        glDrawArrays(GL_TRIANGLE_STRIP, 0, 4);
        s_drawGen++;
        if (s_aoView != 4 || s_aoMode <= 0) {
            glcInvalidate();
            return;
        }
    }
    // 2. the occlusion, at half size (or a third, a quarter: Ambient Occlusion Quality); every
    // other frame only, with Ambient Occlusion Update Rate so (the frame between keeps the last one's)
    const bool reuse = s_aoHalfRate && s_aoTracedFrame + 1 == frame;
    if (!reuse) {
    s_aoTracedFrame = frame;
    glBindFramebuffer(GL_FRAMEBUFFER, s_aoFbo);
    glViewport(0, 0, int(hw), int(hh));
    glDisable(GL_BLEND);
    glColorMask(GL_TRUE, GL_TRUE, GL_TRUE, GL_TRUE);
    glUseProgram(s_aoTraceProg);
    const float fine  = (s_aoMode & 1) ? s_aoStrength : 0.0f;
    const float large = (s_aoMode & 2) ? s_aoStrength * 0.8f : 0.0f;
    const float ao[4] = {fine, large, s_aoDistance * 0.6f, s_aoDistance};
    glUniform4fv(s_aoTLin, 1, lin);
    glUniform4fv(s_aoTF, 1, f);
    glUniform4fv(s_aoTPm, 1, pm);
    glUniform4fv(s_aoTVm, 1, vm);
    glUniform2fv(s_aoTEs, 1, es);
    glUniform4fv(s_aoTAo, 1, ao);
    const float q[4] = {float(kAoSamples[s_aoQuality]), 0.0f, 0.0f, 0.0f};
    glUniform4fv(s_aoTQ, 1, q);
    glUniform4fv(s_aoTMario, 2, s_aoMario);
    // AO Near Grass: the grass's ground map, when made this frame at this size
    const bool gmask = s_aoGrassOn == 1 && grass && s_grassMaskFrame == frame && s_grassMaskW == W && s_grassMaskH == H;
    glActiveTexture(GL_TEXTURE0 + kGrassMaskUnit);
    glBindTexture(GL_TEXTURE_2D, gmask ? s_grassMaskTex : 0);
    glBindSampler(kGrassMaskUnit, 0);
    // All But Characters: the map from above (this frame's), and the characters' depth (this
    // frame's, or none: then nothing is told apart as a character)
    const bool gtop  = s_aoGrassOn == 2 && s_grassTopFrame == frame;
    const bool gchar = gtop && s_charFrame == frame && s_charW == W && s_charH == H;
    glActiveTexture(GL_TEXTURE0 + kAoTopUnit);
    glBindTexture(GL_TEXTURE_2D, gtop ? s_grassTopTex : 0);
    glBindSampler(kAoTopUnit, 0);
    glActiveTexture(GL_TEXTURE0 + kAoCharUnit);
    glBindTexture(GL_TEXTURE_2D, gchar ? s_charDepth : s_aoNoChar());
    glBindSampler(kAoCharUnit, 0);
    glUniform4fv(s_aoTTop, 1, s_grassTop);
    glUniform4fv(s_aoTInv, 3, s_aoInv);
    const float gr[4] = {gtop ? 2.0f : gmask ? 1.0f : 0.0f, 18.0f, 0.0f, 0.0f};
    glUniform4fv(s_aoTGr, 1, gr);
    glUniform4fv(s_aoTG, 1, gu);
    glDrawArrays(GL_TRIANGLE_STRIP, 0, 4);
    }

    // 3. averaged and multiplied onto the scene (its alpha kept)
    glBindFramebuffer(GL_FRAMEBUFFER, s_efbFbo);
    glViewport(0, 0, W, H);
    glEnable(GL_BLEND);
    glBlendEquationSeparate(GL_FUNC_ADD, GL_FUNC_ADD);
    glBlendFuncSeparate(GL_ZERO, GL_SRC_COLOR, GL_ZERO, GL_ONE);
    glColorMask(GL_TRUE, GL_TRUE, GL_TRUE, GL_FALSE);
    glUseProgram(s_aoApplyProg);
    const float half[4] = {1.0f / hw, 1.0f / hh, 1.0f / float(W), 1.0f / float(H)};
    glUniform4fv(s_aoALin, 1, lin);
    glUniform4fv(s_aoAG, 1, gu);
    glUniform4fv(s_aoAHalf, 1, half);
    glDrawArrays(GL_TRIANGLE_STRIP, 0, 4);
    s_drawGen++;

    // the cache knows none of this: everything is set again by the next draw
    glcInvalidate();
    static bool s_told;
    if (!s_told) {
        s_told = true;
        logmsg("ambient occlusion: on the scene as the 3D view ends (%s)",
               s_aoMode == 1 ? "fine" : s_aoMode == 2 ? "large" : "fine and large");
    }
}

// ------------------------------------------------------------------ Fire Lights
// Point lights (ext/core/game/port_lights.cpp: the fires burning near Mario): set in the world
// each tick (GXPC_SetLights: 8 floats a light: x, y, z, radius, r, g, b, strength), taken into a
// view as its camera sets its projection (GXPC_LightsView: the main camera's, a mirror's), and lit
// in the fragment shader while that view is drawn.
extern "C" void GXPC_SetLights(const float* lights, int count) {
    count = count < 0 ? 0 : count > 8 ? 8 : count;
    g.plightCount = count;
    if (count) memcpy(g.plightWorld, lights, size_t(count) * 8 * sizeof(float));
}

// ------------------------------------------------------------------ Moving Vegetation
// Plants that sway (ext/core/game/port_vegetation.cpp): the display lists of the models' leafy
// materials, registered as each model loads (each checked by its size and first bytes, so that a
// list freed with its stage and another put in its place is not taken for it); the wind and what
// pushes them aside, set each tick in the world and taken into each view as its camera sets its
// projection (with the Fire Lights, GXPC_LightsView). The vertex shader moves them (gx_shader.cpp).
#include <unordered_map>
struct SwayList {
    uint32_t size, check;
    float minY, maxY;
};
static std::unordered_map<const void*, SwayList> s_swayLists;
static uint32_t swayCheck(const uint8_t* p, uint32_t size) {
    uint32_t h = 2166136261u;
    for (uint32_t i = 0; i < size && i < 64; i++) h = (h ^ p[i]) * 16777619u;
    return h;
}
extern "C" void GXPC_SwayRegister(const void* list, unsigned size, float minY, float maxY) {
    if (!list || !size) return;
    SwayList& l = s_swayLists[list];
    l.size  = size;
    l.check = swayCheck(static_cast<const uint8_t*>(list), size);
    l.minY  = minY;
    l.maxY  = maxY;
}
// Round Shadows Under Characters: the characters' and enemies' display lists (their round shadow
// is theirs then: no sun shadow), checked as the plants' are
static std::unordered_map<const void*, SwayList> s_charLists;
extern "C" void GXPC_ShadowCharacter(const void* list, unsigned size) {
    if (!list || !size) return;
    SwayList& l = s_charLists[list];
    l.size  = size;
    l.check = swayCheck(static_cast<const uint8_t*>(list), size);
}
extern "C" void GXPC_ShadowRound(int on) {
    if (g.shadowRound == (on != 0)) return;
    flushBatch();
    g.shadowRound = on != 0;
}
// 3D Ladders (ext/core/game/port_ladders.cpp): the ladders' and fences' cards, each with the way to
// the wall behind it (model space), drawn again behind themselves while on (gx_fifo.cpp)
struct LadderList {
    uint32_t size, check;
    float back[3];
};
static std::unordered_map<const void*, LadderList> s_ladderLists;
extern "C" void GXPC_LadderRegister(const void* list, unsigned size, float nx, float ny, float nz) {
    if (!list || !size) return;
    LadderList& l = s_ladderLists[list];
    l.size    = size;
    l.check   = swayCheck(static_cast<const uint8_t*>(list), size);
    l.back[0] = nx;
    l.back[1] = ny;
    l.back[2] = nz;
}
// 3D Ladders by texture: a draw whose first texture is a known ladder's (as the texture pack names
// it; found with the grab log) is drawn again behind itself, as a registered card is. Each texture
// is named once (by its address, size and format) and remembered for the stage.
static const char* const kLadderTextures[] = {
    "tex1_512x512_00b6be1aafdb87d0_14",  // Erto Rock's blue ladders (six cards, solid with see-through holes)
    nullptr,
};
struct LadderTexKey {
    const void* ptr;
    uint32_t img0;
    bool operator==(const LadderTexKey& o) const { return ptr == o.ptr && img0 == o.img0; }
};
struct LadderTexHash {
    size_t operator()(const LadderTexKey& k) const { return std::hash<const void*>()(k.ptr) ^ k.img0; }
};
static std::unordered_map<LadderTexKey, bool, LadderTexHash> s_ladderTex;
static bool ladderTexture() {
    const uint8_t* ptr = g.texImage[0];
    if (!ptr || !kLadderTextures[0]) return false;
    const uint32_t img0 = g.bp[bpTexReg(BP_TX_IMAGE0, 0)];
    const LadderTexKey key{ptr, img0};
    auto it = s_ladderTex.find(key);
    if (it != s_ladderTex.end()) return it->second;
    int cw, ch;
    bool is = false;
    if (!efbCopyLookup(ptr, &cw, &ch)) {
        const uint32_t w = (img0 & 0x3FF) + 1, h = ((img0 >> 10) & 0x3FF) + 1, fmt = (img0 >> 20) & 15;
        const uint32_t mode0 = g.bp[bpTexReg(BP_TX_MODE0, 0)];
        const std::string name = hiresName(ptr, fmt, w, h, ((mode0 >> 5) & 3) != 0, nullptr, 0, false);
        for (const char* const* t = kLadderTextures; *t; t++)
            if (name == *t) is = true;
        if (is) logmsg("ladders: %s is a ladder's texture (3D Ladders)", name.c_str());
    }
    s_ladderTex[key] = is;
    return is;
}
// A ladder's draw again behind itself (3D Ladders by texture): ten layers, each a little further
// back and darker (depthOnly 5; the vertex shader moves each corner along its own normal, away from
// the camera, or along the first triangle's when the draw has none).
template <typename Ranges>
static void ladderLayers(const Ranges& ranges, GLenum mode, const ShaderProgram* sp, float texW[8], float texH[8]) {
    // the first triangle's normal, model space (for draws without normals)
    float nrm[3] = {0.0f, 0.0f, 1.0f};
    const uint8_t* v[3] = {nullptr, nullptr, nullptr};
    for (uint32_t i = 0; i < 3; i++) {
        if (i < s_bcount) v[i] = s_bdata.data + size_t(i) * s_bstride;
        else
            for (const BatchSeg& sg : s_segs)
                if (sg.arena && sg.nverts > i) {
                    v[i] = sg.verts + size_t(i) * s_bstride;
                    break;
                }
    }
    if (v[0] && v[1] && v[2]) {
        float a[3], b[3], c[3];
        memcpy(a, v[0], 12);
        memcpy(b, v[1], 12);
        memcpy(c, v[2], 12);
        const float e1[3] = {b[0] - a[0], b[1] - a[1], b[2] - a[2]}, e2[3] = {c[0] - a[0], c[1] - a[1], c[2] - a[2]};
        const float n[3] = {e1[1] * e2[2] - e1[2] * e2[1], e1[2] * e2[0] - e1[0] * e2[2], e1[0] * e2[1] - e1[1] * e2[0]};
        const float l = std::sqrt(n[0] * n[0] + n[1] * n[1] + n[2] * n[2]);
        if (l > 1e-6f) nrm[0] = n[0] / l, nrm[1] = n[1] / l, nrm[2] = n[2] / l;
    }
    static const int kLayers = 10;
    static const float kDepth = 9.0f;  // units
    g.shellOn = true;
    for (int i = 1; i <= kLayers; i++) {
        const float t = float(i) / float(kLayers);
        g.shell[0] = nrm[0];
        g.shell[1] = nrm[1];
        g.shell[2] = nrm[2];
        g.shell[3] = kDepth * t;
        g.shell[4] = 1.0f - 0.35f * t;
        const ShaderProgram* lsp = shaderForCurrentState(0, false);
        glcUseProgram(lsp->prog);
        uploadUniforms(lsp, texW, texH);
        for (const auto& r : ranges) {
            glcBindVertexArray(r.vao);
            glDrawElementsBaseVertex(mode, r.count, GL_UNSIGNED_INT, reinterpret_cast<const void*>(r.iOff), r.base);
        }
    }
    g.shellOn = false;
    glcUseProgram(sp->prog);
}
extern "C" void GXPC_LadderClear(void) {
    s_ladderLists.clear();
    s_ladderTex.clear();  // a new stage: its textures at other addresses
}
extern "C" void GXPC_Ladders3D(int on) { g.ladders3D = on != 0; }
bool ladderLookup(const void* list, uint32_t size, float back[3]) {
    if (s_ladderLists.empty()) return false;
    auto it = s_ladderLists.find(list);
    if (it == s_ladderLists.end()) return false;
    if (it->second.size != size || it->second.check != swayCheck(static_cast<const uint8_t*>(list), size)) {
        s_ladderLists.erase(it);
        return false;
    }
    memcpy(back, it->second.back, sizeof it->second.back);
    return true;
}
bool characterLookup(const void* list, uint32_t size) {
    if (s_charLists.empty()) return false;
    auto it = s_charLists.find(list);
    if (it == s_charLists.end()) return false;
    if (it->second.size != size || it->second.check != swayCheck(static_cast<const uint8_t*>(list), size)) {
        s_charLists.erase(it);
        return false;
    }
    return true;
}
bool swayLookup(const void* list, uint32_t size, float* minY, float* maxY) {
    if (s_swayLists.empty()) return false;
    auto it = s_swayLists.find(list);
    if (it == s_swayLists.end()) return false;
    if (it->second.size != size || it->second.check != swayCheck(static_cast<const uint8_t*>(list), size)) {
        s_swayLists.erase(it);  // another list where a freed one was
        return false;
    }
    *minY = it->second.minY;
    *maxY = it->second.maxY;
    return true;
}
// world: wind x y z (a unit direction), time in seconds; amount, flutter, push strength; then
// `count` pushers (x y z, radius), at most six. amount 0: off.
extern "C" void GXPC_SwayFrame(const float* world, const float* pushers, int count) {
    count = count < 0 ? 0 : count > 6 ? 6 : count;
    g.swayOn = world && world[4] > 0.0f;
    if (!g.swayOn) {
        g.swayArmed = g.swayActive = false;
        return;
    }
    memcpy(g.swayWorld, world, 8 * sizeof(float));
    g.swayWorld[7] = float(count);
    if (count) memcpy(g.swayWorld + 8, pushers, size_t(count) * 4 * sizeof(float));
}
// u_sway: [0] up (view), on; [1] wind (view), time; [2] the plant's lowest and highest y, amount,
// flutter; [3..8] pushers (view, radius); [9] unused; [10] count, push strength
static void swayView(const float view[3][4]) {
    if (!view || !g.swayOn) {
        g.swayArmed = g.swayActive = false;
        return;
    }
    float* u = g.sway;
    memset(u, 0, sizeof g.sway);
    for (int r = 0; r < 3; r++) {
        u[r]     = view[r][1];  // up: the world's y
        u[4 + r] = view[r][0] * g.swayWorld[0] + view[r][1] * g.swayWorld[1] + view[r][2] * g.swayWorld[2];
    }
    u[7]  = g.swayWorld[3];
    u[10] = g.swayWorld[4];
    u[11] = g.swayWorld[5];
    const int n = int(g.swayWorld[7]);
    for (int i = 0; i < n; i++) {
        const float* w = g.swayWorld + 8 + i * 4;
        for (int r = 0; r < 3; r++)
            u[12 + i * 4 + r] = view[r][0] * w[0] + view[r][1] * w[1] + view[r][2] * w[2] + view[r][3];
        u[12 + i * 4 + 3] = w[3];
    }
    u[40] = float(n);
    u[41] = g.swayWorld[6];
    memcpy(g.swayProj, g.projection, sizeof g.swayProj);
    g.swayArmed = g.swayActive = true;
}

static void roomShadowFrame(const float view[3][4], const float* world, int count);
extern "C" void GXPC_LightsView(const float view[3][4]) {
    flushBatch();
    swayView(view);  // Moving Vegetation's wind, seen from the same camera
    // the game's lights (Global Illumination's), then the rooms' nearest (Interior Lights)
    float world[64];
    if (g.plightCount) memcpy(world, g.plightWorld, size_t(g.plightCount) * 8 * sizeof(float));
    // the rooms' get kRoomSlots at least (the game's farthest left out: they come nearest first)
    int game = g.plightCount;
    if (s_roomMode && s_roomViewOk && !s_roomLights.empty() && game > 8 - kRoomSlots) game = 8 - kRoomSlots;
    const int count = roomAdd(world, game);
    g.plightShown = count;
    roomCasters(world, count, game);      // which two cast shadows
    roomShadowFrame(view, world, count);  // Interior Lights' and Fire Shadows' shadows
    if (!view || !count) {
        g.plightArmed = g.plightActive = false;
        return;
    }
    for (int i = 0; i < count; i++) {
        const float* w = world + i * 8;
        for (int r = 0; r < 3; r++)
            g.plight[i * 8 + r] = view[r][0] * w[0] + view[r][1] * w[1] + view[r][2] * w[2] + view[r][3];
        g.plight[i * 8 + 3] = w[3];
        memcpy(g.plight + i * 8 + 4, w + 4, 4 * sizeof(float));
    }
    memcpy(g.plightProj, g.projection, sizeof g.plightProj);
    g.plightArmed = g.plightActive = true;
}

// ------------------------------------------------------------------ Shadows
// The sun's shadows (GXPC_ShadowFrame, from the game's main camera as it sets its projection). Depth
// maps seen from the sun, two boxes round Mario (cascades): a near one, sharp, and a far one as
// wide as Shadow Distance asks (GXPC_ShadowFrame's `reach`), for the distance; side by side in one
// texture. What the main camera draws (writing depth, not a glow) is drawn into both a second
// time, from the sun (flushBatch, shadowCast), and the main camera's view reads them: a surface toward the sun that a map has
// something in front of is darker (gx_shader.cpp), from the near map where it reaches, else the
// far one. Two textures, one drawn each frame while the other, last frame's, is read: the view's
// pixels need the whole map before any of them is drawn.
// Each cascade's, square (the texture is two wide): Shadow Size, 4096 (High, as it was), 2048 or 1024
// (GXPC_ShadowMapSize); smaller is quicker to draw and takes less video memory, but blurrier
static int s_shadowSize = 4096;
static int s_shadowWant = 4096;
extern "C" void GXPC_ShadowMapSize(int px) { s_shadowWant = px >= 4096 ? 4096 : px >= 2048 ? 2048 : 1024; }
static GLuint s_shadowTex[2], s_shadowFbo[2];
static int s_shadowWrite = 0;
static bool s_shadowFilled[2];
static uint32_t s_shadowFrame = ~0u;
static float s_shadowLightVP[2][2][16];  // [texture][cascade]: world to the cascade's clip space, rows
static float s_shadowWriteRows[2][12];   // this frame's, view space to each cascade (3 rows)
// Far Shadows Update Rate, Every Other Frame: the far cascade is drawn one frame and kept the next
// (copied over from last frame's map, with the box it was drawn for), the near one every frame.
// Far Shadows From, The Level Only (g.shadowFarLevel): Mario's, the characters' and the water's
// draws go into the near cascade only.
static bool s_shadowFarHalf;      // the setting
static bool s_shadowFarKept;      // this frame's far cascade is last frame's: nothing is drawn into it
static bool s_shadowFarDrawn[2];  // [texture]: its far cascade was drawn (not a copy)
extern "C" void GXPC_ShadowFar(int halfRate, int levelOnly) {
    s_shadowFarHalf = halfRate != 0;
    if (g.shadowFarLevel == (levelOnly != 0)) return;
    flushBatch();
    g.shadowFarLevel = levelOnly != 0;
}

static void shadowMake() {
    if (s_shadowFbo[0] && s_shadowSize == s_shadowWant) return;
    s_shadowSize = s_shadowWant;
    if (!s_shadowFbo[0]) {
        glGenTextures(2, s_shadowTex);
        glGenFramebuffers(2, s_shadowFbo);
    }
    s_shadowFilled[0] = s_shadowFilled[1] = false;  // made again: nothing drawn in them yet
    s_shadowFarDrawn[0] = s_shadowFarDrawn[1] = false;
    glActiveTexture(GL_TEXTURE0 + kShadowUnit);
    for (int i = 0; i < 2; i++) {
        glBindTexture(GL_TEXTURE_2D, s_shadowTex[i]);
        glTexImage2D(GL_TEXTURE_2D, 0, GL_DEPTH_COMPONENT24, 2 * s_shadowSize, s_shadowSize, 0, GL_DEPTH_COMPONENT,
                     GL_UNSIGNED_INT, nullptr);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_LINEAR);  // each tap compares 4 texels
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_COMPARE_MODE, GL_COMPARE_REF_TO_TEXTURE);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_COMPARE_FUNC, GL_LEQUAL);
        glBindFramebuffer(GL_FRAMEBUFFER, s_shadowFbo[i]);
        glFramebufferTexture2D(GL_FRAMEBUFFER, GL_DEPTH_ATTACHMENT, GL_TEXTURE_2D, s_shadowTex[i], 0);
        glDrawBuffer(GL_NONE);
        glReadBuffer(GL_NONE);
        GLenum st = glCheckFramebufferStatus(GL_FRAMEBUFFER);
        if (st != GL_FRAMEBUFFER_COMPLETE) logmsg("shadows: the shadow map's framebuffer is not complete (0x%x)", st);
    }
    glBindFramebuffer(GL_FRAMEBUFFER, s_efbFbo);
    g_glc.fbo = s_efbFbo;
    g_glc.activeUnit = -1;  // unit kShadowUnit is active: the cache sets its own again
    logmsg("shadows: two %dx%d shadow maps made, two cascades each", s_shadowSize, s_shadowSize);
}

// out = a * b, 4x4 rows
static void mul44(const float* a, const float* b, float* out) {
    for (int r = 0; r < 4; r++)
        for (int c = 0; c < 4; c++)
            out[r * 4 + c] = a[r * 4] * b[c] + a[r * 4 + 1] * b[4 + c] + a[r * 4 + 2] * b[8 + c] + a[r * 4 + 3] * b[12 + c];
}

// World to a cascade's clip space: an orthographic box `half` either side of focus across the
// sun's light, from `above` units toward the sun to `depth` beyond. Its middle on whole texels, so
// that the map does not shimmer as Mario moves.
static void shadowLightVP(const float* sun, const float* focus, float half, float above, float depth, float* out) {
    float z[3] = {sun[0], sun[1], sun[2]};  // the light's view looks down -z: z is toward the sun
    float up[3] = {0.0f, 1.0f, 0.0f};
    if (fabsf(z[1]) > 0.99f) up[1] = 0.0f, up[2] = 1.0f;
    float x[3] = {up[1] * z[2] - up[2] * z[1], up[2] * z[0] - up[0] * z[2], up[0] * z[1] - up[1] * z[0]};
    float xl = sqrtf(x[0] * x[0] + x[1] * x[1] + x[2] * x[2]);
    for (int i = 0; i < 3; i++) x[i] /= xl;
    float y[3] = {z[1] * x[2] - z[2] * x[1], z[2] * x[0] - z[0] * x[2], z[0] * x[1] - z[1] * x[0]};
    const float texel = 2.0f * half / float(s_shadowSize);
    float cx = x[0] * focus[0] + x[1] * focus[1] + x[2] * focus[2];
    float cy = y[0] * focus[0] + y[1] * focus[1] + y[2] * focus[2];
    cx = floorf(cx / texel) * texel;
    cy = floorf(cy / texel) * texel;
    const float eyeZ = z[0] * focus[0] + z[1] * focus[1] + z[2] * focus[2] + above;  // dot(z, eye)
    const float m[16] = {
        x[0] / half, x[1] / half, x[2] / half, -cx / half,
        y[0] / half, y[1] / half, y[2] / half, -cy / half,
        -z[0] * 2.0f / depth, -z[1] * 2.0f / depth, -z[2] * 2.0f / depth, eyeZ * 2.0f / depth - 1.0f,
        0.0f, 0.0f, 0.0f, 1.0f,
    };
    memcpy(out, m, sizeof m);
}

// Why the batch casts no shadow (nullptr: it casts): it must write depth and colour and not be a
// glow (added onto what is behind it). Blended draws that write depth cast: Mario is drawn blended
// (source alpha), solid all the same; see-through glass and water write no depth.
static const char* shadowNoCast() {
    // Round Shadows Under Characters: theirs is the round one
    if (g.shadowRound && g.shadowTag) return "Mario's round shadow is his (Round Shadows Under Characters)";
    if (g.shadowRound && g.shadowNoCast) return "a character's round shadow is theirs";
    const uint32_t z = g.bp[BP_ZMODE], cm = g.bp[BP_CMODE0];
    if (!(z & 1)) return "no depth test";
    if (!((z >> 4) & 1)) return "no depth write";
    if (!((cm >> 3) & 1)) return "no colour write";
    if ((cm & 1) && (((cm >> 11) & 1) || ((cm >> 5) & 7) == 1)) return "a glow (added or subtracted)";
    return nullptr;
}

// Shapes drawn only into the sun's shadow map, nothing in the view (GXPC_ShadowCastOnly): water in
// the air (FLUDD's drops, its spray weapons' shots), as discs facing the sun, drawn by the game as
// the frame's shadows begin (port_shadows.cpp)
extern "C" void GXPC_ShadowCastOnly(int on) {
    if (g.shadowCastOnly == (on != 0)) return;
    flushBatch();
    g.shadowCastOnly = on != 0;
}

// Mario's own draw, for the log (GXPC_ShadowTag, from port_wet_mario_draw): whether its batches
// cast, and why not.
extern "C" void GXPC_ShadowTag(int on) {
    if (g.shadowTag == (on != 0)) return;
    flushBatch();
    g.shadowTag = on != 0;
}

// Soft Shadow Edges: how wide a shadow's soft edge is, in units (0: as sharp as the maps allow)
static float s_shadowSoft;
extern "C" void GXPC_ShadowSoftness(float units) { s_shadowSoft = units > 0.0f ? units : 0.0f; }

extern "C" void GXPC_ShadowFrame(const float view[3][4], const float sun[3], const float focus[3], float strength,
                                 float half, float reach) {
    flushBatch();
    shadowReplay();  // Draw Shadows Together: the last view's casts, before the maps and rows change
    if (strength <= 0.0f || !view || !sun || !focus) {
        g.shadow[36] = 0.0f;
        g.shadowArmed = g.shadowMain = false;
        return;
    }
    shadowMake();
    const uint32_t frame = GXPC_FrameCount();
    memcpy(s_roomFocus, focus, sizeof s_roomFocus);  // Interior Lights: picked near Mario
    s_roomFocusFrame = frame;
    if (frame != s_shadowFrame) {  // a new frame: last frame's maps are read, the others drawn
        s_shadowFrame = frame;
        s_shadowWrite ^= 1;
        shadowLightVP(sun, focus, half, 4000.0f, 8000.0f, s_shadowLightVP[s_shadowWrite][0]);
        shadowLightVP(sun, focus, reach, 8000.0f, 8000.0f + reach * 1.25f, s_shadowLightVP[s_shadowWrite][1]);
        glBindFramebuffer(GL_FRAMEBUFFER, s_shadowFbo[s_shadowWrite]);
        g_glc.fbo = s_shadowFbo[s_shadowWrite];
        glcCap(GL_SCISSOR_TEST, g_glc.scissor, false);
        if (g_glc.depthMask != GL_TRUE) {
            g_glc.depthMask = GL_TRUE;
            glDepthMask(GL_TRUE);
        }
        glClearDepth(1.0);
        glClear(GL_DEPTH_BUFFER_BIT);
        s_shadowFilled[s_shadowWrite] = false;
        const int last = s_shadowWrite ^ 1;
        s_shadowFarKept = s_shadowFarHalf && s_shadowFilled[last] && s_shadowFarDrawn[last];
        s_shadowFarDrawn[s_shadowWrite] = !s_shadowFarKept;
        if (s_shadowFarKept) {  // the far cascade (the right half) as it was drawn last frame
            memcpy(s_shadowLightVP[s_shadowWrite][1], s_shadowLightVP[last][1], sizeof s_shadowLightVP[0][0]);
            glBindFramebuffer(GL_READ_FRAMEBUFFER, s_shadowFbo[last]);
            glBlitFramebuffer(s_shadowSize, 0, 2 * s_shadowSize, s_shadowSize, s_shadowSize, 0, 2 * s_shadowSize,
                              s_shadowSize, GL_DEPTH_BUFFER_BIT, GL_NEAREST);
            s_shadowFilled[s_shadowWrite] = true;
        }
        glActiveTexture(GL_TEXTURE0 + kShadowUnit);
        glBindTexture(GL_TEXTURE_2D, s_shadowTex[s_shadowWrite ^ 1]);
        g_glc.activeUnit = -1;
        glBindFramebuffer(GL_FRAMEBUFFER, s_efbFbo);  // the EFB's again, as the copies expect
        g_glc.fbo = s_efbFbo;
    }
    // the view's inverse (view: world to view, a rotation and a move)
    const float inv[16] = {
        view[0][0], view[1][0], view[2][0], -(view[0][0] * view[0][3] + view[1][0] * view[1][3] + view[2][0] * view[2][3]),
        view[0][1], view[1][1], view[2][1], -(view[0][1] * view[0][3] + view[1][1] * view[1][3] + view[2][1] * view[2][3]),
        view[0][2], view[1][2], view[2][2], -(view[0][2] * view[0][3] + view[1][2] * view[1][3] + view[2][2] * view[2][3]),
        0.0f, 0.0f, 0.0f, 1.0f,
    };
    const int read = s_shadowWrite ^ 1;
    float m[16];
    for (int c = 0; c < 2; c++) {
        mul44(s_shadowLightVP[read][c], inv, m);
        memcpy(g.shadow + c * 12, m, 12 * sizeof(float));
        mul44(s_shadowLightVP[s_shadowWrite][c], inv, m);
        memcpy(s_shadowWriteRows[c], m, 12 * sizeof(float));
    }
    memcpy(g.shadow + 24, s_shadowWriteRows[0], 12 * sizeof(float));
    g.shadow[36] = s_shadowFilled[read] ? strength : 0.0f;
    g.shadow[37] = 1.5f * 2.0f * half / float(s_shadowSize);  // normal biases: a texel and a half
    g.shadow[38] = 1.5f * 2.0f * reach / float(s_shadowSize);
    g.shadow[39] = 1.0f / float(s_shadowSize);
    g.shadow[47] = s_shadowSoft;
    for (int r = 0; r < 3; r++) g.shadow[40 + r] = view[r][0] * sun[0] + view[r][1] * sun[1] + view[r][2] * sun[2];
    g.shadow[43] = 0.0f;
    g.shadow[44] = 0.0f;
    memcpy(g.shadowProj, g.projection, sizeof g.shadowProj);
    g.shadowArmed = true;
    g.shadowMain = true;
}

// The GL state a cast into the sun's shadow map is drawn with
static void shadowCastState() {
    GlCache& c = g_glc;
    const GLuint fbo = s_shadowFbo[s_shadowWrite];
    if (c.fbo != fbo) {
        c.fbo = fbo;
        glBindFramebuffer(GL_FRAMEBUFFER, fbo);
    }
    if (c.vp[0] != 0 || c.vp[1] != 0 || c.vp[2] != 2 * s_shadowSize || c.vp[3] != s_shadowSize) {
        c.vp[0] = c.vp[1] = 0;
        c.vp[2] = 2 * s_shadowSize;
        c.vp[3] = s_shadowSize;
        glViewport(0, 0, 2 * s_shadowSize, s_shadowSize);
    }
    glcCap(GL_SCISSOR_TEST, c.scissor, false);
    glcCap(GL_CULL_FACE, c.cull, false);
    glcCap(GL_BLEND, c.blend, false);
    glcCap(GL_COLOR_LOGIC_OP, c.logic, false);
    glcCap(GL_DEPTH_TEST, c.depth, true);
    glcCap(GL_CLIP_DISTANCE0, c.clip0, true);  // each cascade kept to its half of the texture
    glcCap(GL_CLIP_DISTANCE0 + 1, c.clip1, true);
    glcCap(GL_CLIP_DISTANCE0 + 2, c.clip2, false);
    glcCap(GL_DEPTH_CLAMP, c.depthClamp, false);
    if (c.depthFunc != GL_LESS) {
        c.depthFunc = GL_LESS;
        glDepthFunc(GL_LESS);
    }
    if (c.depthMask != GL_TRUE) {
        c.depthMask = GL_TRUE;
        glDepthMask(GL_TRUE);
    }
    const GLboolean off[4] = {GL_FALSE, GL_FALSE, GL_FALSE, GL_FALSE};
    if (memcmp(off, c.cmask, sizeof off) != 0) {
        memcpy(c.cmask, off, sizeof off);
        glColorMask(GL_FALSE, GL_FALSE, GL_FALSE, GL_FALSE);
    }
    glEnable(GL_POLYGON_OFFSET_FILL);
    glPolygonOffset(1.5f, 4.0f);
}

// Draw Shadows Together: the casts kept, into each cascade, then the EFB's state back
static void shadowReplay() {
    if (s_castRecs.empty()) return;
    shadowCastState();
    s_castReplay = true;
    float texW[8] = {0}, texH[8] = {0};
    size_t xf = ~size_t(0);
    for (int cascade = 0; cascade < 2; cascade++) {
        memcpy(g.shadow + 24, s_shadowWriteRows[cascade], 12 * sizeof(float));
        g.shadow[44] = float(cascade);
        for (const CastRec& r : s_castRecs) {
            if (cascade && r.nearOnly) continue;
            glcUseProgram(r.csp->prog);
            uploadUniforms(r.csp, texW, texH);
            if (r.xfOffset != xf) {
                xf = r.xfOffset;
                glBindBufferRange(GL_UNIFORM_BUFFER, 0, s_stream.buf, GLintptr(xf), kXfBlockWords * 4);
            }
            if (!r.vtxMtx && memcmp(r.mtx, s_defMtxSet, 12) != 0) {
                memcpy(s_defMtxSet, r.mtx, 12);
                glVertexAttribI4ui(14, r.mtx[0], r.mtx[1], r.mtx[2], 0);
            }
            for (uint32_t i = r.first; i < r.first + r.count; i++) {
                const CastRange& cr = s_castRanges[i];
                glcBindVertexArray(cr.vao);
                glDrawElementsBaseVertex(GL_TRIANGLES, cr.count, GL_UNSIGNED_INT,
                                         reinterpret_cast<const void*>(cr.iOff), cr.base);
            }
        }
    }
    s_castReplay = false;
    s_stream.fenceAgain();
    glDisable(GL_POLYGON_OFFSET_FILL);
    g_glc.uniformBuffer = ~0u;  // the next batch binds its XF block again
    s_shadowFilled[s_shadowWrite] = true;
    s_castRecs.clear();
    s_castRanges.clear();
    s_xmap = drawXMap();
    applyGlState();
}
extern "C" void GXPC_ShadowTogether(int on) {
    if (s_castTogether == (on != 0)) return;
    flushBatch();
    shadowReplay();
    s_castTogether = on != 0;
}

// The batch again, into each cascade of the sun's shadow map, then the EFB's state back.
template <typename Ranges>
static void shadowCast(const Ranges& ranges, GLenum mode, const ShaderProgram* sp, float texW[8], float texH[8]) {
    const ShaderProgram* csp = shaderForCurrentState(2, false);
    // the far cascade: not while it is last frame's, and with The Level Only not what moves
    const bool nearOnly = s_shadowFarKept || (g.shadowFarLevel && (g.shadowTag || g.shadowNoCast || g.shadowCastOnly));
    // Draw Shadows Together: a solid batch's (no blend, no alpha test: every pixel of it casts),
    // still, kept for later
    const uint32_t ac = g.bp[BP_ALPHACOMPARE];
    if (s_castTogether && mode == GL_TRIANGLES && !(g.bp[BP_CMODE0] & 1) && ((ac >> 16) & 7) == 7
        && ((ac >> 19) & 7) == 7 && !g.shadowCastOnly && !(g.swayDraw && g.swayActive)) {
        CastRec rec;
        rec.csp      = csp;
        rec.xfOffset = s_xfOffset;
        const uint32_t matA = g.xfReg[XFR_MATIDX_A], matB = g.xfReg[XFR_MATIDX_B];
        const uint8_t def[12] = {
            uint8_t(matA & 63), uint8_t((matA >> 6) & 63), uint8_t((matA >> 12) & 63), uint8_t((matA >> 18) & 63),
            uint8_t((matA >> 24) & 63), uint8_t(matB & 63), uint8_t((matB >> 6) & 63), uint8_t((matB >> 12) & 63),
            uint8_t((matB >> 18) & 63), 0, 0, 0,
        };
        memcpy(rec.mtx, def, 12);
        rec.vtxMtx   = (s_bfmt & VF_MTX) != 0;
        rec.nearOnly = nearOnly;
        rec.first    = uint32_t(s_castRanges.size());
        for (const auto& r : ranges) s_castRanges.push_back(CastRange{r.vao, r.iOff, r.count, r.base});
        rec.count = uint32_t(s_castRanges.size()) - rec.first;
        s_castRecs.push_back(rec);
        if (s_castRecs.size() >= 16384) {  // never without end
            shadowReplay();
            glcUseProgram(sp->prog);
        }
        return;
    }
    glcUseProgram(csp->prog);
    shadowCastState();
    for (int cascade = 0; cascade < (nearOnly ? 1 : 2); cascade++) {
        memcpy(g.shadow + 24, s_shadowWriteRows[cascade], 12 * sizeof(float));
        g.shadow[44] = float(cascade);
        uploadUniforms(csp, texW, texH);
        for (const auto& r : ranges) {
            glcBindVertexArray(r.vao);
            glDrawElementsBaseVertex(mode, r.count, GL_UNSIGNED_INT, reinterpret_cast<const void*>(r.iOff), r.base);
        }
    }
    glDisable(GL_POLYGON_OFFSET_FILL);
    s_shadowFilled[s_shadowWrite] = true;
    glcUseProgram(sp->prog);
    applyGlState();
}

// ------------------------------------------------------------------ Interior Lights' shadows
// Interior Lights, Lights and Shadows: the two room lights nearest the camera (roomAdd's first two)
// each have six depth maps, one for each way from the light (a cube's faces), side by side in one
// texture (three across, two rows a light). What the main camera draws (writing depth, not a glow)
// is drawn into all of them at once (flushBatch, roomShadowCast: each face an instance, kept to its
// square), and the main camera's view reads last frame's (gx_shader.cpp pshadowLit): a room light
// lights only what nothing stands in front of. Two textures, one drawn while the other is read.
static const int kRoomShadowTile = 512;
static GLuint s_rsTex[2], s_rsFbo[2];
static int s_rsWrite;
static uint32_t s_rsFrame = ~0u;
static RoomAdded s_rsLights[2][2];  // [texture]: the lights drawn into it
static int s_rsCount[2];
static uint32_t s_rsCast, s_rsCastLast, s_rsTold = ~0u;  // for the log: draws cast this frame, last frame

static void roomShadowMake() {
    if (s_rsFbo[0]) return;
    glGenTextures(2, s_rsTex);
    glGenFramebuffers(2, s_rsFbo);
    glActiveTexture(GL_TEXTURE0 + kRoomShadowUnit);
    for (int i = 0; i < 2; i++) {
        glBindTexture(GL_TEXTURE_2D, s_rsTex[i]);
        glTexImage2D(GL_TEXTURE_2D, 0, GL_DEPTH_COMPONENT24, 3 * kRoomShadowTile, 4 * kRoomShadowTile, 0,
                     GL_DEPTH_COMPONENT, GL_UNSIGNED_INT, nullptr);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_LINEAR);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_COMPARE_MODE, GL_COMPARE_REF_TO_TEXTURE);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_COMPARE_FUNC, GL_LEQUAL);
        glBindFramebuffer(GL_FRAMEBUFFER, s_rsFbo[i]);
        glFramebufferTexture2D(GL_FRAMEBUFFER, GL_DEPTH_ATTACHMENT, GL_TEXTURE_2D, s_rsTex[i], 0);
        glDrawBuffer(GL_NONE);
        glReadBuffer(GL_NONE);
        GLenum st = glCheckFramebufferStatus(GL_FRAMEBUFFER);
        if (st != GL_FRAMEBUFFER_COMPLETE) logmsg("interior lights: the shadow texture's framebuffer is not complete (0x%x)", st);
    }
    s_rsCount[0] = s_rsCount[1] = 0;
    glBindFramebuffer(GL_FRAMEBUFFER, s_efbFbo);
    g_glc.fbo = s_efbFbo;
    g_glc.activeUnit = -1;
    logmsg("interior lights: two %dx%d shadow textures made", 3 * kRoomShadowTile, 4 * kRoomShadowTile);
}

// From GXPC_LightsView, with the main camera's view and the lights it gives the shader (world: 8
// floats each, `count` of them): a new frame's texture cleared for this frame's nearest room lights,
// and last frame's found among the lights (by where they are) to be read
static void roomShadowFrame(const float view[3][4], const float* world, int count) {
    float* u = g.pshadow;
    if (!(s_roomMode >= 2 || s_fireShadows) || !view) {
        g.pshadowCast = false;
        u[12] = u[13] = 0.0f;
        return;
    }
    roomShadowMake();
    const uint32_t frame = GXPC_FrameCount();
    if (frame != s_rsFrame) {
        s_rsFrame = frame;
        s_rsCastLast = s_rsCast;
        s_rsCast = 0;
        s_rsWrite ^= 1;
        s_rsCount[s_rsWrite] = s_roomAddedN;
        memcpy(s_rsLights[s_rsWrite], s_roomAdded, sizeof s_roomAdded);
        glBindFramebuffer(GL_FRAMEBUFFER, s_rsFbo[s_rsWrite]);
        g_glc.fbo = s_rsFbo[s_rsWrite];
        glcCap(GL_SCISSOR_TEST, g_glc.scissor, false);
        if (g_glc.depthMask != GL_TRUE) {
            g_glc.depthMask = GL_TRUE;
            glDepthMask(GL_TRUE);
        }
        glClearDepth(1.0);
        glClear(GL_DEPTH_BUFFER_BIT);
        glActiveTexture(GL_TEXTURE0 + kRoomShadowUnit);
        glBindTexture(GL_TEXTURE_2D, s_rsTex[s_rsWrite ^ 1]);
        g_glc.activeUnit = -1;
        glBindFramebuffer(GL_FRAMEBUFFER, s_efbFbo);
        g_glc.fbo = s_efbFbo;
    }
    memset(u, 0, sizeof g.pshadow);
    for (int r = 0; r < 3; r++) u[r * 4] = view[0][r], u[r * 4 + 1] = view[1][r], u[r * 4 + 2] = view[2][r];
    const int read = s_rsWrite ^ 1;
    for (int li = 0; li < 2; li++) {
        const RoomAdded* rd = li < s_rsCount[read] ? &s_rsLights[read][li] : nullptr;
        const RoomAdded* wr = li < s_rsCount[s_rsWrite] ? &s_rsLights[s_rsWrite][li] : nullptr;
        if (rd)  // its slot among the shader's lights, plus one (0: not among them)
            for (int i = 0; i < count; i++)
                if (samePlace(world + i * 8, rd->p)) {
                    u[12 + li] = float(i + 1);
                    break;
                }
        if (rd && u[12 + li] > 0.0f) {
            // how dark its shadow is: faded out as it nears the third nearest's distance
            u[14 + li] = casterAmount(rd->p);
            for (int r = 0; r < 3; r++)
                u[16 + li * 4 + r] = view[r][0] * rd->p[0] + view[r][1] * rd->p[1] + view[r][2] * rd->p[2] + view[r][3];
            u[16 + li * 4 + 3] = rd->fr;
            u[32 + li] = rd->n;
        }
        if (wr) {
            for (int r = 0; r < 3; r++)
                u[24 + li * 4 + r] = view[r][0] * wr->p[0] + view[r][1] * wr->p[1] + view[r][2] * wr->p[2] + view[r][3];
            u[24 + li * 4 + 3] = wr->fr;
            u[34 + li] = wr->n;
        }
    }
    u[36] = 1.0f / float(3 * kRoomShadowTile);
    u[37] = float(s_rsCount[s_rsWrite]);
    g.pshadowCast = s_rsCount[s_rsWrite] > 0;
    // the log, every four seconds: which lights cast, how many draws went in, which are read
    if (frame % 240 == 0 && frame != s_rsTold) {
        s_rsTold = frame;
        if (!s_rsCount[s_rsWrite]) {
            logmsg("interior lights: shadows from none (no room light or fire near; %d of the game's lights)", g.plightCount);
        } else {
            const RoomAdded* a = s_rsLights[s_rsWrite];
            logmsg("interior lights: shadows from %d (at %.0f %.0f %.0f, near %.0f; at %.0f %.0f %.0f, near %.0f), "
                   "%u draws cast last frame, slots read %.0f %.0f",
                   s_rsCount[s_rsWrite], a[0].p[0], a[0].p[1], a[0].p[2], a[0].n, s_rsCount[s_rsWrite] > 1 ? a[1].p[0] : 0.0f,
                   s_rsCount[s_rsWrite] > 1 ? a[1].p[1] : 0.0f, s_rsCount[s_rsWrite] > 1 ? a[1].p[2] : 0.0f,
                   s_rsCount[s_rsWrite] > 1 ? a[1].n : 0.0f, s_rsCastLast, u[12] - 1.0f, u[13] - 1.0f);
        }
    }
}

// The batch again, into each face of the nearest room lights, then the EFB's state back
template <typename Ranges>
static void roomShadowCast(const Ranges& ranges, GLenum mode, const ShaderProgram* sp, float texW[8], float texH[8]) {
    const ShaderProgram* csp = shaderForCurrentState(6, false);
    glcUseProgram(csp->prog);
    GlCache& c = g_glc;
    const GLuint fbo = s_rsFbo[s_rsWrite];
    if (c.fbo != fbo) {
        c.fbo = fbo;
        glBindFramebuffer(GL_FRAMEBUFFER, fbo);
    }
    const int w = 3 * kRoomShadowTile, h = 4 * kRoomShadowTile;
    if (c.vp[0] != 0 || c.vp[1] != 0 || c.vp[2] != w || c.vp[3] != h) {
        c.vp[0] = c.vp[1] = 0;
        c.vp[2] = w;
        c.vp[3] = h;
        glViewport(0, 0, w, h);
    }
    glcCap(GL_SCISSOR_TEST, c.scissor, false);
    glcCap(GL_CULL_FACE, c.cull, false);
    glcCap(GL_BLEND, c.blend, false);
    glcCap(GL_COLOR_LOGIC_OP, c.logic, false);
    glcCap(GL_DEPTH_TEST, c.depth, true);
    glcCap(GL_CLIP_DISTANCE0, c.clip0, true);  // each face kept to its square
    glcCap(GL_CLIP_DISTANCE0 + 1, c.clip1, true);
    glcCap(GL_CLIP_DISTANCE0 + 2, c.clip2, true);
    glEnable(GL_CLIP_DISTANCE0 + 3);
    glcCap(GL_DEPTH_CLAMP, c.depthClamp, false);
    if (c.depthFunc != GL_LESS) {
        c.depthFunc = GL_LESS;
        glDepthFunc(GL_LESS);
    }
    if (c.depthMask != GL_TRUE) {
        c.depthMask = GL_TRUE;
        glDepthMask(GL_TRUE);
    }
    const GLboolean off[4] = {GL_FALSE, GL_FALSE, GL_FALSE, GL_FALSE};
    if (memcmp(off, c.cmask, sizeof off) != 0) {
        memcpy(c.cmask, off, sizeof off);
        glColorMask(GL_FALSE, GL_FALSE, GL_FALSE, GL_FALSE);
    }
    glEnable(GL_POLYGON_OFFSET_FILL);
    glPolygonOffset(1.5f, 4.0f);
    uploadUniforms(csp, texW, texH);
    const GLsizei faces = GLsizei(6 * s_rsCount[s_rsWrite]);
    s_rsCast++;
    for (const auto& r : ranges) {
        glcBindVertexArray(r.vao);
        glDrawElementsInstancedBaseVertex(mode, r.count, GL_UNSIGNED_INT, reinterpret_cast<const void*>(r.iOff), faces,
                                          r.base);
    }
    glDisable(GL_CLIP_DISTANCE0 + 3);
    glDisable(GL_POLYGON_OFFSET_FILL);
    glcUseProgram(sp->prog);
    applyGlState();
}

// ------------------------------------------------------------------ Skip Off-Screen Objects
// A box's corners taken to the view by `m` (3 rows of 4) and on as the vertex shader does it
// (genVS: the projection, the viewport, the whole EFB): hidden when all eight are past one edge of
// the picture, or behind the eye. Only a perspective view's (the HUD and the like are left alone).
// Out of the view, with Real Shadows in the main camera's view: 1 while the box is inside the far
// shadow map's (it may cast a shadow that is seen), else 2.
static uint32_t s_skipSeen, s_skipCast, s_skipGone;
static int boxHidden(const float* m, const float lo[3], const float hi[3]) {
    if (g.xfReg[XFR_PROJ + 6] & 1) return 0;
    const XMap kept = s_xmap;  // the batch's, set again as it is drawn
    s_xmap = drawXMap();
    float vp[8];
    drawViewport(vp);
    s_xmap = kept;
    const float p0 = xff(XFR_PROJ), p1 = xff(XFR_PROJ + 1), p2 = xff(XFR_PROJ + 2), p3 = xff(XFR_PROJ + 3);
    const float sx = 2.0f / float(s_efbW), sy = 2.0f / float(EFB_H);
    // a margin round the box: what moves a corner a little in the shader (a ladder's layers)
    float a[3], b[3];
    for (int i = 0; i < 3; i++) {
        const float pad = (hi[i] - lo[i]) * 0.02f + 12.0f;
        a[i] = lo[i] - pad;
        b[i] = hi[i] + pad;
    }
    float v[8][3];
    bool left = true, right = true, below = true, above = true, behind = true;
    for (int c = 0; c < 8; c++) {
        const float x = c & 1 ? b[0] : a[0], y = c & 2 ? b[1] : a[1], z = c & 4 ? b[2] : a[2];
        for (int r = 0; r < 3; r++) v[c][r] = m[r * 4] * x + m[r * 4 + 1] * y + m[r * 4 + 2] * z + m[r * 4 + 3];
        const float w = -v[c][2];
        const float cx = p0 * v[c][0] + p1 * v[c][2], cy = p2 * v[c][1] + p3 * v[c][2];
        const float gx = ((vp[4] - 342.0f) * w + vp[0] * cx) * sx - w;
        const float gy = ((vp[5] - 342.0f) * w + vp[1] * cy) * sy - w;
        left   = left && gx < -w;
        right  = right && gx > w;
        below  = below && gy < -w;
        above  = above && gy > w;
        behind = behind && w <= 0.0f;
    }
    if (!(left || right || below || above || behind)) return 0;
    if (!(g.shadowArmed && g.shadowMain) || g.shadowCastOnly) return 2;
    // the far shadow map's box (view space to its clip space: this frame's rows)
    const float* s = s_shadowWriteRows[1];
    for (int r = 0; r < 2; r++) {
        bool under = true, over = true;
        for (int c = 0; c < 8; c++) {
            const float t = s[r * 4] * v[c][0] + s[r * 4 + 1] * v[c][1] + s[r * 4 + 2] * v[c][2] + s[r * 4 + 3];
            under = under && t < -1.0f;
            over  = over && t > 1.0f;
        }
        if (under || over) return 2;
    }
    return 1;
}
int boxOffScreen(const float lo[3], const float hi[3]) {
    float m[12];
    memcpy(m, &g.xfMem[(g.xfReg[XFR_MATIDX_A] & 63) * 4], sizeof m);
    const int r = boxHidden(m, lo, hi);
    (r == 0 ? s_skipSeen : r == 1 ? s_skipCast : s_skipGone)++;
    return r;
}
extern "C" void GXPC_SkipOffScreen(int on) {
    // the log, every 30 seconds or so while on: how much it skips
    static uint32_t s_told;
    const uint32_t frame = GXPC_FrameCount();
    if (g.skipOffScreen && frame - s_told >= 3600) {
        s_told = frame;
        logmsg("skip off-screen: of the last %u shapes checked, %u left out, %u drawn only as shadows",
               s_skipSeen + s_skipCast + s_skipGone, s_skipGone, s_skipCast);
        s_skipSeen = s_skipCast = s_skipGone = 0;
    }
    if (g.skipOffScreen == (on != 0)) return;
    flushBatch();
    g.skipOffScreen = on != 0;
}
// A world-space box seen through `view` (the grass's tiles): whether none of it shows
extern "C" int GXPC_BoxOffScreen(const float view[3][4], const float lo[3], const float hi[3]) {
    if (!g.skipOffScreen || !view) return 0;
    return boxHidden(&view[0][0], lo, hi) != 0;
}

// Ambient Occlusion Near Grass's All But Characters: a batch of Mario's (his own draw) or of a
// character's (a registered display list, drawn on its own), in the main camera's view, drawn again
// with its own program into a depth map of the picture (no colour): the shade then knows which
// pixels are theirs (their depth there is the picture's). Cleared as the frame's first is drawn.
template <typename Ranges>
static void charCast(const Ranges& ranges, GLenum mode, const ShaderProgram* sp) {
    if (!g.charMask || !g.aoArmed || g.userClipOn || !(g.shadowTag || g.shadowNoCast)) return;
    if (memcmp(g.projection, g.aoProj, sizeof g.aoProj) != 0) return;  // not the main camera's view
    const int W = scaled(s_efbW), H = scaled(EFB_H);
    GlCache& c = g_glc;
    if (W != s_charW || H != s_charH) {
        if (s_charFbo) {
            glDeleteFramebuffers(1, &s_charFbo);
            glDeleteTextures(1, &s_charDepth);
        }
        s_charW = W, s_charH = H;
        glGenTextures(1, &s_charDepth);
        glGenFramebuffers(1, &s_charFbo);
        glActiveTexture(GL_TEXTURE0 + kGrassMaskUnit);
        glBindTexture(GL_TEXTURE_2D, s_charDepth);
        glTexImage2D(GL_TEXTURE_2D, 0, GL_DEPTH_COMPONENT24, W, H, 0, GL_DEPTH_COMPONENT, GL_UNSIGNED_INT, nullptr);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_NEAREST);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_COMPARE_MODE, GL_NONE);
        glBindFramebuffer(GL_FRAMEBUFFER, s_charFbo);
        glFramebufferTexture2D(GL_FRAMEBUFFER, GL_DEPTH_ATTACHMENT, GL_TEXTURE_2D, s_charDepth, 0);
        glDrawBuffer(GL_NONE);
        glReadBuffer(GL_NONE);
        c.activeUnit = -1;
        s_charFrame = ~0u;
    }
    if (c.fbo != s_charFbo) {
        c.fbo = s_charFbo;
        glBindFramebuffer(GL_FRAMEBUFFER, s_charFbo);
    }
    if (c.vp[0] != 0 || c.vp[1] != 0 || c.vp[2] != W || c.vp[3] != H) {
        c.vp[0] = c.vp[1] = 0;
        c.vp[2] = W;
        c.vp[3] = H;
        glViewport(0, 0, W, H);
    }
    glcCap(GL_SCISSOR_TEST, c.scissor, false);
    if (c.depthMask != GL_TRUE) {
        c.depthMask = GL_TRUE;
        glDepthMask(GL_TRUE);
    }
    const uint32_t frame = GXPC_FrameCount();
    if (s_charFrame != frame) {
        s_charFrame = frame;
        glClearDepth(1.0);
        glClear(GL_DEPTH_BUFFER_BIT);
    }
    glcCap(GL_BLEND, c.blend, false);
    glcCap(GL_COLOR_LOGIC_OP, c.logic, false);
    glcCap(GL_DEPTH_TEST, c.depth, true);
    if (c.depthFunc != GL_LESS) {
        c.depthFunc = GL_LESS;
        glDepthFunc(GL_LESS);
    }
    for (const auto& r : ranges) {
        glcBindVertexArray(r.vao);
        glDrawElementsBaseVertex(mode, r.count, GL_UNSIGNED_INT, reinterpret_cast<const void*>(r.iOff), r.base);
    }
    glcUseProgram(sp->prog);
    applyGlState();
}

// The line programs' geometry shader (gx_shader.cpp, genLineGS) done on the
// CPU, for Vulkan without geometry shaders (MoltenVK): each line becomes a
// quad GXSetLineWidth sixths of an EFB pixel wide, widened along its minor
// axis on screen, as two triangles. Without it the lines were 1 pixel of the
// scaled EFB, and the iris wipes' black field (one line per EFB row) was a
// translucent grey stripe pattern above 1x. The corners move in view space
// (x or y only, so depth and w stay), by the inverse of the position matrix;
// a texgen from the position sees the moved corner, where the geometry
// shader gave every corner its end's coordinates. Line batches are all
// streamed then (no display-list arena runs, gx_fifo.cpp).
static void widenLines() {
    static GrowBuf<uint8_t> verts;
    static GrowBuf<uint32_t> idx;
    const VtxFmtLayout& l = vtxFmtLayout(s_bfmt);
    const uint32_t st = s_bstride, defIdx = g.xfReg[XFR_MATIDX_A] & 63;
    const float P[4] = {xff(XFR_PROJ), xff(XFR_PROJ + 1), xff(XFR_PROJ + 2), xff(XFR_PROJ + 3)};
    const bool ortho = g.xfReg[XFR_PROJ + 6] & 1;
    float vp[8];
    drawViewport(vp);
    const float lw = float(g.bp[BP_LPSIZE] & 0xFF) / 6.0f;  // EFB pixels
    const uint32_t lines = uint32_t(s_bidx.size / 2);
    verts.size = idx.size = 0;
    uint8_t* vo = verts.reserve(size_t(lines) * 4 * st);
    uint32_t* io = idx.reserve(size_t(lines) * 6);
    for (uint32_t n = 0; n < lines; n++) {
        const uint8_t* end[2] = {s_bdata.data + size_t(s_bidx.data[2 * n]) * st,
                                 s_bdata.data + size_t(s_bidx.data[2 * n + 1]) * st};
        float view[2][3], w[2], sx[2], sy[2], m[2][12];
        for (int e = 0; e < 2; e++) {
            float pos[3];
            memcpy(pos, end[e], 12);
            const uint32_t mi = (s_bfmt & VF_MTX) ? (end[e][l.mtx] & 63) : defIdx;
            memcpy(m[e], &g.xfMem[mi * 4], 48);
            for (int r = 0; r < 3; r++)
                view[e][r] = m[e][4 * r] * pos[0] + m[e][4 * r + 1] * pos[1] + m[e][4 * r + 2] * pos[2] + m[e][4 * r + 3];
            w[e] = ortho ? 1.0f : -view[e][2];
            const float aw = std::max(fabsf(w[e]), 1e-6f);
            sx[e] = vp[0] * (P[0] * view[e][0] + (ortho ? P[1] : P[1] * view[e][2])) / aw;
            sy[e] = vp[1] * (P[2] * view[e][1] + (ortho ? P[3] : P[3] * view[e][2])) / aw;
        }
        // a mostly vertical line widens in x, others in y (the geometry shader's test)
        const bool inX = fabsf(sy[1] - sy[0]) > fabsf(sx[1] - sx[0]);
        for (int e = 0; e < 2; e++) {
            // view-space move of half the width: gl_Position moves (lw / efb) * w in NDC
            float d[3] = {0.0f, 0.0f, 0.0f};
            const float k = inX ? vp[0] * P[0] : vp[1] * P[2];
            if (k != 0.0f) d[inX ? 0 : 1] = 0.5f * lw * w[e] / k;
            // to model space: the inverse of the matrix's 3x3
            const float* a = m[e];
            const float c00 = a[5] * a[10] - a[6] * a[9], c01 = a[2] * a[9] - a[1] * a[10], c02 = a[1] * a[6] - a[2] * a[5];
            const float c10 = a[6] * a[8] - a[4] * a[10], c11 = a[0] * a[10] - a[2] * a[8], c12 = a[2] * a[4] - a[0] * a[6];
            const float c20 = a[4] * a[9] - a[5] * a[8], c21 = a[1] * a[8] - a[0] * a[9], c22 = a[0] * a[5] - a[1] * a[4];
            const float det = a[0] * c00 + a[1] * c10 + a[2] * c20;
            float dp[3] = {0.0f, 0.0f, 0.0f};
            if (fabsf(det) > 1e-20f) {
                dp[0] = (c00 * d[0] + c01 * d[1] + c02 * d[2]) / det;
                dp[1] = (c10 * d[0] + c11 * d[1] + c12 * d[2]) / det;
                dp[2] = (c20 * d[0] + c21 * d[1] + c22 * d[2]) / det;
            }
            for (int side = 0; side < 2; side++) {
                uint8_t* v = vo + size_t(4 * n + 2 * e + side) * st;
                memcpy(v, end[e], st);
                float pos[3];
                memcpy(pos, v, 12);
                const float sg = side ? 1.0f : -1.0f;
                for (int c = 0; c < 3; c++) pos[c] += sg * dp[c];
                memcpy(v, pos, 12);
            }
        }
        const uint32_t b = 4 * n;  // corners: end 0 (- +), end 1 (- +)
        const uint32_t q[6] = {b, b + 1, b + 3, b, b + 3, b + 2};
        memcpy(io + 6 * n, q, sizeof q);
    }
    verts.size = size_t(lines) * 4 * st;
    idx.size = size_t(lines) * 6;
    std::swap(verts, s_bdata);
    std::swap(idx, s_bidx);
    s_bcount = lines * 4;
    s_bclass = PRIM_TRIS;
    s_bwidened = true;
}

void flushBatch() {
    if ((!s_bidx.size && !s_barenaIdx) || !s_ready) {
        resetBatch();
        return;
    }
    // Draw Shadows Together: the casts kept read the stream; drawn before it starts over
    if (!s_castRecs.empty()
        && s_stream.wouldWrap(kXfBlockWords * 4 + size_t(s_uboAlign) + s_bdata.size + s_bstride + s_bidx.size * 4 + 4))
        shadowReplay();
    GxTimer timer;
    GxTimer tf(&g_flushSeconds);
    s_xmap = drawXMap();
    if (s_bclass == PRIM_LINES && s_segs.empty() && !platformGeometryShaders()) widenLines();
    const ShaderProgram* sp = shaderForCurrentState(false, s_bclass == PRIM_LINES);
    glcUseProgram(sp->prog);
    applyGlState();

    // textures: every map referenced by an enabled TEV stage or an indirect stage
    float texW[8] = {0}, texH[8] = {0};
    uint32_t used = 0;
    uint32_t gen = g.bp[BP_GENMODE];
    uint32_t nst = ((gen >> 10) & 15) + 1, nind = (gen >> 16) & 7;
    for (uint32_t s = 0; s < nst; s++) {
        uint32_t ord = (g.bp[BP_TREF + (s >> 1)] >> ((s & 1) * 12)) & 0x3FF;
        if ((ord >> 6) & 1) used |= 1u << (ord & 7);
    }
    for (uint32_t i = 0; i < nind && i < 4; i++) used |= 1u << ((g.bp[BP_RAS1_IREF] >> (6 * i)) & 7);
    for (int m = 0; m < 8; m++) {
        if (!(used & (1u << m))) continue;
        GxTimer tt(&s_texSeconds);
        bindTextureMap(m, &texW[m], &texH[m]);
    }
    // a goop layer in colours of its own (GXPC_SetGoopTint): its tint map
    if (sp->uGoopRef >= 0) {
        const int gm = goopMapNow();
        const float inv = bindGoopTint(gm >= 0 ? g.texImage[gm] : nullptr, kGoopUnit);
        glUniform1f(sp->uGoopRef, inv);
    }
    // one object's colour (GXPC_SetObjectTint): the batch is all one object's
    if (sp->uObjTint >= 0) {
        const uint32_t t = objectTintNow();
        const float c[4] = {float(t >> 24) / 255.0f, float((t >> 16) & 255) / 255.0f, float((t >> 8) & 255) / 255.0f,
                            float(t & 255) / 255.0f};
        glUniform4fv(sp->uObjTint, 1, c);
    }

    uploadUniforms(sp, texW, texH);

    uint32_t matA = g.xfReg[XFR_MATIDX_A], matB = g.xfReg[XFR_MATIDX_B];
    uint8_t defMtx[12] = {
        uint8_t(matA & 63), uint8_t((matA >> 6) & 63), uint8_t((matA >> 12) & 63), uint8_t((matA >> 18) & 63),
        uint8_t((matA >> 24) & 63), uint8_t(matB & 63), uint8_t((matB >> 6) & 63), uint8_t((matB >> 12) & 63),
        uint8_t((matB >> 18) & 63), 0, 0, 0,
    };
    if (!(s_bfmt & VF_MTX)) {  // the batch's default matrix indices, as a constant attribute
        uint32_t m[3];
        memcpy(m, defMtx, 12);  // the shader unpacks the bytes little-endian
        if (memcmp(m, s_defMtxSet, 12) != 0) {
            memcpy(s_defMtxSet, m, 12);
            glVertexAttribI4ui(14, m[0], m[1], m[2], 0);
        }
    }
    // this batch's XF block (when it changed), vertices and indices, in one map
    static uint32_t xfBlock[kXfBlockWords];
    StreamPiece pc[3];
    int np = 0;
    size_t worst = sizeof(xfBlock) + size_t(s_uboAlign) + s_bdata.size + s_bstride + s_bidx.size * 4 + 4;
    // Starting a new lap of the stream overwrites older data, possibly the
    // block still bound: write it again with this batch.
    if (s_stream.wouldWrap(worst)) s_xfDirty = true;
    bool xfWritten = s_xfDirty;
    if (s_xfDirty) {
        memcpy(xfBlock, &g.xfMem[0], 256 * 4);
        memcpy(xfBlock + 256, &g.xfMem[0x400], 96 * 4);
        memcpy(xfBlock + 352, &g.xfMem[0x500], 256 * 4);
        memcpy(xfBlock + 608, &g.xfMem[0x600], 128 * 4);
        pc[np++] = {xfBlock, sizeof(xfBlock), size_t(s_uboAlign), 0};
        s_xfDirty = false;
    }
    const bool streamed = s_bidx.size != 0;
    if (streamed) {
        pc[np++] = {s_bdata.data, s_bdata.size, s_bstride, 0};
        pc[np++] = {s_bidx.data, s_bidx.size * 4, 4, 0};
    }
    if (np) s_stream.appendAll(pc, np);
    if (xfWritten) s_xfOffset = pc[0].at;
    if (xfWritten || g_glc.uniformBuffer == ~0u) {
        glBindBufferRange(GL_UNIFORM_BUFFER, 0, s_stream.buf, GLintptr(s_xfOffset), sizeof(xfBlock));
        g_glc.uniformBuffer = s_stream.buf;  // the range bind also sets the generic binding
    }
    const size_t vOff = streamed ? pc[np - 2].at : 0, iOff = streamed ? pc[np - 1].at : 0;
    const GLint streamBase = GLint(vOff / s_bstride);
    GLenum mode = s_bclass == PRIM_TRIS ? GL_TRIANGLES : s_bclass == PRIM_LINES ? GL_LINES : GL_POINTS;
    bool earlyFallback = !shaderHasEarlyFragmentTests() && earlyZWritesRejected();
    // The batch's index ranges in order: (VAO, byte offset of the indices, count, base vertex).
    struct Range {
        GLuint vao;
        size_t iOff;
        GLsizei count;
        GLint base;
    };
    static std::vector<Range> ranges;
    ranges.clear();
    if (s_segs.empty()) {
        ranges.push_back(Range{vaoForFormat(s_bfmt), iOff, GLsizei(s_bidx.size), streamBase});
    } else {
        for (const BatchSeg& sg : s_segs) {
            if (sg.arena) ranges.push_back(Range{vaoForFormat(s_bfmt), sg.iOff, GLsizei(sg.count), sg.baseVertex});
            else ranges.push_back(Range{vaoForFormat(s_bfmt), iOff + size_t(sg.first) * 4, GLsizei(sg.count), streamBase});
        }
    }
    if (g.shadowCastOnly || g.viewHidden) {
        // only a shadow (GXPC_ShadowCastOnly; Skip Off-Screen Objects): nothing drawn in the view, cast below
    } else if (earlyFallback) {
        const ShaderProgram* depthSp = shaderForCurrentState(true, s_bclass == PRIM_LINES);
        glcUseProgram(depthSp->prog);
        uploadUniforms(depthSp, texW, texH);
        GLboolean masks[4];
        memcpy(masks, g_glc.cmask, sizeof masks);
        size_t step = s_bclass == PRIM_TRIS ? 3 : s_bclass == PRIM_LINES ? 2 : 1;
        // Preserve primitive order and the original comparison (including LESS
        // and NOTEQUAL): colour tests the old depth, then an unconditional
        // fragment shader writes depth even where the alpha test discarded.
        // A batch-wide prepass followed by EQUAL would change overlapping draws.
        // Pixel metrics count the colour pass, whose pixels passed the alpha
        // test, and not the depth pass.
        for (const Range& r : ranges) {
            glcBindVertexArray(r.vao);
            for (size_t i = 0; i < size_t(r.count); i += step) {
                const void* indices = reinterpret_cast<const void*>(r.iOff + i * 4);
                glcUseProgram(sp->prog);
                glColorMask(masks[0], masks[1], masks[2], masks[3]);
                glDepthMask(GL_FALSE);
                glDrawElementsBaseVertex(mode, GLsizei(step), GL_UNSIGNED_INT, indices, r.base);
                pixMetricPause();
                glcUseProgram(depthSp->prog);
                glColorMask(GL_FALSE, GL_FALSE, GL_FALSE, GL_FALSE);
                glDepthMask(GL_TRUE);
                glDrawElementsBaseVertex(mode, GLsizei(step), GL_UNSIGNED_INT, indices, r.base);
                pixMetricResume();
            }
        }
        glColorMask(masks[0], masks[1], masks[2], masks[3]);
        glcUseProgram(sp->prog);
    } else {
        // consecutive ranges on one VAO go in one multi-draw
        static std::vector<GLsizei> counts;
        static std::vector<const void*> offsets;
        static std::vector<GLint> bases;
        for (size_t i = 0; i < ranges.size();) {
            size_t j = i + 1;
            while (j < ranges.size() && ranges[j].vao == ranges[i].vao) j++;
            glcBindVertexArray(ranges[i].vao);
            if (j == i + 1) {
                glDrawElementsBaseVertex(mode, ranges[i].count, GL_UNSIGNED_INT,
                                         reinterpret_cast<const void*>(ranges[i].iOff), ranges[i].base);
            } else {
                counts.clear();
                offsets.clear();
                bases.clear();
                for (size_t k = i; k < j; k++) {
                    counts.push_back(ranges[k].count);
                    offsets.push_back(reinterpret_cast<const void*>(ranges[k].iOff));
                    bases.push_back(ranges[k].base);
                }
                glMultiDrawElementsBaseVertex(mode, counts.data(), GL_UNSIGNED_INT, offsets.data(), GLsizei(j - i),
                                              bases.data());
            }
            i = j;
        }
    }
    if (s_probeArmed && s_bclass == PRIM_TRIS) probeBatch();  // the grab log
    // 3D Ladders by texture: a ladder's draw again behind itself (not its reflection, not a layer's)
    if (g.ladders3D && !g.shellOn && !g.viewHidden && s_bclass == PRIM_TRIS && !g.userClipOn
        && !(g.xfReg[XFR_PROJ + 6] & 1) && ladderTexture())
        ladderLayers(ranges, mode, sp, texW, texH);
    if (g.charMask && s_bclass == PRIM_TRIS && !g.shellOn && !g.viewHidden) charCast(ranges, mode, sp);
    // Interior Lights' shadows: what the main camera draws, into the nearest room lights' faces
    if (g.pshadowCast && g.plightActive && s_bclass == PRIM_TRIS && !g.shellOn && !g.userClipOn && !g.shadowCastOnly
        && !(g.xfReg[XFR_PROJ + 6] & 1) && !shadowNoCast())
        roomShadowCast(ranges, mode, sp, texW, texH);
    if (g.shadowArmed && s_bclass == PRIM_TRIS && !g.shellOn) {  // a ladder's layers: its card casts once
        const char* why = g.shadowCastOnly ? (g.shadowMain ? nullptr : "not the main camera's view")
                          : g.shadowMain ? shadowNoCast() : "not the main camera's view";
        if (!why) shadowCast(ranges, mode, sp, texW, texH);
        // the log: Mario's batches that cast no shadow, and why (the first few)
        static int s_toldMario;
        if (why && g.shadowTag && s_toldMario < 12) {
            s_toldMario++;
            logmsg("shadows: a batch of Mario's casts none: %s (z 0x%x, blend 0x%x, alpha 0x%x)", why,
                   unsigned(g.bp[BP_ZMODE] & 0xFFFFFF), unsigned(g.bp[BP_CMODE0] & 0xFFFFFF),
                   unsigned(g.bp[BP_ALPHACOMPARE] & 0xFFFFFF));
        }
    }
    s_stats.draws++;
    s_flushes++;
    s_drawGen++;
    if (s_pixActive && s_bclass == PRIM_TRIS && !s_bwidened) s_pixTris += uint32_t((s_bidx.size + s_barenaIdx) / 3);
    if (traceFile()) {
        static std::vector<HostVertex> hv;
        hv.resize(s_bcount);
        for (uint32_t i = 0; i < s_bcount; i++) unpackVertex(s_bfmt, s_bdata.data + size_t(i) * s_bstride, defMtx, hv[i]);
        traceDraw(int(s_bclass), s_bcount, uint32_t(s_bidx.size), hv.data(), sp->id);
    }
    resetBatch();
    if (traceFile()) {
        traceProbe();
        glcInvalidate();
    }
}

// ------------------------------------------------------------------ EFB copies
// The framebuffer whose attachments hold the EFB's current pixels, and whose
// colour and depth are s_efbColor/s_efbDepth: with MSAA, the multisampled EFB
// is resolved into it first. Leaves the scissor test off.
// Only the region a read needs (x0, y0)-(x1, y1) in EFB pixels, with a
// margin for filtered sampling, and only its buffers are resolved; a region
// resolved since the last draw or clear is not resolved again (the texture
// copies, the display copy and the peeks of a frame each read the EFB).
static uint32_t s_resolvedGen = ~0u;  // s_drawGen at the last resolve
static void forgetResolvedEfb() { s_resolvedGen = ~0u; }
static GLbitfield s_resolvedBits = 0;
static int s_resolvedRect[4];

static GLuint efbReadFbo(int x0 = 0, int y0 = 0, int x1 = INT32_MAX, int y1 = INT32_MAX,
                         GLbitfield bits = GL_COLOR_BUFFER_BIT | GL_DEPTH_BUFFER_BIT) {
    if (!s_msaa) return s_efbFbo;
    const int W = scaled(s_efbW), H = scaled(EFB_H);
    glDisable(GL_SCISSOR_TEST);
#ifdef __APPLE__
    // macOS resolves the whole EFB: a part of a multisampled image is far
    // slower to resolve there than all of it (MoltenVK expands the rest of
    // the destination into a multisampled copy and resolves that back), so
    // with Vulkan at 3x and 4x MSAA the copies' regions cost 2.4 ms a frame
    x0 = y0 = 0;
    x1 = W;
    y1 = H;
#endif
    x0 = std::max(0, x0 - 2);
    y0 = std::max(0, y0 - 2);
    x1 = std::min(W, x1 > W - 2 ? W : x1 + 2);
    y1 = std::min(H, y1 > H - 2 ? H : y1 + 2);
    if (s_resolvedGen == s_drawGen && (s_resolvedBits & bits) == bits && x0 >= s_resolvedRect[0] &&
        y0 >= s_resolvedRect[1] && x1 <= s_resolvedRect[2] && y1 <= s_resolvedRect[3])
        return s_efbResolveFbo;
    glBindFramebuffer(GL_READ_FRAMEBUFFER, s_efbFbo);
    glBindFramebuffer(GL_DRAW_FRAMEBUFFER, s_efbResolveFbo);
    glBlitFramebuffer(x0, y0, x1, y1, x0, y0, x1, y1, bits, GL_NEAREST);
    s_resolvedGen = s_drawGen;
    s_resolvedBits = bits;
    s_resolvedRect[0] = x0;
    s_resolvedRect[1] = y0;
    s_resolvedRect[2] = x1;
    s_resolvedRect[3] = y1;
    return s_efbResolveFbo;
}

// x0 and x1: the scaled EFB's columns, as copyEfb works them out.
static void clearRect(int x0, int x1, int y, int h) {
    uint32_t ar = g.bp[BP_CLEAR_AR], gb = g.bp[BP_CLEAR_GB], z = g.bp[BP_CLEAR_Z];
    glBindFramebuffer(GL_FRAMEBUFFER, s_efbFbo);
    glEnable(GL_SCISSOR_TEST);
    glScissor(x0, scaled(y), x1 - x0, scaled(y + h) - scaled(y));
    bool hasAlpha = (g.bp[BP_PE_CONTROL] & 7) == 1;
    // Copy clears obey the PE write enables, just like ordinary EFB writes.
    // A copy clear in RGB8 must not overwrite the backing alpha used later by
    // SMS's RGBA6 shadow volumes, nor may a disabled alpha/depth write do so.
    bool colour = (g.bp[BP_CMODE0] >> 3) & 1;
    bool alpha = hasAlpha && ((g.bp[BP_CMODE0] >> 4) & 1);
    glColorMask(colour, colour, colour, alpha);
    glDepthMask((g.bp[BP_ZMODE] >> 4) & 1);
    glClearColor(float(ar & 255) / 255.0f, float((gb >> 8) & 255) / 255.0f, float(gb & 255) / 255.0f,
                 hasAlpha ? float((ar >> 8) & 255) / 255.0f : 1.0f);
    glClearDepth(double(z & 0xFFFFFF) / 16777215.0);
    glClear(GL_COLOR_BUFFER_BIT | GL_DEPTH_BUFFER_BIT);
}

// GXCopyTex stores into main memory on the hardware, and the game reads some
// copies back on the CPU: Delfino's goop is cleaned by drawing into the EFB
// and copying into the pollution texture, whose bytes TPollutionLayer::
// isPolluted then reads. So every texture copy is also read back and stored
// in RAM in its GX layout (the GL copy stays as the fast path for sampling).
// SMS_GX_COPY_WRITEBACK=0 turns this off.
static bool copyWriteBackEnabled() {
    static int on = -1;
    if (on < 0) {
        const char* e = getenv("SMS_GX_COPY_WRITEBACK");
        on = !(e && e[0] == '0');
    }
    return on != 0;
}

// Stores a write-back's encoded bytes (n of them) at its destination.
static void storeEncoded(const uint8_t* enc, const void* dest, uint32_t n) {
    static int logCopies = -1;
    if (logCopies < 0) logCopies = getenv("SMS_GX_COPY_LOG") ? atoi(getenv("SMS_GX_COPY_LOG")) : 0;
    if (logCopies > 0) {
        uint32_t changed = 0;
        for (uint32_t i = 0; i < n; i++) changed += enc[i] != static_cast<const uint8_t*>(dest)[i];
        logmsg("copy write-back %p: %u bytes, %u changed", dest, n, changed);
        logCopies--;
    }
    memcpy(const_cast<void*>(dest), enc, n);
    memoryWritten(dest, n);
    textureInvalidateRange(dest, n);
}

// Where a texture copy's texels lie in the EFB: its left and top edges' places in
// their EFB pixels (0 to 1), and EFB pixels per game texel and per copy texel.
struct CopyMap {
    float fx, fy, perX, perY, stepX, stepY;
};

// The copy texel (of n along an axis) that a write-back takes for game texel t:
// the one a draw of the copy over the copied rectangle shows at the EFB pixel
// under t's centre. The encoding shader does the same.
static int copyTexelFor(int t, float f, float per, float step, int n) {
    const float at = floorf(f + (float(t) + 0.5f) * per);
    return std::max(0, std::min(n - 1, int(floorf((at + 0.5f - f) / step))));
}

// Encodes the copy in `tex` (ow x oh) as tw x th texels of `layout` into
// s_encTex and leaves s_encFbo bound for reading; returns the rows (of 256
// pixels, 1 KiB) that hold the `bytes`.
static int encodeCopy(GLuint tex, int ow, int oh, int tw, int th, const CopyMap& map, uint32_t layout, uint32_t bytes) {
    const int rows = int((bytes + 1023) / 1024);
    if (rows > s_encRows) {
        if (!s_encTex) glGenTextures(1, &s_encTex);
        glBindTexture(GL_TEXTURE_2D, s_encTex);
        glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA8, 256, rows, 0, GL_RGBA, GL_UNSIGNED_BYTE, nullptr);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_BASE_LEVEL, 0);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAX_LEVEL, 0);
        glBindFramebuffer(GL_FRAMEBUFFER, s_encFbo);
        glFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, s_encTex, 0);
        s_encRows = rows;
    }
    glBindFramebuffer(GL_FRAMEBUFFER, s_encFbo);
    glViewport(0, 0, 256, rows);
    glUseProgram(s_encProg);
    glActiveTexture(GL_TEXTURE0);
    glBindTexture(GL_TEXTURE_2D, tex);
    glBindSampler(0, 0);
    const GLint size[4] = {tw, th, ow, oh};
    glUniform4iv(s_encUSize, 1, size);
    const float where[4] = {map.fx, map.fy, map.perX, map.perY};
    glUniform4fv(s_encUMap, 1, where);
    glUniform2f(s_encUStep, map.stepX, map.stepY);
    glUniform1i(s_encULayout, GLint(layout));
    glUniform1i(s_encUBytes, GLint(bytes));
    glBindVertexArray(s_copyVao);
    glDrawArrays(GL_TRIANGLE_STRIP, 0, 4);
    glBindVertexArray(s_vao);
    glBindFramebuffer(GL_READ_FRAMEBUFFER, s_encFbo);
    glPixelStorei(GL_PACK_ALIGNMENT, 4);
    return rows;
}

// SMS_GX_COPY_VERIFY=1: every write-back is also encoded on the CPU, from a
// synchronous read of the copy, and differences are logged.
static bool copyVerify() {
    static int on = -1;
    if (on < 0) on = getenv("SMS_GX_COPY_VERIFY") && getenv("SMS_GX_COPY_VERIFY")[0] == '1';
    return on != 0;
}

static void verifyEncode(GLuint tex, int ow, int oh, int tw, int th, const CopyMap& map, uint32_t layout,
                         const uint8_t* gpu, uint32_t n) {
    std::vector<uint8_t> px(size_t(ow) * oh * 4), texels(size_t(tw) * th * 4), enc(n);
    glBindFramebuffer(GL_READ_FRAMEBUFFER, s_tmpFbo);
    glFramebufferTexture2D(GL_READ_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, tex, 0);
    glPixelStorei(GL_PACK_ALIGNMENT, 1);
    glReadPixels(0, 0, ow, oh, GL_RGBA, GL_UNSIGNED_BYTE, px.data());
    for (int y = 0; y < th; y++)
        for (int x = 0; x < tw; x++)
            memcpy(&texels[(size_t(y) * tw + x) * 4],
                   &px[(size_t(copyTexelFor(y, map.fy, map.perY, map.stepY, oh)) * ow +
                        size_t(copyTexelFor(x, map.fx, map.perX, map.stepX, ow))) * 4], 4);
    encodeTexture(texels.data(), layout, uint32_t(tw), uint32_t(th), enc.data());
    uint32_t diff = 0, first = n;
    for (uint32_t i = 0; i < n; i++)
        if (enc[i] != gpu[i]) {
            if (first == n) first = i;
            diff++;
        }
    if (diff)
        logmsg("copy verify: layout %u, %dx%d texels of a %dx%d copy: %u of %u bytes differ, the first at %u (GPU %02x, CPU %02x)",
               layout, tw, th, ow, oh, diff, n, first, gpu[first], enc[first]);
    else
        logmsg("copy verify: layout %u, %dx%d texels of a %dx%d copy: %u bytes match", layout, tw, th, ow, oh, n);
    glBindFramebuffer(GL_READ_FRAMEBUFFER, s_encFbo);
    glPixelStorei(GL_PACK_ALIGNMENT, 4);
}

// A texture copy's write-back is read into a pixel buffer and stored one
// frame later, when the GPU has long finished it (or earlier, when the next
// copy to the same place comes). It is dropped when a newer copy of the same
// frame supersedes it or when the destination's bytes
// changed in the meantime (the CPU wrote them, or a stage load reused the
// memory). A cache flush of the range alone does not drop it: games flush
// copy destinations without writing them.
// With the GL thread, it reads a frame's write-backs once that frame is
// shown (prefetchWriteBacks), so storing one later does not wait for it.
struct WbFetch {
    std::atomic<int> ready{0};
    bool ok = false;
    std::vector<uint8_t> bytes;
};
struct PendingWriteBack {
    const void* dest;
    uint32_t bytes;
    uint64_t hash;
    GLuint pbo;
    GLsync fence;
    uint32_t readBytes;  // the pixel buffer's size
    uint32_t frame;
    bool cancelled;
    WbFetch* fetch;      // the GL thread's read of it, or null
};
static std::vector<PendingWriteBack> s_writeBacks;
static std::vector<GLuint> s_freePbos;

static void resolveWriteBack(PendingWriteBack& w) {
    if (w.fetch) {
        {
            GxTimer tw(&s_waitSeconds);
            glt::waitFlag(w.fetch->ready);
        }
        if (!w.cancelled && w.fetch->ok && hashBytes(w.dest, w.bytes) == w.hash)
            storeEncoded(w.fetch->bytes.data(), w.dest, w.bytes);
        delete w.fetch;
        w.fetch = nullptr;
    } else if (!w.cancelled && hashBytes(w.dest, w.bytes) == w.hash) {
        const void* px;
        {
            GxTimer tw(&s_waitSeconds);
            glClientWaitSync(w.fence, GL_SYNC_FLUSH_COMMANDS_BIT, 1000000000ull);
            glBindBuffer(GL_PIXEL_PACK_BUFFER, w.pbo);
            px = glMapBufferRange(GL_PIXEL_PACK_BUFFER, 0, GLsizeiptr(w.readBytes), GL_MAP_READ_BIT);
        }
        if (px) storeEncoded(static_cast<const uint8_t*>(px), w.dest, w.bytes);
        glUnmapBuffer(GL_PIXEL_PACK_BUFFER);
        glBindBuffer(GL_PIXEL_PACK_BUFFER, 0);
    }
    glDeleteSync(w.fence);
    s_freePbos.push_back(w.pbo);
}

// Stores the write-backs issued before this frame (all of them with `all`).
static void resolveWriteBacks(bool all) {
    size_t keep = 0;
    for (size_t i = 0; i < s_writeBacks.size(); i++) {
        PendingWriteBack& w = s_writeBacks[i];
        if (!all && !w.cancelled && w.frame >= s_frameNo) s_writeBacks[keep++] = w;
        else resolveWriteBack(w);
    }
    s_writeBacks.resize(keep);
}

// tw x th: the copy's size in texels as the game sees it.
static void writeBackCopy(const void* dest, GLuint tex, int ow, int oh, int tw, int th, const CopyMap& map,
                          uint32_t layout) {
    if (!dest || !copyWriteBackEnabled()) return;
    if (tw < 1 || th < 1) return;
    uint32_t bytes = texLevelBytes(layout, uint32_t(tw), uint32_t(th));
    if (!bytes) return;
    efbCopySetBytes(dest, bytes);
    const int rows = encodeCopy(tex, ow, oh, tw, th, map, layout, bytes);
    const uint32_t readBytes = uint32_t(rows) * 1024;
    if (!asyncReads() || copyVerify()) {
        static std::vector<uint8_t> px;
        px.resize(readBytes);
        glReadPixels(0, 0, 256, rows, GL_RGBA, GL_UNSIGNED_BYTE, px.data());
        if (copyVerify()) verifyEncode(tex, ow, oh, tw, th, map, layout, px.data(), bytes);
        if (!asyncReads()) {
            s_syncReads++;
            storeEncoded(px.data(), dest, bytes);
            return;
        }
    }
    // A copy to the same place supersedes one of this frame; one from an
    // earlier frame (most games copy to the same buffer every frame) is
    // stored first, as the CPU may have read it in between.
    size_t keep = 0;
    for (size_t i = 0; i < s_writeBacks.size(); i++) {
        PendingWriteBack& w = s_writeBacks[i];
        if (w.dest != dest) s_writeBacks[keep++] = w;
        else if (w.frame < s_frameNo) resolveWriteBack(w);
        else {
            w.cancelled = true;
            resolveWriteBack(w);
        }
    }
    s_writeBacks.resize(keep);
    GLuint pbo;
    if (!s_freePbos.empty()) {
        pbo = s_freePbos.back();
        s_freePbos.pop_back();
    } else {
        glGenBuffers(1, &pbo);
    }
    glBindBuffer(GL_PIXEL_PACK_BUFFER, pbo);
    glBufferData(GL_PIXEL_PACK_BUFFER, GLsizeiptr(readBytes), nullptr, GL_STREAM_READ);
    glReadPixels(0, 0, 256, rows, GL_RGBA, GL_UNSIGNED_BYTE, nullptr);
    glBindBuffer(GL_PIXEL_PACK_BUFFER, 0);
    PendingWriteBack w{dest, bytes, hashBytes(dest, bytes), pbo, glFenceSync(GL_SYNC_GPU_COMMANDS_COMPLETE, 0),
                       readBytes, s_frameNo, false, nullptr};
    s_writeBacks.push_back(w);
}

// The GL thread waits for the GPU's copies and reads them as soon as the frame
// that made them is shown, while the game goes on (see gx_glthread.h).
static void bindPack(GLuint pbo, GLint* prev) {  // on the GL thread
    if (prev) glGetIntegerv(GL_PIXEL_PACK_BUFFER_BINDING, prev);
    glBindBuffer(GL_PIXEL_PACK_BUFFER, pbo);
}

static void prefetchWriteBacks() {
    for (PendingWriteBack& w : s_writeBacks) {
        if (w.fetch || w.cancelled) continue;
        WbFetch* f = new WbFetch;
        f->bytes.resize(w.bytes);
        const GLsync fence = w.fence;
        const GLuint pbo = w.pbo;
        const uint32_t n = w.bytes;
        glt::post([=] {
            glClientWaitSync(fence, GL_SYNC_FLUSH_COMMANDS_BIT, 1000000000ull);
            GLint prev = 0;
            bindPack(pbo, &prev);
            if (const void* px = glMapBufferRange(GL_PIXEL_PACK_BUFFER, 0, GLsizeiptr(n), GL_MAP_READ_BIT)) {
                memcpy(f->bytes.data(), px, n);
                f->ok = true;
                glUnmapBuffer(GL_PIXEL_PACK_BUFFER);
            }
            bindPack(GLuint(prev), nullptr);
            glt::signalFlag(f->ready);
        });
        w.fetch = f;
    }
}

static void prefetchPeeks();

// GXPC_SetNativeCopy: copy destinations whose copies keep the game's texel
// size (w x h), whatever the internal resolution. SMS_GX_NATIVE_COPY=0 scales
// them like every other copy.
static std::unordered_map<const void*, std::pair<int, int>> s_nativeCopies;

static bool nativeCopy(const void* dest, int tw, int th) {
    static int on = -1;
    if (on < 0) {
        const char* e = getenv("SMS_GX_NATIVE_COPY");
        on = !(e && e[0] == '0');
    }
    if (!on) return false;
    auto it = s_nativeCopies.find(dest);
    return it != s_nativeCopies.end() && it->second.first == tw && it->second.second == th;
}

static void copyEfb(uint32_t ctrl) {
    GxTimer timer;
    GxTimer tc(&s_copySeconds);
    uint32_t src = g.bp[BP_COPY_SRC_TL], size = g.bp[BP_COPY_SRC_WH];
    int x = int(src & 0x3FF), y = int((src >> 10) & 0x3FF);
    int w = int(size & 0x3FF) + 1, h = int((size >> 10) & 0x3FF) + 1;
    const void* dest = g.copyDest;
    bool disp = (ctrl >> 14) & 1;
    bool clear = (ctrl >> 11) & 1;
    if (traceFile()) traceCopy(disp, x, y, w, h, dest, ctrl);
    // widescreen: a full-width copy takes the whole EFB, others the centred 4:3 part
    const int gx = x;
    int gw = w;
    bool stretched = false;
    if (s_efbW != EFB_W) {
        if (x <= 0 && x + w >= EFB_W) {
            x = 0;
            w = s_efbW;
        } else if (s_stretch2D) {  // a fader's pieces of the frame: stretched like its drawing
            stretched = true;
        } else {
            x += s_ox;
        }
    }
    // its columns in the scaled EFB, and its left edge and width in EFB pixels
    int x0 = scaled(x), x1 = scaled(x + w);
    float fx = float(x), fw = float(w);
    if (s_efbW != EFB_W && !stretched && !(x == 0 && w == s_efbW))
        fx = float(x - s_ox) + pixelAligned(float(s_ox));  // where the centred draws it copies landed
    // a split view's copy takes its part of the frame (the texture keeps its size)
    const int fullOw = x1 - x0, fullOh = scaled(y + h) - scaled(y);
    float fy = float(y), fh = float(h);
    if (s_split.on && !disp) {
        fx = splitX(fx);
        fw *= s_split.sx;
        fy = splitY(fy);
        fh *= s_split.sy;
        x0 = int(floorf(fx * s_scale));
        x1 = int(ceilf((fx + fw) * s_scale));
    }
    if (stretched) {
        // A stretched piece's edges fall inside widened pixels, and its quad
        // covers the scaled columns up to them, so the copy and its clear take
        // those columns too. Taken to whole widened pixels, they went a column
        // past the quad the circle wipe's blur draws its centre cell back with,
        // which left a black line down the opening iris above 1x.
        x0 = int(lroundf(float(x) * s_stretch * s_scale));
        x1 = int(lroundf(float(x + w) * s_stretch * s_scale));
        fx = float(x0) / s_scale;
        fw = float(x1 - x0) / s_scale;
    }
    glDisable(GL_SCISSOR_TEST);
    glDisable(GL_BLEND);
    glDisable(GL_COLOR_LOGIC_OP);
    glDisable(GL_DEPTH_TEST);
    glDisable(GL_CULL_FACE);
    glDisable(GL_CLIP_DISTANCE0);
    glDisable(GL_CLIP_DISTANCE0 + 1);
    glDisable(GL_CLIP_DISTANCE0 + 2);
    glColorMask(GL_TRUE, GL_TRUE, GL_TRUE, GL_TRUE);

    if (disp) {
        Xfb& xfb = s_xfbs[dest];
        const int y0 = scaled(y), sw = x1 - x0, sh = scaled(y + h) - y0;
        if (!xfb.tex || xfb.w != sw || xfb.h != sh) {
            if (!xfb.tex) glGenTextures(1, &xfb.tex);
            glBindTexture(GL_TEXTURE_2D, xfb.tex);
            glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA8, sw, sh, 0, GL_RGBA, GL_UNSIGNED_BYTE, nullptr);
            glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_LINEAR);
            glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
            xfb.w = sw;
            xfb.h = sh;
        }
        glBindFramebuffer(GL_READ_FRAMEBUFFER, efbReadFbo(x0, y0, x0 + sw, y0 + sh, GL_COLOR_BUFFER_BIT));
        glBindFramebuffer(GL_DRAW_FRAMEBUFFER, s_tmpFbo);
        glFramebufferTexture2D(GL_DRAW_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, xfb.tex, 0);
        glBlitFramebuffer(x0, y0, x0 + sw, y0 + sh, 0, 0, sw, sh, GL_COLOR_BUFFER_BIT, GL_NEAREST);
        s_lastXfb = dest;
        s_stats.efbCopies++;
    } else {
        uint32_t fmt = ((ctrl >> 3) & 1) << 3 | ((ctrl >> 4) & 7);
        bool intensity = ((ctrl >> 15) & 3) == 3;
        bool zcopy = (g.bp[BP_PE_CONTROL] & 7) == 3;
        bool half = (ctrl >> 9) & 1;
        int ow = fullOw, oh = fullOh;
        if (half) {
            ow /= 2;
            oh /= 2;
        }
        int tw = half ? gw / 2 : gw, th = half ? h / 2 : h;
        // Delfino's goop: the copy takes the EFB pixel under each texel's
        // centre, the one a 1x EFB has (u_src below), and so stays the small
        // texture whose filtering the goop's drawing smooths its edges with.
        if (nativeCopy(dest, tw, th)) {
            ow = tw;
            oh = th;
        }
        if (ow < 1) ow = 1;
        if (oh < 1) oh = 1;
        int cw = 0, chh = 0;
        GLuint tex = efbCopyLookup(dest, &cw, &chh);
        if (!tex || cw != ow || chh != oh) {
            if (!tex) glGenTextures(1, &tex);
            glBindTexture(GL_TEXTURE_2D, tex);
            glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA8, ow, oh, 0, GL_RGBA, GL_UNSIGNED_BYTE, nullptr);
            glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_BASE_LEVEL, 0);
            glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAX_LEVEL, 0);
        }
        uint32_t mode = fmt | (intensity ? 16u : 0u) | (zcopy ? 32u : 0u);
        efbCopyRegister(dest, tex, ow, oh, mode);
        // s_efbColor (s_efbDepth for depth copies), sampled below, holds the current EFB
        efbReadFbo(x0, int(floorf(fy * s_scale)), x1, int(ceilf((fy + fh) * s_scale)), zcopy ? GL_DEPTH_BUFFER_BIT : GL_COLOR_BUFFER_BIT);
        glBindFramebuffer(GL_FRAMEBUFFER, s_tmpFbo);
        glFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, tex, 0);
        glViewport(0, 0, ow, oh);
        glUseProgram(s_copyProg);
        glActiveTexture(GL_TEXTURE1);
        glBindTexture(GL_TEXTURE_2D, s_efbDepth);
        glActiveTexture(GL_TEXTURE0);
        glBindTexture(GL_TEXTURE_2D, s_efbColor);
        float rect[4] = {fx / float(s_efbW), fy / EFB_H, fw / float(s_efbW), fh / EFB_H};
        glUniform4fv(s_copyURect, 1, rect);
        // the copy's rectangle in EFB pixels (the scaled EFB is scaled(s_efbW) x scaled(EFB_H) of them)
        const float pxX = float(scaled(s_efbW)) / float(s_efbW), pxY = float(scaled(EFB_H)) / EFB_H;
        const float left = fx * pxX, top = fy * pxY, across = fw * pxX, down = fh * pxY;
        const float src[4] = {left, top, half ? 0.0f : across / float(ow), down / float(oh)};
        glUniform4fv(s_copyUSrc, 1, src);
        const CopyMap map{left - floorf(left), top - floorf(top), across / float(tw), down / float(th),
                          across / float(ow), down / float(oh)};
        glUniform1i(s_copyUMode, GLint(mode));
        glUniform1i(s_copyUAlphaOne, (g.bp[BP_PE_CONTROL] & 7) != 1);
        glBindVertexArray(s_copyVao);
        glDrawArrays(GL_TRIANGLE_STRIP, 0, 4);
        glBindVertexArray(s_vao);
        s_stats.efbCopies++;
        writeBackCopy(dest, tex, ow, oh, tw, th, map, copyLayout(fmt, zcopy));
    }
    if (clear) {
        // The clear also takes the columns a scissor of the copied rectangle
        // gives the draws it copies: the scissor is rounded out to whole EFB
        // pixels after centring and splitting, and a pass's geometry reaches
        // it past its viewport. Left out, those columns kept the pass's colour
        // and depth, and the frame drawn after it failed the depth test there:
        // the water's 256x256 mirror view left a line at each of its edges in
        // the sky (two per view in split-screen co-op, one at some widescreen
        // sizes and fractional resolutions).
        int cx0 = x0, cx1 = x1;
        if (!disp && !stretched) {
            int l = gx, lw = gw;
            XMap m;
            m.b = pixelAligned(float(s_ox));  // where a centred draw lands (drawXMap)
            scissorColumns(l, lw, m);
            cx0 = std::min(cx0, scaled(l));
            cx1 = std::max(cx1, scaled(l + lw));
        }
        if (s_split.on && !disp) clearRect(cx0, cx1, int(floorf(fy)), int(ceilf(fy + fh)) - int(floorf(fy)));
        else clearRect(cx0, cx1, y, h);
    }
    glBindFramebuffer(GL_FRAMEBUFFER, s_efbFbo);
    if (clear) s_drawGen++;
    if (disp) {
        resolveWriteBacks(false);
        hiresEndFrame();
        s_frameNo++;
        g_displayFrames++;
        traceFrameAdvance();
        statsFrame();
        hitchFrame();
        shaderWarmFrame();
        firstPlayNotice();
        s_lastFrameStats = s_stats;
        s_stats.draws = s_stats.vertices = s_stats.efbCopies = 0;
    }
}

void executeCopy(uint32_t ctrl) {
    if (!s_ready) return;
    flushBatch();
    glcInvalidate();  // copies, clears and write-backs set GL state directly
    pixMetricPause();
    struct Resume { ~Resume() { pixMetricResume(); } } resume;
    const void* dest = g.copyDest;
    bool disp = (ctrl >> 14) & 1;
    copyEfb(ctrl);
    if (disp) pixMetricFrameShown();
    // presenting (the hook) is timed apart from sms_gx: GXPC_GetTimes
    if (disp && g_displayCopyHook) g_displayCopyHook(dest);
    if (disp && glt::active()) {  // the frame is shown: the GL thread reads its results (see gx_glthread.h)
        prefetchWriteBacks();
        prefetchPeeks();
        prefetchMetrics();
    }
}

// GXPC_SetObjectTint: the colour of the draws now, 0 none. A batch keeps one.
static uint32_t s_objectTint = 0;
uint32_t objectTintNow() { return s_objectTint; }

}  // namespace gx

using namespace gx;

extern "C" {

int GXPC_Init(GXPCGetProcFn getProc, float efbScale) {
    if (!gl::load(getProc)) return 0;
    resetState();
    rendererInit(efbScale);
    hiresEnabled();  // immutable index/format support published before loader threads run
    return glCheckFramebufferStatus(GL_FRAMEBUFFER) == GL_FRAMEBUFFER_COMPLETE;
}

void GXPC_PrefetchResource(const void* data, uint32_t size, const char* name) {
    hiresPrefetchResource(data, size, name);
}

void GXPC_PreloadTextures(void) {
    if (!s_ready) return;
    flushBatch();
    glcInvalidate();
    hiresPreload();
}

void GXPC_PrepareStage(int stage) {
    if (!s_ready) return;
    flushBatch();
    glcInvalidate();
    shaderPrepareStage(stage);
    hiresPreload();
}

void GXPC_Shutdown(void) {
    if (!s_ready) return;
    textureShutdown();
    shaderShutdown();
    for (int i = 0; i < OVERLAY_SLOTS; i++) {
        if (s_overlayTex[i]) glDeleteTextures(1, &s_overlayTex[i]);
        s_overlayTex[i] = 0;
        s_overlayW[i] = s_overlayH[i] = 0;
    }
    if (s_overlayProg) glDeleteProgram(s_overlayProg);
    s_overlayProg = 0;
    invalidateOverlay();
    for (auto& kv : s_xfbs) glDeleteTextures(1, &kv.second.tex);
    s_xfbs.clear();
    s_ready = false;
    releaseGlThread();
}

void GXPC_InvalidateRange(const void* p, uint32_t size) {
    memoryWritten(p, size);
    if (copyWriteBackEnabled()) textureCpuWrote(p, size);
    else textureInvalidateRange(p, size);
}

}  // extern "C"

namespace gx {
// GXPeekARGB/GXPeekZ: the sun's lens-flare test peeks 17 depths a frame and
// Mario's occlusion test one colour. Peeks with no drawing in between form a
// group; the first peek of a group starts an asynchronous read of the whole
// buffer, and the group is answered from the same group's read one frame
// earlier (synchronously the first time a group appears).
enum { kPeekGroups = 8 };
struct PeekSnap {
    GLuint pbo = 0;
    GLsync fence = 0;
    uint32_t frame = ~0u;
    const uint8_t* map = nullptr;
    // the GL thread's mapping of it (prefetchPeeks), handed over through ready
    bool fetching = false;
    std::atomic<int> ready{0};
    const uint8_t* fetched = nullptr;
};
static PeekSnap s_peek[2][kPeekGroups][2];  // [frame parity][group][colour, depth]
static uint32_t s_peekDrawGen = ~0u, s_peekFrame = ~0u, s_peekIssued = 0;
static int s_peekGroup = -1;

// A snapshot the GL thread mapped (prefetchPeeks): its mapping, once ready.
static void takeFetchedPeek(PeekSnap& p) {
    if (!p.fetching) return;
    {
        GxTimer tw(&s_waitSeconds);
        glt::waitFlag(p.ready);
    }
    p.map = p.fetched;
    p.fetching = false;
}

// Maps the snapshots of the frame just shown on the GL thread, which waits
// for the GPU there instead of the game at its next peek.
static void prefetchPeeks() {
    const uint32_t frame = s_frameNo - 1;
    const GLsizeiptr bytes = GLsizeiptr(s_efbW) * EFB_H * 4;
    for (int gi = 0; gi < kPeekGroups; gi++)
        for (int t = 0; t < 2; t++) {
            PeekSnap& p = s_peek[frame & 1][gi][t];
            if (!p.pbo || p.frame != frame || p.map || p.fetching) continue;
            p.fetching = true;
            p.ready.store(0);
            PeekSnap* ps = &p;
            const GLsync fence = p.fence;
            const GLuint pbo = p.pbo;
            glt::post([=] {
                glClientWaitSync(fence, GL_SYNC_FLUSH_COMMANDS_BIT, 1000000000ull);
                GLint prev = 0;
                bindPack(pbo, &prev);
                ps->fetched = static_cast<const uint8_t*>(glMapBufferRange(GL_PIXEL_PACK_BUFFER, 0, bytes, GL_MAP_READ_BIT));
                bindPack(GLuint(prev), nullptr);
                glt::signalFlag(ps->ready);
            });
        }
}

static uint32_t peekSync(int x, int y, bool depth) {
    glcInvalidate();
    GxTimer tw(&s_waitSeconds);
    s_syncReads++;
    uint32_t v = 0;
    uint8_t px[4] = {0, 0, 0, 0};
    glBindFramebuffer(GL_FRAMEBUFFER, efbReadFbo(scaled(x), scaled(y), scaled(x) + 1, scaled(y) + 1,
                                                 depth ? GL_DEPTH_BUFFER_BIT : GL_COLOR_BUFFER_BIT));
    if (depth) {
        glPixelStorei(GL_PACK_ALIGNMENT, 4);
        glReadPixels(scaled(x), scaled(y), 1, 1, GL_DEPTH_COMPONENT, GL_UNSIGNED_INT, &v);
        return v;
    }
    glPixelStorei(GL_PACK_ALIGNMENT, 1);
    glReadPixels(scaled(x), scaled(y), 1, 1, GL_RGBA, GL_UNSIGNED_BYTE, px);
    return uint32_t(px[0]) | uint32_t(px[1]) << 8 | uint32_t(px[2]) << 16 | uint32_t(px[3]) << 24;
}

// A frame's peek snapshot is read at 1x: the EFB is first blitted (nearest)
// into this buffer, so a read stays 1.3 MiB. At scale 1 too: reading the EFB
// itself into a pixel buffer, while the game goes on drawing into it, garbled
// the whole picture into blocks on Intel's Windows driver (HD 530, 21.20).
static GLuint s_peekFbo, s_peekColor, s_peekDepth;

static GLuint peekSource(bool depth) {
    const GLbitfield bits = depth ? GL_DEPTH_BUFFER_BIT : GL_COLOR_BUFFER_BIT;
    if (!s_peekFbo) {
        glGenRenderbuffers(1, &s_peekColor);
        glBindRenderbuffer(GL_RENDERBUFFER, s_peekColor);
        glRenderbufferStorage(GL_RENDERBUFFER, GL_RGBA8, s_efbW, EFB_H);
        glGenRenderbuffers(1, &s_peekDepth);
        glBindRenderbuffer(GL_RENDERBUFFER, s_peekDepth);
        glRenderbufferStorage(GL_RENDERBUFFER, GL_DEPTH_COMPONENT24, s_efbW, EFB_H);
        glBindRenderbuffer(GL_RENDERBUFFER, 0);
        glGenFramebuffers(1, &s_peekFbo);
        glBindFramebuffer(GL_FRAMEBUFFER, s_peekFbo);
        glFramebufferRenderbuffer(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_RENDERBUFFER, s_peekColor);
        glFramebufferRenderbuffer(GL_FRAMEBUFFER, GL_DEPTH_ATTACHMENT, GL_RENDERBUFFER, s_peekDepth);
    }
    glDisable(GL_SCISSOR_TEST);
    const GLuint src = efbReadFbo(0, 0, INT32_MAX, INT32_MAX, bits);
    glBindFramebuffer(GL_READ_FRAMEBUFFER, src);
    glBindFramebuffer(GL_DRAW_FRAMEBUFFER, s_peekFbo);
    glBlitFramebuffer(0, 0, scaled(s_efbW), scaled(EFB_H), 0, 0, s_efbW, EFB_H, bits, GL_NEAREST);
    return s_peekFbo;
}

// The EFB's width changed: the snapshots (made at the old width, mapped and indexed by it) and the
// buffer they are blitted through go, so no peek is answered from a buffer of another shape. The
// GL thread has run anything it was asked to do with them (see takeFetchedPeek).
static void peekReset() {
    for (auto& parity : s_peek)
        for (auto& group : parity)
            for (PeekSnap& p : group) {
                takeFetchedPeek(p);
                if (p.fence) glDeleteSync(p.fence);
                if (p.pbo) glDeleteBuffers(1, &p.pbo);  // an unmapped buffer is deleted with its mapping
                p.pbo = 0;
                p.fence = 0;
                p.frame = ~0u;
                p.map = p.fetched = nullptr;
            }
    s_peekDrawGen = s_peekFrame = ~0u;
    s_peekIssued = 0;
    s_peekGroup = -1;
    if (s_peekFbo) {
        glDeleteFramebuffers(1, &s_peekFbo);
        glDeleteRenderbuffers(1, &s_peekColor);
        glDeleteRenderbuffers(1, &s_peekDepth);
        s_peekFbo = s_peekColor = s_peekDepth = 0;
    }
}

// Returns the raw texel: RGBA bytes packed little-endian, or the 32-bit depth.
static uint32_t peekRaw(int x, int y, bool depth) {
    // no renderer (SMS_GX_BACKEND=none, or no OpenGL at all): nothing was drawn,
    // so clear colour and the far plane
    if (!s_ready) return depth ? 0xFFFFFF00u : 0;
    if (s_efbW != EFB_W && x >= 0) x = int((float(x) + 0.5f) * s_stretch);  // the game camera's coordinates: stretched
    if (s_split.on && x >= 0 && y >= 0) {  // a split view's: in its part of the frame
        x = int(splitX(float(x)));
        y = int(splitY(float(y) + 0.5f));
    }
    flushBatch();
    glcInvalidate();
    GxTimer tp(&s_peekSeconds);
    if (!asyncReads() || x < 0 || y < 0 || x >= s_efbW || y >= EFB_H) return peekSync(x, y, depth);
    if (s_peekDrawGen != s_drawGen || s_peekFrame != s_frameNo) {
        if (s_peekFrame != s_frameNo) s_peekGroup = -1;
        s_peekGroup++;
        s_peekDrawGen = s_drawGen;
        s_peekFrame = s_frameNo;
        s_peekIssued = 0;
    }
    if (s_peekGroup >= kPeekGroups) return peekSync(x, y, depth);
    const GLsizeiptr bytes = GLsizeiptr(s_efbW) * EFB_H * 4;
    int cur = s_frameNo & 1, t = depth ? 1 : 0;
    if (!(s_peekIssued & (1u << t))) {
        s_peekIssued |= 1u << t;
        PeekSnap& now = s_peek[cur][s_peekGroup][t];
        takeFetchedPeek(now);
        if (!now.pbo) glGenBuffers(1, &now.pbo);
        glBindBuffer(GL_PIXEL_PACK_BUFFER, now.pbo);
        if (now.map) {
            glUnmapBuffer(GL_PIXEL_PACK_BUFFER);
            now.map = nullptr;
        }
        if (now.fence) glDeleteSync(now.fence);
        glBufferData(GL_PIXEL_PACK_BUFFER, bytes, nullptr, GL_STREAM_READ);
        glBindFramebuffer(GL_READ_FRAMEBUFFER, peekSource(depth));
        glPixelStorei(GL_PACK_ALIGNMENT, 4);
        if (depth) glReadPixels(0, 0, s_efbW, EFB_H, GL_DEPTH_COMPONENT, GL_UNSIGNED_INT, nullptr);
        else glReadPixels(0, 0, s_efbW, EFB_H, GL_RGBA, GL_UNSIGNED_BYTE, nullptr);
        glBindBuffer(GL_PIXEL_PACK_BUFFER, 0);
        glBindFramebuffer(GL_FRAMEBUFFER, s_efbFbo);
        now.fence = glFenceSync(GL_SYNC_GPU_COMMANDS_COMPLETE, 0);
        now.frame = s_frameNo;
    }
    PeekSnap& prev = s_peek[cur ^ 1][s_peekGroup][t];
    if (prev.pbo && prev.frame + 1 == s_frameNo) {
        takeFetchedPeek(prev);
        if (!prev.map) {
            GxTimer tw(&s_waitSeconds);
            glClientWaitSync(prev.fence, GL_SYNC_FLUSH_COMMANDS_BIT, 1000000000ull);
            glBindBuffer(GL_PIXEL_PACK_BUFFER, prev.pbo);
            prev.map = static_cast<const uint8_t*>(glMapBufferRange(GL_PIXEL_PACK_BUFFER, 0, bytes, GL_MAP_READ_BIT));
            glBindBuffer(GL_PIXEL_PACK_BUFFER, 0);
        }
        if (prev.map) {
            uint32_t v;
            memcpy(&v, prev.map + (size_t(y) * s_efbW + x) * 4, 4);
            return v;
        }
    }
    return peekSync(x, y, depth);
}

uint32_t peekColor(int x, int y) {
    uint32_t p = peekRaw(x, y, false);
    uint32_t c = (p >> 24) << 24 | (p & 0xFF) << 16 | ((p >> 8) & 0xFF) << 8 | ((p >> 16) & 0xFF);
    if (FILE* f = traceFile()) fprintf(f, "  GXPeekARGB(%d,%d) = %08X\n", x, y, c);
    return c;
}
uint32_t peekZ(int x, int y) {
    uint32_t v = peekRaw(x, y, true);
    if (FILE* f = traceFile()) fprintf(f, "  GXPeekZ(%d,%d) = %06X\n", x, y, v >> 8);
    return v >> 8;
}
}  // namespace gx

static gx::PresentRect s_presentRect{0, 0, 0, 0};
gx::PresentRect gx::lastPresentRect() { return s_presentRect; }

extern "C" {

int GXPC_PresentXFB(const void* xfb, int winW, int winH) {
    flushBatch();
    glcInvalidate();
    if (!xfb) xfb = s_lastXfb;
    auto it = s_xfbs.find(xfb);
    if (it == s_xfbs.end()) return 0;
    const Xfb& x = it->second;
    // letterbox to 4:3, or to the widened aspect
    float aspect = 4.0f / 3.0f * float(s_efbW) / float(EFB_W);
    int vw = winW, vh = winH;
    if (s_post.aspect != 1) {
        if (float(vw) > float(vh) * aspect) vw = int(float(vh) * aspect + 0.5f);
        else vh = int(float(vw) / aspect + 0.5f);
    }
    const int baseH = int(float(x.h) / s_scale + 0.5f);  // the picture's height at the GameCube's resolution
    if (s_post.aspect == 2 && baseH > 0 && vh >= baseH) {
        vh = vh / baseH * baseH;
        vw = int(float(vh) * aspect + 0.5f);
    }
    int ox = (winW - vw) / 2, oy = (winH - vh) / 2;
    s_presentRect = {ox, oy, vw, vh};
    glDisable(GL_SCISSOR_TEST);
    glBindFramebuffer(GL_FRAMEBUFFER, g_presentFbo);
    glColorMask(GL_TRUE, GL_TRUE, GL_TRUE, GL_TRUE);
    glClearColor(0, 0, 0, 1);
    glClear(GL_COLOR_BUFFER_BIT);
    postPresent(x.tex, x.w, x.h, ox, oy, vw, vh);
    glViewport(0, 0, winW, winH);
    // Framebuffer 0 stays bound through the swap: macOS presents nothing
    // (a black window) if an FBO is bound at SDL_GL_SwapWindow.
    // GXPC_EndPresent restores the EFB.
    glBindFramebuffer(GL_FRAMEBUFFER, g_presentFbo);
    memset(&s_stats, 0, sizeof(s_stats));
    return 1;
}

void GXPC_EndPresent(void) {
    if (s_ready) glBindFramebuffer(GL_FRAMEBUFFER, s_efbFbo);
}

void GXPC_ReadEFB(uint8_t* rgba, int* w, int* h) {
    flushBatch();
    glcInvalidate();
    *w = scaled(s_efbW);
    *h = scaled(EFB_H);
    if (!rgba) return;
    glBindFramebuffer(GL_FRAMEBUFFER, efbReadFbo());
    glPixelStorei(GL_PACK_ALIGNMENT, 1);
    glReadPixels(0, 0, *w, *h, GL_RGBA, GL_UNSIGNED_BYTE, rgba);
}

int GXPC_ReadXFB(const void* xfb, uint8_t* rgba, int* w, int* h) {
    flushBatch();
    glcInvalidate();
    if (!xfb) xfb = s_lastXfb;
    auto it = s_xfbs.find(xfb);
    if (it == s_xfbs.end()) return 0;
    *w = it->second.w;
    *h = it->second.h;
    if (!rgba) return 1;
    glBindFramebuffer(GL_FRAMEBUFFER, s_tmpFbo);
    glFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, it->second.tex, 0);
    glPixelStorei(GL_PACK_ALIGNMENT, 1);
    glReadPixels(0, 0, *w, *h, GL_RGBA, GL_UNSIGNED_BYTE, rgba);
    glBindFramebuffer(GL_FRAMEBUFFER, s_efbFbo);
    return 1;
}

void GXPC_GetLastFrameStats(GXPCStats* out) {
    *out = s_lastFrameStats;
    out->shaderCompiles = g_statShaderCompiles;
    out->textureUploads = g_statTexUploads;
}

void GXPC_SetHud(int on) {
    if (!s_hudEdges || s_hud == (on != 0)) return;
    flushBatch();
    s_hud = on != 0;
    s_hudPanes.clear();
    s_hudAnchor = -1.0f;
}

// Anchor on the outermost pane that is a piece, not a container; the batch
// queued so far keeps its mapping when the anchor moves to another side.
static void hudReanchor() {
    float now = -1.0f;
    for (const HudPane& p : s_hudPanes) {
        if (p.x2 - p.x1 < float(EFB_W) * 3 / 4) {
            now = (p.x1 + p.x2) / 2;
            break;
        }
    }
    if (now == s_hudAnchor) return;
    if (now < 0.0f || s_hudAnchor < 0.0f || hudOffset(now) != hudOffset(s_hudAnchor)) flushBatch();
    s_hudAnchor = now;
}

void GXPC_SetObjectTint(uint32_t rgba) {
    if (!(rgba & 0xFF)) rgba = 0;
    if (rgba == s_objectTint) return;
    flushBatch();
    s_objectTint = rgba;
}

void GXPC_HudPaneBegin(float x1, float x2) {
    if (!s_hud) return;
    s_hudPanes.push_back({std::min(x1, x2), std::max(x1, x2)});
    hudReanchor();
}

void GXPC_HudPaneEnd(void) {
    if (!s_hud || s_hudPanes.empty()) return;
    s_hudPanes.pop_back();
    hudReanchor();
}

// whether each open GXPC_HudPieceBegin found the HUD already being drawn
static std::vector<bool> s_hudPieceInHud;

void GXPC_HudPieceBegin(float x1, float x2) {
    if (!s_hudEdges) return;
    s_hudPieceInHud.push_back(s_hud);
    GXPC_SetHud(1);
    GXPC_HudPaneBegin(x1, x2);
}

void GXPC_HudPieceEnd(void) {
    if (!s_hudEdges || s_hudPieceInHud.empty()) return;
    GXPC_HudPaneEnd();
    if (!s_hudPieceInHud.back()) GXPC_SetHud(0);
    s_hudPieceInHud.pop_back();
}

void GXPC_SetSplitView(int on, float x, float y, float w, float h) {
    flushBatch();
    s_split.on = on != 0;
    s_split.x = x * float(s_efbW);
    s_split.y = y * 448.0f;  // the game's frame: the EFB's top 448 lines
    s_split.sx = w > 0.0f ? w : 1.0f;
    s_split.sy = h > 0.0f ? h : 1.0f;
}

void GXPC_SetStretch2D(int on) {
    if (s_efbW == EFB_W || s_stretch2D == (on != 0)) return;
    flushBatch();  // what was queued keeps its own mapping
    s_stretch2D = on != 0;
}

void GXPC_SetNativeCopy(const void* dest, int w, int h) {
    if (w > 0 && h > 0) s_nativeCopies[dest] = {w, h};
    else s_nativeCopies.erase(dest);
}

void GXPC_SetWide2D(int on) {
    if (s_efbW == EFB_W || s_wide2D == (on != 0)) return;
    flushBatch();
    s_wide2D = on != 0;
}

void GXPC_SetWidescreen(float widthOver43) {
    if (s_ready) return;  // the EFB size is fixed once it exists
    s_wide = widthOver43 > 1.0f ? widthOver43 : 1.0f;
}
float GXPC_GetWidescreen(void) { return s_wide; }

double GXPC_GxSeconds(void) { return s_gxSeconds + g_decodeSeconds; }

void GXPC_GetTimes(GXPCTimes* out) {
    out->gx = s_gxSeconds + g_decodeSeconds;
    out->vertices = g_decodeSeconds;
    out->draws = g_flushSeconds - s_texSeconds;
    out->textures = s_texSeconds;
    out->copies = s_copySeconds;
    out->peeks = s_peekSeconds;
    out->gpuWait = s_waitSeconds;
    if (glt::active()) {
        // waiting for the GL thread (the driver's work for the frame) counts as
        // waiting for the GPU; the waits inside sms_gx's timed parts are in gx
        // already, the one before presenting is added, presenting itself is not
        out->gx += g_presentDrain;
        out->gpuWait = glt::waitedSeconds() - g_presentWaited + g_presentDrain;
    }
    out->present = g_presentSeconds;
    out->swap = g_swapSeconds;
    out->idle = s_idleClock ? s_idleClock() : 0;
}

void GXPC_SetDetailedTimers(int on) { g_gxStats = on || statsEnv(); }
void GXPC_SetIdleClock(double (*idleSeconds)(void)) { s_idleClock = idleSeconds; }

void GXPC_DrawOverlay(const uint8_t* rgba, int w, int h, int x, int y, int scale, int winW, int winH) {
    drawOverlayPanel(OVERLAY_DEBUG, rgba, w, h, x, y, scale, winW, winH);
}

}  // extern "C"

// SMS_WINDOW_SHOTS=frame,frame,...: the window as it is shown, with the menus
// drawn over the game, at those GX frames (GXPC_FrameCount), written to
// SMS_SHOT_DIR (default "shots") as window<frame>.ppm. The XFB captures
// (SMS_SHOTS) have the game's picture only.
void gx::captureWindow(uint32_t frame, int w, int h) {
    static std::vector<uint32_t> frames;
    static bool parsed = false;
    if (!parsed) {
        parsed = true;
        if (const char* e = getenv("SMS_WINDOW_SHOTS"))
            for (const char* p = e; *p;) {
                frames.push_back(uint32_t(strtoul(p, const_cast<char**>(&p), 10)));
                while (*p == ',' || *p == ' ') p++;
            }
    }
    if (w <= 0 || h <= 0 || std::find(frames.begin(), frames.end(), frame) == frames.end()) return;
    std::vector<uint8_t> px(size_t(w) * h * 4);
    glBindFramebuffer(GL_READ_FRAMEBUFFER, 0);
    glReadPixels(0, 0, w, h, GL_RGBA, GL_UNSIGNED_BYTE, px.data());
    const char* dir = getenv("SMS_SHOT_DIR");
    char path[1024];
    snprintf(path, sizeof path, "%s/window%05u.ppm", dir ? dir : "shots", frame);
    if (FILE* f = fopen(path, "wb")) {
        fprintf(f, "P6\n%d %d\n255\n", w, h);
        for (int y = h - 1; y >= 0; y--)  // GL's rows go bottom up
            for (int x = 0; x < w; x++) fwrite(&px[(size_t(y) * w + x) * 4], 1, 3, f);
        fclose(f);
        fprintf(stderr, "[sms_gx] captured the window at frame %u -> %s\n", frame, path);
    }
}

void gx::drawOverlayPanel(OverlaySlot slot, const uint8_t* rgba, int w, int h, int x, int y, int scale, int winW, int winH) {
    if (!s_ready || w <= 0 || h <= 0) return;
    if (!rgba && (!s_overlayTex[slot] || w != s_overlayW[slot] || h != s_overlayH[slot])) return;
    flushBatch();
    glcInvalidate();
    // glBlitFramebuffer ignores alpha, so draw the panel with source-alpha blending.
    if (!s_overlayProg) {
        static const char* vs = R"(#version 330 core
uniform vec4 u_rect;
uniform vec2 u_window;
out vec2 v_uv;
void main() {
    vec2 p = vec2(float(gl_VertexID & 1), float(gl_VertexID >> 1));
    v_uv = vec2(p.x, 1.0 - p.y);
    gl_Position = vec4((u_rect.xy + p * u_rect.zw) / u_window * 2.0 - 1.0, 0.0, 1.0);
}
)";
        static const char* fs = R"(#version 330 core
uniform sampler2D u_color;
in vec2 v_uv;
out vec4 o_color;
void main() { o_color = texture(u_color, v_uv); }
)";
        s_overlayProg = compileProgram(vs, fs);
        s_overlayRect = glGetUniformLocation(s_overlayProg, "u_rect");
        s_overlayWindow = glGetUniformLocation(s_overlayProg, "u_window");
    }
    GLint activeUnit = 0, boundTex = 0, rowLength = 0, unpackAlign = 4;
    GLint program = 0, vao = 0, drawFbo = 0, viewport[4], colorMask[4];
    GLint blend = 0, depth = 0, stencil = 0, cull = 0, scissor = 0, logic = 0, clip0 = 0, clip1 = 0, clip2 = 0;
    GLint srcRGB = 0, dstRGB = 0, srcAlpha = 0, dstAlpha = 0, eqRGB = 0, eqAlpha = 0;
    glGetIntegerv(GL_ACTIVE_TEXTURE, &activeUnit);
    glActiveTexture(GL_TEXTURE0);
    glGetIntegerv(GL_TEXTURE_BINDING_2D, &boundTex);
    glGetIntegerv(GL_UNPACK_ROW_LENGTH, &rowLength);
    glGetIntegerv(GL_UNPACK_ALIGNMENT, &unpackAlign);
    glGetIntegerv(GL_CURRENT_PROGRAM, &program);
    glGetIntegerv(GL_VERTEX_ARRAY_BINDING, &vao);
    glGetIntegerv(GL_DRAW_FRAMEBUFFER_BINDING, &drawFbo);
    glGetIntegerv(GL_VIEWPORT, viewport);
    glGetIntegerv(GL_COLOR_WRITEMASK, colorMask);
    glGetIntegerv(GL_BLEND, &blend);
    glGetIntegerv(GL_DEPTH_TEST, &depth);
    glGetIntegerv(GL_STENCIL_TEST, &stencil);
    glGetIntegerv(GL_CULL_FACE, &cull);
    glGetIntegerv(GL_SCISSOR_TEST, &scissor);
    glGetIntegerv(GL_COLOR_LOGIC_OP, &logic);
    glGetIntegerv(GL_CLIP_DISTANCE0, &clip0);
    glGetIntegerv(GL_CLIP_DISTANCE1, &clip1);
    glGetIntegerv(GL_CLIP_DISTANCE2, &clip2);
    glGetIntegerv(GL_BLEND_SRC_RGB, &srcRGB);
    glGetIntegerv(GL_BLEND_DST_RGB, &dstRGB);
    glGetIntegerv(GL_BLEND_SRC_ALPHA, &srcAlpha);
    glGetIntegerv(GL_BLEND_DST_ALPHA, &dstAlpha);
    glGetIntegerv(GL_BLEND_EQUATION_RGB, &eqRGB);
    glGetIntegerv(GL_BLEND_EQUATION_ALPHA, &eqAlpha);
    glPixelStorei(GL_UNPACK_ROW_LENGTH, 0);
    glPixelStorei(GL_UNPACK_ALIGNMENT, 4);
    if (!s_overlayTex[slot]) {
        glGenTextures(1, &s_overlayTex[slot]);
        glBindTexture(GL_TEXTURE_2D, s_overlayTex[slot]);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_NEAREST);
    } else {
        glBindTexture(GL_TEXTURE_2D, s_overlayTex[slot]);
    }
    if (rgba) {
        if (w != s_overlayW[slot] || h != s_overlayH[slot]) {
            glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA8, w, h, 0, GL_RGBA, GL_UNSIGNED_BYTE, rgba);
            s_overlayW[slot] = w;
            s_overlayH[slot] = h;
        } else {
            glTexSubImage2D(GL_TEXTURE_2D, 0, 0, 0, w, h, GL_RGBA, GL_UNSIGNED_BYTE, rgba);
        }
    }
    glDisable(GL_SCISSOR_TEST);
    glDisable(GL_DEPTH_TEST);
    glDisable(GL_STENCIL_TEST);
    glDisable(GL_CULL_FACE);
    glDisable(GL_COLOR_LOGIC_OP);
    glDisable(GL_CLIP_DISTANCE0);
    glDisable(GL_CLIP_DISTANCE1);
    glDisable(GL_CLIP_DISTANCE2);
    glEnable(GL_BLEND);
    glBlendEquationSeparate(GL_FUNC_ADD, GL_FUNC_ADD);
    glBlendFuncSeparate(GL_SRC_ALPHA, GL_ONE_MINUS_SRC_ALPHA, GL_ONE, GL_ONE_MINUS_SRC_ALPHA);
    glColorMask(GL_TRUE, GL_TRUE, GL_TRUE, GL_TRUE);
    glBindFramebuffer(GL_DRAW_FRAMEBUFFER, g_presentFbo);
    glViewport(0, 0, winW, winH);
    glUseProgram(s_overlayProg);
    glUniform1i(glGetUniformLocation(s_overlayProg, "u_color"), 0);
    glBindVertexArray(s_copyVao);
    float rect[4] = {float(x), float(winH - y - h * scale), float(w * scale), float(h * scale)};
    float window[2] = {float(winW), float(winH)};
    glUniform4fv(s_overlayRect, 1, rect);
    glUniform2fv(s_overlayWindow, 1, window);
    glDrawArrays(GL_TRIANGLE_STRIP, 0, 4);
    glBindTexture(GL_TEXTURE_2D, GLuint(boundTex));
    glActiveTexture(GLenum(activeUnit));
    glPixelStorei(GL_UNPACK_ROW_LENGTH, rowLength);
    glPixelStorei(GL_UNPACK_ALIGNMENT, unpackAlign);
    glBindVertexArray(GLuint(vao));
    glUseProgram(GLuint(program));
    glBindFramebuffer(GL_DRAW_FRAMEBUFFER, GLuint(drawFbo));
    glViewport(viewport[0], viewport[1], viewport[2], viewport[3]);
    glBlendFuncSeparate(GLenum(srcRGB), GLenum(dstRGB), GLenum(srcAlpha), GLenum(dstAlpha));
    glBlendEquationSeparate(GLenum(eqRGB), GLenum(eqAlpha));
    glColorMask(colorMask[0], colorMask[1], colorMask[2], colorMask[3]);
    if (!blend) glDisable(GL_BLEND);
    if (depth) glEnable(GL_DEPTH_TEST);
    if (stencil) glEnable(GL_STENCIL_TEST);
    if (cull) glEnable(GL_CULL_FACE);
    if (scissor) glEnable(GL_SCISSOR_TEST);
    if (logic) glEnable(GL_COLOR_LOGIC_OP);
    if (clip0) glEnable(GL_CLIP_DISTANCE0);
    if (clip1) glEnable(GL_CLIP_DISTANCE1);
    if (clip2) glEnable(GL_CLIP_DISTANCE2);
}

extern "C" {

void GXPC_GetStats(GXPCStats* out) {
    *out = s_stats;
    out->shaderCompiles = g_statShaderCompiles;
    out->textureUploads = g_statTexUploads;
}

}  // extern "C"

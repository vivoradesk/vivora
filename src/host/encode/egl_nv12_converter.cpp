// SPDX-FileCopyrightText: 2026 Andrii Myronov
// SPDX-License-Identifier: AGPL-3.0-or-later

#ifdef VIVORA_LINUX

#include "host/encode/egl_nv12_converter.h"
#include "common/utils/log.h"

#include <va/va.h>
#include <va/va_drmcommon.h>

#include <dlfcn.h>
#include <fcntl.h>
#include <unistd.h>

#include <cstring>
#include <string>
#include <vector>

// The EGL / GLES entry points are resolved at runtime and the handful of
// types and enums used here are spelled out below, so the build needs no
// EGL, GLES or GBM development headers (the Debian 11 release container
// doesn't carry them) and the binary has no link-time dependency on them.

namespace vivora::host {

namespace {
constexpr const char* TAG = "EGLCONV";

// ---- EGL ----
using EGLDisplay = void*;
using EGLContext = void*;
using EGLConfig  = void*;
using EGLSurface = void*;
using EGLImage   = void*;
using EGLClientBuffer = void*;
using EGLint     = int32_t;
using EGLBoolean = unsigned int;
using EGLenum    = unsigned int;

constexpr EGLint  kEGL_NONE                     = 0x3038;
constexpr EGLint  kEGL_EXTENSIONS               = 0x3055;
constexpr EGLint  kEGL_WIDTH                    = 0x3057;
constexpr EGLint  kEGL_HEIGHT                   = 0x3056;
constexpr EGLenum kEGL_OPENGL_ES_API            = 0x30A0;
constexpr EGLint  kEGL_CONTEXT_MAJOR_VERSION    = 0x3098;
constexpr EGLint  kEGL_CONTEXT_MINOR_VERSION    = 0x30FB;
constexpr EGLenum kEGL_PLATFORM_GBM_KHR         = 0x31D7;
constexpr EGLenum kEGL_LINUX_DMA_BUF_EXT        = 0x3270;
constexpr EGLint  kEGL_LINUX_DRM_FOURCC_EXT     = 0x3271;
constexpr EGLint  kEGL_DMA_BUF_PLANE0_FD_EXT    = 0x3272;
constexpr EGLint  kEGL_DMA_BUF_PLANE0_OFFSET_EXT = 0x3273;
constexpr EGLint  kEGL_DMA_BUF_PLANE0_PITCH_EXT = 0x3274;
constexpr EGLint  kEGL_DMA_BUF_PLANE0_MODIFIER_LO_EXT = 0x3443;
constexpr EGLint  kEGL_DMA_BUF_PLANE0_MODIFIER_HI_EXT = 0x3444;

using PFN_eglGetProcAddress   = void* (*)(const char*);
using PFN_eglGetError         = EGLint (*)();
using PFN_eglGetPlatformDisplay = EGLDisplay (*)(EGLenum, void*, const EGLint*);
using PFN_eglInitialize       = EGLBoolean (*)(EGLDisplay, EGLint*, EGLint*);
using PFN_eglTerminate        = EGLBoolean (*)(EGLDisplay);
using PFN_eglQueryString      = const char* (*)(EGLDisplay, EGLint);
using PFN_eglBindAPI          = EGLBoolean (*)(EGLenum);
using PFN_eglCreateContext    = EGLContext (*)(EGLDisplay, EGLConfig, EGLContext, const EGLint*);
using PFN_eglDestroyContext   = EGLBoolean (*)(EGLDisplay, EGLContext);
using PFN_eglMakeCurrent      = EGLBoolean (*)(EGLDisplay, EGLSurface, EGLSurface, EGLContext);
using PFN_eglCreateImageKHR   = EGLImage (*)(EGLDisplay, EGLContext, EGLenum, EGLClientBuffer, const EGLint*);
using PFN_eglDestroyImageKHR  = EGLBoolean (*)(EGLDisplay, EGLImage);

// ---- GLES ----
using GLuint   = unsigned int;
using GLint    = int;
using GLenum   = unsigned int;
using GLsizei  = int;
using GLchar   = char;
using GLfloat  = float;
using GLubyte  = unsigned char;
using GLboolean = unsigned char;
using GLbitfield = unsigned int;

constexpr GLenum kGL_EXTENSIONS          = 0x1F03;
constexpr GLenum kGL_RENDERER            = 0x1F01;
constexpr GLenum kGL_TEXTURE_2D          = 0x0DE1;
constexpr GLenum kGL_TEXTURE_EXTERNAL_OES = 0x8D65;
constexpr GLenum kGL_TEXTURE0            = 0x84C0;
constexpr GLenum kGL_TEXTURE_MIN_FILTER  = 0x2801;
constexpr GLenum kGL_TEXTURE_MAG_FILTER  = 0x2800;
constexpr GLenum kGL_TEXTURE_WRAP_S      = 0x2802;
constexpr GLenum kGL_TEXTURE_WRAP_T      = 0x2803;
constexpr GLint  kGL_LINEAR              = 0x2601;
constexpr GLint  kGL_NEAREST             = 0x2600;
constexpr GLint  kGL_CLAMP_TO_EDGE       = 0x812F;
constexpr GLenum kGL_FRAMEBUFFER         = 0x8D40;
constexpr GLenum kGL_COLOR_ATTACHMENT0   = 0x8CE0;
constexpr GLenum kGL_FRAMEBUFFER_COMPLETE = 0x8CD5;
constexpr GLenum kGL_VERTEX_SHADER       = 0x8B31;
constexpr GLenum kGL_FRAGMENT_SHADER     = 0x8B30;
constexpr GLenum kGL_COMPILE_STATUS      = 0x8B81;
constexpr GLenum kGL_LINK_STATUS         = 0x8B82;
constexpr GLenum kGL_TRIANGLES           = 0x0004;
constexpr GLenum kGL_BLEND               = 0x0BE2;
constexpr GLenum kGL_DEPTH_TEST          = 0x0B71;
constexpr GLenum kGL_NO_ERROR            = 0;

struct Gl {
    void (*GenTextures)(GLsizei, GLuint*);
    void (*DeleteTextures)(GLsizei, const GLuint*);
    void (*BindTexture)(GLenum, GLuint);
    void (*TexParameteri)(GLenum, GLenum, GLint);
    void (*ActiveTexture)(GLenum);
    void (*EGLImageTargetTexture2DOES)(GLenum, void*);
    void (*GenFramebuffers)(GLsizei, GLuint*);
    void (*DeleteFramebuffers)(GLsizei, const GLuint*);
    void (*BindFramebuffer)(GLenum, GLuint);
    void (*FramebufferTexture2D)(GLenum, GLenum, GLenum, GLuint, GLint);
    GLenum (*CheckFramebufferStatus)(GLenum);
    GLuint (*CreateShader)(GLenum);
    void (*ShaderSource)(GLuint, GLsizei, const GLchar* const*, const GLint*);
    void (*CompileShader)(GLuint);
    void (*GetShaderiv)(GLuint, GLenum, GLint*);
    void (*GetShaderInfoLog)(GLuint, GLsizei, GLsizei*, GLchar*);
    void (*DeleteShader)(GLuint);
    GLuint (*CreateProgram)();
    void (*AttachShader)(GLuint, GLuint);
    void (*LinkProgram)(GLuint);
    void (*GetProgramiv)(GLuint, GLenum, GLint*);
    void (*GetProgramInfoLog)(GLuint, GLsizei, GLsizei*, GLchar*);
    void (*DeleteProgram)(GLuint);
    void (*UseProgram)(GLuint);
    GLint (*GetUniformLocation)(GLuint, const GLchar*);
    void (*Uniform1i)(GLint, GLint);
    void (*Viewport)(GLint, GLint, GLsizei, GLsizei);
    void (*Disable)(GLenum);
    void (*DrawArrays)(GLenum, GLint, GLsizei);
    void (*Finish)();
    GLenum (*GetError)();
    const GLubyte* (*GetString)(GLenum);
};

// One oversized triangle covering the viewport; no vertex buffers needed
// (GLES 3 has a default vertex array).  v_uv runs 0..1 across the target,
// and both the source texture and the targets keep memory row 0 at v=0,
// so nothing is flipped.
const char* kVertexShader = R"(#version 300 es
out vec2 v_uv;
void main() {
    vec2 p = vec2(float((gl_VertexID & 1) << 2), float((gl_VertexID & 2) << 1));
    v_uv = p * 0.5;
    gl_Position = vec4(p - 1.0, 0.0, 1.0);
}
)";

// BT.601 limited range, the matrix swscale uses on the shared-memory path.
const char* kLumaShader = R"(#version 300 es
#extension GL_OES_EGL_image_external_essl3 : require
precision highp float;
uniform samplerExternalOES src;
in vec2 v_uv;
out vec4 o;
void main() {
    vec3 c = texture(src, v_uv).rgb;
    float y = dot(c, vec3(0.299, 0.587, 0.114));
    o = vec4(y * (219.0 / 255.0) + 16.0 / 255.0, 0.0, 0.0, 1.0);
}
)";

// Each chroma texel sits on the corner shared by a 2x2 block of source
// pixels; with linear filtering a single fetch there averages all four.
// GR88 keeps R in the first byte, so R=Cb, G=Cr is NV12's U,V order.
const char* kChromaShader = R"(#version 300 es
#extension GL_OES_EGL_image_external_essl3 : require
precision highp float;
uniform samplerExternalOES src;
in vec2 v_uv;
out vec4 o;
void main() {
    vec3 c = texture(src, v_uv).rgb;
    float u = dot(c, vec3(-0.168736, -0.331264, 0.5));
    float v = dot(c, vec3(0.5, -0.418688, -0.081312));
    o = vec4(u * (224.0 / 255.0) + 128.0 / 255.0,
             v * (224.0 / 255.0) + 128.0 / 255.0, 0.0, 1.0);
}
)";

constexpr uint64_t kModInvalid = 0x00ffffffffffffffULL;

bool has_ext(const char* list, const char* name) {
    if (!list) return false;
    const size_t n = std::strlen(name);
    for (const char* p = list; (p = std::strstr(p, name)) != nullptr; p += n) {
        const bool start = (p == list) || p[-1] == ' ';
        const bool end   = p[n] == '\0' || p[n] == ' ';
        if (start && end) return true;
    }
    return false;
}

// Imports are cached per PipeWire buffer and per pool surface; past this the
// cache isn't being invalidated and is better flushed than grown.
constexpr size_t kMaxCached = 16;
} // namespace

struct EglNv12Converter::Impl {
    void* egl_lib = nullptr;
    void* gbm_lib = nullptr;
    int   drm_fd  = -1;
    void* gbm_dev = nullptr;
    void (*gbm_device_destroy)(void*) = nullptr;

    PFN_eglGetProcAddress  GetProcAddress = nullptr;
    PFN_eglGetError        GetError = nullptr;
    PFN_eglInitialize      Initialize = nullptr;
    PFN_eglTerminate       Terminate = nullptr;
    PFN_eglQueryString     QueryString = nullptr;
    PFN_eglBindAPI         BindAPI = nullptr;
    PFN_eglCreateContext   CreateContext = nullptr;
    PFN_eglDestroyContext  DestroyContext = nullptr;
    PFN_eglMakeCurrent     MakeCurrent = nullptr;
    PFN_eglCreateImageKHR  CreateImage = nullptr;
    PFN_eglDestroyImageKHR DestroyImage = nullptr;
    Gl gl{};

    EGLDisplay dpy = nullptr;
    EGLContext ctx = nullptr;
    bool has_modifiers = false;
    VADisplay va = nullptr;

    GLuint prog_y = 0, prog_uv = 0;

    struct Source {
        int fd = -1;
        uint32_t offset = 0, stride = 0, drm_format = 0;
        uint64_t modifier = 0;
        EGLImage image = nullptr;
        GLuint tex = 0;
    };
    std::vector<Source> sources;
    uint32_t sources_generation = 0;

    struct Target {
        uint32_t surface = 0;
        EGLImage image[2] = {nullptr, nullptr};
        GLuint tex[2] = {0, 0};
        GLuint fbo[2] = {0, 0};
        int w[2] = {0, 0}, h[2] = {0, 0};
    };
    std::vector<Target> targets;

    template <typename T> bool sym(T& out, const char* name) {
        void* p = egl_lib ? ::dlsym(egl_lib, name) : nullptr;
        if (!p && GetProcAddress) p = GetProcAddress(name);
        out = reinterpret_cast<T>(p);
        return p != nullptr;
    }
    template <typename T> bool glsym(T& out, const char* name) {
        out = reinterpret_cast<T>(GetProcAddress(name));
        return out != nullptr;
    }

    bool make_current()  { return MakeCurrent(dpy, nullptr, nullptr, ctx) != 0; }
    void release()       { MakeCurrent(dpy, nullptr, nullptr, nullptr); }

    bool load();
    bool load_gl();
    GLuint compile(GLenum type, const char* src);
    GLuint link(const char* frag);
    EGLImage import_plane(int fd, uint32_t w, uint32_t h, uint32_t drm_format,
                          uint32_t offset, uint32_t pitch, uint64_t modifier);
    const Source* source_for(const ILinuxEncoder::DmaBufFrame& f);
    const Target* target_for(uint32_t surface);
    void drop_sources();
    void drop_targets();
    void teardown();
};

bool EglNv12Converter::Impl::load() {
    egl_lib = ::dlopen("libEGL.so.1", RTLD_NOW | RTLD_LOCAL);
    if (!egl_lib) { log::warn(TAG, "libEGL.so.1 not available: %s", ::dlerror()); return false; }
    gbm_lib = ::dlopen("libgbm.so.1", RTLD_NOW | RTLD_LOCAL);
    if (!gbm_lib) { log::warn(TAG, "libgbm.so.1 not available: %s", ::dlerror()); return false; }

    GetProcAddress = reinterpret_cast<PFN_eglGetProcAddress>(::dlsym(egl_lib, "eglGetProcAddress"));
    if (!GetProcAddress) return false;
    bool ok = sym(GetError, "eglGetError") && sym(Initialize, "eglInitialize")
           && sym(Terminate, "eglTerminate") && sym(QueryString, "eglQueryString")
           && sym(BindAPI, "eglBindAPI") && sym(CreateContext, "eglCreateContext")
           && sym(DestroyContext, "eglDestroyContext") && sym(MakeCurrent, "eglMakeCurrent")
           && sym(CreateImage, "eglCreateImageKHR") && sym(DestroyImage, "eglDestroyImageKHR");
    if (!ok) { log::warn(TAG, "libEGL lacks an entry point this path needs"); return false; }

    auto gbm_create = reinterpret_cast<void* (*)(int)>(::dlsym(gbm_lib, "gbm_create_device"));
    gbm_device_destroy = reinterpret_cast<void (*)(void*)>(::dlsym(gbm_lib, "gbm_device_destroy"));
    if (!gbm_create || !gbm_device_destroy) return false;
    gbm_dev = gbm_create(drm_fd);
    if (!gbm_dev) { log::warn(TAG, "gbm_create_device failed"); return false; }
    return true;
}

bool EglNv12Converter::Impl::load_gl() {
    return glsym(gl.GenTextures, "glGenTextures") && glsym(gl.DeleteTextures, "glDeleteTextures")
        && glsym(gl.BindTexture, "glBindTexture") && glsym(gl.TexParameteri, "glTexParameteri")
        && glsym(gl.ActiveTexture, "glActiveTexture")
        && glsym(gl.EGLImageTargetTexture2DOES, "glEGLImageTargetTexture2DOES")
        && glsym(gl.GenFramebuffers, "glGenFramebuffers")
        && glsym(gl.DeleteFramebuffers, "glDeleteFramebuffers")
        && glsym(gl.BindFramebuffer, "glBindFramebuffer")
        && glsym(gl.FramebufferTexture2D, "glFramebufferTexture2D")
        && glsym(gl.CheckFramebufferStatus, "glCheckFramebufferStatus")
        && glsym(gl.CreateShader, "glCreateShader") && glsym(gl.ShaderSource, "glShaderSource")
        && glsym(gl.CompileShader, "glCompileShader") && glsym(gl.GetShaderiv, "glGetShaderiv")
        && glsym(gl.GetShaderInfoLog, "glGetShaderInfoLog") && glsym(gl.DeleteShader, "glDeleteShader")
        && glsym(gl.CreateProgram, "glCreateProgram") && glsym(gl.AttachShader, "glAttachShader")
        && glsym(gl.LinkProgram, "glLinkProgram") && glsym(gl.GetProgramiv, "glGetProgramiv")
        && glsym(gl.GetProgramInfoLog, "glGetProgramInfoLog")
        && glsym(gl.DeleteProgram, "glDeleteProgram") && glsym(gl.UseProgram, "glUseProgram")
        && glsym(gl.GetUniformLocation, "glGetUniformLocation") && glsym(gl.Uniform1i, "glUniform1i")
        && glsym(gl.Viewport, "glViewport") && glsym(gl.Disable, "glDisable")
        && glsym(gl.DrawArrays, "glDrawArrays") && glsym(gl.Finish, "glFinish")
        && glsym(gl.GetError, "glGetError") && glsym(gl.GetString, "glGetString");
}

GLuint EglNv12Converter::Impl::compile(GLenum type, const char* src) {
    GLuint s = gl.CreateShader(type);
    gl.ShaderSource(s, 1, &src, nullptr);
    gl.CompileShader(s);
    GLint ok = 0;
    gl.GetShaderiv(s, kGL_COMPILE_STATUS, &ok);
    if (!ok) {
        char info[512]{};
        gl.GetShaderInfoLog(s, sizeof(info) - 1, nullptr, info);
        log::warn(TAG, "shader compile failed: %s", info);
        gl.DeleteShader(s);
        return 0;
    }
    return s;
}

GLuint EglNv12Converter::Impl::link(const char* frag) {
    GLuint vs = compile(kGL_VERTEX_SHADER, kVertexShader);
    GLuint fs = vs ? compile(kGL_FRAGMENT_SHADER, frag) : 0;
    if (!fs) { if (vs) gl.DeleteShader(vs); return 0; }
    GLuint p = gl.CreateProgram();
    gl.AttachShader(p, vs);
    gl.AttachShader(p, fs);
    gl.LinkProgram(p);
    gl.DeleteShader(vs);
    gl.DeleteShader(fs);
    GLint ok = 0;
    gl.GetProgramiv(p, kGL_LINK_STATUS, &ok);
    if (!ok) {
        char info[512]{};
        gl.GetProgramInfoLog(p, sizeof(info) - 1, nullptr, info);
        log::warn(TAG, "program link failed: %s", info);
        gl.DeleteProgram(p);
        return 0;
    }
    gl.UseProgram(p);
    gl.Uniform1i(gl.GetUniformLocation(p, "src"), 0);
    gl.UseProgram(0);
    return p;
}

EGLImage EglNv12Converter::Impl::import_plane(int fd, uint32_t w, uint32_t h,
                                              uint32_t drm_format, uint32_t offset,
                                              uint32_t pitch, uint64_t modifier) {
    EGLint a[32];
    int n = 0;
    a[n++] = kEGL_WIDTH;                     a[n++] = static_cast<EGLint>(w);
    a[n++] = kEGL_HEIGHT;                    a[n++] = static_cast<EGLint>(h);
    a[n++] = kEGL_LINUX_DRM_FOURCC_EXT;      a[n++] = static_cast<EGLint>(drm_format);
    a[n++] = kEGL_DMA_BUF_PLANE0_FD_EXT;     a[n++] = fd;
    a[n++] = kEGL_DMA_BUF_PLANE0_OFFSET_EXT; a[n++] = static_cast<EGLint>(offset);
    a[n++] = kEGL_DMA_BUF_PLANE0_PITCH_EXT;  a[n++] = static_cast<EGLint>(pitch);
    // INVALID means "whatever layout the driver implies" -- that is what
    // leaving the modifier out says, and the only option without the
    // modifiers extension.
    if (modifier != kModInvalid && has_modifiers) {
        a[n++] = kEGL_DMA_BUF_PLANE0_MODIFIER_LO_EXT;
        a[n++] = static_cast<EGLint>(modifier & 0xffffffffu);
        a[n++] = kEGL_DMA_BUF_PLANE0_MODIFIER_HI_EXT;
        a[n++] = static_cast<EGLint>(modifier >> 32);
    }
    a[n++] = kEGL_NONE;
    EGLImage img = CreateImage(dpy, nullptr, kEGL_LINUX_DMA_BUF_EXT, nullptr, a);
    if (!img) {
        log::warn(TAG, "EGLImage import failed (%ux%u fmt=0x%08x mod=0x%016llx): EGL error 0x%04x",
                  w, h, drm_format, static_cast<unsigned long long>(modifier),
                  static_cast<unsigned>(GetError()));
    }
    return img;
}

const EglNv12Converter::Impl::Source*
EglNv12Converter::Impl::source_for(const ILinuxEncoder::DmaBufFrame& f) {
    if (f.generation != sources_generation || sources.size() >= kMaxCached) {
        drop_sources();
        sources_generation = f.generation;
    }
    for (const auto& s : sources) {
        if (s.fd == f.fd && s.offset == f.offset && s.stride == f.stride
            && s.drm_format == f.drm_format && s.modifier == f.modifier)
            return &s;
    }
    Source s{f.fd, f.offset, f.stride, f.drm_format, f.modifier, nullptr, 0};
    s.image = import_plane(f.fd, f.width, f.height, f.drm_format, f.offset, f.stride, f.modifier);
    if (!s.image) return nullptr;
    gl.GenTextures(1, &s.tex);
    gl.BindTexture(kGL_TEXTURE_EXTERNAL_OES, s.tex);
    gl.TexParameteri(kGL_TEXTURE_EXTERNAL_OES, kGL_TEXTURE_MIN_FILTER, kGL_LINEAR);
    gl.TexParameteri(kGL_TEXTURE_EXTERNAL_OES, kGL_TEXTURE_MAG_FILTER, kGL_LINEAR);
    gl.TexParameteri(kGL_TEXTURE_EXTERNAL_OES, kGL_TEXTURE_WRAP_S, kGL_CLAMP_TO_EDGE);
    gl.TexParameteri(kGL_TEXTURE_EXTERNAL_OES, kGL_TEXTURE_WRAP_T, kGL_CLAMP_TO_EDGE);
    gl.EGLImageTargetTexture2DOES(kGL_TEXTURE_EXTERNAL_OES, s.image);
    gl.BindTexture(kGL_TEXTURE_EXTERNAL_OES, 0);
    if (gl.GetError() != kGL_NO_ERROR) {
        log::warn(TAG, "binding the captured frame as a texture failed");
        gl.DeleteTextures(1, &s.tex);
        DestroyImage(dpy, s.image);
        return nullptr;
    }
    sources.push_back(s);
    return &sources.back();
}

const EglNv12Converter::Impl::Target* EglNv12Converter::Impl::target_for(uint32_t surface) {
    for (const auto& t : targets) {
        if (t.surface == surface) return &t;
    }
    if (targets.size() >= kMaxCached) drop_targets();

    // The pool's surfaces live as long as the encoder, so each is exported
    // once.  Separate layers: one R8 image for Y, one GR88 for UV.
    VADRMPRIMESurfaceDescriptor desc{};
    VAStatus st = vaExportSurfaceHandle(va, surface, VA_SURFACE_ATTRIB_MEM_TYPE_DRM_PRIME_2,
                                        VA_EXPORT_SURFACE_WRITE_ONLY | VA_EXPORT_SURFACE_SEPARATE_LAYERS,
                                        &desc);
    if (st != VA_STATUS_SUCCESS) {
        log::warn(TAG, "vaExportSurfaceHandle failed: %s", vaErrorStr(st));
        return nullptr;
    }
    Target t{};
    t.surface = surface;
    bool ok = desc.num_layers == 2;
    if (!ok) log::warn(TAG, "NV12 surface exported as %u layers, expected 2", desc.num_layers);
    for (uint32_t i = 0; ok && i < 2; ++i) {
        const auto& L = desc.layers[i];
        const auto& O = desc.objects[L.object_index[0]];
        t.w[i] = i == 0 ? static_cast<int>(desc.width)  : static_cast<int>((desc.width + 1) / 2);
        t.h[i] = i == 0 ? static_cast<int>(desc.height) : static_cast<int>((desc.height + 1) / 2);
        t.image[i] = import_plane(O.fd, t.w[i], t.h[i], L.drm_format, L.offset[0], L.pitch[0],
                                  O.drm_format_modifier);
        if (!t.image[i]) { ok = false; break; }
        gl.GenTextures(1, &t.tex[i]);
        gl.BindTexture(kGL_TEXTURE_2D, t.tex[i]);
        gl.TexParameteri(kGL_TEXTURE_2D, kGL_TEXTURE_MIN_FILTER, kGL_NEAREST);
        gl.TexParameteri(kGL_TEXTURE_2D, kGL_TEXTURE_MAG_FILTER, kGL_NEAREST);
        gl.EGLImageTargetTexture2DOES(kGL_TEXTURE_2D, t.image[i]);
        gl.GenFramebuffers(1, &t.fbo[i]);
        gl.BindFramebuffer(kGL_FRAMEBUFFER, t.fbo[i]);
        gl.FramebufferTexture2D(kGL_FRAMEBUFFER, kGL_COLOR_ATTACHMENT0, kGL_TEXTURE_2D, t.tex[i], 0);
        const GLenum fb = gl.CheckFramebufferStatus(kGL_FRAMEBUFFER);
        if (fb != kGL_FRAMEBUFFER_COMPLETE) {
            log::warn(TAG, "NV12 plane %u (fmt 0x%08x) is not renderable: 0x%04x",
                      i, L.drm_format, fb);
            ok = false;
        }
    }
    gl.BindFramebuffer(kGL_FRAMEBUFFER, 0);
    gl.BindTexture(kGL_TEXTURE_2D, 0);
    // The EGLImages hold their own references to the buffer.
    for (uint32_t i = 0; i < desc.num_objects; ++i) ::close(desc.objects[i].fd);
    if (!ok) {
        for (int i = 0; i < 2; ++i) {
            if (t.fbo[i]) gl.DeleteFramebuffers(1, &t.fbo[i]);
            if (t.tex[i]) gl.DeleteTextures(1, &t.tex[i]);
            if (t.image[i]) DestroyImage(dpy, t.image[i]);
        }
        return nullptr;
    }
    targets.push_back(t);
    return &targets.back();
}

void EglNv12Converter::Impl::drop_sources() {
    for (auto& s : sources) {
        if (s.tex) gl.DeleteTextures(1, &s.tex);
        if (s.image) DestroyImage(dpy, s.image);
    }
    sources.clear();
}

void EglNv12Converter::Impl::drop_targets() {
    for (auto& t : targets) {
        for (int i = 0; i < 2; ++i) {
            if (t.fbo[i]) gl.DeleteFramebuffers(1, &t.fbo[i]);
            if (t.tex[i]) gl.DeleteTextures(1, &t.tex[i]);
            if (t.image[i]) DestroyImage(dpy, t.image[i]);
        }
    }
    targets.clear();
}

void EglNv12Converter::Impl::teardown() {
    if (dpy && ctx && make_current()) {
        drop_sources();
        drop_targets();
        if (prog_y)  gl.DeleteProgram(prog_y);
        if (prog_uv) gl.DeleteProgram(prog_uv);
        release();
    }
    sources.clear();
    targets.clear();
    prog_y = prog_uv = 0;
    if (dpy && ctx) DestroyContext(dpy, ctx);
    ctx = nullptr;
    if (dpy) Terminate(dpy);
    dpy = nullptr;
    if (gbm_dev && gbm_device_destroy) gbm_device_destroy(gbm_dev);
    gbm_dev = nullptr;
    if (drm_fd >= 0) ::close(drm_fd);
    drm_fd = -1;
    // libEGL stays loaded: drivers register atexit handlers and TLS that
    // don't survive dlclose.
}

EglNv12Converter::EglNv12Converter() = default;

EglNv12Converter::~EglNv12Converter() {
    shutdown();
}

void EglNv12Converter::shutdown() {
    if (impl_) impl_->teardown();
    impl_.reset();
}

bool EglNv12Converter::init(const char* drm_node, void* va_display) {
    shutdown();
    impl_ = std::make_unique<Impl>();
    Impl& d = *impl_;
    d.va = static_cast<VADisplay>(va_display);

    d.drm_fd = ::open(drm_node, O_RDWR | O_CLOEXEC);
    if (d.drm_fd < 0) { log::warn(TAG, "open(%s) failed", drm_node); shutdown(); return false; }
    if (!d.load()) { shutdown(); return false; }

    const char* client_ext = d.QueryString(nullptr, kEGL_EXTENSIONS);
    if (!has_ext(client_ext, "EGL_KHR_platform_gbm") && !has_ext(client_ext, "EGL_MESA_platform_gbm")) {
        log::warn(TAG, "EGL has no GBM platform");
        shutdown();
        return false;
    }
    PFN_eglGetPlatformDisplay get_display = nullptr;
    if (!d.sym(get_display, "eglGetPlatformDisplay")) d.sym(get_display, "eglGetPlatformDisplayEXT");
    if (!get_display) { shutdown(); return false; }
    d.dpy = get_display(kEGL_PLATFORM_GBM_KHR, d.gbm_dev, nullptr);
    EGLint major = 0, minor = 0;
    if (!d.dpy || !d.Initialize(d.dpy, &major, &minor)) {
        log::warn(TAG, "eglInitialize on %s failed", drm_node);
        d.dpy = nullptr;
        shutdown();
        return false;
    }

    const char* ext = d.QueryString(d.dpy, kEGL_EXTENSIONS);
    const char* missing = nullptr;
    if (!has_ext(ext, "EGL_EXT_image_dma_buf_import"))      missing = "EGL_EXT_image_dma_buf_import";
    else if (!has_ext(ext, "EGL_KHR_surfaceless_context"))  missing = "EGL_KHR_surfaceless_context";
    else if (!has_ext(ext, "EGL_KHR_no_config_context")
             && !has_ext(ext, "EGL_MESA_configless_context")) missing = "EGL_KHR_no_config_context";
    if (missing) {
        log::warn(TAG, "EGL %d.%d lacks %s", major, minor, missing);
        shutdown();
        return false;
    }
    d.has_modifiers = has_ext(ext, "EGL_EXT_image_dma_buf_import_modifiers");

    const EGLint ctx_attrs[] = {kEGL_CONTEXT_MAJOR_VERSION, 3, kEGL_CONTEXT_MINOR_VERSION, 0, kEGL_NONE};
    if (!d.BindAPI(kEGL_OPENGL_ES_API)
        || !(d.ctx = d.CreateContext(d.dpy, nullptr, nullptr, ctx_attrs))) {
        log::warn(TAG, "no GLES 3 context: EGL error 0x%04x", static_cast<unsigned>(d.GetError()));
        d.ctx = nullptr;
        shutdown();
        return false;
    }
    if (!d.make_current()) { shutdown(); return false; }
    bool ok = d.load_gl();
    if (!ok) log::warn(TAG, "GLES lacks an entry point this path needs");
    if (ok) {
        const char* gl_ext = reinterpret_cast<const char*>(d.gl.GetString(kGL_EXTENSIONS));
        if (!has_ext(gl_ext, "GL_OES_EGL_image_external_essl3")) {
            log::warn(TAG, "GLES lacks GL_OES_EGL_image_external_essl3");
            ok = false;
        }
    }
    if (ok) {
        d.prog_y  = d.link(kLumaShader);
        d.prog_uv = d.prog_y ? d.link(kChromaShader) : 0;
        ok = d.prog_uv != 0;
    }
    if (ok) {
        const char* renderer = reinterpret_cast<const char*>(d.gl.GetString(kGL_RENDERER));
        log::info(TAG, "GLES colour converter ready on %s (%s)", drm_node,
                  renderer ? renderer : "unknown renderer");
    }
    d.release();
    if (!ok) { shutdown(); return false; }
    return true;
}

bool EglNv12Converter::convert(const ILinuxEncoder::DmaBufFrame& src, uint32_t dst_surface) {
    if (!impl_ || !impl_->ctx) return false;
    Impl& d = *impl_;
    if (!d.make_current()) return false;

    bool ok = false;
    const Impl::Source* s = d.source_for(src);
    const Impl::Target* t = s ? d.target_for(dst_surface) : nullptr;
    if (s && t) {
        d.gl.Disable(kGL_BLEND);
        d.gl.Disable(kGL_DEPTH_TEST);
        d.gl.ActiveTexture(kGL_TEXTURE0);
        d.gl.BindTexture(kGL_TEXTURE_EXTERNAL_OES, s->tex);
        const GLuint progs[2] = {d.prog_y, d.prog_uv};
        for (int i = 0; i < 2; ++i) {
            d.gl.BindFramebuffer(kGL_FRAMEBUFFER, t->fbo[i]);
            d.gl.Viewport(0, 0, t->w[i], t->h[i]);
            d.gl.UseProgram(progs[i]);
            d.gl.DrawArrays(kGL_TRIANGLES, 0, 3);
        }
        d.gl.UseProgram(0);
        d.gl.BindFramebuffer(kGL_FRAMEBUFFER, 0);
        d.gl.BindTexture(kGL_TEXTURE_EXTERNAL_OES, 0);
        // The compositor gets its buffer back and the encoder reads the
        // surface as soon as this returns, so wait for the GPU here.
        d.gl.Finish();
        const GLenum err = d.gl.GetError();
        ok = err == kGL_NO_ERROR;
        if (!ok) log::warn(TAG, "GLES conversion failed: 0x%04x", err);
    }
    d.release();
    return ok;
}

} // namespace vivora::host

#endif // VIVORA_LINUX

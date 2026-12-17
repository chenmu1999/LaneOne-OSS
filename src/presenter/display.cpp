#include "display.hpp"
#include "common/log.hpp"
#include "present_vert.hpp"
#include "present_frag.hpp"

#define GL_GLEXT_PROTOTYPES 1
#include <GL/gl.h>
#include <GL/glext.h>
#include <GL/glx.h>
#include <GL/glxext.h>
#include <X11/Xatom.h>
#include <X11/extensions/shape.h>

#include <algorithm>
#include <array>
#include <cassert>
#include <cstring>
#include <stdexcept>
#include <string>
#include <string_view>

namespace laneone::presenter {
namespace {

// Xlib's error callback is process-wide. All X calls for a given Display are
// confined to its session thread, so a destroyed parent only ends its session.
thread_local int x_error = 0;
int handle_error(Display*, XErrorEvent* event) {
    x_error = event->error_code;
    return 0;
}

void check_x(Display* display, const char* where) {
    XSync(display, False);
    if (x_error) throw std::runtime_error(std::string(where) + ": X11 error " +
                                          std::to_string(x_error));
}

void check_gl(const char* where) {
    const auto error = glGetError();
    if (error != GL_NO_ERROR)
        throw std::runtime_error(std::string(where) + ": GL error " + std::to_string(error));
}

class BypassHint {
public:
    void acquire(Display* display, Window parent) {
        parent_ = parent;
        const Atom hint = XInternAtom(display, "_NET_WM_BYPASS_COMPOSITOR", False);
        const unsigned long one = 1;
        XChangeProperty(display, parent, hint, XA_CARDINAL, 32, PropModeReplace,
                        reinterpret_cast<const unsigned char*>(&one), 1);
        XFlush(display);
    }

    void release(Display* display) noexcept {
        if (!parent_) return;
        const Atom hint = XInternAtom(display, "_NET_WM_BYPASS_COMPOSITOR", False);
        XDeleteProperty(display, parent_, hint);
        XFlush(display);
        parent_ = 0;
    }
private:
    Window parent_ = 0;
};

bool extension(const char* list, std::string_view name) {
    std::string_view text(list ? list : "");
    while (!text.empty()) {
        auto end = text.find(' ');
        if (text.substr(0, end) == name) return true;
        if (end == std::string_view::npos) break;
        text.remove_prefix(end + 1);
    }
    return false;
}

template<typename T>
T proc(const char* name) {
    return reinterpret_cast<T>(glXGetProcAddressARB(
        reinterpret_cast<const GLubyte*>(name)));
}

GLuint compile(GLenum type, const char* source) {
    const auto shader = glCreateShader(type);
    glShaderSource(shader, 1, &source, nullptr);
    glCompileShader(shader);
    GLint ok = 0;
    glGetShaderiv(shader, GL_COMPILE_STATUS, &ok);
    if (!ok) {
        char message[2048]{};
        glGetShaderInfoLog(shader, sizeof(message), nullptr, message);
        glDeleteShader(shader);
        throw std::runtime_error(std::string("GL shader compilation failed: ") + message);
    }
    return shader;
}

void link_program(GLuint program) {
    for (const auto type : {GL_VERTEX_SHADER, GL_FRAGMENT_SHADER}) {
        const GLuint shader = compile(type, type == GL_VERTEX_SHADER ?
                                           shaders::present_vert : shaders::present_frag);
        glAttachShader(program, shader);
        glDeleteShader(shader);
    }
    glLinkProgram(program);
    GLint ok = 0;
    glGetProgramiv(program, GL_LINK_STATUS, &ok);
    if (!ok) {
        char message[2048]{};
        glGetProgramInfoLog(program, sizeof(message), nullptr, message);
        throw std::runtime_error(std::string("GL program link failed: ") + message);
    }
}

GLenum texture_format(const Config& cfg) {
    const bool srgb = cfg.transfer == Transfer::srgb;
    if (cfg.codec == Codec::bc7)
        return srgb ? GL_COMPRESSED_SRGB_ALPHA_BPTC_UNORM : GL_COMPRESSED_RGBA_BPTC_UNORM;
    return srgb ? GL_COMPRESSED_SRGB_S3TC_DXT1_EXT : GL_COMPRESSED_RGB_S3TC_DXT1_EXT;
}

struct UploadSlot {
    GLuint texture = 0, buffer = 0, query = 0;
    void* mapping = nullptr;
    GLsync fence = nullptr;

    void destroy() noexcept {
        if (fence) glDeleteSync(fence);
        if (mapping) {
            glBindBuffer(GL_PIXEL_UNPACK_BUFFER, buffer);
            glUnmapBuffer(GL_PIXEL_UNPACK_BUFFER);
        }
        if (buffer) glDeleteBuffers(1, &buffer);
        if (texture) glDeleteTextures(1, &texture);
        if (query) glDeleteQueries(1, &query);
        *this = {};
    }

    void create(const Config& cfg, GLenum format) {
        glGenTextures(1, &texture);
        glBindTexture(GL_TEXTURE_2D, texture);
        glTexStorage2D(GL_TEXTURE_2D, 1, format, cfg.width, cfg.height);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_LINEAR);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
        glGenBuffers(1, &buffer);
        glBindBuffer(GL_PIXEL_UNPACK_BUFFER, buffer);
        constexpr auto flags = GL_MAP_WRITE_BIT | GL_MAP_PERSISTENT_BIT | GL_MAP_COHERENT_BIT;
        glBufferStorage(GL_PIXEL_UNPACK_BUFFER, cfg.bytes, nullptr, flags);
        mapping = glMapBufferRange(GL_PIXEL_UNPACK_BUFFER, 0, cfg.bytes, flags);
        glGenQueries(1, &query);
        check_gl("persistent PBO allocation");
        if (!mapping) throw std::runtime_error("glMapBufferRange returned null");
    }

    double wait(std::stop_token stop) {
        if (!fence) return -1;
        while (true) {
            const auto status = glClientWaitSync(fence, GL_SYNC_FLUSH_COMMANDS_BIT, 5000000);
            if (status == GL_ALREADY_SIGNALED || status == GL_CONDITION_SATISFIED) break;
            if (status == GL_WAIT_FAILED || stop.stop_requested())
                throw std::runtime_error("PBO fence wait interrupted or failed");
        }
        glDeleteSync(fence);
        fence = nullptr;
        GLuint64 ns = 0;
        glGetQueryObjectui64v(query, GL_QUERY_RESULT, &ns);
        return static_cast<double>(ns) * 1e-6;
    }
};

} // namespace

void install_x11_handler() {
    if (!XInitThreads()) throw std::runtime_error("XInitThreads failed");
    XSetErrorHandler(handle_error);
}

struct DisplaySession::State {
    Display* display = nullptr;
    Window parent = 0, child = 0;
    Colormap colormap = 0;
    GLXContext context = nullptr;
    GLXWindow drawable = 0;
    GLuint program = 0, vao = 0;
    int screen = 0, width = 0, height = 0;
    bool current = false;
    bool framebuffer_srgb = false;
    bool mapped = false;
    bool redraw = false;
    Options options{};
    BypassHint bypass;
    std::array<UploadSlot, 2> slots{};
    unsigned next = 0;
    bool have_frame = false;
    Config cfg{};
    GLenum format = 0;

    ~State() {
        if (!display) return;
        if (current) {
            for (auto& slot : slots) slot.destroy();
            if (vao) glDeleteVertexArrays(1, &vao);
            if (program) glDeleteProgram(program);
            glXMakeContextCurrent(display, None, None, nullptr);
        }
        if (context) glXDestroyContext(display, context);
        if (drawable) glXDestroyWindow(display, drawable);
        if (child) XDestroyWindow(display, child);
        bypass.release(display);
        if (colormap) XFreeColormap(display, colormap);
        XCloseDisplay(display);
    }

    void open(std::uint32_t window, Options opts) {
        x_error = 0;
        options = opts;
        display = XOpenDisplay(nullptr);
        if (!display) throw std::runtime_error("cannot open DISPLAY");
        parent = window;
        XWindowAttributes attrs{};
        if (!XGetWindowAttributes(display, parent, &attrs))
            throw std::runtime_error("target X11 window no longer exists");
        screen = XScreenNumberOfScreen(attrs.screen);
        width = attrs.width;
        height = attrs.height;

        const int criteria[]{
            GLX_X_RENDERABLE, True, GLX_DRAWABLE_TYPE, GLX_WINDOW_BIT,
            GLX_RENDER_TYPE, GLX_RGBA_BIT, GLX_X_VISUAL_TYPE, GLX_TRUE_COLOR,
            GLX_RED_SIZE, 8, GLX_GREEN_SIZE, 8, GLX_BLUE_SIZE, 8,
            GLX_DOUBLEBUFFER, True, GLX_SAMPLE_BUFFERS, 0, None
        };
        int count = 0;
        GLXFBConfig* configs = glXChooseFBConfig(display, screen, criteria, &count);
        if (!configs || count <= 0) {
            if (configs) XFree(configs);
            throw std::runtime_error("no double-buffered GLX configuration");
        }
        const auto config = configs[0];
        XFree(configs);
        auto* visual = glXGetVisualFromFBConfig(display, config);
        if (!visual) throw std::runtime_error("no GLX visual");
        colormap = XCreateColormap(display, parent, visual->visual, AllocNone);
        XSetWindowAttributes settings{};
        settings.colormap = colormap;
        settings.border_pixel = 0;
        settings.background_pixel = 0;
        settings.event_mask = ExposureMask | StructureNotifyMask;
        child = XCreateWindow(display, parent, 0, 0, width, height, 0, visual->depth,
                              InputOutput, visual->visual,
                              CWColormap | CWBorderPixel | CWBackPixel | CWEventMask, &settings);
        XFree(visual);
        XSelectInput(display, parent, StructureNotifyMask);
        XShapeCombineRectangles(display, child, ShapeInput, 0, 0, nullptr, 0, ShapeSet, Unsorted);
        if (options.bypass) bypass.acquire(display, parent);
        check_x(display, "attach input-transparent child");

        auto create_context = proc<PFNGLXCREATECONTEXTATTRIBSARBPROC>("glXCreateContextAttribsARB");
        if (!create_context) throw std::runtime_error("GLX_ARB_create_context unavailable");
        const int context_attributes[]{
            GLX_CONTEXT_MAJOR_VERSION_ARB, 4, GLX_CONTEXT_MINOR_VERSION_ARB, 4,
            GLX_CONTEXT_PROFILE_MASK_ARB, GLX_CONTEXT_CORE_PROFILE_BIT_ARB, None
        };
        context = create_context(display, config, nullptr, True, context_attributes);
        check_x(display, "create OpenGL 4.4 core context");
        if (!context) throw std::runtime_error("OpenGL 4.4 core unavailable");
        drawable = glXCreateWindow(display, config, child, nullptr);
        if (!drawable || !glXMakeContextCurrent(display, drawable, drawable, context))
            throw std::runtime_error("cannot bind GLX context to child");
        current = true;
        check_x(display, "bind GLX drawable");
        GLint encoding = GL_LINEAR;
        glGetFramebufferAttachmentParameteriv(GL_FRAMEBUFFER, GL_BACK_LEFT,
            GL_FRAMEBUFFER_ATTACHMENT_COLOR_ENCODING, &encoding);
        framebuffer_srgb = encoding == GL_SRGB;
        program = glCreateProgram();
        link_program(program);
        glUseProgram(program);
        glGenVertexArrays(1, &vao);
        glBindVertexArray(vao);
        glDisable(GL_DITHER);
        check_gl("initialize presentation");
        log(Level::info, "window 0x%x using %s, GL %s", window,
            reinterpret_cast<const char*>(glGetString(GL_RENDERER)),
            reinterpret_cast<const char*>(glGetString(GL_VERSION)));
    }

    void swap_interval(bool enabled) {
        const char* extensions = glXQueryExtensionsString(display, screen);
        if (extension(extensions, "GLX_EXT_swap_control")) {
            if (auto fn = proc<PFNGLXSWAPINTERVALEXTPROC>("glXSwapIntervalEXT")) {
                fn(display, drawable, enabled ? 1 : 0);
                return;
            }
        }
        if (extension(extensions, "GLX_MESA_swap_control")) {
            if (auto fn = proc<PFNGLXSWAPINTERVALMESAPROC>("glXSwapIntervalMESA"))
                if (fn(enabled ? 1 : 0) == 0) return;
        }
        log(Level::warn, "driver cannot set requested swap interval %d", int(enabled));
    }

    void draw(unsigned index) const {
        glViewport(0, 0, width, height);
        glBindTexture(GL_TEXTURE_2D, slots[index].texture);
        glDrawArrays(GL_TRIANGLES, 0, 3);
    }
};

DisplaySession::DisplaySession(const Config& config, Options options)
    : state_(std::make_unique<State>()) {
    state_->open(config.window, options);
    configure(config);
}

DisplaySession::~DisplaySession() = default;

int DisplaySession::connection() const {
    return ConnectionNumber(state_->display);
}

void DisplaySession::configure(const Config& config) {
    auto& s = *state_;
    assert(config.window == s.parent && config.generation > s.cfg.generation);
    s.format = texture_format(config);
    const bool enable_srgb = config.transfer == Transfer::srgb;
    if (enable_srgb && s.framebuffer_srgb) glEnable(GL_FRAMEBUFFER_SRGB);
    else glDisable(GL_FRAMEBUFFER_SRGB);
    glUniform1i(0, enable_srgb && !s.framebuffer_srgb);
    for (auto& slot : s.slots) {
        if (slot.fence) slot.wait({});
        slot.destroy();
        slot.create(config, s.format);
    }
    s.next = 0;
    s.have_frame = false;
    s.cfg = config;
    const bool sync = s.options.vsync && config.delivery != Delivery::immediate;
    s.swap_interval(sync);
    check_x(s.display, "configure swap interval");
    log(Level::info, "window 0x%x generation %u: %ux%u %s %s, requested vsync %d",
        config.window, config.generation, config.width, config.height,
        config.codec == Codec::bc7 ? "BC7" : "BC1",
        enable_srgb ? "SRGB" : "UNORM", int(sync));
}

bool DisplaySession::events() {
    auto& s = *state_;
    while (XPending(s.display)) {
        XEvent event{};
        XNextEvent(s.display, &event);
        if (event.type == DestroyNotify) {
            if (event.xdestroywindow.window == s.child) s.child = 0;
            return false;
        }
        if (event.type == ConfigureNotify && event.xconfigure.window == s.parent) {
            s.width = std::max(event.xconfigure.width, 1);
            s.height = std::max(event.xconfigure.height, 1);
            XResizeWindow(s.display, s.child, s.width, s.height);
            s.redraw = true;
        }
        if (event.type == Expose && !event.xexpose.count) s.redraw = true;
    }
    if (x_error) return false;
    if (s.redraw && s.have_frame) {
        s.draw(1u - s.next);
        glXSwapBuffers(s.display, s.drawable);
    }
    s.redraw = false;
    return !x_error;
}

Sample DisplaySession::present(const Frame& frame, std::stop_token stop) {
    auto& s = *state_;
    auto& slot = s.slots[s.next];
    Sample result{};
    const auto begin = monotonic_ns();
    result.gpu_ms = slot.wait(stop);
    const auto ready = monotonic_ns();
    std::memcpy(slot.mapping, frame.data.data(), s.cfg.bytes);
    const auto copied = monotonic_ns();
    if (!s.mapped) {
        // Keep the previous swapchain visible during the replacement handshake.
        XMapRaised(s.display, s.child);
        check_x(s.display, "map GLX child");
        s.mapped = true;
    }
    glBindBuffer(GL_PIXEL_UNPACK_BUFFER, slot.buffer);
    glBindTexture(GL_TEXTURE_2D, slot.texture);
    glBeginQuery(GL_TIME_ELAPSED, slot.query);
    glCompressedTexSubImage2D(GL_TEXTURE_2D, 0, 0, 0, s.cfg.width, s.cfg.height,
                              s.format, s.cfg.bytes, nullptr);
    s.draw(s.next);
    glEndQuery(GL_TIME_ELAPSED);
    slot.fence = glFenceSync(GL_SYNC_GPU_COMMANDS_COMPLETE, 0);
    const auto submitted = monotonic_ns();
    glXSwapBuffers(s.display, s.drawable);
    result.wait_ms = (ready - begin) * 1e-6;
    result.copy_ms = (copied - ready) * 1e-6;
    result.swap_ms = (monotonic_ns() - submitted) * 1e-6;
    s.next ^= 1;
    s.have_frame = true;
    return result;
}

} // namespace laneone::presenter

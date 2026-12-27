#include "UiWindowX11.h"

#ifndef _WIN32

#include <X11/Xlib.h>
#include <X11/Xutil.h>

#include <mutex>

namespace uix11 {
namespace {

// One connection for the host's own window calls. JUCE keeps a separate
// connection for the editor's events; window ids are global to the server, so
// the two cooperate without sharing a Display.
Display* connection() {
    static Display* display = ::XOpenDisplay(nullptr);
    return display;
}

std::mutex& lock() {
    static std::mutex m;
    return m;
}

// X reports a bad window id through an asynchronous error event that kills the
// process by default. Trap errors around each call and turn them into a result.
int gLastError = 0;
int trap(Display*, XErrorEvent* event) {
    gLastError = event->error_code;
    return 0;
}

class ErrorTrap {
public:
    explicit ErrorTrap(Display* display) : display_(display) {
        ::XSync(display_, False);
        gLastError = 0;
        previous_ = ::XSetErrorHandler(&trap);
    }
    // Flushes the request queue so every error from our calls has arrived
    // before the handler is restored.
    int finish() {
        ::XSync(display_, False);
        return gLastError;
    }
    ~ErrorTrap() {
        ::XSync(display_, False);
        ::XSetErrorHandler(previous_);
    }

private:
    Display* display_;
    int (*previous_)(Display*, XErrorEvent*) = nullptr;
};

} // namespace

bool windowExists(unsigned long window) {
    Display* display = connection();
    if (display == nullptr || window == 0) return false;
    const std::lock_guard<std::mutex> guard(lock());
    ErrorTrap trapErrors(display);
    XWindowAttributes attributes{};
    const Status ok = ::XGetWindowAttributes(display, window, &attributes);
    return trapErrors.finish() == 0 && ok != 0;
}

unsigned long parentOf(unsigned long window) {
    Display* display = connection();
    if (display == nullptr || window == 0) return 0;
    const std::lock_guard<std::mutex> guard(lock());
    ErrorTrap trapErrors(display);
    Window root = 0;
    Window parent = 0;
    Window* children = nullptr;
    unsigned int count = 0;
    const Status ok = ::XQueryTree(display, window, &root, &parent, &children, &count);
    if (children != nullptr) ::XFree(children);
    return trapErrors.finish() == 0 && ok != 0 ? parent : 0;
}

bool embed(unsigned long window, unsigned long parent, int x, int y, int w, int h, bool show,
           int& error) {
    error = 0;
    Display* display = connection();
    if (display == nullptr) {
        error = -1;
        return false;
    }
    const std::lock_guard<std::mutex> guard(lock());
    ErrorTrap trapErrors(display);
    // A managed top-level must be unmapped before it is reparented, or the
    // window manager keeps its frame around a window it no longer owns.
    ::XUnmapWindow(display, window);
    ::XReparentWindow(display, window, parent, x, y);
    ::XMoveResizeWindow(display, window, x, y, static_cast<unsigned>(w > 0 ? w : 1),
                        static_cast<unsigned>(h > 0 ? h : 1));
    if (show) ::XMapWindow(display, window);
    error = trapErrors.finish();
    return error == 0;
}

void detach(unsigned long window) {
    Display* display = connection();
    if (display == nullptr || window == 0) return;
    const std::lock_guard<std::mutex> guard(lock());
    ErrorTrap trapErrors(display);
    ::XUnmapWindow(display, window);
    ::XReparentWindow(display, window, ::XDefaultRootWindow(display), 0, 0);
    trapErrors.finish();
}

bool rectInParent(unsigned long window, int& left, int& top, int& right, int& bottom) {
    Display* display = connection();
    if (display == nullptr || window == 0) return false;
    const std::lock_guard<std::mutex> guard(lock());
    ErrorTrap trapErrors(display);
    XWindowAttributes attributes{};
    const Status ok = ::XGetWindowAttributes(display, window, &attributes);
    if (trapErrors.finish() != 0 || ok == 0) return false;
    left = attributes.x;
    top = attributes.y;
    right = attributes.x + attributes.width;
    bottom = attributes.y + attributes.height;
    return true;
}

void moveResize(unsigned long window, int x, int y, int w, int h) {
    Display* display = connection();
    if (display == nullptr || window == 0) return;
    const std::lock_guard<std::mutex> guard(lock());
    ErrorTrap trapErrors(display);
    ::XMoveResizeWindow(display, window, x, y, static_cast<unsigned>(w > 0 ? w : 1),
                        static_cast<unsigned>(h > 0 ? h : 1));
    trapErrors.finish();
}

void map(unsigned long window) {
    Display* display = connection();
    if (display == nullptr || window == 0) return;
    const std::lock_guard<std::mutex> guard(lock());
    ErrorTrap trapErrors(display);
    ::XMapWindow(display, window);
    trapErrors.finish();
}

void unmap(unsigned long window) {
    Display* display = connection();
    if (display == nullptr || window == 0) return;
    const std::lock_guard<std::mutex> guard(lock());
    ErrorTrap trapErrors(display);
    ::XUnmapWindow(display, window);
    trapErrors.finish();
}

unsigned long createTestWindow(int width, int height) {
    Display* display = connection();
    if (display == nullptr) return 0;
    const std::lock_guard<std::mutex> guard(lock());
    const int screen = ::XDefaultScreen(display);
    const Window window = ::XCreateSimpleWindow(display, ::XRootWindow(display, screen), 0, 0,
                                                static_cast<unsigned>(width),
                                                static_cast<unsigned>(height), 0, 0, 0);
    ::XMapWindow(display, window);
    ::XSync(display, False);
    return window;
}

void destroyTestWindow(unsigned long window) {
    Display* display = connection();
    if (display == nullptr || window == 0) return;
    const std::lock_guard<std::mutex> guard(lock());
    ::XDestroyWindow(display, window);
    ::XSync(display, False);
}

} // namespace uix11

#endif // !_WIN32

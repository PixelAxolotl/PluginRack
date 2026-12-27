// X11 window operations for the out-of-process editor host (PluginUiHost) on
// Linux. Kept in its own translation unit with a plain-integer interface
// because <X11/Xlib.h> defines macros (Status, None, Bool, ...) that collide
// with JUCE and with the IPC headers. Windows are identified by their X11
// window id carried in an unsigned long, the value JUCE's ComponentPeer
// reports as its native handle.
#pragma once

#ifndef _WIN32

namespace uix11 {

// True while the window id still names a live window on the X server. A
// destroyed parent is how the editor host learns the app is gone.
bool windowExists(unsigned long window);

// The window's parent id, or 0 when it cannot be read.
unsigned long parentOf(unsigned long window);

// Makes `window` a child of `parent` at (x, y), sized w x h, and maps it when
// `show` is set. Returns false when the server refused; `error` then holds the
// X error code (0 if none was reported).
bool embed(unsigned long window, unsigned long parent, int x, int y, int w, int h, bool show,
           int& error);

// Returns the window to the root window and unmaps it, so tearing it down
// never involves a parent that lives in another process.
void detach(unsigned long window);

// The window's rectangle in its parent's coordinates. False when unreadable.
bool rectInParent(unsigned long window, int& left, int& top, int& right, int& bottom);

void moveResize(unsigned long window, int x, int y, int w, int h);
void map(unsigned long window);
void unmap(unsigned long window);

// Test support: a plain top-level window the embed diagnostics can use as the
// app's window. Returns 0 when there is no X server.
unsigned long createTestWindow(int width, int height);
void destroyTestWindow(unsigned long window);

} // namespace uix11

#endif // !_WIN32

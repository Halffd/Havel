#include "ForeignToplevel.hpp"
#include "WaylandProtocolClient.hpp"
#include "utils/Logger.hpp"

#include <wayland-client.h>
#include <algorithm>
#include <cstring>

extern "C" {
#include "wlr-foreign-toplevel-management-unstable-v1-client-protocol.h"
}

namespace havel {

namespace {
// The zwlr_foreign_toplevel_manager_v1 proxy is a process-wide singleton owned
// by WaylandProtocolClient, so every ForeignToplevel in the process shares it.
// A single process-wide sink owns the listener for as long as the compositor
// connection lives; it must never be torn down while the proxy remains valid,
// or a later instance re-arms a live proxy and libwayland reports
// "proxy ... already has listener" and wedges the client.
//
// current_ points at the instance that should receive the events. When an
// IO/IOBackend is destroyed and a new one initializes, current_ moves to the
// new instance, so window events keep flowing without ever re-arming.
std::mutex &toplevelListenerClaimMutex() {
    static std::mutex mutex;
    return mutex;
}
ForeignToplevel *&toplevelListenerCurrent() {
    static ForeignToplevel *current = nullptr;
    return current;
}
bool &toplevelListenerArmed() {
    static bool armed = false;
    return armed;
}

// Every compositor event arrives on the instance that armed the listener. Route
// to the instance currently serving the connection instead, so an IO backend
// being replaced later still receives window updates.
ForeignToplevel *toplevelEventTarget(void *data) {
    ForeignToplevel *target = toplevelListenerCurrent();
    return target ? target : static_cast<ForeignToplevel *>(data);
}

// stop() is one-shot per compositor session: the manager proxy is process-wide,
// and cleanup() runs on every instance teardown.
bool &toplevelStopSent() {
    static bool sent = false;
    return sent;
}
} // namespace

const struct zwlr_foreign_toplevel_handle_v1_listener ForeignToplevel::toplevelListener_ = {
    .title = ForeignToplevel::handleTitle,
    .app_id = ForeignToplevel::handleAppId,
    .output_enter = ForeignToplevel::handleOutputEnter,
    .output_leave = ForeignToplevel::handleOutputLeave,
    .state = ForeignToplevel::handleState,
    .done = ForeignToplevel::handleDone,
    .closed = ForeignToplevel::handleClosed,
    .parent = ForeignToplevel::handleParent,
};

const struct zwlr_foreign_toplevel_manager_v1_listener ForeignToplevel::managerListener_ = {
    .toplevel = ForeignToplevel::handleToplevel,
    .finished = ForeignToplevel::managerFinished,
};

ForeignToplevel::ForeignToplevel(WaylandProtocolClient &client)
    : client_(client) {}

ForeignToplevel::~ForeignToplevel() {
    cleanup();
}

bool ForeignToplevel::initialize() {
    if (available_) return true;

    if (!client_.hasForeignToplevel()) {
        debug("ForeignToplevel: compositor does not support foreign-toplevel protocol");
        return false;
    }

    manager_ = client_.foreignToplevelManager();
    if (!manager_) return false;

    // Arm the shared listener once per compositor connection, and route events to
    // whichever instance is current. A second add_listener on the same proxy
    // makes libwayland print "proxy ... already has listener" and wedge.
    {
        std::lock_guard<std::mutex> claim(toplevelListenerClaimMutex());
        if (!toplevelListenerArmed()) {
            zwlr_foreign_toplevel_manager_v1_add_listener(manager_,
                                                          &managerListener_,
                                                          this);
            toplevelListenerArmed() = true;
        } else {
            // Inherit the window list the sink collected while we were gone.
            ForeignToplevel *sink = toplevelListenerCurrent();
            if (sink && sink != this) {
                std::lock_guard<std::mutex> data_lock(mutex_);
                std::lock_guard<std::mutex> sink_lock(sink->mutex_);
                windows_ = sink->windows_;
                sink->windows_ = {};
            }
        }
        toplevelListenerCurrent() = this;
    }
    client_.roundtrip();

    available_ = true;
    info("ForeignToplevel: initialized, found {} windows", windows_.size());
    return true;
}

void ForeignToplevel::cleanup() {
    // The listener stays armed for the life of the compositor connection: the
    // proxy belongs to the WaylandProtocolClient singleton and outlives this
    // instance. Only move the event target away, so a later instance that
    // initializes receives the events instead of them landing on freed state.
    {
        std::lock_guard<std::mutex> claim(toplevelListenerClaimMutex());
        if (toplevelListenerCurrent() == this) {
            toplevelListenerCurrent() = nullptr;
        }
    }

    std::lock_guard<std::mutex> lock(mutex_);
    // Order is protocol-mandated: stop() must be sent BEFORE any
    // zwlr_foreign_toplevel_handle_v1 is destroyed. Clearing the manager first
    // leaves the compositor free to keep pending the handles; destroying the
    // handles first and then stopping leaves it referencing a proxy the client
    // already destroyed, which the compositor reports as
    // "wl_display#1: error 0: invalid object N". Verified: that error appeared
    // exactly after this function's old order, under WAYLAND_DEBUG, and
    // disappeared with stop() moved ahead of the handle destroys.
    //
    // cleanup() runs on every instance teardown and the manager proxy is
    // process-wide, so stop() must be sent at most once: a second stop() on the
    // same proxy is the "invalid object 4" seen under WAYLAND_DEBUG.
    if (manager_ && !toplevelStopSent()) {
        zwlr_foreign_toplevel_manager_v1_stop(manager_);
        toplevelStopSent() = true;
    }
    for (auto &w : windows_) {
        if (w.handle) {
            zwlr_foreign_toplevel_handle_v1_destroy(w.handle);
            w.handle = nullptr;
        }
    }
    windows_.clear();
    available_ = false;
}

std::vector<ForeignToplevelWindow> ForeignToplevel::windows() const {
    std::lock_guard<std::mutex> lock(mutex_);
    return windows_;
}

ForeignToplevelWindow ForeignToplevel::activeWindow() const {
    std::lock_guard<std::mutex> lock(mutex_);
    for (const auto &w : windows_) {
        if (w.active) return w;
    }
    return {};
}

bool ForeignToplevel::focusWindow(uint32_t id) {
    std::lock_guard<std::mutex> lock(mutex_);
    for (auto &w : windows_) {
        if (w.id == id && w.handle) {
            zwlr_foreign_toplevel_handle_v1_activate(w.handle, client_.seat());
            client_.roundtrip();
            return true;
        }
    }
    return false;
}

bool ForeignToplevel::closeWindow(uint32_t id) {
    std::lock_guard<std::mutex> lock(mutex_);
    for (auto &w : windows_) {
        if (w.id == id && w.handle) {
            zwlr_foreign_toplevel_handle_v1_close(w.handle);
            client_.roundtrip();
            return true;
        }
    }
    return false;
}

bool ForeignToplevel::minimizeWindow(uint32_t id) {
    std::lock_guard<std::mutex> lock(mutex_);
    for (auto &w : windows_) {
        if (w.id == id && w.handle) {
            zwlr_foreign_toplevel_handle_v1_set_minimized(w.handle);
            client_.roundtrip();
            return true;
        }
    }
    return false;
}

bool ForeignToplevel::maximizeWindow(uint32_t id) {
    std::lock_guard<std::mutex> lock(mutex_);
    for (auto &w : windows_) {
        if (w.id == id && w.handle) {
            zwlr_foreign_toplevel_handle_v1_set_maximized(w.handle);
            client_.roundtrip();
            return true;
        }
    }
    return false;
}

bool ForeignToplevel::setFullscreen(uint32_t id, bool fullscreen) {
    std::lock_guard<std::mutex> lock(mutex_);
    for (auto &w : windows_) {
        if (w.id == id && w.handle) {
            if (fullscreen) {
                zwlr_foreign_toplevel_handle_v1_set_fullscreen(w.handle, nullptr);
            } else {
                zwlr_foreign_toplevel_handle_v1_unset_fullscreen(w.handle);
            }
            client_.roundtrip();
            return true;
        }
    }
    return false;
}

bool ForeignToplevel::pollEvents(int timeoutMs) {
    client_.dispatch(timeoutMs);
    return client_.isConnected();
}

void ForeignToplevel::removeHandle(struct zwlr_foreign_toplevel_handle_v1 *handle) {
    auto it = std::find_if(windows_.begin(), windows_.end(),
                            [handle](const ForeignToplevelWindow &w) { return w.handle == handle; });
    if (it != windows_.end()) {
        if (removeCallback_) removeCallback_(*it);
        if (it->handle) zwlr_foreign_toplevel_handle_v1_destroy(it->handle);
        windows_.erase(it);
    }
}

void ForeignToplevel::handleToplevel(void *data,
                                      struct zwlr_foreign_toplevel_manager_v1 *,
                                      struct zwlr_foreign_toplevel_handle_v1 *toplevel) {
    // Routed through toplevelEventTarget so the current instance is served even
    // though the listener was armed on the first instance to initialize.
    auto *self = toplevelEventTarget(data);
    std::lock_guard<std::mutex> lock(self->mutex_);

    ForeignToplevelWindow w;
    w.id = self->nextId_++;
    w.handle = toplevel;
    self->windows_.push_back(w);

    zwlr_foreign_toplevel_handle_v1_add_listener(toplevel, &toplevelListener_, data);
}

void ForeignToplevel::handleTitle(void *data,
                                   struct zwlr_foreign_toplevel_handle_v1 *toplevel,
                                   const char *title) {
    auto *self = toplevelEventTarget(data);
    std::lock_guard<std::mutex> lock(self->mutex_);

    for (auto &w : self->windows_) {
        if (w.handle == toplevel) {
            w.title = title ? title : "";
            break;
        }
    }
}

void ForeignToplevel::handleAppId(void *data,
                                   struct zwlr_foreign_toplevel_handle_v1 *toplevel,
                                   const char *appId) {
    auto *self = toplevelEventTarget(data);
    std::lock_guard<std::mutex> lock(self->mutex_);

    for (auto &w : self->windows_) {
        if (w.handle == toplevel) {
            w.appId = appId ? appId : "";
            break;
        }
    }
}

void ForeignToplevel::handleOutputEnter(void *data,
                                         struct zwlr_foreign_toplevel_handle_v1 *toplevel,
                                         struct wl_output *output) {
    auto *self = toplevelEventTarget(data);
    std::lock_guard<std::mutex> lock(self->mutex_);

    for (auto &w : self->windows_) {
        if (w.handle == toplevel) {
            for (const auto &o : self->client_.outputs()) {
                if (o.output == output) {
                    w.output = o.name;
                    break;
                }
            }
            break;
        }
    }
}

void ForeignToplevel::handleOutputLeave(void *data,
                                         struct zwlr_foreign_toplevel_handle_v1 *,
                                         struct wl_output *) {
    (void)data;
}

void ForeignToplevel::handleState(void *data,
                                   struct zwlr_foreign_toplevel_handle_v1 *toplevel,
                                   struct wl_array *state) {
    auto *self = toplevelEventTarget(data);
    std::lock_guard<std::mutex> lock(self->mutex_);

    for (auto &w : self->windows_) {
        if (w.handle == toplevel) {
            w.maximized = false;
            w.fullscreen = false;
            w.active = false;
            w.minimized = false;

            auto *states = static_cast<uint32_t *>(state->data);
            size_t count = state->size / sizeof(uint32_t);
            for (size_t i = 0; i < count; ++i) {
                switch (states[i]) {
                    case ZWLR_FOREIGN_TOPLEVEL_HANDLE_V1_STATE_MAXIMIZED:
                        w.maximized = true; break;
                    case ZWLR_FOREIGN_TOPLEVEL_HANDLE_V1_STATE_FULLSCREEN:
                        w.fullscreen = true; break;
                    case ZWLR_FOREIGN_TOPLEVEL_HANDLE_V1_STATE_ACTIVATED:
                        w.active = true; break;
                    case ZWLR_FOREIGN_TOPLEVEL_HANDLE_V1_STATE_MINIMIZED:
                        w.minimized = true; break;
                }
            }
            break;
        }
    }
}

void ForeignToplevel::handleDone(void *data,
                                  struct zwlr_foreign_toplevel_handle_v1 *toplevel) {
    auto *self = toplevelEventTarget(data);
    std::lock_guard<std::mutex> lock(self->mutex_);

    for (const auto &w : self->windows_) {
        if (w.handle == toplevel) {
            if (self->changeCallback_) self->changeCallback_(w);
            break;
        }
    }
}

void ForeignToplevel::handleClosed(void *data,
                                    struct zwlr_foreign_toplevel_handle_v1 *toplevel) {
    auto *self = toplevelEventTarget(data);
    std::lock_guard<std::mutex> lock(self->mutex_);
    self->removeHandle(toplevel);
}

void ForeignToplevel::handleParent(void *data,
                                    struct zwlr_foreign_toplevel_handle_v1 *,
                                    struct zwlr_foreign_toplevel_handle_v1 *) {
    (void)data;
}

void ForeignToplevel::managerFinished(void *data,
                                       struct zwlr_foreign_toplevel_manager_v1 *) {
    auto *self = toplevelEventTarget(data);
    self->available_ = false;
}

} // namespace havel

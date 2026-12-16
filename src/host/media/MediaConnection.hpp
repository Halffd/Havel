#pragma once

#include "utils/ExitHandler.hpp"
#include <atomic>
#include <dbus/dbus.h>
#include <memory>
#include <mutex>
#include <vector>

namespace havel::host {

struct MediaConnectionOwner {
  explicit MediaConnectionOwner(DBusConnection *c) : connection(c) {}
  DBusConnection *connection;
  std::atomic<bool> owned{true};
};

inline std::mutex &mediaOwnerMutex() {
  static auto *mutex = new std::mutex;
  return *mutex;
}

inline std::vector<std::weak_ptr<MediaConnectionOwner>> &mediaOwners() {
  static auto *owners = new std::vector<std::weak_ptr<MediaConnectionOwner>>;
  return *owners;
}

inline void trackMediaConnection(const std::shared_ptr<MediaConnectionOwner> &owner) {
  static std::once_flag shutdown_once;
  std::call_once(shutdown_once, [] {
    havel::registerExitCleanup([] {
      std::vector<std::shared_ptr<MediaConnectionOwner>> live;
      {
        std::lock_guard lock(mediaOwnerMutex());
        for (const auto &weak : mediaOwners()) {
          if (auto current = weak.lock()) live.push_back(std::move(current));
        }
        mediaOwners().clear();
      }
      // Every connection is unref'd BEFORE dbus_shutdown invalidates the
      // process-wide DBus generation. MediaService and MediaControl are both
      // constructed repeatedly, so one flag per service is not enough.
      for (const auto &current : live) {
        if (current->owned.exchange(false)) {
          dbus_connection_set_exit_on_disconnect(current->connection, FALSE);
          dbus_connection_unref(current->connection);
        }
      }
      dbus_shutdown();
    });
  });
  std::lock_guard lock(mediaOwnerMutex());
  mediaOwners().push_back(owner);
}

} // namespace havel::host

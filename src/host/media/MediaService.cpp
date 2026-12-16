/*
 * MediaService.cpp - Media control via MPRIS/DBus
 */
#include "MediaService.hpp"

#include <dbus/dbus.h>
#include <atomic>
#include <memory>
#include <mutex>
#include <stdexcept>
#include <vector>
#include "utils/ExitHandler.hpp"

namespace havel::host {

struct MediaConnectionOwner {
  explicit MediaConnectionOwner(DBusConnection *c) : connection(c) {}
  DBusConnection *connection;
  std::atomic<bool> owned{true};
};

std::mutex &mediaOwnerMutex() {
  static auto *mutex = new std::mutex;
  return *mutex;
}

std::vector<std::weak_ptr<MediaConnectionOwner>> &mediaOwners() {
  static auto *owners = new std::vector<std::weak_ptr<MediaConnectionOwner>>;
  return *owners;
}

void trackMediaConnection(const std::shared_ptr<MediaConnectionOwner> &owner) {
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
      // process-wide DBus generation. The registry is necessary because
      // MediaService is constructed once per bridge call, not once per process.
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

struct MediaService::Impl {
  DBusConnection *connection = nullptr;
  // Ownership handover between this object and the process-lifetime exit
  // cleanup. Non-null once the cleanup is registered; exactly one of the two
  // unrefs the connection. See the constructor for why the cleanup cannot
  // reach through `this`.
  std::shared_ptr<MediaConnectionOwner> connection_owner_;
  std::string active_player;

  struct DBusMessageDeleter {
    void operator()(DBusMessage *message) {
      if (message)
        dbus_message_unref(message);
    }
  };
  using DBusMessagePtr = std::unique_ptr<DBusMessage, DBusMessageDeleter>;

  int64_t get_int64_property(const std::string &property_name) {
    if (active_player.empty()) {
      find_active_player();
      if (active_player.empty()) {
        throw std::runtime_error("No active media player found");
      }
    }

    DBusMessagePtr msg(dbus_message_new_method_call(
        active_player.c_str(), "/org/mpris/MediaPlayer2",
        "org.freedesktop.DBus.Properties", "Get"));

    if (!msg)
      throw std::runtime_error("Failed to create DBus message");

    const char *interface_name = "org.mpris.MediaPlayer2.Player";

    dbus_message_append_args(msg.get(), DBUS_TYPE_STRING, &interface_name,
                             DBUS_TYPE_STRING, &property_name,
                             DBUS_TYPE_INVALID);

    DBusError error;
    dbus_error_init(&error);

    DBusMessagePtr reply(dbus_connection_send_with_reply_and_block(
        connection, msg.get(), 1000, &error));

    if (dbus_error_is_set(&error)) {
      std::string err_msg = error.message;
      dbus_error_free(&error);
      throw std::runtime_error("DBus error: " + err_msg);
    }

    DBusMessageIter iter, variant_iter;
    if (!dbus_message_iter_init(reply.get(), &iter)) {
      throw std::runtime_error("Reply has no arguments");
    }

    dbus_message_iter_recurse(&iter, &variant_iter);

    int64_t value = 0;
    if (dbus_message_iter_get_arg_type(&variant_iter) == DBUS_TYPE_INT64) {
      dbus_message_iter_get_basic(&variant_iter, &value);
    }

    return value;
  }

  void set_int64_property(const std::string &property_name, int64_t value) {
    if (active_player.empty()) {
      find_active_player();
      if (active_player.empty()) {
        throw std::runtime_error("No active media player found");
      }
    }

    DBusMessagePtr msg(dbus_message_new_method_call(
        active_player.c_str(), "/org/mpris/MediaPlayer2",
        "org.freedesktop.DBus.Properties", "Set"));

    if (!msg)
      throw std::runtime_error("Failed to create DBus message");

    const char *interface_name = "org.mpris.MediaPlayer2.Player";

    DBusMessageIter args_iter, variant;
    dbus_message_iter_init_append(msg.get(), &args_iter);
    dbus_message_iter_append_basic(&args_iter, DBUS_TYPE_STRING, &interface_name);
    dbus_message_iter_append_basic(&args_iter, DBUS_TYPE_STRING, &property_name);

    dbus_message_iter_open_container(&args_iter, DBUS_TYPE_VARIANT, "x", &variant);
    dbus_message_iter_append_basic(&variant, DBUS_TYPE_INT64, &value);
    dbus_message_iter_close_container(&args_iter, &variant);

    DBusError error;
    dbus_error_init(&error);

    dbus_connection_send_with_reply_and_block(connection, msg.get(), 1000,
                                               &error);

    if (dbus_error_is_set(&error)) {
      std::string err_msg = error.message;
      dbus_error_free(&error);

      if (err_msg.find("org.freedesktop.DBus.Error.ServiceUnknown") !=
          std::string::npos) {
        active_player = "";
        set_int64_property(property_name, value);
      } else {
        throw std::runtime_error("DBus error: " + err_msg);
      }
    }
  }

  void seek(int64_t offset) {
    if (active_player.empty()) {
      find_active_player();
      if (active_player.empty()) {
        throw std::runtime_error("No active media player found");
      }
    }

    DBusMessagePtr msg(dbus_message_new_method_call(
        active_player.c_str(), "/org/mpris/MediaPlayer2",
        "org.mpris.MediaPlayer2.Player", "Seek"));

    if (!msg)
      throw std::runtime_error("Failed to create DBus message");

    dbus_message_append_args(msg.get(), DBUS_TYPE_INT64, &offset,
                             DBUS_TYPE_INVALID);

    DBusError error;
    dbus_error_init(&error);

    dbus_connection_send_with_reply_and_block(connection, msg.get(), 1000,
                                               &error);

    if (dbus_error_is_set(&error)) {
      std::string err_msg = error.message;
      dbus_error_free(&error);

      if (err_msg.find("org.freedesktop.DBus.Error.ServiceUnknown") !=
          std::string::npos) {
        active_player = "";
        seek(offset);
      } else {
        throw std::runtime_error("DBus error: " + err_msg);
      }
    }
  }

  Impl() {
    DBusError error;
    dbus_error_init(&error);

    connection = dbus_bus_get(DBUS_BUS_SESSION, &error);

    if (dbus_error_is_set(&error)) {
      std::string err_msg = error.message;
      dbus_error_free(&error);
      throw std::runtime_error("Failed to connect to DBus: " + err_msg);
    }

    if (!connection) {
      throw std::runtime_error("Failed to connect to DBus");
    }

    // libdbus keeps internal allocator state (message loader buffers,
    // string pools) alive past the last connection unref; only
    // dbus_shutdown() releases them. Without this, every havel exit
    // reports ~1.6KB of libdbus leaks under LeakSanitizer even after the
    // MediaService is destroyed.
    //
    // Ordering is load-bearing, twice over:
    //   1. dbus_bus_get sets exit_on_disconnect on the shared connection;
    //      dbus_shutdown() tears it down while still flagged and libdbus
    //      then _exit(1)s silently - every `havel run` on a dbus desktop
    //      died with exit code 1 after the script's own output. Clearing
    //      the flag first keeps the process alive (verified with a
    //      minimal libdbus repro).
    //   2. dbus_shutdown() bumps libdbus's generation counter, which
    //      invalidates every DBusConnection* - a later unref asserts
    //      ("connection->generation == _dbus_current_generation") and
    //      SIGABRTs. So the cleanup must do the entire teardown in one
    //      place: clear flag, unref our connection, null the member so
    //      ~Impl cannot touch the stale pointer, and only then shut down.
    // Static destruction order between translation units is unspecified,
    // so the destructor may run after this cleanup; the null guard is
    // what makes that safe.
    //
    // The cleanup must not reach through `this`: the MediaService is
    // created on the stack per bridge call (MediaBridge.cpp), so it is
    // destroyed at the end of that call while this process-lifetime
    // cleanup is still registered. Calling through the stale `this` read
    // freed memory (observed: heap-buffer-overflow in
    // MediaService.cpp under ASAN, at process exit).
    //
    // Instead the cleanup takes the connection pointer by value, and the
    // shared flag records whether the connection is still owned by this
    // object. Exactly one of ~Impl and the exit cleanup unrefs it.
    connection_owner_ = std::make_shared<MediaConnectionOwner>(connection);
    trackMediaConnection(connection_owner_);

    find_active_player();
  }

  ~Impl() {
    if (connection) {
      // Clear before unref: if this destructor runs before the exit
      // cleanup, the connection would otherwise sit in libdbus's shared
      // cache still flagged, and the cleanup's dbus_shutdown() would
      // _exit(1) again. Both orderings must be safe.
      dbus_connection_set_exit_on_disconnect(connection, FALSE);
      if (!connection_owner_ || connection_owner_->owned.exchange(false)) {
        dbus_connection_unref(connection);
      }
      connection = nullptr;
    }
  }

  // Find active MPRIS player
  void find_active_player() {
    DBusMessagePtr msg(dbus_message_new_method_call(
        "org.freedesktop.DBus", "/org/freedesktop/DBus", "org.freedesktop.DBus",
        "ListNames"));

    if (!msg)
      throw std::runtime_error("Failed to create DBus message");

    DBusMessagePtr reply;
    DBusError error;
    dbus_error_init(&error);

    reply.reset(dbus_connection_send_with_reply_and_block(
        connection, msg.get(), 1000, &error));

    if (dbus_error_is_set(&error)) {
      std::string err_msg = error.message;
      dbus_error_free(&error);
      throw std::runtime_error("DBus error: " + err_msg);
    }

    DBusMessageIter iter;
    if (!dbus_message_iter_init(reply.get(), &iter)) {
      throw std::runtime_error("Reply has no arguments");
    }

    if (dbus_message_iter_get_arg_type(&iter) != DBUS_TYPE_ARRAY) {
      throw std::runtime_error("Argument is not an array");
    }

    DBusMessageIter array_iter;
    dbus_message_iter_recurse(&iter, &array_iter);

    std::vector<std::string> players;

    while (dbus_message_iter_get_arg_type(&array_iter) == DBUS_TYPE_STRING) {
      const char *name;
      dbus_message_iter_get_basic(&array_iter, &name);
      std::string name_str(name);

      if (name_str.find("org.mpris.MediaPlayer2.") == 0) {
        players.push_back(name_str);
      }

      dbus_message_iter_next(&array_iter);
    }

    // Select the first available player
    active_player = players.empty() ? "" : players[0];
  }

  // Send a simple method call with no arguments
  void send_simple_command(const std::string &method) {
    if (active_player.empty()) {
      find_active_player();
      if (active_player.empty()) {
        throw std::runtime_error("No active media player found");
      }
    }

    DBusMessagePtr msg(dbus_message_new_method_call(
        active_player.c_str(), "/org/mpris/MediaPlayer2",
        "org.mpris.MediaPlayer2.Player", method.c_str()));

    if (!msg)
      throw std::runtime_error("Failed to create DBus message");

    DBusError error;
    dbus_error_init(&error);

    dbus_connection_send_with_reply_and_block(connection, msg.get(), 1000,
                                              &error);

    if (dbus_error_is_set(&error)) {
      std::string err_msg = error.message;
      dbus_error_free(&error);

      // If the player is no longer available, try to find another one
      if (err_msg.find("org.freedesktop.DBus.Error.ServiceUnknown") !=
          std::string::npos) {
        active_player = "";
        send_simple_command(method); // Retry with a new player
      } else {
        throw std::runtime_error("DBus error: " + err_msg);
      }
    }
  }

  // Get list of available players
  std::vector<std::string> get_available_players() {
    DBusMessagePtr msg(dbus_message_new_method_call(
        "org.freedesktop.DBus", "/org/freedesktop/DBus", "org.freedesktop.DBus",
        "ListNames"));

    if (!msg)
      throw std::runtime_error("Failed to create DBus message");

    DBusMessagePtr reply;
    DBusError error;
    dbus_error_init(&error);

    reply.reset(dbus_connection_send_with_reply_and_block(
        connection, msg.get(), 1000, &error));

    if (dbus_error_is_set(&error)) {
      std::string err_msg = error.message;
      dbus_error_free(&error);
      throw std::runtime_error("DBus error: " + err_msg);
    }

    DBusMessageIter iter;
    if (!dbus_message_iter_init(reply.get(), &iter)) {
      throw std::runtime_error("Reply has no arguments");
    }

    if (dbus_message_iter_get_arg_type(&iter) != DBUS_TYPE_ARRAY) {
      throw std::runtime_error("Argument is not an array");
    }

    DBusMessageIter array_iter;
    dbus_message_iter_recurse(&iter, &array_iter);

    std::vector<std::string> players;

    while (dbus_message_iter_get_arg_type(&array_iter) == DBUS_TYPE_STRING) {
      const char *name;
      dbus_message_iter_get_basic(&array_iter, &name);
      std::string name_str(name);

      if (name_str.find("org.mpris.MediaPlayer2.") == 0) {
        players.push_back(name_str);
      }

      dbus_message_iter_next(&array_iter);
    }

    return players;
  }

  // Get property value
  double get_volume_property() {
    if (active_player.empty()) {
      find_active_player();
      if (active_player.empty()) {
        throw std::runtime_error("No active media player found");
      }
    }

    DBusMessagePtr msg(dbus_message_new_method_call(
        active_player.c_str(), "/org/mpris/MediaPlayer2",
        "org.freedesktop.DBus.Properties", "Get"));

    if (!msg)
      throw std::runtime_error("Failed to create DBus message");

    const char *interface_name = "org.mpris.MediaPlayer2.Player";
    const char *property_name = "Volume";

    dbus_message_append_args(msg.get(), DBUS_TYPE_STRING, &interface_name,
                             DBUS_TYPE_STRING, &property_name,
                             DBUS_TYPE_INVALID);

    DBusError error;
    dbus_error_init(&error);

    DBusMessagePtr reply(dbus_connection_send_with_reply_and_block(
        connection, msg.get(), 1000, &error));

    if (dbus_error_is_set(&error)) {
      std::string err_msg = error.message;
      dbus_error_free(&error);
      throw std::runtime_error("DBus error: " + err_msg);
    }

    // Parse variant containing volume
    DBusMessageIter iter, variant_iter;
    if (!dbus_message_iter_init(reply.get(), &iter)) {
      throw std::runtime_error("Reply has no arguments");
    }

    dbus_message_iter_recurse(&iter, &variant_iter);
    
    double volume = 0.0;
    if (dbus_message_iter_get_arg_type(&variant_iter) == DBUS_TYPE_DOUBLE) {
      dbus_message_iter_get_basic(&variant_iter, &volume);
    }

    return volume;
  }
};

MediaService::MediaService() : impl_(new Impl()) {}

MediaService::~MediaService() { delete impl_; }

void MediaService::playPause() { impl_->send_simple_command("PlayPause"); }

void MediaService::play() { impl_->send_simple_command("Play"); }

void MediaService::pause() { impl_->send_simple_command("Pause"); }

void MediaService::stop() { impl_->send_simple_command("Stop"); }

void MediaService::next() { impl_->send_simple_command("Next"); }

void MediaService::previous() { impl_->send_simple_command("Previous"); }

double MediaService::getVolume() const { return impl_->get_volume_property(); }

void MediaService::setVolume(double volume) {
  if (impl_->active_player.empty()) {
    impl_->find_active_player();
    if (impl_->active_player.empty()) {
      throw std::runtime_error("No active media player found");
    }
  }

  Impl::DBusMessagePtr msg(dbus_message_new_method_call(
      impl_->active_player.c_str(), "/org/mpris/MediaPlayer2",
      "org.freedesktop.DBus.Properties", "Set"));

  if (!msg)
    throw std::runtime_error("Failed to create DBus message");

  const char *interface_name = "org.mpris.MediaPlayer2.Player";
  const char *property_name = "Volume";

  DBusMessageIter args;
  DBusMessageIter variant;

  dbus_message_iter_init_append(msg.get(), &args);
  dbus_message_iter_append_basic(&args, DBUS_TYPE_STRING, &interface_name);
  dbus_message_iter_append_basic(&args, DBUS_TYPE_STRING, &property_name);

  dbus_message_iter_open_container(&args, DBUS_TYPE_VARIANT, "d", &variant);
  dbus_message_iter_append_basic(&variant, DBUS_TYPE_DOUBLE, &volume);
  dbus_message_iter_close_container(&args, &variant);

  DBusError error;
  dbus_error_init(&error);

  dbus_connection_send_with_reply_and_block(impl_->connection, msg.get(), 1000,
                                            &error);

  if (dbus_error_is_set(&error)) {
    std::string err_msg = error.message;
    dbus_error_free(&error);
    throw std::runtime_error("DBus error: " + err_msg);
  }
}

int64_t MediaService::getPosition() const {
  return impl_->get_int64_property("Position");
}

void MediaService::setPosition(int64_t position) {
  int64_t current = getPosition();
  int64_t offset = position - current;
  impl_->seek(offset);
}

std::vector<std::string> MediaService::getAvailablePlayers() const {
  return impl_->get_available_players();
}

std::string MediaService::getActivePlayer() const {
  return impl_->active_player;
}

void MediaService::setActivePlayer(const std::string &player) {
  if (player.find("org.mpris.MediaPlayer2.") == 0) {
    impl_->active_player = player;
  } else {
    impl_->active_player = "org.mpris.MediaPlayer2." + player;
  }
}

bool MediaService::hasPlayer() const { return !impl_->active_player.empty(); }

} // namespace havel::host

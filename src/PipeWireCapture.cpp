#include <Knot/Capture.hpp>

#if defined(__linux__) && !defined(ANDROID)

#include <gio/gio.h>
#include <pipewire/pipewire.h>
#include <spa/debug/types.h>
#include <spa/param/video/format-utils.h>

#include <atomic>
#include <ctime>
#include <format>
#include <functional>
#include <iostream>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

namespace knot {

template<typename Fn>
struct GlibCallback {
  Fn fn;

  static auto make(Fn fn) -> gpointer {
    return new GlibCallback<Fn>{std::move(fn)};
  }

  static void invoke(GDBusConnection* conn, const gchar* sender,
                     const gchar* obj,    const gchar* iface,
                     const gchar* signal, GVariant*    params,
                     gpointer user_data) {
    static_cast<GlibCallback<Fn>*>(user_data)->fn(
        conn, sender, obj, iface, signal, params);
  }

  static void destroy(gpointer user_data) {
    delete static_cast<GlibCallback<Fn>*>(user_data);
  }
};

class PipeWireCaptureDevice : public ICaptureDevice {
private:
  CaptureConfig config_;
  std::shared_ptr<IVideoSink> video_sink_;
  std::shared_ptr<IAudioSink> audio_sink_;
  mutable std::mutex sink_mutex_;

  pw_loop*         loop_    = nullptr;
  pw_context*      context_ = nullptr;
  pw_core*         core_    = nullptr;
  pw_stream*       stream_  = nullptr;
  pw_stream_events stream_events_ = {};
  spa_hook         stream_hook_   = {}; // owned by this object, not the heap

  spa_source* stop_event_ = nullptr;

  std::thread       pw_thread_;
  std::atomic<bool> pw_thread_running_ {false};

  std::thread  glib_thread_;
  GMainLoop*   main_loop_ = nullptr;

  bool     is_capturing_     = false;
  uint32_t pipewire_node_id_ = 0;

  GDBusConnection* connection_   = nullptr;
  std::string      session_handle_;
  std::string      sender_name_;

  auto getRequestHandle(std::string_view token) const -> std::string {
    std::string path = sender_name_;
    if (!path.empty() && path[0] == ':') {
      path.erase(0, 1);
    }
    for (char& c : path) {
      if (c == '.') c = '_';
    }
    return std::format("/org/freedesktop/portal/desktop/request/{}/{}", path, token);
  }

public:
  PipeWireCaptureDevice() {
    srand(time(nullptr));
    pw_init(nullptr, nullptr);

    loop_ = pw_loop_new(nullptr);
    stop_event_ = pw_loop_add_event(loop_, [](void* data, uint64_t) {
      static_cast<PipeWireCaptureDevice*>(data)->pw_thread_running_ = false;
    }, this);

    context_ = pw_context_new(loop_, nullptr, 0);
    core_    = pw_context_connect(context_, nullptr, 0);

    GError* error = nullptr;
    connection_ = g_bus_get_sync(G_BUS_TYPE_SESSION, nullptr, &error);
    if (connection_) {
      sender_name_ = g_dbus_connection_get_unique_name(connection_);
    } else {
      std::cerr << "Failed to connect to session bus: "
                << (error ? error->message : "Unknown error") << '\n';
      if (error) g_error_free(error);
    }

    main_loop_   = g_main_loop_new(nullptr, FALSE);
    glib_thread_ = std::thread([this]() { g_main_loop_run(main_loop_); });

    stream_events_.version = PW_VERSION_STREAM_EVENTS;
    stream_events_.process = onProcess;
  }

  ~PipeWireCaptureDevice() override {
    PipeWireCaptureDevice::stopCapture();

    if (main_loop_) {
      g_main_loop_quit(main_loop_);
      if (glib_thread_.joinable()) glib_thread_.join();
      g_main_loop_unref(main_loop_);
    }

    if (core_)       pw_core_disconnect(core_);
    if (context_)    pw_context_destroy(context_);
    if (loop_)       pw_loop_destroy(loop_);
    if (connection_) g_object_unref(connection_);

    pw_deinit();
  }

  auto configure(const CaptureConfig& config) -> bool override {
    config_ = config;
    return true;
  }

  void setAudioSink(std::shared_ptr<IAudioSink> sink) override {
    std::lock_guard lock(sink_mutex_);
    audio_sink_ = std::move(sink);
  }

  void setVideoSink(std::shared_ptr<IVideoSink> sink) override {
    std::lock_guard lock(sink_mutex_);
    video_sink_ = std::move(sink);
  }

  void removeVideoSink() override {
    std::lock_guard lock(sink_mutex_);
    video_sink_.reset();
  }

  void removeAudioSink() override {
    std::lock_guard lock(sink_mutex_);
    audio_sink_.reset();
  }

  auto startCapture() -> bool override {
    if (pipewire_node_id_ == 0 || is_capturing_) return false;

    stream_ = pw_stream_new(core_, "KnotCapture",
        pw_properties_new(
            PW_KEY_MEDIA_TYPE, "Video",
            PW_KEY_MEDIA_CATEGORY, "Capture",
            PW_KEY_MEDIA_ROLE, "Screen",
            nullptr));
    if (!stream_) return false;

    pw_stream_add_listener(stream_, &stream_hook_, &stream_events_, this);

    uint8_t          buffer[1024];
    spa_pod_builder  b = SPA_POD_BUILDER_INIT(buffer, sizeof(buffer));
    const spa_pod*   params[1];

    spa_video_info_raw video_info = SPA_VIDEO_INFO_RAW_INIT(
        .format = SPA_VIDEO_FORMAT_BGRx,
        .size   = SPA_RECTANGLE(config_.targetWidth, config_.targetHeight));
    params[0] = reinterpret_cast<const spa_pod*>(
        spa_format_video_raw_build(&b, SPA_PARAM_EnumFormat, &video_info));

    if (pw_stream_connect(stream_, PW_DIRECTION_INPUT, pipewire_node_id_,
            static_cast<pw_stream_flags>(
                PW_STREAM_FLAG_AUTOCONNECT | PW_STREAM_FLAG_MAP_BUFFERS),
            params, 1) < 0) {
      return false;
    }

    pw_thread_running_ = true;
    pw_thread_ = std::thread([this]() {
      while (pw_thread_running_) {
        pw_loop_iterate(loop_, -1);
      }
    });

    is_capturing_ = true;
    return true;
  }

  auto stopCapture() -> bool override {
    if (stop_event_) pw_loop_signal_event(loop_, stop_event_);
    if (pw_thread_.joinable()) pw_thread_.join();

    if (stream_) {
      pw_stream_destroy(stream_);
      stream_ = nullptr;
    }

    is_capturing_ = false;
    return true;
  }

  auto isCapturing() const -> bool override { return is_capturing_; }
  auto hasSystemPicker() const -> bool override { return true; }

  void openSystemPicker(std::function<void(bool)> callback) override {
    if (!connection_) {
      if (callback) callback(false);
      return;
    }
    portalHandshake(std::move(callback));
  }

private:

  void portalHandshake(std::function<void(bool)> callback) {
    createSession([this, callback = std::move(callback)](
                      bool success, const std::string& session_handle) mutable {
      if (!success) { if (callback) callback(false); return; }
      session_handle_ = session_handle;

      selectSources([this, callback = std::move(callback)](bool ok) mutable {
        if (!ok) { if (callback) callback(false); return; }

        startSession([this, callback = std::move(callback)](
                         bool ok2, uint32_t node_id) mutable {
          if (ok2) pipewire_node_id_ = node_id;
          if (callback) callback(ok2);
        });
      });
    });
  }

  template<typename Fn>
  void subscribeOnce(const std::string& request_path, Fn handler) {
    using SigFn = std::function<void(GDBusConnection*, const gchar*,
                                     const gchar*,    const gchar*,
                                     const gchar*,    GVariant*)>;
    using CB = GlibCallback<SigFn>;

    auto* sub_id = new guint(0);

    SigFn wrapper = [this, sub_id, handler = std::move(handler)](
                        GDBusConnection*, const gchar*, const gchar*,
                        const gchar*,     const gchar*, GVariant* parameters) {
      g_dbus_connection_signal_unsubscribe(connection_, *sub_id);
      delete sub_id;
      handler(parameters);
    };

    *sub_id = g_dbus_connection_signal_subscribe(
        connection_,
        "org.freedesktop.portal.Desktop",
        "org.freedesktop.portal.Request",
        "Response",
        request_path.c_str(),
        nullptr,
        static_cast<GDBusSignalFlags>(G_DBUS_SIGNAL_FLAGS_NO_MATCH_RULE),
        &CB::invoke,
        CB::make(std::move(wrapper)),
        &CB::destroy);
  }

  void createSession(std::function<void(bool, std::string)> callback) {
    std::string token        = "knot_create_" + std::to_string(rand());
    std::string request_path = getRequestHandle(token);

    subscribeOnce(request_path,
        [callback = std::move(callback)](GVariant* parameters) {
          uint32_t  response = 0;
          GVariant* results  = nullptr;
          g_variant_get(parameters, "(u@a{sv})", &response, &results);

          if (response == 0) {
            const gchar* session_handle = nullptr;
            g_variant_lookup(results, "session_handle", "&s", &session_handle);
            callback(true, session_handle ? session_handle : "");
          } else {
            callback(false, "");
          }
          if (results) g_variant_unref(results);
        });

    GVariantBuilder opt_builder;
    g_variant_builder_init(&opt_builder, G_VARIANT_TYPE_VARDICT);
    g_variant_builder_add(&opt_builder, "{sv}", "session_handle_token",
                          g_variant_new_string(token.c_str()));
    g_variant_builder_add(&opt_builder, "{sv}", "handle_token",
                          g_variant_new_string(token.c_str()));

    g_dbus_connection_call(connection_,
        "org.freedesktop.portal.Desktop",
        "/org/freedesktop/portal/desktop",
        "org.freedesktop.portal.ScreenCast", "CreateSession",
        g_variant_new("(a{sv})", &opt_builder),
        nullptr, G_DBUS_CALL_FLAGS_NONE, -1, nullptr, nullptr, nullptr);
  }

  void selectSources(std::function<void(bool)> callback) {
    std::string token        = "knot_select_" + std::to_string(rand());
    std::string request_path = getRequestHandle(token);

    subscribeOnce(request_path,
        [callback = std::move(callback)](GVariant* parameters) {
          uint32_t response = 0;
          g_variant_get(parameters, "(u@a{sv})", &response, nullptr);
          callback(response == 0);
        });

    GVariantBuilder opt_builder;
    g_variant_builder_init(&opt_builder, G_VARIANT_TYPE_VARDICT);
    g_variant_builder_add(&opt_builder, "{sv}", "handle_token",
                          g_variant_new_string(token.c_str()));
    g_variant_builder_add(&opt_builder, "{sv}", "types",
                          g_variant_new_uint32(1 | 2)); // Screen | Window
    g_variant_builder_add(&opt_builder, "{sv}", "multiple",
                          g_variant_new_boolean(FALSE));
    g_variant_builder_add(&opt_builder, "{sv}", "cursor_mode",
                          g_variant_new_uint32(2)); // Embedded

    g_dbus_connection_call(connection_,
        "org.freedesktop.portal.Desktop",
        "/org/freedesktop/portal/desktop",
        "org.freedesktop.portal.ScreenCast", "SelectSources",
        g_variant_new("(oa{sv})", session_handle_.c_str(), &opt_builder),
        nullptr, G_DBUS_CALL_FLAGS_NONE, -1, nullptr, nullptr, nullptr);
  }

  void startSession(std::function<void(bool, uint32_t)> callback) {
    std::string token        = "knot_start_" + std::to_string(rand());
    std::string request_path = getRequestHandle(token);

    subscribeOnce(request_path,
        [callback = std::move(callback)](GVariant* parameters) {
          uint32_t  response = 0;
          GVariant* results  = nullptr;
          g_variant_get(parameters, "(u@a{sv})", &response, &results);

          if (response == 0 && results) {
            GVariant* streams = nullptr;
            g_variant_lookup(results, "streams", "@a(ua{sv})", &streams);
            if (streams) {
              GVariantIter iter;
              g_variant_iter_init(&iter, streams);
              uint32_t node_id = 0;
              if (g_variant_iter_next(&iter, "(u@a{sv})", &node_id, nullptr)) {
                callback(true, node_id);
              } else {
                callback(false, 0);
              }
              g_variant_unref(streams);
            } else {
              callback(false, 0);
            }
            g_variant_unref(results);
          } else {
            if (results) g_variant_unref(results);
            callback(false, 0);
          }
        });

    GVariantBuilder opt_builder;
    g_variant_builder_init(&opt_builder, G_VARIANT_TYPE_VARDICT);
    g_variant_builder_add(&opt_builder, "{sv}", "handle_token",
                          g_variant_new_string(token.c_str()));

    g_dbus_connection_call(connection_,
        "org.freedesktop.portal.Desktop",
        "/org/freedesktop/portal/desktop",
        "org.freedesktop.portal.ScreenCast", "Start",
        g_variant_new("(osa{sv})", session_handle_.c_str(), "", &opt_builder),
        nullptr, G_DBUS_CALL_FLAGS_NONE, -1, nullptr, nullptr, nullptr);
  }

  static void onProcess(void* data) {
    auto* self = static_cast<PipeWireCaptureDevice*>(data);
    pw_buffer* b = pw_stream_dequeue_buffer(self->stream_);
    if (!b) return;

    spa_buffer* buf = b->buffer;
    if (buf->datas[0].data == nullptr) {
      pw_stream_queue_buffer(self->stream_, b);
      return;
    }

    std::lock_guard lock(self->sink_mutex_);
    if (self->video_sink_) {
      VideoFrame frame   = {};
      frame.data         = {static_cast<uint8_t*>(buf->datas[0].data),
                            buf->datas[0].chunk->size};
      frame.width        = self->config_.targetWidth;
      frame.height       = self->config_.targetHeight;
      frame.stride       = buf->datas[0].chunk->stride;
      frame.pixel_format = PIXEL_FORMAT_BGRA_8888_UINT;
      frame.timestamp    = buf->datas[0].chunk->offset;
      self->video_sink_->onVideoFrame(frame);
    }

    pw_stream_queue_buffer(self->stream_, b);
  }
};

auto ICaptureDevice::Create() -> std::unique_ptr<ICaptureDevice> {
  return std::make_unique<PipeWireCaptureDevice>();
}

auto EnumerateMonitors() -> std::vector<MonitorInfo> {
  return {};
}

} // namespace knot

#endif

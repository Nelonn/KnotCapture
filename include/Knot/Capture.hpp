#pragma once

#include <functional>
#include <memory>
#include <span>
#include <string>
#include <vector>

namespace knot {

enum PixelFormat : uint8_t {
  PIXEL_FORMAT_UNKNOWN = 0,
  PIXEL_FORMAT_RGBA_8888_UINT = 1,
  PIXEL_FORMAT_BGRA_8888_UINT = 2,
  PIXEL_FORMAT_ABGR_8888_UINT = 3,
  PIXEL_FORMAT_RGBA_1010102_UINT = 4,
  PIXEL_FORMAT_RGBA_16161616_FLOAT = 5,
  PIXEL_FORMAT_YUV420 = 6,
  PIXEL_FORMAT_NV12 = 7,
};

enum SampleFormat : uint8_t {
  SAMPLE_FORMAT_UNKNOWN = 0,
  SAMPLE_FORMAT_S16 = 1,
  SAMPLE_FORMAT_F32 = 1,
};

struct VideoFrame {
  uint64_t timestamp = 0;
  PixelFormat pixel_format = PIXEL_FORMAT_UNKNOWN;
  std::span<const uint8_t> data;
  size_t width = 0;
  size_t height = 0;
  size_t stride = 0;
};

struct AudioFrame {
  uint64_t timestamp = 0;
  SampleFormat sample_format = SAMPLE_FORMAT_UNKNOWN;
  std::span<const uint8_t> data;
  uint8_t bits_per_sample = 0;
  size_t sample_count = 0; // samples per channel
  size_t channel_count = 0;
  uint32_t sample_rate = 0;
};

using MonitorId = uintptr_t;

struct MonitorInfo {
  MonitorId id = 0;
  uint32_t width = 0;
  uint32_t height = 0;
  int32_t origin_x = 0;
  int32_t origin_y = 0;
  double refresh_rate = 0;
  std::string name;
  bool is_primary = false;
};

auto EnumerateMonitors() -> std::vector<MonitorInfo>;


struct CaptureConfig {
  MonitorId monitor_id = 0; // 0 = primary monitor
  bool captureVideo = true;
  bool captureAudio = false;
  bool showCursor = true;
  bool scaleToFit = false;
  uint32_t targetWidth = 0;  // 0 = native resolution
  uint32_t targetHeight = 0; // 0 = native resolution
  uint32_t targetFps = 60;
  uint32_t audioSampleRate = 44100;
  uint32_t audioChannels = 2;
};

class IAudioSink {
public:
  virtual ~IAudioSink() = default;

  virtual void onAudioFrame(const AudioFrame& frame) = 0;

  virtual void onAudioError(const std::string& error) = 0;
};

class IVideoSink {
public:
  virtual ~IVideoSink() = default;

  virtual void onVideoFrame(const VideoFrame& frame) = 0;

  virtual void onVideoError(const std::string& error) = 0;
};

class ICaptureDevice {
public:
  static auto Create() -> std::unique_ptr<ICaptureDevice>;

  virtual ~ICaptureDevice() = default;

  virtual auto configure(const CaptureConfig& config) -> bool = 0;

  virtual void setAudioSink(std::shared_ptr<IAudioSink> sink) = 0;

  virtual void setVideoSink(std::shared_ptr<IVideoSink> sink) = 0;

  virtual void removeVideoSink() = 0;

  virtual void removeAudioSink() = 0;

  virtual auto startCapture() -> bool = 0;

  virtual auto stopCapture() -> bool = 0;

  virtual auto isCapturing() const -> bool = 0;

  virtual auto hasSystemPicker() const -> bool = 0;

  virtual void openSystemPicker(std::function<void(bool)> callback) = 0;
};

} // namespace knot

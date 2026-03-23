#include <Knot/Capture.hpp>

#if defined(_WIN32)

#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <thread>
#include <chrono>
#include <mutex>
#include <functional>
#include <Windows.h>
#include <dxgi1_2.h>
#include <dxgi1_6.h>
#include <d3d11.h>
#include <dwmapi.h>
#include <wrl/client.h>
#include <ProcessLoopbackCapture.hpp>

using Microsoft::WRL::ComPtr;

using namespace knot;

static auto wstr_to_utf8(const wchar_t* wide_str) -> std::string {
  int buffer_size = WideCharToMultiByte(CP_UTF8, 0, wide_str, -1, nullptr, 0, nullptr, nullptr);
  std::string result(buffer_size - 1, '\0');
  WideCharToMultiByte(CP_UTF8, 0, wide_str, -1, &result[0], buffer_size, nullptr, nullptr);
  return result;
}

static auto win_get_monitor_name(LPCWSTR device) -> std::string {
  UINT32 flags = QDC_ONLY_ACTIVE_PATHS;
  UINT32 path_count;
  UINT32 mode_count;
  if (ERROR_SUCCESS != GetDisplayConfigBufferSizes(flags, &path_count, &mode_count)) return {};
  std::vector<DISPLAYCONFIG_PATH_INFO> paths(path_count);
  std::vector<DISPLAYCONFIG_MODE_INFO> modes(mode_count);
  if (ERROR_SUCCESS != QueryDisplayConfig(flags, &path_count, paths.data(), &mode_count, modes.data(), nullptr)) return {};
  paths.resize(path_count);
  modes.resize(mode_count);
  size_t len = paths.size();
  for (size_t i = 0; i < len; i++) {
    const DISPLAYCONFIG_PATH_INFO& path = paths[i];

    DISPLAYCONFIG_SOURCE_DEVICE_NAME source_device;
    source_device.header.type = DISPLAYCONFIG_DEVICE_INFO_GET_SOURCE_NAME;
    source_device.header.size = sizeof(source_device);
    source_device.header.adapterId = path.sourceInfo.adapterId;
    source_device.header.id = path.sourceInfo.id;
    if (ERROR_SUCCESS != DisplayConfigGetDeviceInfo(&source_device.header)) continue;
    if (wcscmp(device, source_device.viewGdiDeviceName) != 0) continue;

    DISPLAYCONFIG_TARGET_DEVICE_NAME target_name = {};
    target_name.header.type = DISPLAYCONFIG_DEVICE_INFO_GET_TARGET_NAME;
    target_name.header.size = sizeof(target_name);
    target_name.header.adapterId = path.targetInfo.adapterId;
    target_name.header.id = path.targetInfo.id;
    if (ERROR_SUCCESS != DisplayConfigGetDeviceInfo(&target_name.header)) continue;
    if (!target_name.flags.friendlyNameFromEdid) continue;
    return wstr_to_utf8(target_name.monitorFriendlyDeviceName);
  }
  return {};
}

static BOOL CALLBACK MonitorEnumProc(HMONITOR hMonitor, HDC, LPRECT rect, LPARAM dwData) {
  auto* monitors = reinterpret_cast<std::vector<MonitorInfo>*>(dwData);

  MONITORINFOEXW mi;
  mi.cbSize = sizeof(MONITORINFOEXW);
  if (GetMonitorInfoW(hMonitor, &mi)) {
    DISPLAY_DEVICEW dd;
    dd.cb = sizeof(dd);
    if (EnumDisplayDevicesW(mi.szDevice, 0, &dd, 0)) {
      if (dd.StateFlags & DISPLAY_DEVICE_ACTIVE && !(dd.StateFlags & DISPLAY_DEVICE_MIRRORING_DRIVER)) {
        MonitorInfo monitor;
        monitor.id = reinterpret_cast<uintptr_t>(hMonitor);
        monitor.width = rect->right - rect->left;
        monitor.height = rect->bottom - rect->top;
        monitor.origin_x = rect->left;
        monitor.origin_y = rect->top;
        {
          DEVMODEW dm = {};
          dm.dmSize = sizeof(dm);
          if (EnumDisplaySettingsW(mi.szDevice, ENUM_CURRENT_SETTINGS, &dm)) { monitor.refresh_rate = static_cast<double>(dm.dmDisplayFrequency); }
        }
        if ((monitor.name = win_get_monitor_name(mi.szDevice)).empty()) { monitor.name = wstr_to_utf8(dd.DeviceString); }
        monitor.is_primary = mi.dwFlags & MONITORINFOF_PRIMARY;
        monitors->emplace_back(std::move(monitor));
      }
    }
  }
  return TRUE;
}

auto EnumerateMonitors() -> std::vector<MonitorInfo> {
  std::vector<MonitorInfo> monitors;
  EnumDisplayMonitors(nullptr, nullptr, MonitorEnumProc, reinterpret_cast<LPARAM>(&monitors));
  return monitors;
}

struct ColorInfo {
  bool hdr = false;
  uint8_t bits = 8;
};

static auto GetMonitorColorInfo(HMONITOR monitor) -> ColorInfo {
  ComPtr<IDXGIFactory1> factory;
  if (FAILED(CreateDXGIFactory1(__uuidof(IDXGIFactory1), &factory))) return {};
  ComPtr<IDXGIAdapter> adapter;
  for (UINT adapter_idx = 0; SUCCEEDED(factory->EnumAdapters(adapter_idx, &adapter)); adapter_idx++) {
    ComPtr<IDXGIOutput> output;
    for (UINT output_idx = 0; SUCCEEDED(adapter->EnumOutputs(output_idx, &output)); output_idx++) {
      DXGI_OUTPUT_DESC1 desc1;
      ComPtr<IDXGIOutput6> output6;
      if (FAILED(output->QueryInterface(IID_PPV_ARGS(&output6)))) continue;
      if (FAILED(output6->GetDesc1(&desc1))) continue;
      if (desc1.Monitor != monitor) continue;
      return ColorInfo{
          .hdr = desc1.ColorSpace == DXGI_COLOR_SPACE_RGB_FULL_G2084_NONE_P2020,
          .bits = static_cast<uint8_t>(desc1.BitsPerColor),
      };
    }
  }
  return {};
}

class DesktopDuplicationCapture {
private:
  HMONITOR monitor_ = nullptr;

  ComPtr<ID3D11Device> d3d11_device_;
  ComPtr<ID3D11DeviceContext> d3d11_context_;

  ComPtr<IDXGIOutputDuplication> duplication_;
  ComPtr<ID3D11Texture2D> staging_texture_;

public:
  D3D11_TEXTURE2D_DESC textureDesc = {};

public:
  DesktopDuplicationCapture() = default;
  ~DesktopDuplicationCapture() { Cleanup(); }

  auto Initialize(HMONITOR monitor, ID3D11Device* existing_device = nullptr) -> HRESULT {
    this->monitor_ = monitor;

    HRESULT hr = S_OK;

    if (existing_device) {
      d3d11_device_ = existing_device;
      d3d11_device_->AddRef();
    } else {
      hr = CreateD3D11Device();
      if (FAILED(hr)) return hr;
    }

    hr = SetupDuplication();
    if (FAILED(hr)) return hr;

    hr = CreateStagingTexture();
    if (FAILED(hr)) return hr;

    return S_OK;
  }

  auto CopyToSystemMemory(ID3D11Texture2D* texture, std::vector<uint8_t>& data) -> HRESULT {
    if (!d3d11_context_ || !staging_texture_) { return E_FAIL; }

    d3d11_context_->CopyResource(staging_texture_.Get(), texture);

    D3D11_MAPPED_SUBRESOURCE mapped;
    HRESULT hr = d3d11_context_->Map(staging_texture_.Get(), 0, D3D11_MAP_READ, 0, &mapped);
    if (FAILED(hr)) return hr;

    UINT data_size = mapped.RowPitch * textureDesc.Height;
    data.resize(data_size);
    memcpy(data.data(), mapped.pData, data_size);

    d3d11_context_->Unmap(staging_texture_.Get(), 0);
    return S_OK;
  }

  auto CaptureFrame(const std::function<void(ID3D11Texture2D*)>& callback) -> bool {
    if (!duplication_) return false;

    ComPtr<IDXGIResource> desktop_resource;
    DXGI_OUTDUPL_FRAME_INFO frame_info;

    HRESULT hr = duplication_->AcquireNextFrame(0, &frame_info, &desktop_resource);

    if (FAILED(hr)) {
      if (hr == DXGI_ERROR_WAIT_TIMEOUT) {
        // No new frame
      } else if (hr == DXGI_ERROR_ACCESS_LOST) {
        SetupDuplication();
      }

      return false;
    }

    if (frame_info.LastPresentTime.QuadPart == 0) {
      duplication_->ReleaseFrame();
      return false;
    }

    ComPtr<ID3D11Texture2D> texture;
    hr = desktop_resource->QueryInterface(IID_PPV_ARGS(&texture));
    if (FAILED(hr)) {
      duplication_->ReleaseFrame();
      return false;
    }

    if (callback) {
      callback(texture.Get());
    }

    duplication_->ReleaseFrame();

    return true;
  }

private:
  auto CreateD3D11Device() -> HRESULT {
    D3D_FEATURE_LEVEL feature_levels[] = {
        D3D_FEATURE_LEVEL_11_1,
        D3D_FEATURE_LEVEL_11_0,
        D3D_FEATURE_LEVEL_10_1,
        D3D_FEATURE_LEVEL_10_0,
    };

    UINT create_flags = D3D11_CREATE_DEVICE_BGRA_SUPPORT;
#if defined(_DEBUG)
    create_flags |= D3D11_CREATE_DEVICE_DEBUG;
#endif

    HRESULT hr = D3D11CreateDevice(
        nullptr,
        D3D_DRIVER_TYPE_HARDWARE,
        nullptr,
        create_flags,
        feature_levels,
        ARRAYSIZE(feature_levels),
        D3D11_SDK_VERSION,
        &d3d11_device_,
        nullptr,
        &d3d11_context_);
    if (FAILED(hr)) return hr;

    return S_OK;
  }

  auto SetupDuplication() -> HRESULT {
    if (duplication_) {
      duplication_.Reset();
    }

    SetProcessDpiAwarenessContext(DPI_AWARENESS_CONTEXT_PER_MONITOR_AWARE_V2);
    //SetThreadDpiAwarenessContext(DPI_AWARENESS_CONTEXT_PER_MONITOR_AWARE); // Or maybe this, or maybe V2

    ComPtr<IDXGIDevice> dxgi_device;
    HRESULT hr = d3d11_device_->QueryInterface(IID_PPV_ARGS(&dxgi_device));
    if (FAILED(hr)) return hr;

    ComPtr<IDXGIAdapter> adapter;
    hr = dxgi_device->GetAdapter(&adapter);
    if (FAILED(hr)) return hr;

    ComPtr<IDXGIOutput> output;
    hr = FindOutputByMonitor(adapter.Get(), monitor_, &output);
    if (FAILED(hr)) return hr;

    ComPtr<IDXGIOutput6> output6;
    hr = output->QueryInterface(IID_PPV_ARGS(&output6));
    if (FAILED(hr)) {
      ComPtr<IDXGIOutput1> output1;
      hr = output->QueryInterface(IID_PPV_ARGS(&output1));
      if (FAILED(hr)) return hr;

      return output1->DuplicateOutput(d3d11_device_.Get(), &duplication_);
    }

    DXGI_OUTPUT_DESC1 desc1;
    hr = output6->GetDesc1(&desc1);
    if (FAILED(hr)) return hr;

    textureDesc.Width = desc1.DesktopCoordinates.right - desc1.DesktopCoordinates.left;
    textureDesc.Height = desc1.DesktopCoordinates.bottom - desc1.DesktopCoordinates.top;

    // Search for `Display Scan-Out` here https://learn.microsoft.com/en-us/windows/win32/direct3ddxgi/format-support-for-direct3d-11-0-feature-level-hardware
    constexpr static DXGI_FORMAT SUPPORTED_FORMATS[6] = {
        DXGI_FORMAT_R16G16B16A16_FLOAT,
        DXGI_FORMAT_R10G10B10A2_UNORM,
        DXGI_FORMAT_R8G8B8A8_UNORM,
        DXGI_FORMAT_R8G8B8A8_UNORM_SRGB,
        DXGI_FORMAT_B8G8R8A8_UNORM,
        DXGI_FORMAT_B8G8R8A8_UNORM_SRGB,
        //DXGI_FORMAT_R10G10B10_XR_BIAS_A2_UNORM,
    };
    return output6->DuplicateOutput1(d3d11_device_.Get(), 0, 6, SUPPORTED_FORMATS, &duplication_);
  }

  static auto FindOutputByMonitor(IDXGIAdapter* adapter, HMONITOR monitor, IDXGIOutput** output) -> HRESULT {
    UINT i = 0;
    ComPtr<IDXGIOutput> current_output;

    while (adapter->EnumOutputs(i++, &current_output) != DXGI_ERROR_NOT_FOUND) {
      DXGI_OUTPUT_DESC desc;
      HRESULT hr = current_output->GetDesc(&desc);
      if (SUCCEEDED(hr) && desc.Monitor == monitor) {
        *output = current_output.Detach();
        return S_OK;
      }
      current_output.Reset();
    }

    return DXGI_ERROR_NOT_FOUND;
  }

  auto CreateStagingTexture() -> HRESULT {
    if (!duplication_) return E_FAIL;

    DXGI_OUTDUPL_DESC desc;
    duplication_->GetDesc(&desc);

    textureDesc.Width = desc.ModeDesc.Width;
    textureDesc.Height = desc.ModeDesc.Height;
    textureDesc.MipLevels = 1;
    textureDesc.ArraySize = 1;
    textureDesc.Format = desc.ModeDesc.Format;
    textureDesc.SampleDesc.Count = 1;
    textureDesc.SampleDesc.Quality = 0;
    textureDesc.Usage = D3D11_USAGE_STAGING;
    textureDesc.BindFlags = 0;
    textureDesc.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
    textureDesc.MiscFlags = 0;

    return d3d11_device_->CreateTexture2D(&textureDesc, nullptr, &staging_texture_);
  }

  void Cleanup() {
    duplication_.Reset();
    staging_texture_.Reset();
    d3d11_context_.Reset();
    d3d11_device_.Reset();
  }
};

enum class CaptureSyncMethod : uint8_t {
  VBlank, // Sync with VBlank using DwmFlush
  PresentEvent, // Use Present Event
  Polling, // Active polling Desktop Duplication
  Hybrid, // Hybrid
};

class CaptureSync {
private:
  std::function<void(ID3D11Texture2D*)> callback_;

  DesktopDuplicationCapture* capture_instance_ = nullptr;
  CaptureSyncMethod sync_method_;

  std::atomic<bool> running_ = false;
  std::atomic<uint64_t> frame_counter_ = 0;
  std::thread sync_thread_;
  std::function<void()> capture_callback_;

  HANDLE present_event_ = nullptr;

public:
  explicit CaptureSync(DesktopDuplicationCapture* captureInstance, CaptureSyncMethod method = CaptureSyncMethod::Hybrid)
      : capture_instance_(captureInstance)
      , sync_method_(method) {}

  ~CaptureSync() {
    Stop();
  }

  void SetCallback(std::function<void(ID3D11Texture2D*)>&& callback_in) {
    callback_ = std::move(callback_in);
  }

  auto Initialize(IDXGISwapChain* swap_chain = nullptr) -> HRESULT {
    if (sync_method_ == CaptureSyncMethod::PresentEvent && swap_chain) { return InitializePresentEvent(swap_chain); }
    return S_OK;
  }

  void Start(const std::function<void()>& capture_callback) {
    if (running_) return;

    running_ = true;
    capture_callback_ = capture_callback;

    switch (sync_method_) {
      case CaptureSyncMethod::VBlank: sync_thread_ = std::thread(&CaptureSync::VBlankSyncLoop, this);
        break;
      case CaptureSyncMethod::PresentEvent: sync_thread_ = std::thread(&CaptureSync::PresentEventLoop, this);
        break;
      case CaptureSyncMethod::Polling: sync_thread_ = std::thread(&CaptureSync::PollingLoop, this);
        break;
      case CaptureSyncMethod::Hybrid: sync_thread_ = std::thread(&CaptureSync::HybridSyncLoop, this);
        break;
      default: break;
    }
  }

  void Stop() {
    running_ = false;
    if (sync_thread_.joinable()) { sync_thread_.join(); }
  }

  auto GetFrameCounter() const -> uint64_t { return frame_counter_; }

private:
  auto TryCaptureFrame() -> bool {
    if (!capture_instance_) return false;

    if (!capture_instance_->CaptureFrame(callback_)) {
      return false;
    }

    return true;
  }

  void VBlankSyncLoop() {
    while (running_) {
      HRESULT hr = DwmFlush();
      if (SUCCEEDED(hr) && running_) {
        if (capture_callback_) { capture_callback_(); }
        ++frame_counter_;
      }
    }
  }

  void PresentEventLoop() {
    if (!present_event_) return;

    while (running_) {
      DWORD result = WaitForSingleObject(present_event_, 100);
      if (result == WAIT_OBJECT_0 && running_) {
        if (capture_callback_) { capture_callback_(); }
        ++frame_counter_;
      }
    }
  }

  void PollingLoop() {
    while (running_) {
      if (capture_callback_) { capture_callback_(); }
      ++frame_counter_;

      std::this_thread::sleep_for(std::chrono::microseconds(100));
    }
  }

  void HybridSyncLoop() {
    int consecutive_empty_frames = 0;

    while (running_) {
      HRESULT hr = DwmFlush();
      if (FAILED(hr) || !running_) continue;

      if (TryCaptureFrame()) {
        consecutive_empty_frames = 0;
      } else {
        consecutive_empty_frames++;
        if (consecutive_empty_frames > 2) {
          for (int i = 0; i < 3 && running_; i++) {
            std::this_thread::sleep_for(std::chrono::microseconds(500));
            if (TryCaptureFrame()) {
              consecutive_empty_frames = 0;
              break;
            }
          }
        }
      }
    }
  }

  auto InitializePresentEvent(IDXGISwapChain* swapChain) -> HRESULT {
    // DXGI 1.5+
    ComPtr<IDXGISwapChain2> swap_chain2;
    HRESULT hr = swapChain->QueryInterface(IID_PPV_ARGS(&swap_chain2));
    if (FAILED(hr)) return hr;

    hr = swap_chain2->SetMaximumFrameLatency(1);
    if (FAILED(hr)) return hr;

    present_event_ = swap_chain2->GetFrameLatencyWaitableObject();
    if (!present_event_) return E_FAIL;

    return S_OK;
  }

  void SetCaptureInstance(DesktopDuplicationCapture* capture) { capture_instance_ = capture; }

};

class WindowsCapture : public ICaptureDevice {
public:
  CaptureConfig capture_config;
  mutable std::mutex sink_mutex;
  std::shared_ptr<IVideoSink> video_sink;
  std::shared_ptr<IAudioSink> audio_sink;
  std::unique_ptr<DesktopDuplicationCapture> desktop_duplication;
  std::unique_ptr<CaptureSync> capture_sync;
  ProcessLoopbackCapture loopback_capture;

  WindowsCapture() = default;
  ~WindowsCapture() override = default;

  auto configure(const CaptureConfig& config) -> bool override {
    capture_config = config;
    loopback_capture.SetCaptureFormat(config.audioSampleRate, 16, config.audioChannels, WAVE_FORMAT_PCM);
    loopback_capture.SetTargetProcess(GetCurrentProcessId(), false);
    loopback_capture.SetCallback([](const std::vector<unsigned char>::iterator& begin, const std::vector<unsigned char>::iterator& end, void* self_ptr) {
      auto* self = static_cast<WindowsCapture*>(self_ptr);
      std::vector<uint8_t> audio_buffer(begin, end);
      AudioFrame audio_frame = {};
      audio_frame.data = audio_buffer;
      audio_frame.sample_count = audio_buffer.size() / sizeof(int16_t);;
      audio_frame.channel_count = self->capture_config.audioChannels;
      audio_frame.sample_rate = self->capture_config.audioSampleRate;
      audio_frame.bits_per_sample = 16;
      audio_frame.timestamp = 0;
      std::lock_guard lock(self->sink_mutex);
      self->audio_sink->onAudioFrame(audio_frame);
    }, this);
    return true;
  }

  void setVideoSink(std::shared_ptr<IVideoSink> sink) override {
    std::lock_guard lock(sink_mutex);
    video_sink = std::move(sink);
  }
  void setAudioSink(std::shared_ptr<IAudioSink> sink) override {
    std::lock_guard lock(sink_mutex);
    audio_sink = std::move(sink);
  }
  void removeVideoSink() override {
    std::lock_guard lock(sink_mutex);
    video_sink.reset();
  }
  void removeAudioSink() override {
    std::lock_guard lock(sink_mutex);
    audio_sink.reset();
  }

  auto startCapture() -> bool override {
    std::lock_guard lock(sink_mutex);
    desktop_duplication = std::make_unique<DesktopDuplicationCapture>();
    desktop_duplication->Initialize(reinterpret_cast<HMONITOR>(capture_config.monitor_id));
    capture_sync = std::make_unique<CaptureSync>(desktop_duplication.get());
    capture_sync->Start({});
    capture_sync->SetCallback([this](ID3D11Texture2D* texture) {
      std::vector<uint8_t> buffer;
      desktop_duplication->CopyToSystemMemory(texture, buffer);
      VideoFrame frame{};
      frame.data = buffer;
      frame.width = desktop_duplication->textureDesc.Width;
      frame.height = desktop_duplication->textureDesc.Height;
      frame.stride = desktop_duplication->textureDesc.Width * 4;
      frame.pixel_format = PIXEL_FORMAT_RGBA_8888_UINT;
      frame.timestamp = 0;
      std::lock_guard lock(sink_mutex);
      if (video_sink) {
        video_sink->onVideoFrame(frame);
      }
    });
    eCaptureError capture_error = loopback_capture.StartCapture();
    if (capture_error != eCaptureError::NONE) {
      return false;
    }
    return true;
  }
  
  auto stopCapture() -> bool override {
    std::lock_guard lock(sink_mutex);
    capture_sync->Stop();
    capture_sync.reset();
    desktop_duplication.reset();
    loopback_capture.StopCapture();
    return true;
  }
  
  auto isCapturing() const -> bool override {
    std::lock_guard lock(sink_mutex);
    return capture_sync != nullptr;
  }

  auto hasSystemPicker() const -> bool override { return false; }

  void openSystemPicker(std::function<void(bool)> callback) override {
    if (callback) callback(false);
  }
};

auto ICaptureDevice::Create() -> std::unique_ptr<ICaptureDevice> {
  return std::make_unique<WindowsCapture>();
}

#endif

#include <Knot/Capture.hpp>

#import <Foundation/Foundation.h>
#import <CoreVideo/CoreVideo.h>
#import <ScreenCaptureKit/ScreenCaptureKit.h>
#import <CoreGraphics/CoreGraphics.h>
#import <AVFoundation/AVFoundation.h>
#include <mutex>
#include <vector>
#include <utility>
#include <functional>

using SampleCallback = std::function<void(CMSampleBufferRef sample_buffer, SCStreamOutputType type)>;
using ErrorCallback = std::function<void(NSError* error)>;

@interface MacOSScreenCaptureDelegate : NSObject <SCStreamDelegate, SCStreamOutput> {
  SampleCallback sample_callback;
  ErrorCallback error_callback;
}

- (instancetype)initWithSampleCallback:(SampleCallback)sampleCallback
                         errorCallback:(ErrorCallback)errorCallback;
@end

@implementation MacOSScreenCaptureDelegate

- (instancetype)initWithSampleCallback:(SampleCallback)sampleCallback
                         errorCallback:(ErrorCallback)errorCallback {
  if (self = [super init]) {
    sample_callback = sampleCallback;
    error_callback = errorCallback;
  }
  return self;
}

- (void)stream:(SCStream*)stream didOutputSampleBuffer:(CMSampleBufferRef)sample_buffer ofType:(SCStreamOutputType)type {
  if (sample_callback) {
    sample_callback(sample_buffer, type);
  }
}

- (void)stream:(SCStream*)stream didStopWithError:(NSError*)error {
  if (error_callback) {
    error_callback(error);
  }
}

@end

namespace knot {

class MacOSCaptureDevice : public ICaptureDevice {
private:
  bool setupCaptureStream();

  CaptureConfig config_;
  std::shared_ptr<IVideoSink> video_sink;
  std::shared_ptr<IAudioSink> audio_sink;

  SCStream* captureStream_;
  MacOSScreenCaptureDelegate* delegate_;
  SCShareableContent* shareableContent_;
  bool is_capturing;

  mutable std::mutex sink_mutex;

public:
  MacOSCaptureDevice();
  ~MacOSCaptureDevice() override;

  bool configure(const CaptureConfig& config) override;

  void setVideoSink(std::shared_ptr<IVideoSink> sink) override;
  void setAudioSink(std::shared_ptr<IAudioSink> sink) override;
  void removeVideoSink() override;
  void removeAudioSink() override;

  bool startCapture() override;
  bool stopCapture() override;
  bool isCapturing() const override;

  // Internal methods called by delegate
  void onStreamSample(CMSampleBufferRef sample_buffer, SCStreamOutputType type);
  void onStreamError(NSError* error);

  void onVideoFrame(CMSampleBufferRef sampleBuffer);
  void onAudioFrame(CMSampleBufferRef sampleBuffer);
};

MacOSCaptureDevice::MacOSCaptureDevice()
        : captureStream_(nil)
        , delegate_(nil)
        , shareableContent_(nil)
        , is_capturing(false) {
  SampleCallback sample_callback = [this](CMSampleBufferRef sample_buffer, SCStreamOutputType type) {
    onStreamSample(sample_buffer, type);
  };
  ErrorCallback error_callback = [this](NSError* error) {
    onStreamError(error);
  };
  delegate_ = [[MacOSScreenCaptureDelegate alloc]
      initWithSampleCallback:sample_callback
      errorCallback:error_callback
  ];
}

MacOSCaptureDevice::~MacOSCaptureDevice() {
  stopCapture();
  if (delegate_) {
    [delegate_ release];
    delegate_ = nil;
  }
  if (captureStream_) {
    [captureStream_ release];
    captureStream_ = nil;
  }
  if (shareableContent_) {
    [shareableContent_ release];
    shareableContent_ = nil;
  }
}

bool MacOSCaptureDevice::configure(const CaptureConfig& config) {
  if (is_capturing) {
    return false; // Cannot reconfigure while capturing
  }

  config_ = config;
  return setupCaptureStream();
}

void MacOSCaptureDevice::setVideoSink(std::shared_ptr<IVideoSink> sink) {
  std::lock_guard<std::mutex> lock(sink_mutex);
  video_sink = sink;
}

void MacOSCaptureDevice::setAudioSink(std::shared_ptr<IAudioSink> sink) {
  std::lock_guard<std::mutex> lock(sink_mutex);
  audio_sink = sink;
}

void MacOSCaptureDevice::removeVideoSink() {
  std::lock_guard<std::mutex> lock(sink_mutex);
  video_sink.reset();
}

void MacOSCaptureDevice::removeAudioSink() {
  std::lock_guard<std::mutex> lock(sink_mutex);
  audio_sink.reset();
}

bool MacOSCaptureDevice::setupCaptureStream() {
  if (@available(macOS 12.3, *)) {
    if (captureStream_) {
      [captureStream_ release];
      captureStream_ = nil;
    }

    if (shareableContent_) {
      [shareableContent_ release];
      shareableContent_ = nil;
    }

    dispatch_semaphore_t semaphore = dispatch_semaphore_create(0);
    __block bool success = false;

    [SCShareableContent getShareableContentWithCompletionHandler:^(SCShareableContent* content, NSError* error) {
      if (!error && content) {
        shareableContent_ = [content retain];
        success = true;
      }
      dispatch_semaphore_signal(semaphore);
    }];

    dispatch_semaphore_wait(semaphore, DISPATCH_TIME_FOREVER);
    dispatch_release(semaphore);

    if (!success || !shareableContent_ || !shareableContent_.displays) {
      return false;
    }

    SCDisplay* targetDisplay = nil;
    for (SCDisplay* display in shareableContent_.displays) {
      if (config_.monitor_id == 0) {
        CGDirectDisplayID mainDisplayID = CGMainDisplayID();
        if (display.displayID == mainDisplayID) {
          targetDisplay = display;
          break;
        }
      } else if (display.displayID == config_.monitor_id) {
        targetDisplay = display;
        break;
      }
    }

    if (!targetDisplay) {
      return false;
    }

    SCContentFilter* filter = [[SCContentFilter alloc] initWithDisplay:targetDisplay excludingWindows:@[]];
    SCStreamConfiguration* streamConfig = [[SCStreamConfiguration alloc] init];

    if (config_.captureVideo) {
      streamConfig.width = config_.targetWidth > 0 ? config_.targetWidth : targetDisplay.width;
      streamConfig.height = config_.targetHeight > 0 ? config_.targetHeight : targetDisplay.height;
      streamConfig.pixelFormat = kCVPixelFormatType_32BGRA;
      //streamConfig.pixelFormat = kCVPixelFormatType_420YpCbCr8BiPlanarVideoRange; // NV12
      streamConfig.showsCursor = config_.showCursor;
      streamConfig.colorSpaceName = kCGColorSpaceSRGB;
      streamConfig.scalesToFit = config_.scaleToFit;

      int32_t fps = config_.targetFps > 0 ? static_cast<int32_t>(config_.targetFps) : 30;
      streamConfig.minimumFrameInterval = CMTimeMake(1, fps);
    }

    if (@available(macOS 13.0, *)) {
      if (config_.captureAudio) {
        streamConfig.capturesAudio = YES;
        streamConfig.sampleRate = config_.audioSampleRate;
        streamConfig.channelCount = config_.audioChannels;
        streamConfig.excludesCurrentProcessAudio = YES;
      }
    }

    NSError* error = nil;
    captureStream_ = [[SCStream alloc] initWithFilter:filter configuration:streamConfig delegate:delegate_];

    [filter release];
    [streamConfig release];

    if (!captureStream_) {
      return false;
    }

    if (config_.captureVideo) {
      [captureStream_ addStreamOutput:delegate_
                                 type:SCStreamOutputTypeScreen
                   sampleHandlerQueue:dispatch_get_main_queue()
                                error:&error];
      if (error) return false;
    }

    if (@available(macOS 13.0, *)) {
      if (config_.captureAudio) {
        [captureStream_ addStreamOutput:delegate_
                                   type:SCStreamOutputTypeAudio
                     sampleHandlerQueue:dispatch_get_main_queue()
                                  error:&error];
        if (error) return false;
      }
    }

    return true;
  }

  return false;
}

bool MacOSCaptureDevice::startCapture() {
  if (!captureStream_ || is_capturing) {
    return false;
  }

  if (!captureStream_) {
    if (!setupCaptureStream()) {
      return false;
    }
  }

  dispatch_semaphore_t semaphore = dispatch_semaphore_create(0);
  __block BOOL success = NO;

  [captureStream_ startCaptureWithCompletionHandler:^(NSError *error) {
    success = (error == nil);
    dispatch_semaphore_signal(semaphore);
  }];

  dispatch_semaphore_wait(semaphore, DISPATCH_TIME_FOREVER);

  if (success) {
    is_capturing = true;
  }

  return success;
}

bool MacOSCaptureDevice::stopCapture() {
  if (!captureStream_ || !is_capturing) {
    return false;
  }

  dispatch_semaphore_t semaphore = dispatch_semaphore_create(0);
  __block BOOL success = NO;

  [captureStream_ stopCaptureWithCompletionHandler:^(NSError *error) {
    success = (error == nil);
    dispatch_semaphore_signal(semaphore);
  }];

  dispatch_semaphore_wait(semaphore, DISPATCH_TIME_FOREVER);

  if (success) {
    is_capturing = false;

    if (captureStream_) {
      [captureStream_ release];
      captureStream_ = nil;
    }
  }

  return success;
}

bool MacOSCaptureDevice::isCapturing() const {
  return is_capturing;
}

bool MacOSCaptureDevice::hasSystemPicker() const {
  if (@available(macOS 14.0, *)) {
    return true;
  }
  return false;
}

void MacOSCaptureDevice::openSystemPicker(std::function<void(bool)> callback) {
  if (@available(macOS 14.0, *)) {
    SCContentSharingPicker* picker = [SCContentSharingPicker sharedPicker];
    [picker setActive:YES];
    [picker setMaximumStreamCount:[NSNumber numberWithInt:1]];
    // Since this is a simple implementation, we just call the callback with true
    // as we don't handle the picker selection events here yet.
    if (callback) callback(true);
    return;
  }
  if (callback) callback(false);
}

void MacOSCaptureDevice::onStreamSample(CMSampleBufferRef sample_buffer, SCStreamOutputType type) {
  switch (type) {
    case SCStreamOutputTypeScreen: {
      onVideoFrame(sample_buffer);
    } break;
    case SCStreamOutputTypeAudio: {
      onAudioFrame(sample_buffer);
    } break;
  }
}

void MacOSCaptureDevice::onStreamError(NSError* error) {
  std::lock_guard<std::mutex> lock(sink_mutex);
  std::string error_str = error ? error.localizedDescription.UTF8String : "Unknown error";

  if (video_sink) {
    video_sink->onVideoError(error_str);
  }
  if (audio_sink) {
    audio_sink->onAudioError(error_str);
  }
}

void MacOSCaptureDevice::onVideoFrame(CMSampleBufferRef sampleBuffer) {
  std::lock_guard<std::mutex> lock(sink_mutex);
  if (!video_sink) return;

  CVImageBufferRef imageBuffer = CMSampleBufferGetImageBuffer(sampleBuffer);
  if (!imageBuffer) return;

  OSStatus status = CVPixelBufferLockBaseAddress(imageBuffer, kCVPixelBufferLock_ReadOnly);
  if (status != kCVReturnSuccess) {
    NSLog(@"Failed to lock pixel buffer: %d", status);
    return;
  }

  VideoFrame frame = {};
  frame.data = {static_cast<const uint8_t*>(CVPixelBufferGetBaseAddress(imageBuffer)), CVPixelBufferGetHeight(imageBuffer) * CVPixelBufferGetBytesPerRow(imageBuffer)};
  frame.width = CVPixelBufferGetWidth(imageBuffer);
  frame.height = CVPixelBufferGetHeight(imageBuffer);
  frame.stride = CVPixelBufferGetBytesPerRow(imageBuffer);

  OSType pixelFormat = CVPixelBufferGetPixelFormatType(imageBuffer);
  switch (pixelFormat) {
    case kCVPixelFormatType_32ARGB:
    case kCVPixelFormatType_32BGRA:
    case kCVPixelFormatType_32ABGR:
    case kCVPixelFormatType_32RGBA:
      frame.pixel_format = PIXEL_FORMAT_RGBA_8888_UINT;
      break;
    case kCVPixelFormatType_ARGB2101010LEPacked:
      frame.pixel_format = PIXEL_FORMAT_RGBA_1010102_UINT;
      break;
    case kCVPixelFormatType_64RGBAHalf:
      frame.pixel_format = PIXEL_FORMAT_RGBA_16161616_FLOAT;
      break;
    case kCVPixelFormatType_420YpCbCr8BiPlanarVideoRange:
      frame.pixel_format = PIXEL_FORMAT_NV12;
      break;
    default:
      NSLog(@"Unsupported pixel format: %u", pixelFormat);
      CVPixelBufferUnlockBaseAddress(imageBuffer, kCVPixelBufferLock_ReadOnly);
  }

  CMTime presentationTime = CMSampleBufferGetOutputPresentationTimeStamp(sampleBuffer);
  frame.timestamp = static_cast<uint64_t>(CMTimeGetSeconds(presentationTime) * 1000);

  try {
    video_sink->onVideoFrame(frame);
  } catch (const std::exception& e) {
    video_sink->onVideoError(e.what());
  }

  CVPixelBufferUnlockBaseAddress(imageBuffer, kCVPixelBufferLock_ReadOnly);
}

void MacOSCaptureDevice::onAudioFrame(CMSampleBufferRef sampleBuffer) {
  std::lock_guard<std::mutex> lock(sink_mutex);
  if (!audio_sink) return;

  CMFormatDescriptionRef format_desc = CMSampleBufferGetFormatDescription(sampleBuffer);
  if (!format_desc) {
    NSLog(@"No format description in audio sample");
    return;
  }

  const AudioStreamBasicDescription* audio_desc = CMAudioFormatDescriptionGetStreamBasicDescription(format_desc);
  if (!audio_desc) {
    NSLog(@"No audio stream description");
    return;
  }

  CMBlockBufferRef block_buffer = CMSampleBufferGetDataBuffer(sampleBuffer);
  if (!block_buffer) {
    NSLog(@"No block buffer in audio sample");
    return;
  }

  size_t totalLength = CMBlockBufferGetDataLength(block_buffer);
  if (totalLength == 0) {
    NSLog(@"Empty audio buffer");
    return;
  }

  std::vector<char> audio_data(totalLength);

  const uint32_t channelCount = audio_desc->mChannelsPerFrame;
  const uint32_t bytesPerSample = audio_desc->mBitsPerChannel / 8;
  const uint32_t samplesPerChannel = totalLength / bytesPerSample / channelCount;

  OSStatus status = CMBlockBufferCopyDataBytes(block_buffer, 0, totalLength, audio_data.data());
  if (status != noErr) {
    NSLog(@"Failed to copy mono audio data: %d", status);
    CFRelease(block_buffer);
    return;
  }

  if (audio_desc->mChannelsPerFrame > 1) {
    std::vector<char> audio_data_interleaved(totalLength);

    const float* planarData = reinterpret_cast<const float*>(audio_data.data());
    float* interleavedData = reinterpret_cast<float*>(audio_data_interleaved.data());

    for (uint32_t sample = 0; sample < samplesPerChannel; ++sample) {
      for (uint32_t channel = 0; channel < audio_desc->mChannelsPerFrame; ++channel) {
        uint32_t planarIndex = channel * samplesPerChannel + sample;
        uint32_t interleavedIndex = sample * audio_desc->mChannelsPerFrame + channel;
        interleavedData[interleavedIndex] = planarData[planarIndex];
      }
    }

    audio_data.swap(audio_data_interleaved);
  }

  AudioFrame frame = {};
  frame.data = {reinterpret_cast<const float*>(audio_data.data()), totalLength};
  frame.sample_rate = static_cast<uint32_t>(audio_desc->mSampleRate);
  frame.channel_count = audio_desc->mChannelsPerFrame;
  frame.sample_count = totalLength / bytesPerSample / audio_desc->mChannelsPerFrame;

  CMTime presentation_time = CMSampleBufferGetOutputPresentationTimeStamp(sampleBuffer);
  frame.timestamp = static_cast<uint64_t>(CMTimeGetSeconds(presentation_time) * 1000);

  try {
    audio_sink->onAudioFrame(frame);
  } catch (const std::exception& e) {
    NSLog(@"Audio sink error: %s", e.what());
    audio_sink->onAudioError(e.what());
  }
}

auto ICaptureDevice::Create() -> std::unique_ptr<ICaptureDevice> {
  return std::make_unique<MacOSCaptureDevice>();
}

auto EnumerateMonitors() -> std::vector<MonitorInfo> {
  std::vector<MonitorInfo> monitors;

  if (@available(macOS 12.3, *)) {
    dispatch_semaphore_t semaphore = dispatch_semaphore_create(0);

    std::vector<MonitorInfo>* monitors_ptr = &monitors;

    [SCShareableContent getShareableContentWithCompletionHandler:^(SCShareableContent* content, NSError* error) {
      if (error) {
        fprintf(stderr,
                "Failed to get shareable content with error %s %s\n",
                [[error localizedFailureReason] cStringUsingEncoding:NSUTF8StringEncoding],
                [[error localizedDescription] cStringUsingEncoding:NSUTF8StringEncoding]);
      } else if (content) {
        for (SCDisplay* display in content.displays) {
          NSScreen* display_screen = nil;
          for (NSScreen* screen in NSScreen.screens) {
            NSNumber* screen_num = screen.deviceDescription[@"NSScreenNumber"];
            auto screen_display_id = (CGDirectDisplayID) screen_num.unsignedIntValue;
            if (screen_display_id == display.displayID) {
              display_screen = screen;
              break;
            }
          }
          if (!display_screen) {
            continue;
          }

          MonitorInfo info = {};
          info.id = display.displayID;
          info.width = display.width;
          info.height = display.height;
          info.origin_x = static_cast<int32_t>(display_screen.frame.origin.x);
          info.origin_y = static_cast<int32_t>(display_screen.frame.origin.y);

          CGDisplayModeRef mode = CGDisplayCopyDisplayMode(display.displayID);
          if (mode) {
            info.refresh_rate = CGDisplayModeGetRefreshRate(mode);
            CGDisplayModeRelease(mode);
          }

          info.name = display_screen.localizedName.UTF8String;

          CGDirectDisplayID mainDisplayID = CGMainDisplayID();
          info.is_primary = (display.displayID == mainDisplayID);

          monitors_ptr->push_back(info);
        }
      }
      dispatch_semaphore_signal(semaphore);
    }];

    dispatch_semaphore_wait(semaphore, DISPATCH_TIME_FOREVER);
  }

  return monitors;
}

}

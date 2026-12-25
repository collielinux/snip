/** @fileoverview Captures native monitor outputs through Wayland protocols. */
#include "capture.hpp"
#include "startup-timing.hpp"

#include "wlr-screencopy-unstable-v1-client-protocol.h"

#include <QDeadlineTimer>
#include <QImage>
#include <QThread>
#include <QTransform>

#include <wayland-client.h>

#include <algorithm>
#include <cerrno>
#include <chrono>
#include <cstdio>
#include <cstring>
#include <fcntl.h>
#include <limits>
#include <memory>
#include <poll.h>
#include <string>
#include <sys/mman.h>
#include <unistd.h>
#include <vector>

// Named (not anonymous) so OutputCapture::State can derive from it without
// giving an exported type internal-linkage members.
namespace capture_detail {
struct OutputInfo {
  wl_output *output = nullptr;
  std::string name;
  uint32_t globalName = 0;
  /// The compositor hands over the output's raw buffer, so the capture has to
  /// undo this itself.
  int32_t transform = WL_OUTPUT_TRANSFORM_NORMAL;
};

struct CaptureState {
  wl_display *display = nullptr;
  wl_registry *registry = nullptr;
  wl_shm *shm = nullptr;
  zwlr_screencopy_manager_v1 *captureManager = nullptr;
  zwlr_screencopy_frame_v1 *frame = nullptr;
  wl_shm_pool *pool = nullptr;
  wl_buffer *buffer = nullptr;
  std::vector<std::unique_ptr<OutputInfo>> outputs;
  /// The captured output; owned by `outputs`.
  OutputInfo *target = nullptr;
  /// What the compositor asked for with the latest frame.
  uint32_t width = 0;
  uint32_t height = 0;
  uint32_t stride = 0;
  uint32_t format = 0;
  /// What the current shm buffer was created with. A mode change between two
  /// frames changes the values above, so everything that touches the mapped
  /// buffer must use these.
  uint32_t bufferWidth = 0;
  uint32_t bufferHeight = 0;
  uint32_t bufferStride = 0;
  uint32_t bufferFormat = 0;
  bool yInvert = false;
  bool formatDone = false;
  bool stopped = false;
  bool frameDone = false;
  bool frameReady = false;
  int fd = -1;
  void *memory = MAP_FAILED;
  std::size_t memorySize = 0;

  /** Releases capture protocol objects before disconnecting the display. */
  ~CaptureState() {
    if (frame)
      zwlr_screencopy_frame_v1_destroy(frame);
    for (const auto &output : outputs) {
      if (output->output)
        wl_output_release(output->output);
    }
    if (captureManager)
      zwlr_screencopy_manager_v1_destroy(captureManager);
    if (buffer)
      wl_buffer_destroy(buffer);
    if (pool)
      wl_shm_pool_destroy(pool);
    if (memory != MAP_FAILED)
      munmap(memory, memorySize);
    if (fd >= 0)
      close(fd);
    if (shm)
      wl_shm_destroy(shm);
    if (registry)
      wl_registry_destroy(registry);
    if (display)
      wl_display_disconnect(display);
  }
};

void outputGeometry(void *data, wl_output *, int32_t, int32_t, int32_t, int32_t,
                    int32_t, const char *, const char *, int32_t transform) {
  static_cast<OutputInfo *>(data)->transform = transform;
}
void outputMode(void *, wl_output *, uint32_t, int32_t, int32_t, int32_t) {}
void outputDone(void *, wl_output *) {}
void outputScale(void *, wl_output *, int32_t) {}
void outputName(void *data, wl_output *, const char *name) {
  static_cast<OutputInfo *>(data)->name = name ? name : "";
}
void outputDescription(void *, wl_output *, const char *) {}
constexpr wl_output_listener kOutputListener{outputGeometry, outputMode,
                                             outputDone,     outputScale,
                                             outputName,     outputDescription};

void registryGlobal(void *data, wl_registry *registry, uint32_t name,
                    const char *interface, uint32_t version) {
  auto &state = *static_cast<CaptureState *>(data);
  if (std::strcmp(interface, wl_shm_interface.name) == 0) {
    state.shm = static_cast<wl_shm *>(wl_registry_bind(
        registry, name, &wl_shm_interface, std::min(version, 1U)));
  } else if (std::strcmp(interface,
                         zwlr_screencopy_manager_v1_interface.name) == 0 &&
             version >= 3) {
    state.captureManager =
        static_cast<zwlr_screencopy_manager_v1 *>(wl_registry_bind(
            registry, name, &zwlr_screencopy_manager_v1_interface, 3));
  } else if (std::strcmp(interface, wl_output_interface.name) == 0 &&
             version >= 4) {
    auto output = std::make_unique<OutputInfo>();
    output->globalName = name;
    output->output = static_cast<wl_output *>(
        wl_registry_bind(registry, name, &wl_output_interface, 4));
    wl_output_add_listener(output->output, &kOutputListener, output.get());
    state.outputs.push_back(std::move(output));
  }
}
void registryRemoved(void *data, wl_registry *, uint32_t name) {
  auto &state = *static_cast<CaptureState *>(data);
  if (state.target && state.target->globalName == name)
    state.stopped = true;
}
constexpr wl_registry_listener kRegistryListener{registryGlobal,
                                                 registryRemoved};

void frameBuffer(void *data, zwlr_screencopy_frame_v1 *, uint32_t format,
                 uint32_t width, uint32_t height, uint32_t stride) {
  auto &state = *static_cast<CaptureState *>(data);
  state.format = format;
  state.width = width;
  state.height = height;
  state.stride = stride;
}
void frameFlags(void *data, zwlr_screencopy_frame_v1 *, uint32_t flags) {
  static_cast<CaptureState *>(data)->yInvert =
      flags & ZWLR_SCREENCOPY_FRAME_V1_FLAGS_Y_INVERT;
}
void frameReady(void *data, zwlr_screencopy_frame_v1 *, uint32_t, uint32_t,
                uint32_t) {
  auto &state = *static_cast<CaptureState *>(data);
  state.frameReady = true;
  state.frameDone = true;
}
void frameFailed(void *data, zwlr_screencopy_frame_v1 *) {
  auto &state = *static_cast<CaptureState *>(data);
  // Also ends the wait for a buffer description that will not come.
  state.formatDone = true;
  state.frameDone = true;
}
void frameDamage(void *, zwlr_screencopy_frame_v1 *, uint32_t, uint32_t,
                 uint32_t, uint32_t) {}
void frameDmabuf(void *, zwlr_screencopy_frame_v1 *, uint32_t, uint32_t,
                 uint32_t) {}
void frameBufferDone(void *data, zwlr_screencopy_frame_v1 *) {
  static_cast<CaptureState *>(data)->formatDone = true;
}
constexpr zwlr_screencopy_frame_v1_listener kFrameListener{
    frameBuffer, frameFlags,  frameReady,     frameFailed,
    frameDamage, frameDmabuf, frameBufferDone};

bool dispatchUntil(CaptureState &state, const bool *done, int timeoutMs,
                   QString &error) {
  const auto deadline =
      std::chrono::steady_clock::now() + std::chrono::milliseconds(timeoutMs);
  while (!*done) {
    if (wl_display_dispatch_pending(state.display) < 0) {
      error = QStringLiteral("Wayland surface capture dispatch failed");
      return false;
    }
    if (*done)
      return true;

    while (wl_display_prepare_read(state.display) != 0) {
      if (wl_display_dispatch_pending(state.display) < 0) {
        error = QStringLiteral("Wayland surface capture dispatch failed");
        return false;
      }
      if (*done)
        return true;
    }
    if (wl_display_flush(state.display) < 0 && errno != EAGAIN) {
      wl_display_cancel_read(state.display);
      error = QStringLiteral("Could not flush Wayland surface capture request");
      return false;
    }

    const auto remaining =
        std::chrono::duration_cast<std::chrono::milliseconds>(
            deadline - std::chrono::steady_clock::now());
    if (remaining.count() <= 0) {
      wl_display_cancel_read(state.display);
      error = QStringLiteral("Wayland surface capture timed out");
      return false;
    }
    pollfd descriptor{wl_display_get_fd(state.display), POLLIN, 0};
    const int result =
        poll(&descriptor, 1, static_cast<int>(remaining.count()));
    if (result <= 0 || !(descriptor.revents & POLLIN)) {
      wl_display_cancel_read(state.display);
      error = result == 0
                  ? QStringLiteral("Wayland surface capture timed out")
                  : QStringLiteral("Wayland surface capture connection failed");
      return false;
    }
    if (wl_display_read_events(state.display) < 0) {
      error = QStringLiteral("Could not read Wayland surface capture response");
      return false;
    }
  }
  return true;
}

QImage::Format capturedImageFormat(uint32_t format) {
  switch (format) {
  case WL_SHM_FORMAT_ARGB8888:
    return QImage::Format_ARGB32_Premultiplied;
  case WL_SHM_FORMAT_XRGB8888:
    return QImage::Format_RGB32;
  case WL_SHM_FORMAT_ABGR8888:
    return QImage::Format_RGBA8888_Premultiplied;
  case WL_SHM_FORMAT_XBGR8888:
    return QImage::Format_RGBX8888;
  default:
    return QImage::Format_Invalid;
  }
}

bool createShmBuffer(CaptureState &state, QString &error) {
  StartupTimingScope timing("allocate capture shm buffer");
  if (capturedImageFormat(state.format) == QImage::Format_Invalid) {
    error = QStringLiteral(
        "Compositor offered no supported surface capture format");
    return false;
  }
  if (state.width == 0 || state.height == 0 || state.width > 32768 ||
      state.height > 32768 || state.stride < state.width * 4) {
    error = QStringLiteral("Compositor returned an invalid surface size");
    return false;
  }

  state.bufferWidth = state.width;
  state.bufferHeight = state.height;
  state.bufferStride = state.stride;
  state.bufferFormat = state.format;

  const std::size_t stride = state.bufferStride;
  state.memorySize = stride * state.bufferHeight;
  if (state.memorySize >
      static_cast<std::size_t>(std::numeric_limits<int32_t>::max())) {
    error = QStringLiteral("Surface capture buffer is too large");
    return false;
  }
  char name[96];
  std::snprintf(name, sizeof(name), "/collie-capture-%d-%p", getpid(),
                static_cast<void *>(&state));
  state.fd = shm_open(name, O_RDWR | O_CREAT | O_EXCL | O_CLOEXEC, 0600);
  if (state.fd < 0) {
    error = QStringLiteral("Could not allocate surface capture memory");
    return false;
  }
  shm_unlink(name);
  if (ftruncate(state.fd, static_cast<off_t>(state.memorySize)) < 0) {
    error = QStringLiteral("Could not size surface capture memory");
    return false;
  }
  state.memory = mmap(nullptr, state.memorySize, PROT_READ | PROT_WRITE,
                      MAP_SHARED, state.fd, 0);
  if (state.memory == MAP_FAILED) {
    error = QStringLiteral("Could not map surface capture memory");
    return false;
  }
  // A newly extended shm object reads as zero, and the first frame is captured
  // with full-buffer damage. Pre-clearing here only faults and writes every
  // page once before the compositor immediately overwrites it.

  state.pool = wl_shm_create_pool(state.shm, state.fd,
                                  static_cast<int32_t>(state.memorySize));
  if (!state.pool) {
    error = QStringLiteral("Could not create Wayland surface capture pool");
    return false;
  }
  state.buffer = wl_shm_pool_create_buffer(
      state.pool, 0, static_cast<int32_t>(state.bufferWidth),
      static_cast<int32_t>(state.bufferHeight), static_cast<int32_t>(stride),
      state.bufferFormat);
  if (!state.buffer) {
    error = QStringLiteral("Could not create Wayland surface capture buffer");
    return false;
  }
  return true;
}

/** Releases the shm buffer so createShmBuffer() can size a new one. */
void destroyShmBuffer(CaptureState &state) {
  if (state.buffer)
    wl_buffer_destroy(state.buffer);
  if (state.pool)
    wl_shm_pool_destroy(state.pool);
  if (state.memory != MAP_FAILED)
    munmap(state.memory, state.memorySize);
  if (state.fd >= 0)
    close(state.fd);
  state.buffer = nullptr;
  state.pool = nullptr;
  state.memory = MAP_FAILED;
  state.memorySize = 0;
  state.fd = -1;
}

/** Captures one frame of the target output into the shm buffer, which is kept
 *  between frames and replaced only when the output's mode changed. The cursor
 *  is left out: scroll-capture frames are stitched, and a painted cursor would
 *  become a moving artefact. */
bool captureFrame(CaptureState &state, QString &error, int timeoutMs) {
  StartupTimingScope timing("request + await output frame");
  state.formatDone = false;
  state.frameDone = false;
  state.frameReady = false;
  state.yInvert = false;
  state.frame = zwlr_screencopy_manager_v1_capture_output(
      state.captureManager, 0, state.target->output);
  zwlr_screencopy_frame_v1_add_listener(state.frame, &kFrameListener, &state);
  bool done = dispatchUntil(state, &state.formatDone, timeoutMs, error);
  if (done && !state.frameDone) {
    if (state.buffer && (state.width != state.bufferWidth ||
                         state.height != state.bufferHeight ||
                         state.stride != state.bufferStride ||
                         state.format != state.bufferFormat))
      destroyShmBuffer(state);
    done = state.buffer || createShmBuffer(state, error);
    if (done) {
      zwlr_screencopy_frame_v1_copy(state.frame, state.buffer);
      done = dispatchUntil(state, &state.frameDone, timeoutMs, error);
    }
  }
  zwlr_screencopy_frame_v1_destroy(state.frame);
  state.frame = nullptr;
  if (done && !state.frameReady)
    error = state.stopped
                ? QStringLiteral("The captured output is gone")
                : QStringLiteral("Compositor could not capture the output");
  return done && state.frameReady;
}

QImage copyCapturedImage(const CaptureState &state) {
  StartupTimingScope timing("copy captured pixels");
  const QImage::Format imageFormat = capturedImageFormat(state.bufferFormat);
  if (imageFormat == QImage::Format_Invalid)
    return {};
  const int stride = static_cast<int>(state.bufferStride);
  return QImage(static_cast<uchar *>(state.memory),
                static_cast<int>(state.bufferWidth),
                static_cast<int>(state.bufferHeight), stride, imageFormat)
      .copy();
}

struct CapturedMapping {
  void *memory = MAP_FAILED;
  std::size_t size = 0;
};

void unmapCapturedImage(void *context) {
  const std::unique_ptr<CapturedMapping> mapping(
      static_cast<CapturedMapping *>(context));
  if (mapping->memory != MAP_FAILED)
    munmap(mapping->memory, mapping->size);
}

/** Transfers a one-shot capture's mmap into QImage instead of copying the
 * entire output. Persistent OutputCapture sessions use copyCapturedImage()
 * because their Wayland buffer is reused for later frames. For an untransformed
 * output the mapping remains the image's storage until its last shallow copy is
 * dropped; transformed outputs detach while normalizing and unmap it sooner. */
QImage takeCapturedImage(CaptureState &state) {
  StartupTimingScope timing("take captured pixel buffer");
  const QImage::Format imageFormat = capturedImageFormat(state.bufferFormat);
  if (imageFormat == QImage::Format_Invalid || state.memory == MAP_FAILED)
    return {};

  if (state.buffer) {
    wl_buffer_destroy(state.buffer);
    state.buffer = nullptr;
  }
  if (state.pool) {
    wl_shm_pool_destroy(state.pool);
    state.pool = nullptr;
  }
  if (state.fd >= 0) {
    close(state.fd);
    state.fd = -1;
  }

  auto *mapping = new CapturedMapping{state.memory, state.memorySize};
  QImage image(static_cast<uchar *>(state.memory),
               static_cast<int>(state.bufferWidth),
               static_cast<int>(state.bufferHeight),
               static_cast<int>(state.bufferStride), imageFormat,
               unmapCapturedImage, mapping);
  state.memory = MAP_FAILED;
  state.memorySize = 0;
  return image;
}
} // namespace capture_detail

using namespace capture_detail;

QImage normalizeWaylandCapture(const QImage &image, std::uint32_t transform) {
  const auto rotated = [&image](qreal degrees) {
    return image.transformed(QTransform().rotate(degrees));
  };
  const auto flipped = [](const QImage &source) {
    return source.transformed(QTransform().scale(-1, 1));
  };
  switch (transform) {
  case WL_OUTPUT_TRANSFORM_NORMAL:
    return image;
  case WL_OUTPUT_TRANSFORM_90:
    return rotated(90);
  case WL_OUTPUT_TRANSFORM_180:
    return rotated(180);
  case WL_OUTPUT_TRANSFORM_270:
    return rotated(-90);
  case WL_OUTPUT_TRANSFORM_FLIPPED:
    return flipped(image);
  case WL_OUTPUT_TRANSFORM_FLIPPED_90:
    return flipped(rotated(90));
  case WL_OUTPUT_TRANSFORM_FLIPPED_180:
    return flipped(rotated(180));
  case WL_OUTPUT_TRANSFORM_FLIPPED_270:
    return flipped(rotated(-90));
  default:
    return {};
  }
}

/** Turns the raw output buffer upright. */
static bool uprightCapture(const CaptureState &state, const QImage &captured,
                           QImage &image, QString &error) {
  if (captured.isNull()) {
    error = QStringLiteral("Could not decode native output capture");
    return false;
  }
  image = normalizeWaylandCapture(
      state.yInvert ? captured.transformed(QTransform().scale(1, -1))
                    : captured,
      static_cast<std::uint32_t>(state.target->transform));
  if (image.isNull()) {
    error = QStringLiteral("Unsupported transform in native output capture");
    return false;
  }
  return true;
}

/** Connects to the display and finds the named output to capture. */
static bool connectOutputCapture(CaptureState &state,
                                 const QString &outputName, QString &error) {
  StartupTimingScope timing("Wayland connect + registry roundtrips");
  state.display = wl_display_connect(nullptr);
  if (!state.display) {
    error = QStringLiteral("Could not connect to Wayland for output capture");
    return false;
  }
  state.registry = wl_display_get_registry(state.display);
  wl_registry_add_listener(state.registry, &kRegistryListener, &state);
  if (wl_display_roundtrip(state.display) < 0 ||
      wl_display_roundtrip(state.display) < 0) {
    error = QStringLiteral("Could not enumerate Wayland capture sources");
    return false;
  }
  if (!state.shm || !state.captureManager) {
    error = QStringLiteral(
        "Compositor does not expose wlr-screencopy output capture");
    return false;
  }
  const auto match =
      std::ranges::find_if(state.outputs, [&](const auto &output) {
        return output->name == outputName.toStdString();
      });
  if (match == state.outputs.end()) {
    error = QStringLiteral("Could not find Wayland output %1 for capture")
                .arg(outputName);
    return false;
  }
  state.target = match->get();
  return true;
}

bool captureOutputSurface(const MonitorInfo &monitor, QImage &image,
                          QString &error) {
  StartupTimingScope timing("native output capture total");
  if (monitor.name.isEmpty()) {
    error = QStringLiteral("Focused monitor has no output name");
    return false;
  }

  CaptureState state;
  return connectOutputCapture(state, monitor.name, error) &&
         captureFrame(state, error, 2000) &&
         uprightCapture(state, takeCapturedImage(state), image, error);
}

struct OutputCapture::State : capture_detail::CaptureState {
  QImage previous; // the last frame handed out, as captured
};

OutputCapture::OutputCapture() = default;
OutputCapture::~OutputCapture() = default;

bool OutputCapture::open(const QString &outputName, QString &error) {
  close();
  auto state = std::make_unique<State>();
  // The first frame sizes the buffer that every later grab reuses.
  if (!connectOutputCapture(*state, outputName, error) ||
      !captureFrame(*state, error, 2000))
    return false;
  state_ = std::move(state);
  return true;
}

bool OutputCapture::grab(QImage &image, QString &error, int timeoutMs) {
  if (!state_) {
    error = QStringLiteral("Output capture is not open");
    return false;
  }
  // copy_with_damage would wait in the compositor, but Niri only looks for
  // damage when it redraws: a change drawn just before the request is missed
  // until the next one. Compare here instead, at a pace that leaves the
  // compositor time to draw.
  constexpr int kPollMs = 25;
  const QDeadlineTimer deadline(timeoutMs);
  while (captureFrame(*state_, error, 2000)) {
    const QImage captured = copyCapturedImage(*state_);
    if (captured != state_->previous) {
      state_->previous = captured;
      return uprightCapture(*state_, captured, image, error);
    }
    if (deadline.remainingTime() <= kPollMs) {
      error = QStringLiteral("Nothing on the output changed");
      return false;
    }
    QThread::msleep(kPollMs);
  }
  return false;
}

bool OutputCapture::isOpen() const { return state_ != nullptr; }

bool OutputCapture::sessionStopped() const { return state_ && state_->stopped; }

QSize OutputCapture::bufferSize() const {
  if (!state_)
    return {};
  return {static_cast<int>(state_->bufferWidth),
          static_cast<int>(state_->bufferHeight)};
}

void OutputCapture::close() { state_.reset(); }

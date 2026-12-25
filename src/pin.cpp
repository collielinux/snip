#include <QThreadPool>
#include <QFutureWatcher>
#include <QtConcurrent/QtConcurrentRun>
#include <QLockFile>
#include <QSaveFile>
#include <QDateTime>
#include "pin.hpp"
#include "chrome-theme.hpp"
#include "card-stack.hpp"
#include "capture.hpp"
#include "pin-file.hpp"
#include "pin-expiry.hpp"
#include "pin-layout.hpp"
#include "icons.hpp"
#include "niri.hpp"
#include "overlay-chrome.hpp"
#include "overlay-dismissal.hpp"
#include "startup-timing.hpp"

#include <QApplication>
#include <QBuffer>
#include <QDir>
#include <QDrag>
#include <QFile>
#include <QFileInfo>
#include <QFileSystemWatcher>
#include <QEnterEvent>
#include <QElapsedTimer>
#include <QFontMetrics>
#include <QGuiApplication>
#include <QHash>
#include <QImage>
#include <QImageReader>
#include <QKeyEvent>
#include <QMimeData>
#include <QMouseEvent>
#include <QPainterPath>
#include <QPainter>
#include <QPixmap>
#include <QProcess>
#include <QScreen>
#include <QSocketNotifier>
#include <QShowEvent>
#include <QCloseEvent>
#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonObject>
#include <QTimer>
#include <QToolTip>
#include <QVariantAnimation>
#include <QRegion>
#include <QtNumeric>

#include <QUrl>
#include <QWheelEvent>
#include <QWidget>
#include <QWindow>
#include <Qt>

#include <fcntl.h>
#include <linux/input.h>
#include <unistd.h>

#include <algorithm>
#include <climits>
#include <memory>
#include <optional>
#include <functional>
#include <utility>

namespace {

constexpr qreal kCornerMargin = 14;
constexpr int kPinGap = 10;
constexpr int kToastMs = 1200;
constexpr int kStackWatchMs = 180;
constexpr int kStackCloseMs = 360;

// Every pin's title starts with this, followed by the process id, so pins
// can recognize each other in the compositor's client list and a dispatcher
// can name exactly one of them. Without the unique half a title pattern
// matches every pin and the compositor acts on whichever it finds first.
const QString kPinTitlePrefix = QStringLiteral("snip-pin");

QString pinTitle() {
  return QStringLiteral("%1 %2").arg(kPinTitlePrefix).arg(
      QCoreApplication::applicationPid());
}

// A single worker preserves each process's dispatch order. Cross-process
// placement is protected separately by the runtime transaction below.
QThreadPool &pinPool() {
  static QThreadPool pool;
  pool.setMaxThreadCount(1);
  return pool;
}

QString runForOutput(const QString &program, const QStringList &arguments,
                     bool *ok = nullptr, int timeoutMs = 500) {
  if (ok)
    *ok = false;
  QProcess process;
  process.start(program, arguments);
  if (!process.waitForFinished(timeoutMs)) {
    process.kill();
    process.waitForFinished(500);
    return {};
  }
  if (process.exitStatus() != QProcess::NormalExit || process.exitCode() != 0)
    return {};
  if (ok)
    *ok = true;
  return QString::fromUtf8(process.readAllStandardOutput());
}

QString sharedPinPath(const QString &path, const QString &shared,
                      QString &error) {
  if (!shared.isEmpty() && QFileInfo::exists(shared))
    return shared;
  OperationLog metadata;
  if (!loadSidecarOperationLog(path, metadata, error))
    return {};
  if (!metadata.savedPath.isEmpty()) {
    if (QFileInfo(metadata.savedPath).isFile())
      return metadata.savedPath;
    error = QStringLiteral("Saved screenshot is no longer available");
    return {};
  }
  const QFileInfo source(path);
  if (!source.isFile()) {
    error = QStringLiteral("Screenshot file is no longer available");
    return {};
  }
  // Runtime previews disappear when closed. Path sharing and revealing use
  // one durable copy of the current rendered PNG, including returned edits.
  return source.absolutePath() == secureRuntimeDirectory()
             ? copySnapshotToScreenshots(path, error) : source.absoluteFilePath();
}

bool revealFileInFolder(const QString &path, QString &error) {
  const QFileInfo file(path);
  if (!file.isFile()) {
    error = QStringLiteral("Screenshot file is no longer available");
    return false;
  }
  // The generic FileManager1 service can belong to a different application
  // than the user's folder default. Ask the configured application itself;
  // D-Bus-activatable desktop IDs name their service without ".desktop".
  QString application = runForOutput(
      QStringLiteral("xdg-mime"), {QStringLiteral("query"),
                                    QStringLiteral("default"),
                                    QStringLiteral("inode/directory")}).trimmed();
  if (application.endsWith(QLatin1StringView(".desktop"))) {
    application.chop(8);
    bool revealed = false;
    static_cast<void>(runForOutput(
        QStringLiteral("busctl"),
        {QStringLiteral("--user"), QStringLiteral("--timeout=3s"),
         QStringLiteral("--"), QStringLiteral("call"), application,
         QStringLiteral("/org/freedesktop/FileManager1"),
         QStringLiteral("org.freedesktop.FileManager1"), QStringLiteral("ShowItems"),
         QStringLiteral("ass"), QStringLiteral("1"),
         QUrl::fromLocalFile(file.absoluteFilePath()).toString(QUrl::FullyEncoded),
         QString()}, &revealed, 4000));
    if (revealed)
      return true;
  }
  // File managers without ShowItems still open their containing folder via
  // the user's association. Detach: the chosen browser may stay in this process.
  if (QProcess::startDetached(
          QStringLiteral("xdg-open"),
          {QUrl::fromLocalFile(file.absolutePath()).toString(QUrl::FullyEncoded)}))
    return true;
  error = QStringLiteral("Could not open the file browser");
  return false;
}

struct CompositorPin {
  QString title;
  QString address;
  QRect rect;
  bool floating = false;
  bool free = false;
  /// Mid-drag: Niri has no position or workspace for it until it is dropped.
  bool moving = false;
};

struct CompositorState {
  QVector<MonitorInfo> monitors;
  QVector<CompositorPin> pins;
};

/** Every pin in Niri's `windows` reply, in global logical coordinates. */
QVector<CompositorPin> parseNiriPins(const QByteArray &windows,
                                     const QByteArray &workspaces,
                                     const QVector<MonitorInfo> &monitors) {
  QHash<qint64, QPoint> origins;
  for (const QJsonValue value : QJsonDocument::fromJson(workspaces).array()) {
    const QJsonObject workspace = value.toObject();
    const auto monitor = std::ranges::find(
        monitors, workspace.value(QStringLiteral("output")).toString(),
        &MonitorInfo::name);
    if (monitor != monitors.end())
      origins.insert(workspace.value(QStringLiteral("id")).toInteger(),
                     monitor->geometry.topLeft());
  }
  QVector<CompositorPin> pins;
  for (const QJsonValue value : QJsonDocument::fromJson(windows).array()) {
    const QJsonObject window = value.toObject();
    CompositorPin pin;
    pin.title = window.value(QStringLiteral("title")).toString();
    if (window.value(QStringLiteral("app_id")).toString() != QStringLiteral("snip") ||
        !pin.title.startsWith(kPinTitlePrefix + QLatin1Char(' ')))
      continue;
    pin.address = QString::number(window.value(QStringLiteral("id")).toInteger());
    const QJsonValue workspace = window.value(QStringLiteral("workspace_id"));
    pin.moving = workspace.isNull();
    const QJsonObject layout = window.value(QStringLiteral("layout")).toObject();
    const QJsonArray tile =
        layout.value(QStringLiteral("tile_pos_in_workspace_view")).toArray();
    const QJsonArray offset =
        layout.value(QStringLiteral("window_offset_in_tile")).toArray();
    const QJsonArray size = layout.value(QStringLiteral("window_size")).toArray();
    pin.floating = tile.size() == 2;
    if (pin.floating)
      pin.rect = QRect(QPoint(qRound(tile.at(0).toDouble() + offset.at(0).toDouble()),
                              qRound(tile.at(1).toDouble() + offset.at(1).toDouble())) +
                           origins.value(workspace.toInteger()),
                       QSize(size.at(0).toInt(), size.at(1).toInt()));
    pins.push_back(pin);
  }
  return pins;
}

CompositorState compositorState() {
  const QByteArrayList replies = niriQuery({QStringLiteral("outputs"),
                                            QStringLiteral("workspaces"),
                                            QStringLiteral("windows")});
  CompositorState state;
  const QJsonObject outputs = QJsonDocument::fromJson(replies.at(0)).object();
  for (const QJsonValue value : outputs) {
    MonitorInfo monitor;
    if (parseNiriOutput(value.toObject(), monitor))
      state.monitors.push_back(monitor);
  }
  state.pins = parseNiriPins(replies.at(2), replies.at(1), state.monitors);
  return state;
}

/** Brings a pin to the workspace showing on its output, position kept. */
void followWorkspace(const QString &title) {
  const QByteArrayList replies = niriQuery(
      {QStringLiteral("windows"), QStringLiteral("workspaces")});
  const QJsonArray workspaces = QJsonDocument::fromJson(replies.at(1)).array();
  for (const QJsonValue value : QJsonDocument::fromJson(replies.at(0)).array()) {
    const QJsonObject window = value.toObject();
    if (window.value(QStringLiteral("title")).toString() != title)
      continue;
    const auto home = std::ranges::find_if(workspaces, [&](const QJsonValue &workspace) {
      return workspace.toObject().value(QStringLiteral("id")) ==
             window.value(QStringLiteral("workspace_id"));
    });
    if (home == workspaces.end())
      return;
    for (const QJsonValue candidate : workspaces) {
      const QJsonObject shown = candidate.toObject();
      if (shown.value(QStringLiteral("is_active")).toBool() && shown != home->toObject() &&
          shown.value(QStringLiteral("output")) ==
              home->toObject().value(QStringLiteral("output")))
        static_cast<void>(niriAction(
            {QStringLiteral("move-window-to-workspace"), QStringLiteral("--window-id"),
             QString::number(window.value(QStringLiteral("id")).toInteger()),
             QStringLiteral("--focus=false"),
             QString::number(shown.value(QStringLiteral("idx")).toInt())}));
    }
    return;
  }
}

std::optional<MonitorInfo> monitorAt(const QVector<MonitorInfo> &monitors,
                                     const QPoint &point) {
  const auto monitor = std::ranges::find_if(monitors, [&](const auto &candidate) {
    return candidate.geometry.contains(point);
  });
  return monitor == monitors.end() ? std::nullopt : std::optional(*monitor);
}

bool niriMovePin(const CompositorPin &pin, const QPoint &target) {
  // Absolute positions count from the work area's corner, which Niri doesn't
  // report, so move by the difference instead.
  const auto step = [](int delta) {
    return QStringLiteral("%1%2").arg(delta < 0 ? QString() : QStringLiteral("+")).arg(delta);
  };
  const QPoint delta = target - pin.rect.topLeft();
  return niriAction({QStringLiteral("move-floating-window"),
                     QStringLiteral("--id"), pin.address,
                     QStringLiteral("--x=") + step(delta.x()),
                     QStringLiteral("--y=") + step(delta.y())});
}

bool niriFocusPin(const QString &address) {
  return niriAction({QStringLiteral("focus-window"), QStringLiteral("--id"), address});
}

// One lock around reading and moving pins, so another pin cannot claim the same
// corner in between. Niri reports where a window is going, not where its
// animation has got to, so what it says is always current.
class PinPlacement {
public:
  PinPlacement() : root_(secureRuntimeDirectory()),
                   lock_(QDir(root_).filePath(QStringLiteral("pin-placement.lock"))) {
    ready_ = !root_.isEmpty() && lock_.tryLock(1000);
    if (!ready_)
      return;
    QFile file(QDir(root_).filePath(QStringLiteral("pin-targets.json")));
    if (file.open(QIODevice::ReadOnly))
      state_ = QJsonDocument::fromJson(file.readAll()).object();
    CompositorState compositor = compositorState();
    monitors = std::move(compositor.monitors);
    pins = std::move(compositor.pins);
    const QJsonObject free = state_.value(QStringLiteral("free")).toObject();
    QJsonObject liveFree;
    for (CompositorPin &pin : pins) {
      pin.free = free.value(pin.title).toBool();
      if (pin.free)
        liveFree.insert(pin.title, true);
    }
    state_.insert(QStringLiteral("free"), liveFree);
    QJsonObject tilts = state_.value(QStringLiteral("tilts")).toObject();
    for (const QString &title : tilts.keys()) {
      if (std::none_of(pins.cbegin(), pins.cend(), [&](const CompositorPin &pin) {
            return pin.title == title;
          }))
        tilts.remove(title);
    }
    state_.insert(QStringLiteral("tilts"), tilts);
    for (const QString &key : {QStringLiteral("hover"), QStringLiteral("drag")}) {
      const QString title = state_.value(key).toString();
      if (std::none_of(pins.cbegin(), pins.cend(), [&](const CompositorPin &pin) {
            return pin.title == title;
          }))
        state_.remove(key);
    }
  }
  bool ready() const { return ready_; }
  QString hoverOwner() const { return state_.value(QStringLiteral("hover")).toString(); }
  QString dragging() const { return state_.value(QStringLiteral("drag")).toString(); }
  QRect hoverScreen() const {
    const QJsonArray rect = state_.value(QStringLiteral("screen")).toArray();
    return rect.size() == 4 ? QRect(rect.at(0).toInt(), rect.at(1).toInt(),
                                    rect.at(2).toInt(), rect.at(3).toInt()) : QRect();
  }
  bool setHover(const QString &title, const QRect &screen = {}) {
    state_.insert(QStringLiteral("hover"), title);
    state_.insert(QStringLiteral("screen"),
                  QJsonArray{screen.x(), screen.y(), screen.width(), screen.height()});
    return save();
  }
  void beginDrag(const QString &title) {
    state_.insert(QStringLiteral("drag"), title);
    setTilt(title, 0.0);
    save();
  }
  void endDrag(const QString &title) {
    if (dragging() == title) {
      state_.remove(QStringLiteral("drag"));
      save();
    }
  }
  void setFree(const QString &title, bool free) {
    setTilt(title, 0.0);
    auto entries = state_.value(QStringLiteral("free")).toObject();
    if (free)
      entries.insert(title, true);
    else
      entries.remove(title);
    state_.insert(QStringLiteral("free"), entries);
    for (CompositorPin &pin : pins) {
      if (pin.title == title)
        pin.free = free;
    }
    save();
  }
  void setTilt(const QString &title, qreal degrees) {
    auto tilts = state_.value(QStringLiteral("tilts")).toObject();
    tilts.insert(title, degrees);
    state_.insert(QStringLiteral("tilts"), tilts);
  }
  bool move(const QString &title, const QRect &rect) {
    const auto pin = std::find_if(pins.begin(), pins.end(), [&](const CompositorPin &p) {
      return p.title == title;
    });
    if (pin == pins.end())
      return false;
    if (!save() || !niriMovePin(*pin, rect.topLeft()))
      return false;
    pin->rect = rect;
    return true;
  }
  QVector<QPair<QString, QRect>> column(const QRect &screen,
                                       const QString &excluded = {}) const {
    QVector<QPair<QString, QRect>> result;
    for (const CompositorPin &pin : pins) {
      const QRect local = pin.rect.translated(-screen.topLeft());
      if (!pin.free && pin.title != excluded && screen.intersects(pin.rect) &&
          pinInColumn(local, screen.size(), qRound(kCornerMargin), kPinGap))
        result.push_back({pin.title, local});
    }
    std::sort(result.begin(), result.end(), [](const auto &a, const auto &b) {
      if (a.second.right() != b.second.right())
        return a.second.right() > b.second.right();
      return a.second.bottom() > b.second.bottom();
    });
    return result;
  }
  bool arrange(const QRect &screen, bool expanded, const QString &excluded = {},
               const QString &newFront = {}) {
    if (screen.isEmpty())
      return false;
    auto ordered = column(screen, newFront.isEmpty() ? excluded : newFront);
    QVector<QRect> blockers;
    for (const CompositorPin &pin : pins) {
      if (pin.title == excluded)
        continue;
      if (pin.title == newFront) {
        ordered.prepend({pin.title, pin.rect.translated(-screen.topLeft())});
      } else if (screen.intersects(pin.rect) &&
                 std::none_of(ordered.cbegin(), ordered.cend(), [&](const auto &card) {
                   return card.first == pin.title;
                 })) {
        blockers.push_back(pin.rect.translated(-screen.topLeft()));
      }
    }
    const auto layout = pinStackLayout(ordered, blockers, screen.size(),
                                        kPinGap, qRound(kCornerMargin), expanded);
    if (layout.size() != ordered.size())
      return true; // No complete layout fits: leave every window where it is.
    auto tilts = state_.value(QStringLiteral("tilts")).toObject();
    int depth = 0;
    int columnRight = INT_MIN;
    for (const auto &[title, rect] : layout) {
      if (rect.right() != columnRight) {
        columnRight = rect.right();
        depth = 0;
      }
      tilts.insert(title, stackCardTilt(depth++, expanded ? 1.0 : 0.0));
    }
    if (tilts != state_.value(QStringLiteral("tilts")).toObject()) {
      state_.insert(QStringLiteral("tilts"), tilts);
      if (!save())
        return false;
    }
    bool changed = !newFront.isEmpty();
    for (const auto &[title, rect] : layout) {
      const auto pin = std::find_if(pins.cbegin(), pins.cend(), [&](const CompositorPin &p) {
        return p.title == title;
      });
      const QRect target = rect.translated(screen.topLeft());
      if (pin != pins.cend() && pin->rect != target) {
        if (!move(title, target))
          return false;
        changed = true;
      }
    }
    // Hover focus can raise any exposed card. Niri raises a window by focusing
    // it, so restore the deck from back to front and hand the focus back.
    if (!expanded && changed && layout.size() > 1) {
      const QString focused = QString::number(
          QJsonDocument::fromJson(
              niriQuery({QStringLiteral("focused-window")}).constFirst())
              .object().value(QStringLiteral("id")).toInteger(-1));
      for (auto card = layout.crbegin(); card != layout.crend(); ++card) {
        const auto pin = std::ranges::find(pins, card->first, &CompositorPin::title);
        if (pin != pins.cend() && !niriFocusPin(pin->address))
          return false;
      }
      if (focused != QStringLiteral("-1"))
        static_cast<void>(niriFocusPin(focused));
    }
    return true;
  }
  void focusNext(const QString &excluded, const QRect &screen) const {
    const auto ordered = column(screen, excluded);
    const CompositorPin *next = nullptr;
    for (const CompositorPin &pin : pins) {
      if (pin.title == excluded || !screen.contains(pin.rect.center()))
        continue;
      if (!ordered.isEmpty() && pin.title != ordered.front().first)
        continue;
      if (!next || pin.rect.bottom() > next->rect.bottom())
        next = &pin;
    }
    if (next)
      static_cast<void>(niriFocusPin(next->address));
  }
  /// The part of a monitor that bars leave free. Niri doesn't report it, so it
  /// is what the last pin placed there measured; without one, a bar is assumed
  /// to take the same edges as on a measured monitor.
  QRect workArea(const MonitorInfo &monitor) const {
    const QJsonObject areas = state_.value(QStringLiteral("areas")).toObject();
    QJsonArray insets = areas.value(monitor.name).toArray();
    if (insets.isEmpty() && !areas.isEmpty())
      insets = areas.constBegin().value().toArray();
    return monitor.geometry.adjusted(insets.at(0).toInt(), insets.at(1).toInt(),
                                     -insets.at(2).toInt(), -insets.at(3).toInt());
  }
  bool measured(const QPoint &point) const {
    const auto monitor = monitorAt(monitors, point);
    return monitor && state_.value(QStringLiteral("areas"))
                          .toObject().contains(monitor->name);
  }
  QRect workAreaAt(const QPoint &point) const {
    const auto monitor = monitorAt(monitors, point);
    return monitor ? workArea(*monitor) : QRect();
  }
  /// Finds the work area by moving a pin to two known fractions of it.
  bool measureWorkArea(const QString &title) {
    const auto at = [&](const QString &fraction) -> std::optional<CompositorPin> {
      const auto pin = std::ranges::find(pins, title, &CompositorPin::title);
      if (pin == pins.end() ||
          !niriAction({QStringLiteral("move-floating-window"),
                       QStringLiteral("--id"), pin->address,
                       QStringLiteral("--x=") + fraction,
                       QStringLiteral("--y=") + fraction}))
        return std::nullopt;
      pins = compositorState().pins;
      const auto moved = std::ranges::find(pins, title, &CompositorPin::title);
      if (moved == pins.end() || !moved->floating || moved->moving)
        return std::nullopt;
      return *moved;
    };
    const auto corner = at(QStringLiteral("0%"));
    const auto centre = corner ? at(QStringLiteral("50%")) : std::nullopt;
    if (!centre)
      return false;
    const auto monitor = monitorAt(monitors, corner->rect.center());
    if (!monitor)
      return false;
    const QPoint half = centre->rect.topLeft() - corner->rect.topLeft();
    const QRect area = QRect(corner->rect.topLeft(), QSize(half.x() * 2, half.y() * 2))
                           .intersected(monitor->geometry);
    if (area.isEmpty())
      return false;
    QJsonObject areas = state_.value(QStringLiteral("areas")).toObject();
    areas.insert(monitor->name,
                 QJsonArray{area.left() - monitor->geometry.left(),
                            area.top() - monitor->geometry.top(),
                            monitor->geometry.right() - area.right(),
                            monitor->geometry.bottom() - area.bottom()});
    state_.insert(QStringLiteral("areas"), areas);
    return save();
  }
  QVector<MonitorInfo> monitors;
  QVector<CompositorPin> pins;
private:
  bool save() {
    QSaveFile file(QDir(root_).filePath(QStringLiteral("pin-targets.json")));
    const QByteArray data = QJsonDocument(state_).toJson(QJsonDocument::Compact);
    return file.open(QIODevice::WriteOnly) && file.write(data) == data.size() && file.commit();
  }
  QString root_;
  QLockFile lock_;
  QJsonObject state_;
  bool ready_ = false;
};

QFuture<bool> movePin(const QString &title, const QRect &target) {
  return QtConcurrent::run(&pinPool(), [title, target] {
    PinPlacement placement;
    placement.setTilt(title, 0.0);
    return placement.ready() && placement.move(title, target);
  });
}

void compactPinColumn(const QString &excludedTitle, const QRect &screen) {
  static_cast<void>(QtConcurrent::run(&pinPool(), [excludedTitle, screen] {
    PinPlacement placement;
    if (!placement.ready() || screen.isEmpty())
      return;
    const bool expanded = !placement.dragging().isEmpty() ||
        (!placement.hoverOwner().isEmpty() && placement.hoverScreen() == screen);
    placement.arrange(screen, expanded, excludedTitle);
  }));
}

struct StackSnapshot {
  QRect screen;
  QVector<CompositorPin> pins;
  bool watching = false;
  bool outside = false;
};

// Exactly one hovered pin owns the short-lived fan watch. Ownership moves
// with the pointer; crossing the gaps keeps the fan open. No idle polling.
StackSnapshot watchPinStack(const QString &title, const QRect &screen,
                            bool opening, bool mayClose, bool hovered) {
  PinPlacement placement;
  if (!placement.ready())
    return {screen, {}, true};
  if (!placement.dragging().isEmpty())
    return {screen, placement.pins, placement.hoverOwner() == title};
  if (opening) {
    const auto column = placement.column(screen);
    if (std::none_of(column.cbegin(), column.cend(), [&](const auto &card) {
          return card.first == title;
        })) {
      if (placement.hoverOwner() == title) {
        placement.arrange(placement.hoverScreen(), false);
        placement.setHover({});
      }
      return {};
    }
    if (!placement.hoverOwner().isEmpty() && placement.hoverScreen() != screen)
      placement.arrange(placement.hoverScreen(), false);
    if (!placement.setHover(title, screen) || !placement.arrange(screen, true))
      return {screen, placement.pins, true};
  } else if (placement.hoverOwner() != title) {
    return {};
  }

  // Niri has no pointer position to ask for. Entering another card hands it
  // the ownership, so leaving this one for long enough means leaving them all.
  const bool outside = !hovered;
  if (outside && mayClose) {
    if (placement.arrange(screen, false)) {
      placement.setHover({});
      return {screen, placement.pins};
    }
  }
  return {screen, placement.pins, true, outside};
}

struct PinStackState {
  qreal tilt = 0.0;
  bool interacting = false;
};

struct PinPreview {
  QImage image;
  QByteArray png;
  QImage drag;
  bool replaced = false;
};

class PinWindow final : public QWidget {
  friend bool runPinRevealSmoke(QString &error);
public:
  explicit PinWindow(QImage image, QString path, const QSize &frame,
                      PinLifetime lifetime = PinLifetime::Persistent)
      : image_(std::move(image)), expiry_(lifetime == PinLifetime::Persistent),
        path_(std::move(path)), snapshotFile_(path_) {
    setWindowTitle(pinTitle());
    setWindowFlags(Qt::Window | Qt::FramelessWindowHint);
    setAttribute(Qt::WA_ShowWithoutActivating);
    setAttribute(Qt::WA_TranslucentBackground);
    // Fixed, not merely sized: min equal to max is the hint a compositor
    // honors when floating, and Niri floats an unresizable window on
    // its own instead of first stretching it into a tile.
    setFixedSize(frame);
    setAttribute(Qt::WA_AlwaysShowToolTips, true);
    QToolTip::setFont(chromeFont(11));
    setMouseTracking(true);
    connect(&expiry_, &PinExpiry::opacityChanged, this, [this](qreal opacity) {
      opacity_ = opacity;
      update();
    });
    connect(&expiry_, &PinExpiry::expired, this, [this] {
      expired_ = true;
      close();
    });
    dragWatchTimer_.setInterval(80);
    connect(&dragWatchTimer_, &QTimer::timeout, this,
            [this] { requestDragSnapshot(); });
    stackWatchTimer_.setSingleShot(true);
    stackWatchTimer_.setInterval(kStackWatchMs);
    connect(&stackWatchTimer_, &QTimer::timeout, this,
            [this] { requestStackWatch(); });
    connect(&stackWatcher_, &QFutureWatcher<StackSnapshot>::finished, this,
            [this] { finishStackWatch(); });
    tiltAnimation_.setDuration(150);
    tiltAnimation_.setEasingCurve(QEasingCurve::OutCubic);
    connect(&tiltAnimation_, &QVariantAnimation::valueChanged, this,
            [this](const QVariant &value) {
      tilt_ = value.toReal();
      updateCardMask();
      update();
    });
    stackStateReloadTimer_.setSingleShot(true);
    stackStateReloadTimer_.setInterval(20);
    connect(&stackStateReloadTimer_, &QTimer::timeout, this, [this] { reloadStackState(); });
    connect(&stackFiles_, &QFileSystemWatcher::directoryChanged, this,
            [this] { stackStateReloadTimer_.start(); });
    connect(&stackStateWatcher_, &QFutureWatcher<PinStackState>::finished, this, [this] {
      stackStateQueryPending_ = false;
      if (!closing_) {
        const auto state = stackStateWatcher_.result();
        setTilt(hovered_ || dragWatchTimer_.isActive() ? 0.0 : state.tilt);
        stackInteracting_ = state.interacting;
        updateExpiryPause();
      }
      if (stackStateReloadPending_)
        reloadStackState();
    });
    auto *runtime = new QFutureWatcher<QString>(this);
    connect(runtime, &QFutureWatcher<QString>::finished, this, [this, runtime] {
      const QString root = runtime->result();
      runtime->deleteLater();
      if (!root.isEmpty()) {
        stackStatePath_ = QDir(root).filePath(QStringLiteral("pin-targets.json"));
        stackFiles_.addPath(root);
        reloadStackState();
      }
    });
    runtime->setFuture(QtConcurrent::run(&pinPool(), [] { return secureRuntimeDirectory(); }));
    connect(&documentFiles_, &QFileSystemWatcher::fileChanged, this, [this](const QString &path) {
      // QSaveFile replaces the inode, so each completed edit needs a new watch.
      documentFiles_.addPath(path);
      reloadPinDocument();
    });
    connect(&documentWatcher_, &QFutureWatcher<PinPreview>::finished, this, [this] {
      documentLoading_ = false;
      const auto preview = documentWatcher_.result();
      if (preview.replaced) {
        close();
        return;
      }
      if (!closing_ && !preview.image.isNull()) {
        image_ = preview.image;
        dragPng_ = preview.png;
        dragPreview_ = preview.drag;
        path_ = pinDocument_->previewPath();
        sharedPath_.clear();
        update();
      }
      if (std::exchange(documentReloadPending_, false))
        reloadPinDocument();
    });
    using DragPayload = QPair<QByteArray, QImage>;
    auto *payload = new QFutureWatcher<DragPayload>(this);
    connect(payload, &QFutureWatcher<DragPayload>::finished, this, [this, payload, path = path_] {
      auto result = payload->result();
      if (path_ == path) {
        dragPng_ = std::move(result.first);
        dragPreview_ = std::move(result.second);
      }
      payload->deleteLater();
    });
    payload->setFuture(QtConcurrent::run([image = image_, path = path_] {
      QFile file(path);
      QByteArray png;
      if (file.open(QIODevice::ReadOnly))
        png = file.readAll();
      return DragPayload{png, image.scaled(256, 256, Qt::KeepAspectRatio,
                                           Qt::SmoothTransformation)};
    }));
  }

  void setPlacementSnapshot(const QRect &screen, const QVector<CompositorPin> &pins) {
    dragScreen_ = screen;
    cachedPins_ = pins;
    if (hovered_)
      openStack();
    reloadStackState();
  }

  void openStack() {
    stackOpenRequested_ = true;
    stackOutside_.invalidate();
    requestStackWatch();
  }

  void requestStackWatch() {
    if (closing_ || dragScreen_.isEmpty() || stackQueryPending_)
      return;
    if (dragWatchTimer_.isActive() || finishRequested_ || snapPending_) {
      stackWatchTimer_.start();
      return;
    }
    stackQueryPending_ = true;
    const bool opening = std::exchange(stackOpenRequested_, false);
    const bool mayClose = !opening && stackOutside_.isValid() &&
                          stackOutside_.elapsed() >= kStackCloseMs;
    stackGeneration_ = snapGeneration_;
    stackWatcher_.setFuture(QtConcurrent::run(&pinPool(),
        [title = windowTitle(), screen = dragScreen_, opening, mayClose,
         hovered = hovered_] {
      return watchPinStack(title, screen, opening, mayClose, hovered);
    }));
  }

  void finishStackWatch() {
    const auto snapshot = stackWatcher_.result();
    stackQueryPending_ = false;
    if (closing_)
      return;
    if (stackGeneration_ == snapGeneration_ && !dragWatchTimer_.isActive() &&
        !snapshot.pins.isEmpty())
      cachedPins_ = snapshot.pins;
    if (snapshot.outside) {
      if (!stackOutside_.isValid())
        stackOutside_.start();
    } else {
      stackOutside_.invalidate();
    }
    if (stackOpenRequested_)
      requestStackWatch();
    else if (snapshot.watching)
      stackWatchTimer_.start();
  }

  void endStackDrag() {
    snapPending_ = false;
    updateExpiryPause();
    static_cast<void>(QtConcurrent::run(&pinPool(),
        [title = windowTitle(), screen = dragScreen_, origin = dragOriginScreen_,
         free = dragFree_] {
      PinPlacement placement;
      if (!placement.ready())
        return;
      placement.endDrag(title);
      if (free)
        placement.setFree(title, *free);
      if (placement.hoverOwner().isEmpty()) {
        placement.arrange(screen, false);
        if (origin != screen)
          placement.arrange(origin, false);
      }
    }));
    // Reclaim the hover watch even when the compositor never sent another
    // enter after its move grab. A free pin does not join just by hovering.
    openStack();
  }

  void requestDragSnapshot() {
    if (queryPending_)
      return;
    queryPending_ = true;
    const bool finalSnapshot = finishRequested_;
    finishRequested_ = false;
    struct Snapshot {
      QRect screen;
      QRect origin;
      QVector<CompositorPin> pins;
    };
    auto *watcher = new QFutureWatcher<Snapshot>(this);
    connect(watcher, &QFutureWatcher<Snapshot>::finished, this, [this, watcher, finalSnapshot] {
      const auto snapshot = watcher->result();
      cachedPins_ = snapshot.pins;
      if (!snapshot.origin.isEmpty())
        dragOriginScreen_ = snapshot.origin;
      if (!snapshot.screen.isEmpty() && snapshot.screen != dragScreen_) {
        compactPinColumn(windowTitle(), dragScreen_);
        dragScreen_ = snapshot.screen;
        commandedTargets_.clear();
      }
      watcher->deleteLater();
      queryPending_ = false;
      if (closing_)
        return;
      if (finishRequested_) {
        // A release arrived while this query was already in flight. Read
        // again so the drop uses a position observed after the release.
        requestDragSnapshot();
      } else if (finalSnapshot) {
        finishDragFromSnapshot();
      } else if (dragWatchTimer_.isActive()) {
        observeDrag();
      }
    });
    const QString title = windowTitle();
    // The previous final snapshot can precede a recovery move. Its pin
    // position may still be clipped on another output; the saved work area
    // identifies the actual starting monitor and lets us refresh its bar.
    const QPoint origin = dragOriginScreen_.center();
    watcher->setFuture(QtConcurrent::run(&pinPool(), [title, origin]() -> Snapshot {
      const PinPlacement placement;
      const auto pins = placement.pins;
      for (const CompositorPin &pin : pins) {
        if (pin.title == title) {
          return {placement.workAreaAt(pin.rect.center()),
                  placement.workAreaAt(origin), pins};
        }
      }
      return {{}, {}, pins};
    }));
  }

  ~PinWindow() override { closeButtonWatch(); }

  [[nodiscard]] bool hasPinLock() const { return snapshotFile_.isLocked(); }

protected:
  void showEvent(QShowEvent *event) override {
    QWidget::showEvent(event);
    expiry_.start();
  }

  void resizeEvent(QResizeEvent *event) override {
    QWidget::resizeEvent(event);
    updateCardMask();
  }

  void paintEvent(QPaintEvent *) override {
    if (!painted_) {
      startupTimingMark("pin first paint");
      painted_ = true;
    }
    QPainter painter(this);
    painter.setRenderHint(QPainter::Antialiasing, true);
    painter.setRenderHint(QPainter::SmoothPixmapTransform, true);

    // Paint the frame with the image so an idle card can lean without an
    // upright compositor border around it. Keep the existing window bounds
    // for packing and dragging; transparent corners take no pointer input.
    painter.setCompositionMode(QPainter::CompositionMode_Source);
    painter.fillRect(rect(), Qt::transparent);
    painter.setCompositionMode(QPainter::CompositionMode_SourceOver);
    painter.setOpacity(opacity_);
    painter.save();
    painter.setTransform(pinCardTransform(size(), tilt_));
    const QPainterPath card = cardPath();
    painter.save();
    painter.setClipPath(card);
    painter.fillRect(rect(), chromeTheme().surface);
    if (!image_.isNull()) {
      const qreal scale =
          std::max(static_cast<qreal>(width()) / image_.width(),
                   static_cast<qreal>(height()) / image_.height());
      const QRectF source((image_.width() - width() / scale) / 2.0, 0.0,
                          width() / scale, height() / scale);
      painter.drawImage(QRectF(rect()), image_, source);
    }
    painter.restore();
    painter.setBrush(Qt::NoBrush);
    painter.setPen(QPen((hovered_ ? chromeTheme().activeBorder
                                  : chromeTheme().inactiveBorder).brush(rect()), 1.5));
    painter.drawPath(card);
    if (expiry_.kept() && !hovered_)
      drawControlButton(painter, pinButtonRect(), QStringLiteral("pin"));
    painter.restore();
    if (!toast_.isEmpty())
      paintToast(painter);
    if (!hovered_)
      return;

    drawControlButton(painter, dragButtonRect(), QStringLiteral("drag-handle"));
    drawControlButton(painter, editButtonRect(), QStringLiteral("edit"),
                       QStringLiteral("Edit"));
    drawControlButton(painter, pinButtonRect(), QStringLiteral("pin"));
    drawControlButton(painter, pathButtonRect(), QStringLiteral("path"));
    drawControlButton(painter, revealButtonRect(), QStringLiteral("folder"));
    drawControlButton(painter, copyButtonRect(), QStringLiteral("copy"),
                       QStringLiteral("Copy"));
    drawControlButton(painter, closeButtonRect(), QStringLiteral("close"));
  }

  void drawControlButton(QPainter &painter, const QRectF &rect,
                         const QString &action,
                         const QString &label = {}) const {
    painter.setPen(Qt::NoPen);
    const bool hovered = hovered_ && rect == controlRect(hoveredControl_);
    painter.setBrush(hovered ? chromeTheme().buttonHover : chromeTheme().button);
    painter.drawRoundedRect(rect, 6, 6);
    // Kept state is independent of hover. Gradient borders use their leading
    // color for the small pin glyph.
    const QColor foreground = action == QStringLiteral("pin") && expiry_.kept()
                                  ? chromeTheme().activeBorder.colors.constFirst()
                              : hovered ? chromeTheme().buttonHoverText
                                        : chromeTheme().buttonText;
    if (label.isEmpty()) {
      drawToolbarIcon(painter, rect, action, {}, foreground);
    } else {
      painter.setFont(chromeFont(11, true));
      painter.setPen(foreground);
      painter.drawText(rect, Qt::AlignCenter, label);
    }
  }

  void paintToast(QPainter &painter) const {
    const QFontMetrics metrics(painter.font());
    const QRectF pill((width() - metrics.horizontalAdvance(toast_) - 28) / 2.0,
                      height() - 42, metrics.horizontalAdvance(toast_) + 28,
                      26);
    painter.setRenderHint(QPainter::Antialiasing, true);
    painter.setPen(Qt::NoPen);
    painter.setBrush(chromeTheme().toastBackground);
    painter.drawRoundedRect(pill, 13, 13);
    painter.setPen(chromeTheme().toastText);
    painter.drawText(pill, Qt::AlignCenter, toast_);
  }

  void mousePressEvent(QMouseEvent *event) override {
    if (event->button() == Qt::MiddleButton) {
      close();
      return;
    }
    const QPointF position = event->position();
    if (event->button() == Qt::LeftButton) {
      if (closeButtonRect().contains(position)) {
        close();
        return;
      }
      if (pinButtonRect().contains(position)) {
        toggleKept();
        return;
      }
      if (dragButtonRect().contains(position)) {
        beginFileDrag();
        return;
      }
      if (copyButtonRect().contains(position)) {
        copyImage();
        return;
      }
      if (pathButtonRect().contains(position)) {
        copyPath();
        return;
      }
      if (revealButtonRect().contains(position)) {
        revealFile();
        return;
      }
      if (editButtonRect().contains(position)) {
        reopenInEditor();
        return;
      }
      if (QWindow *handle = windowHandle())
        handle->startSystemMove();
      beginDragWatch();
      event->accept();
    }
  }

  // startSystemMove hands the drag to the compositor and this side never
  // hears when it ends, so the end is read off the effect: the window left
  // its starting position and then held one spot for a few polls. A press
  // that never moves the window was a click and times out instead. Either
  // way the column closes the gap behind a pin that was dragged away.
  void beginDragWatch(bool compositorDrag = false) {
    if (compositorDrag && dragWatchTimer_.isActive())
      return;
    setTilt(0.0, false);
    ++snapGeneration_;
    dragStartRect_ = ownCompositorRect();
    if (dragStartRect_.isNull())
      return;
    const QString title = windowTitle();
    static_cast<void>(QtConcurrent::run(&pinPool(), [title] {
      PinPlacement placement;
      if (placement.ready())
        placement.beginDrag(title);
    }));
    dragOriginScreen_ = dragScreen_;
    compositorDrag_ = compositorDrag;
    dragFree_.reset();
    dragButtonDown_ = std::nullopt;
    finishRequested_ = false;

    dragPreviousRect_ = {};
    commandedTargets_.clear();
    dragMoved_ = false;
    dragSeenMoving_ = false;
    dragPolls_ = 0;
    dragStablePolls_ = 0;
    spreadActive_ = false;
    snapSpot_ = {};
    openButtonWatch();
    dragWatchTimer_.start();
    updateExpiryPause();
  }

  void observeDrag() {
    const QRect rect = ownCompositorRect();
    ++dragPolls_;
    const bool superHeld = QGuiApplication::keyboardModifiers().testFlag(Qt::MetaModifier);
    if (compositorDrag_ && !superHeld && dragButtonDown_ != true) {
      finishDrag();
      return;
    }
    if (ownPinMoving()) {
      dragSeenMoving_ = true;
      return;
    }
    // Niri gives the window a place again the moment it is dropped.
    if (dragSeenMoving_) {
      finishDrag();
      return;
    }
    const bool clickTimeout = !dragMoved_ && dragPolls_ >= 12 &&
                              (!compositorDrag_ || !hovered_ || !superHeld);
    if (rect.isNull() || clickTimeout || dragPolls_ >= 750) {
      dragWatchTimer_.stop();
      closeButtonWatch();
      if (spreadActive_)
        compactPinColumn(windowTitle(), dragScreen_);
      spreadActive_ = false;
      endStackDrag();
      return;
    }
    recordDragMovement(rect);
    if (dragMoved_)
      previewInsertion(rect);
    const bool still = rect == dragPreviousRect_;
    dragStablePolls_ = dragMoved_ && still ? dragStablePolls_ + 1 : 0;
    dragPreviousRect_ = rect;
    // The release normally arrives from the input device watch or as a
    // pointer event; this long stillness fallback only catches a session
    // where neither could be established.
    if (dragMoved_ && dragStablePolls_ >= 25 && dragButtonDown_ != true &&
        (!compositorDrag_ || !superHeld))
      finishDrag();
  }

  // The kernel pushes the button release the instant it happens, no matter
  // whether the pointer ever moves again; the compositor tells this window
  // nothing until it does. Best effort: without permission to read the
  // devices, the pointer-event and stillness paths still finish the drag.
  void openButtonWatch() {
    closeButtonWatch();
    QDir devices(QStringLiteral("/dev/input/by-id"));
    const QStringList entries =
        devices.entryList({QStringLiteral("*-event-mouse")},
                          QDir::System | QDir::Files | QDir::NoDotAndDotDot);
    for (const QString &entry : entries) {
      const int fd =
          ::open(QFile::encodeName(devices.filePath(entry)).constData(),
                 O_RDONLY | O_NONBLOCK | O_CLOEXEC);
      if (fd < 0)
        continue;
      auto *notifier = new QSocketNotifier(fd, QSocketNotifier::Read, this);
      connect(notifier, &QSocketNotifier::activated, this,
              [this, fd] { readButtonEvents(fd); });
      buttonWatches_.push_back({fd, notifier});
    }
  }

  void readButtonEvents(int fd) {
    struct input_event events[16];
    for (;;) {
      const ssize_t bytes = ::read(fd, events, sizeof events);
      if (bytes <= 0)
        return;
      const int count = static_cast<int>(bytes / sizeof(input_event));
      for (int index = 0; index < count; ++index) {
        if (events[index].type != EV_KEY || events[index].code != BTN_LEFT ||
            !dragWatchTimer_.isActive())
          continue;
        dragButtonDown_ = events[index].value != 0;
        if (*dragButtonDown_)
          continue;
        finishDrag();
        closeButtonWatch();
        return;
      }
    }
  }

  void closeButtonWatch() {
    for (const auto &[fd, notifier] : buttonWatches_) {
      notifier->setEnabled(false);
      notifier->deleteLater();
      ::close(fd);
    }
    buttonWatches_.clear();
  }

  // The compositor's move grab starves this window of pointer events, so
  // the first enter or hover after the grab began is the release itself,
  // and the snap can happen right then instead of waiting for a poll.
  // Holding the pin still mid-drag stays a drag for as long as the button
  // is down.
  void pointerWokeDuringWatch() {
    if (!dragWatchTimer_.isActive())
      return;
    // Unlike an XDG move, a compositor keybind can keep delivering motion
    // throughout its drag. Those events are not a release.
    if (compositorDrag_ && (dragButtonDown_ == true ||
        QGuiApplication::keyboardModifiers().testFlag(Qt::MetaModifier)))
      return;
    finishDrag();
  }

  void watchCompositorDrag(Qt::KeyboardModifiers modifiers) {
    // Super+mouse is consumed by Niri, so arm the same geometry watch
    // when Super reaches a hovered pin, including entering with it held.
    if (hovered_ && modifiers.testFlag(Qt::MetaModifier))
      beginDragWatch(true);
  }

  void finishDrag() {
    finishRequested_ = true;
    requestDragSnapshot();
  }

  void finishDragFromSnapshot() {
    // Still in the air: the watch goes on until it lands.
    if (ownPinMoving()) {
      dragSeenMoving_ = true;
      return;
    }
    dragWatchTimer_.stop();
    closeButtonWatch();
    // One last look at the true final position; the last poll can be a
    // frame behind it.
    const QRect rect = ownCompositorRect();
    recordDragMovement(rect);
    if (!dragMoved_) {
      endStackDrag();
      return;
    }
    QRect visible = rect;
    if (!rect.isEmpty() && !dragScreen_.contains(rect) && !dragOriginScreen_.isEmpty()) {
      // Remember the starting monitor throughout the drag. A clipped drop
      // returns there even if its centre crossed into a neighbouring output
      // or an empty part of the desktop layout. Fully visible transfers stay.
      visible = pinVisibleRect(rect, dragOriginScreen_, qRound(kCornerMargin));
      if (dragScreen_ != dragOriginScreen_) {
        compactPinColumn(windowTitle(), dragScreen_);
        dragScreen_ = dragOriginScreen_;
        commandedTargets_.clear();
      }
    }
    if (!visible.isNull())
      previewInsertion(visible);
    dragFree_ = snapSpot_.isNull();
    if (!snapSpot_.isNull()) {
      requestSnap(snapSpot_, ++snapGeneration_);
    } else {
      if (visible != rect)
        requestSnap(visible, ++snapGeneration_);
      compactPinColumn(windowTitle(), dragScreen_);
      if (visible == rect)
        endStackDrag();
    }
    spreadActive_ = false;
  }

  void requestSnap(const QRect &target, quint64 generation, int attempt = 0) {
    if (closing_ || generation != snapGeneration_)
      return;
    snapPending_ = true;
    auto *watcher = new QFutureWatcher<bool>(this);
    connect(watcher, &QFutureWatcher<bool>::finished, this,
            [this, watcher, target, generation, attempt] {
      const bool moved = watcher->result();
      watcher->deleteLater();
      if (closing_ || generation != snapGeneration_)
        return;
      if (moved) {
        for (CompositorPin &pin : cachedPins_) {
          if (pin.title == windowTitle())
            pin.rect = target;
        }
        endStackDrag();
        return;
      }
      if (attempt < 2) {
        QTimer::singleShot(50, this, [this, target, generation, attempt] {
          requestSnap(target, generation, attempt + 1);
        });
      } else {
        compactPinColumn(windowTitle(), dragScreen_);
        showToast(QStringLiteral("Could not position pinned capture"));
        endStackDrag();
      }
    });
    watcher->setFuture(movePin(windowTitle(), target));
  }

  // While the drag hovers the column, the others step aside around a hole
  // where this pin would land, live; leaving the column packs them back.
  void previewInsertion(const QRect &rect) {
    if (dragScreen_.isEmpty())
      return;
    QVector<QPair<QString, QRect>> column;
    QVector<QRect> blockers;
    for (const CompositorPin &pin : cachedPins_) {
      if (pin.title == windowTitle() || !dragScreen_.intersects(pin.rect))
        continue;
      if (!pin.free && pinInColumn(pin.rect.translated(-dragScreen_.topLeft()), dragScreen_.size(), qRound(kCornerMargin), kPinGap))
        column.push_back({pin.title, pin.rect.translated(-dragScreen_.topLeft())});
      else
        blockers.push_back(pin.rect.translated(-dragScreen_.topLeft()));
    }
    const PinInsertionPlan plan = pinInsertionPlan(
        column, blockers, rect.translated(-dragScreen_.topLeft()), dragScreen_.size(), kPinGap, qRound(kCornerMargin));
    if (plan.index < 0) {
      if (spreadActive_)
        compactPinColumn(windowTitle(), dragScreen_);
      spreadActive_ = false;
      snapSpot_ = {};
      commandedTargets_.clear();
      return;
    }
    // Dispatch each move once, against what was last commanded rather than
    // the live rect: a pin mid-animation is never at its target yet, and
    // re-sending the same move every poll restarts the animation, which
    // reads as flicker. One command per new target lets the slide play out.
    for (const auto &[title, target] : plan.spread) {
      if (commandedTargets_.value(title, QPoint(INT_MIN, INT_MIN)) !=
          target.topLeft()) {
        static_cast<void>(movePin(title, target.translated(dragScreen_.topLeft())));
        commandedTargets_.insert(title, target.topLeft());
      }
    }
    spreadActive_ = true;
    snapSpot_ = plan.spot.translated(dragScreen_.topLeft());
  }

  [[nodiscard]] QRect ownCompositorRect() const {
    for (const CompositorPin &pin : cachedPins_) {
      if (pin.title == windowTitle())
        return pin.rect;
    }
    return {};
  }

  [[nodiscard]] bool ownPinMoving() const {
    return std::ranges::any_of(cachedPins_, [&](const CompositorPin &pin) {
      return pin.title == windowTitle() && pin.moving;
    });
  }

  struct ActionResult {
    QString error;
    QString sharedPath;
    std::shared_ptr<PinSnapshotFile> document;
  };

  void runAction(std::function<ActionResult()> worker, QString message) {
    if (actionPending_)
      return;
    actionPending_ = true;
    updateExpiryPause();
    auto *watcher = new QFutureWatcher<ActionResult>(this);
    connect(watcher, &QFutureWatcher<ActionResult>::finished, this,
            [this, watcher, message] {
      const auto result = watcher->result();
      watcher->deleteLater();
      actionPending_ = false;
      updateExpiryPause();
      // Reuse a successful save even if copying or revealing it failed.
      if (!result.sharedPath.isEmpty())
        sharedPath_ = result.sharedPath;
      if (result.document && !pinDocument_) {
        pinDocument_ = result.document;
        documentFiles_.addPath(operationLogPath(pinDocument_->path()));
        reloadPinDocument();
      }
      if (!result.error.isEmpty())
        showToast(result.error);
      else if (!message.isEmpty()) {
        showToast(message);
      }
    });
    watcher->setFuture(QtConcurrent::run(std::move(worker)));
  }

  void copyImage() {
    runAction([path = path_, image = image_] {
      QString error;
      // Internal thumbnails are display-only. Public --pin files may use
      // another format, in which case image still holds their full pixels.
      // A missing internal PNG must fail rather than copy its thumbnail.
      if (PinSnapshotFile::isOwnedPath(path) ||
          QImageReader::imageFormat(path) == "png")
        static_cast<void>(copyPngFileToClipboard(path, error));
      else
        static_cast<void>(copyImageToClipboard(image, error));
      return ActionResult{error, {}, {}};
    }, QStringLiteral("Copied to clipboard"));
  }

  void copyPath() {
    runAction([path = path_, shared = sharedPath_] {
      QString error;
      const QString saved = sharedPinPath(path, shared, error);
      if (!saved.isEmpty())
        static_cast<void>(copyTextToClipboard(saved, error));
      return ActionResult{error, saved, {}};
    }, QStringLiteral("Copied path"));
  }

  void revealFile() {
    runAction([path = path_, shared = sharedPath_] {
      QString error;
      const QString saved = sharedPinPath(path, shared, error);
      if (!saved.isEmpty())
        static_cast<void>(revealFileInFolder(saved, error));
      return ActionResult{error, saved, {}};
    }, {});
  }

  void reopenInEditor() {
    const QString monitor = screen() ? screen()->name() : QString();
    runAction([program = QCoreApplication::applicationFilePath(), path = path_,
               document = pinDocument_, monitor]() mutable -> ActionResult {
      QString error;
      if (!document)
        document = copyPinDocument(path, error);
      if (!document)
        return {error, {}, {}};
      const QStringList arguments{QStringLiteral("--file"), document->path(),
                                   QStringLiteral("--pin-document"), document->path(),
                                   QStringLiteral("--handoff-monitor"), monitor};
      if (!QProcess::startDetached(program, arguments))
        return {QStringLiteral("Could not start snip"), {}, document};
      return {{}, {}, document};
    }, {});
  }

  void reloadPinDocument() {
    if (closing_ || !pinDocument_)
      return;
    if (documentLoading_) {
      documentReloadPending_ = true;
      return;
    }
    documentLoading_ = true;
    documentWatcher_.setFuture(QtConcurrent::run([document = pinDocument_] {
      PinPreview result;
      OperationLog log;
      QString error;
      if (loadOperationLog(operationLogPath(document->path()), log, error) &&
          !log.savedPath.isEmpty()) {
        result.replaced = true;
        return result;
      }
      QFile file(document->previewPath());
      if (file.open(QIODevice::ReadOnly)) {
        result.png = file.readAll();
        result.image = QImage::fromData(result.png, "PNG");
        if (!result.image.isNull())
          result.drag = result.image.scaled(256, 256, Qt::KeepAspectRatio,
                                            Qt::SmoothTransformation);
      }
      return result;
    }));
  }

  void mouseMoveEvent(QMouseEvent *event) override {
    pointerWokeDuringWatch();
    watchCompositorDrag(event->modifiers());
    const int control = controlRectAt(event->position());
    setCursor(control >= 0 ? Qt::PointingHandCursor : Qt::ArrowCursor);
    if (control != hoveredControl_) {
      hoveredControl_ = control;
      QToolTip::hideText();
      update();
    }
  }

  // The window is an ordinary toplevel now, so the app's own tooltip can
  // appear at the cursor instead of a pill painted in one corner. Anchored
  // to the control's rect so it stays up while the cursor is inside it.
  bool event(QEvent *event) override {
    if (event->type() == QEvent::ToolTip) {
      auto *help = static_cast<QHelpEvent *>(event);
      const int control = controlRectAt(help->pos());
      const QString tip = pinControlTip(control, expiry_.kept());
      if (!tip.isEmpty()) {
        QToolTip::showText(help->globalPos(), tip, this,
                           controlRect(control).toAlignedRect());
      } else {
        QToolTip::hideText();
      }
      return true;
    }
    return QWidget::event(event);
  }


  // The six-dot control starts a file drag. Its optional PNG and thumbnail
  // payloads are prepared on a worker so pointer input never encodes images.
  void beginFileDrag() {
    fileDragActive_ = true;
    updateExpiryPause();
    dragFree_.reset();
    static_cast<void>(QtConcurrent::run(&pinPool(), [title = windowTitle()] {
      PinPlacement placement;
      if (placement.ready())
        placement.beginDrag(title);
    }));
    QMimeData *mime = new QMimeData;
    const QList<QUrl> urls{QUrl::fromLocalFile(path_)};
    mime->setUrls(urls);
    mime->setText(urls.constFirst().toLocalFile());
    if (!dragPng_.isEmpty())
      mime->setData(QStringLiteral("image/png"), dragPng_);
    QDrag drag(this);
    drag.setMimeData(mime);
    if (!dragPreview_.isNull())
      drag.setPixmap(QPixmap::fromImage(dragPreview_));
    drag.exec(Qt::CopyAction | Qt::MoveAction);
    fileDragActive_ = false;
    endStackDrag();
  }

  void wheelEvent(QWheelEvent *event) override {
    // Pinned captures deliberately keep a stable display-shaped frame so the
    // controls remain usable and the image area never reflows.
    event->accept();
  }

  void keyPressEvent(QKeyEvent *event) override {
    if (event->isAutoRepeat()) {
      event->accept();
      return;
    }
    if (event->key() == Qt::Key_Meta) {
      watchCompositorDrag(event->modifiers() | Qt::MetaModifier);
      event->accept();
      return;
    }
    if (event->key() == Qt::Key_P && event->modifiers() == Qt::ControlModifier) {
      toggleKept();
      return;
    }
    // Closing transfers keyboard focus to the next pin, which need not have
    // received a pointer-enter event before the next key press arrives.
    if (event->key() == Qt::Key_W && event->modifiers() == Qt::MetaModifier) {
      if (!dismissActiveOverlay())
        close();
      return;
    }
    if (event->key() == Qt::Key_X && event->modifiers() == Qt::NoModifier) {
      close();
      return;
    }
    if (hovered_) {
      if (event->modifiers() == Qt::NoModifier) {
        switch (event->key()) {
        case Qt::Key_T:
          toggleKept();
          return;
        case Qt::Key_A:
        case Qt::Key_E:
          reopenInEditor();
          return;
        case Qt::Key_C:
          copyImage();
          return;
        case Qt::Key_L:
        case Qt::Key_F:
          copyPath();
          return;
        case Qt::Key_R:
          revealFile();
          return;
        default:
          break;
        }
      }
    }
    if (event->key() == Qt::Key_Escape) {
      close();
      return;
    }
    if (event->matches(QKeySequence::Copy)) {
      copyImage();
      return;
    }
    QWidget::keyPressEvent(event);
  }

  void keyReleaseEvent(QKeyEvent *event) override {
    if (event->key() == Qt::Key_Meta && !event->isAutoRepeat() &&
        compositorDrag_ && dragWatchTimer_.isActive() && dragButtonDown_ != true)
      finishDrag();
    QWidget::keyReleaseEvent(event);
  }

  void closeEvent(QCloseEvent *event) override {
    // Niri consumes Super+W and closes its active compositor window,
    // which can still be a pin underneath the exclusive layer-shell editor.
    // Explicit pin actions and expiry use non-spontaneous close events.
    if (event->spontaneous() && dismissActiveOverlay()) {
      event->ignore();
      return;
    }
    closing_ = true;
    expiry_.setPaused(true);
    stackStateReloadTimer_.stop();
    tiltAnimation_.stop();
    dragWatchTimer_.stop();
    stackWatchTimer_.stop();
    closeButtonWatch();
    // The compositor may still list this window while it closes, so it is
    // excluded by name rather than trusted to be gone.
    static_cast<void>(QtConcurrent::run(&pinPool(),
        [title = windowTitle(), screen = dragScreen_,
         advanceFocus = !expired_ && (hovered_ || isActiveWindow())] {
      PinPlacement placement;
      if (!placement.ready())
        return;
      placement.endDrag(title);
      if (placement.hoverOwner() == title)
        placement.setHover({});
      placement.arrange(screen, !placement.hoverOwner().isEmpty() &&
                                 placement.hoverScreen() == screen, title);
      if (advanceFocus)
        placement.focusNext(title, screen);
    }));
    QWidget::closeEvent(event);
  }

  void enterEvent(QEnterEvent *event) override {
    pointerWokeDuringWatch();
    hovered_ = true;
    updateExpiryPause();
    setTilt(0.0, false);
    watchCompositorDrag(QGuiApplication::keyboardModifiers());
    openStack();
    hoveredControl_ = controlRectAt(event->position());
    setCursor(hoveredControl_ >= 0 ? Qt::PointingHandCursor : Qt::ArrowCursor);
    update();
  }

  void leaveEvent(QEvent *) override {
    hovered_ = false;
    updateExpiryPause();
    hoveredControl_ = -1;
    setCursor(Qt::ArrowCursor);
    reloadStackState();
    update();
  }

private:
  void recordDragMovement(const QRect &rect) {
    if (dragMoved_ || rect.isEmpty() || rect == dragStartRect_)
      return;
    dragMoved_ = true;
    // Moving a preview expresses intent to keep it, even within the stack.
    // A click or arming the compositor drag watch alone does not pin it.
    expiry_.setKept(true);
  }

  void updateExpiryPause() {
    expiry_.setPaused(closing_ || hovered_ || stackInteracting_ || actionPending_ ||
                      fileDragActive_ || dragWatchTimer_.isActive() ||
                      finishRequested_ || snapPending_);
  }

  void toggleKept() {
    expiry_.setKept(!expiry_.kept());
    QToolTip::hideText();
    showToast(expiry_.kept() ? QStringLiteral("Pinned")
                             : QStringLiteral("Fades after 7 seconds"));
  }

  QPainterPath cardPath() const {
    QPainterPath path;
    path.addRoundedRect(QRectF(rect()).adjusted(1, 1, -1, -1), 7, 7);
    return path;
  }

  void updateCardMask() {
    if (QWindow *handle = windowHandle()) {
      const QPainterPath card = pinCardTransform(size(), tilt_).map(cardPath());
      handle->setMask(QRegion(card.toFillPolygon().toPolygon()));
    }
  }

  void setTilt(qreal degrees, bool animate = true) {
    if (animate && qFuzzyCompare(tiltTarget_ + 1.0, degrees + 1.0))
      return;
    tiltTarget_ = degrees;
    tiltAnimation_.stop();
    if (!animate) {
      tilt_ = degrees;
      updateCardMask();
      update();
      return;
    }
    tiltAnimation_.setStartValue(tilt_);
    tiltAnimation_.setEndValue(degrees);
    tiltAnimation_.start();
  }

  void reloadStackState() {
    if (closing_ || stackStatePath_.isEmpty())
      return;
    if (stackStateQueryPending_) {
      stackStateReloadPending_ = true;
      return;
    }
    stackStateQueryPending_ = true;
    stackStateReloadPending_ = false;
    stackStateWatcher_.setFuture(QtConcurrent::run(&pinPool(),
        [path = stackStatePath_, title = windowTitle(), screen = dragScreen_]() -> PinStackState {
      QFile file(path);
      if (!file.open(QIODevice::ReadOnly))
        return {};
      const auto state = QJsonDocument::fromJson(file.readAll()).object();
      const QJsonArray area = state.value(QStringLiteral("screen")).toArray();
      const bool sameScreen = area == QJsonArray{screen.x(), screen.y(), screen.width(), screen.height()};
      const bool free = state.value(QStringLiteral("free")).toObject().value(title).toBool();
      const bool interacting = !state.value(QStringLiteral("drag")).toString().isEmpty() ||
          (!free && sameScreen && !state.value(QStringLiteral("hover")).toString().isEmpty());
      return {state.value(QStringLiteral("tilts")).toObject().value(title).toDouble(), interacting};
    }));
  }

  void showToast(QString message) {
    toast_ = std::move(message);
    update();
    QTimer::singleShot(kToastMs, this, [this] {
      toast_.clear();
      update();
    });
  }

  // Painting, hover feedback, and clicks all use the same control geometry.
  [[nodiscard]] QRectF closeButtonRect() const { return controlRect(0); }

  [[nodiscard]] QRectF copyButtonRect() const { return controlRect(1); }

  [[nodiscard]] QRectF pathButtonRect() const { return controlRect(2); }

  [[nodiscard]] QRectF editButtonRect() const { return controlRect(3); }

  [[nodiscard]] QRectF dragButtonRect() const { return controlRect(4); }

  [[nodiscard]] QRectF pinButtonRect() const { return controlRect(5); }

  [[nodiscard]] QRectF revealButtonRect() const { return controlRect(6); }

  [[nodiscard]] QRectF controlRect(int index) const {
    return pinControlRect(size(), index);
  }

  [[nodiscard]] int controlRectAt(const QPointF &position) const {
    for (int index = 0; index < 7; ++index) {
      if (controlRect(index).contains(position))
        return index;
    }
    return -1;
  }

  QImage image_;
  bool painted_ = false;
  PinExpiry expiry_;
  qreal opacity_ = 1.0;
  bool expired_ = false;
  bool stackInteracting_ = false;
  bool fileDragActive_ = false;
  qreal tilt_ = 0.0;
  qreal tiltTarget_ = 0.0;
  QVariantAnimation tiltAnimation_;
  QFileSystemWatcher stackFiles_;
  QTimer stackStateReloadTimer_;
  QFutureWatcher<PinStackState> stackStateWatcher_;
  QString stackStatePath_;
  bool stackStateQueryPending_ = false;
  bool stackStateReloadPending_ = false;
  QByteArray dragPng_;
  QImage dragPreview_;
  bool actionPending_ = false;
  QString path_;
  QString sharedPath_;
  PinSnapshotFile snapshotFile_;
  std::shared_ptr<PinSnapshotFile> pinDocument_;
  QFileSystemWatcher documentFiles_;
  QFutureWatcher<PinPreview> documentWatcher_;
  bool documentLoading_ = false;
  bool documentReloadPending_ = false;
  QVector<CompositorPin> cachedPins_;
  bool closing_ = false;
  quint64 snapGeneration_ = 0;
  bool queryPending_ = false;
  bool finishRequested_ = false;
  bool compositorDrag_ = false;
  std::optional<bool> dragButtonDown_;
  std::optional<bool> dragFree_;
  QTimer dragWatchTimer_;
  QTimer stackWatchTimer_;
  QFutureWatcher<StackSnapshot> stackWatcher_;
  quint64 stackGeneration_ = 0;
  QElapsedTimer stackOutside_;
  bool stackQueryPending_ = false;
  bool stackOpenRequested_ = false;
  bool snapPending_ = false;
  QRect dragStartRect_;
  QRect dragOriginScreen_;
  QRect dragPreviousRect_;
  QRect dragScreen_;
  QHash<QString, QPoint> commandedTargets_;
  QVector<QPair<int, QSocketNotifier *>> buttonWatches_;
  QRect snapSpot_;
  bool spreadActive_ = false;
  bool dragMoved_ = false;
  bool dragSeenMoving_ = false;
  int dragPolls_ = 0;
  int dragStablePolls_ = 0;
  QString toast_;
  bool hovered_ = false;
  int hoveredControl_ = -1;
};

} // namespace

int runPinnedCapture(const QString &path, PinLifetime lifetime) {
  QImage image;
  {
    StartupTimingScope timing("load pin display image");
    if (PinSnapshotFile::isOwnedPath(path))
      image.load(PinSnapshotFile::thumbnailPath(path));
    if (image.isNull())
      image.load(path);
  }
  if (image.isNull()) {
    qWarning("snip: could not load pinned image %s", qUtf8Printable(path));
    return 1;
  }

  PinWindow window(std::move(image), path, pinFrameSize({}), lifetime);
  if (!window.hasPinLock()) {
    qWarning("snip: could not lock pinned image %s", qUtf8Printable(path));
    return 1;
  }
  auto *settle = new QTimer(&window);
  settle->setSingleShot(true);
  settle->setInterval(50);
  using PlacementResult = QPair<QRect, QVector<CompositorPin>>;
  auto *watcher = new QFutureWatcher<PlacementResult>(&window);
  QObject::connect(watcher, &QFutureWatcher<PlacementResult>::finished, &window,
                   [&window, watcher, settle, attempts = 0]() mutable {
    const auto result = watcher->result();
    if (!result.first.isEmpty()) {
      window.setPlacementSnapshot(result.first, result.second);
      startupTimingMark("pin placement complete");
      watcher->deleteLater();
      settle->deleteLater();
    } else if (++attempts < 10) {
      settle->start();
    } else {
      watcher->deleteLater();
      settle->deleteLater();
    }
  });
  QObject::connect(settle, &QTimer::timeout, &window, [&window, watcher] {
    const QString title = window.windowTitle();
    const QSize frame = window.size();
    watcher->setFuture(QtConcurrent::run(&pinPool(), [title, frame]() -> PlacementResult {
      PinPlacement placement;
      if (!placement.ready())
        return {};
      const auto own = [&] {
        return std::ranges::find(placement.pins, title, &CompositorPin::title);
      };
      if (own() == placement.pins.end())
        return {};
      if (!own()->floating) {
        // Its place is only known once Niri has floated it: look again.
        static_cast<void>(niriAction({QStringLiteral("move-window-to-floating"),
                                      QStringLiteral("--id"), own()->address}));
        return {};
      }
      // A new capture is the front of the idle deck. Keep an already-open
      // fan exposed, and never rearrange pins during somebody else's drag.
      if (own()->rect.size() != frame || !placement.dragging().isEmpty())
        return {};
      // Collie's window rule opens pins in the corner of the work area. One
      // that opened elsewhere means the bar changed or the rule is missing.
      const QPoint corner(qRound(kCornerMargin), qRound(kCornerMargin));
      if ((!placement.measured(own()->rect.center()) ||
           own()->rect.bottomRight() + corner !=
               placement.workAreaAt(own()->rect.center()).bottomRight()) &&
          !placement.measureWorkArea(title))
        return {};
      const QRect screen = placement.workAreaAt(own()->rect.center());
      const bool expanded = !placement.hoverOwner().isEmpty() &&
                             placement.hoverScreen() == screen;
      if (!placement.arrange(screen, expanded, {}, title))
        return {};
      return {screen, placement.pins};
    }));
  });
  auto *monitor = new QFutureWatcher<QSize>(&window);
  const auto probe = [] {
    MonitorInfo focused;
    QString error;
    return probeFocusedMonitor(focused, error) ? focused.geometry.size() : QSize();
  };
  QObject::connect(monitor, &QFutureWatcher<QSize>::finished, &window,
                   [&window, monitor, settle, probe, attempts = 0]() mutable {
    if (monitor->result().isEmpty()) {
      if (++attempts < 10) {
        QTimer::singleShot(50, &window, [monitor, probe] {
          monitor->setFuture(QtConcurrent::run(&pinPool(), probe));
        });
      } else {
        qWarning("snip: could not determine the pin monitor after retries");
        QApplication::exit(1);
      }
      return;
    }
    // Niri picks the window's place when it opens, so size it first. The
    // window rule keeps it from taking focus from the app the user is
    // returning to; hovering then follows normal mouse focus.
    window.setFixedSize(pinFrameSize(monitor->result()));
    monitor->deleteLater();
    window.show();
    settle->start();
  });
  monitor->setFuture(QtConcurrent::run(&pinPool(), probe));

  // Niri has no windows that show on every workspace, so go along whenever
  // another one comes up on the pin's output.
  QProcess events;
  QObject::connect(&events, &QProcess::readyReadStandardOutput, &window,
                   [&events, title = window.windowTitle()] {
    bool switched = false;
    while (events.canReadLine())
      switched |= events.readLine().contains("\"WorkspaceActivated\"");
    if (switched)
      static_cast<void>(QtConcurrent::run(&pinPool(), followWorkspace, title));
  });
  events.start(QStringLiteral("niri"), {QStringLiteral("msg"), QStringLiteral("--json"),
                                        QStringLiteral("event-stream")});
  const int result = QApplication::exec();
  events.disconnect();
  events.kill();
  events.waitForFinished(500);
  return result;
}

/** @fileoverview Niri IPC through `niri msg`, and tiled window discovery. */
#include "niri.hpp"

#include <QDeadlineTimer>
#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonObject>
#include <QMap>
#include <QProcess>

#include <algorithm>
#include <cmath>
#include <cstdlib>
#include <memory>
#include <optional>
#include <utility>
#include <vector>

QByteArrayList niriQuery(const QStringList &requests, int timeoutMs) {
  std::vector<std::unique_ptr<QProcess>> processes;
  for (const QString &request : requests) {
    auto process = std::make_unique<QProcess>();
    process->start(QStringLiteral("niri"),
                   {QStringLiteral("msg"), QStringLiteral("--json"), request});
    process->closeWriteChannel();
    processes.push_back(std::move(process));
  }
  QByteArrayList replies;
  const QDeadlineTimer deadline(timeoutMs);
  for (const auto &process : processes) {
    if (process->state() != QProcess::NotRunning &&
        !process->waitForFinished(static_cast<int>(deadline.remainingTime()))) {
      process->kill();
      process->waitForFinished(500);
      replies.push_back({});
      continue;
    }
    replies.push_back(process->error() == QProcess::UnknownError &&
                              process->exitStatus() == QProcess::NormalExit &&
                              process->exitCode() == 0
                          ? process->readAllStandardOutput()
                          : QByteArray());
  }
  return replies;
}

bool niriAction(const QStringList &arguments) {
  QProcess process;
  process.start(QStringLiteral("niri"),
                QStringList{QStringLiteral("msg"), QStringLiteral("action")} +
                    arguments);
  if (!process.waitForFinished(500)) {
    process.kill();
    process.waitForFinished(500);
    return false;
  }
  return process.exitStatus() == QProcess::NormalExit &&
         process.exitCode() == 0;
}

bool parseNiriOutput(const QJsonObject &object, MonitorInfo &monitor) {
  const QJsonObject logical = object.value(QStringLiteral("logical")).toObject();
  const QJsonObject mode = object.value(QStringLiteral("modes"))
                               .toArray()
                               .at(object.value(QStringLiteral("current_mode"))
                                       .toInt(-1))
                               .toObject();
  monitor.name = object.value(QStringLiteral("name")).toString();
  monitor.geometry = {logical.value(QStringLiteral("x")).toInt(),
                      logical.value(QStringLiteral("y")).toInt(),
                      logical.value(QStringLiteral("width")).toInt(),
                      logical.value(QStringLiteral("height")).toInt()};
  monitor.scale = logical.value(QStringLiteral("scale")).toDouble(1.0);
  // A mode is the panel's own size; the logical one is already rotated.
  monitor.pixelSize = {mode.value(QStringLiteral("width")).toInt(),
                       mode.value(QStringLiteral("height")).toInt()};
  return !monitor.name.isEmpty() && !monitor.geometry.isEmpty();
}

bool parseNiriFocusedOutput(const QByteArray &json, MonitorInfo &monitor,
                            QString &error) {
  if (json.isEmpty()) {
    error = QStringLiteral("Could not ask Niri for the focused output");
    return false;
  }
  if (parseNiriOutput(QJsonDocument::fromJson(json).object(), monitor))
    return true;
  error = QStringLiteral("Niri did not report a focused output");
  return false;
}

namespace {
constexpr int kStep = 12;       // colour distance that makes an edge
constexpr int kMaxGap = 64;     // logical px between tiles
constexpr qreal kMinEdge = 0.6; // share of a line that has to be an edge

int distance(QRgb a, QRgb b) {
  return std::abs(qRed(a) - qRed(b)) + std::abs(qGreen(a) - qGreen(b)) +
         std::abs(qBlue(a) - qBlue(b));
}

/** Scores straight lines in a capture. A tile's outermost pixels are a border
 *  or a window's own edge: they differ from what is beside them but barely
 *  change along the line, which busy wallpapers and text don't manage. */
class EdgeMap {
public:
  EdgeMap(const QImage &capture, const QVector<QRect> &covered)
      : image_(capture.convertToFormat(QImage::Format_RGB32)),
        covered_(covered) {}

  int width() const { return image_.width(); }
  int height() const { return image_.height(); }

  /** Score of a vertical line whose tile starts (`side` 1) or ends (-1) at
   *  column `inside`; -1 when it is off the picture or hidden. */
  qreal vertical(int inside, int side, int from, int to) const {
    return score(inside, side, from, to, width(), height(),
                 [](int across, int along) { return QPoint(across, along); });
  }
  qreal horizontal(int inside, int side, int from, int to) const {
    return score(inside, side, from, to, height(), width(),
                 [](int across, int along) { return QPoint(along, across); });
  }

private:
  template <typename At>
  qreal score(int inside, int side, int from, int to, int acrossSize,
              int alongSize, At at) const {
    const int outside = inside - side;
    if (std::min(inside, outside) < 0 ||
        std::max(inside, outside) >= acrossSize)
      return -1;
    from = std::max(from, 0);
    to = std::min(to, alongSize - 1);
    const int stride = std::max(1, (to - from) / 160);
    int samples = 0;
    int hits = 0;
    int possible = 0;
    for (int along = from; along < to; along += stride) {
      ++possible;
      const QPoint point = at(inside, along);
      if (std::ranges::any_of(covered_, [&](const QRect &rect) {
            return rect.contains(point);
          }))
        continue;
      ++samples;
      const QRgb pixel = this->pixel(point);
      hits += distance(pixel, this->pixel(at(outside, along))) >= kStep &&
              distance(pixel, this->pixel(at(inside, along + 1))) < kStep / 2;
    }
    if (possible < 8 || samples * 4 < possible)
      return -1;
    return qreal(hits) / samples;
  }
  QRgb pixel(const QPoint &point) const {
    return reinterpret_cast<const QRgb *>(
        image_.constScanLine(point.y()))[point.x()];
  }

  QImage image_;
  QVector<QRect> covered_;
};

struct Column {
  qreal x = 0; // from the anchor column, without gaps
  int gaps = 0;
  QSizeF size;
  QVector<NiriTile> tiles;
};
} // namespace

QHash<quint64, QPointF> locateNiriTiles(const QImage &capture,
                                        const QSize &outputSize,
                                        const QVector<NiriTile> &tiles,
                                        const QVector<QRect> &covered) {
  if (tiles.isEmpty() || capture.isNull() || outputSize.isEmpty())
    return {};
  const qreal scale = qreal(capture.width()) / outputSize.width();
  const auto physical = [scale](qreal value) { return qRound(value * scale); };
  QVector<QRect> hidden;
  for (const QRect &rect : covered)
    hidden.push_back(QRect(physical(rect.x()), physical(rect.y()),
                           physical(rect.width()), physical(rect.height()))
                         .adjusted(-4, -4, 4, 4));
  const EdgeMap edges(capture, hidden);

  QMap<int, QVector<NiriTile>> grouped;
  for (const NiriTile &tile : tiles)
    grouped[tile.column].push_back(tile);
  QVector<Column> columns;
  int anchor = 0;
  qreal anchorFocus = -1;
  for (auto &group : grouped) {
    std::ranges::sort(group, {}, &NiriTile::row);
    Column column;
    for (const NiriTile &tile : group)
      column.size = {std::max(column.size.width(), tile.size.width()),
                     column.size.height() + tile.size.height()};
    // Taller than the output: a tabbed column, showing its last used tab.
    if (group.size() > 1 && column.size.height() > outputSize.height()) {
      const NiriTile shown = *std::ranges::max_element(
          group, {}, [](const NiriTile &tile) {
            return tile.active ? HUGE_VAL : tile.focusedAt;
          });
      column.size = shown.size;
      group = {shown};
    }
    column.tiles = group;
    for (const NiriTile &tile : group) {
      const qreal focus = tile.active ? HUGE_VAL : tile.focusedAt;
      if (focus > anchorFocus) {
        anchorFocus = focus;
        anchor = static_cast<int>(columns.size());
      }
    }
    columns.push_back(column);
  }
  // Niri keeps the column that was used last in view, so everything is
  // measured from that one.
  for (int index = anchor + 1; index < columns.size(); ++index) {
    columns[index].x = columns[index - 1].x + columns[index - 1].size.width();
    columns[index].gaps = index - anchor;
  }
  for (int index = anchor - 1; index >= 0; --index) {
    columns[index].x = columns[index + 1].x - columns[index].size.width();
    columns[index].gaps = index - anchor;
  }
  const Column &main = columns.at(anchor);

  // A fullscreen or edge-to-edge tile has no edges to find and hides the rest.
  const bool fillsWidth = main.size.width() >= outputSize.width() - 0.5;
  if (fillsWidth && main.tiles.size() == 1 &&
      main.size.height() >= outputSize.height() - 0.5)
    return QHash<quint64, QPointF>{
        std::pair(main.tiles.constFirst().id, QPointF(0, 0))};

  // Columns start near the top whatever a bar takes, so the middle of the
  // main one is a safe place to look for its sides.
  const int bandTop = edges.height() * 12 / 100;
  const int bandBottom = std::min(edges.height() * 88 / 100,
                                  physical(main.size.height() * 0.85));
  std::vector<qreal> starts(edges.width());
  std::vector<qreal> ends(edges.width());
  for (int x = 0; x < edges.width(); ++x) {
    starts[x] = edges.vertical(x, 1, bandTop, bandBottom);
    ends[x] = edges.vertical(x, -1, bandTop, bandBottom);
  }
  // Tiles snap to whole pixels one by one, so a fractional scale can put an
  // edge one pixel off.
  const auto lookup = [](const std::vector<qreal> &scores, int at) {
    qreal best = -1;
    for (int index = std::max(0, at - 1);
         index <= std::min<int>(at + 1, static_cast<int>(scores.size()) - 1);
         ++index)
      best = std::max(best, scores[index] - (index == at ? 0 : 0.05));
    return best;
  };

  int left = 0;
  int gap = 0;
  qreal best = 0;
  const int mainWidth = physical(main.size.width());
  for (int x = fillsWidth ? 0 : 1; x + (fillsWidth ? 0 : mainWidth) <
                                       (fillsWidth ? 1 : edges.width());
       ++x) {
    qreal score = 0;
    if (!fillsWidth) {
      const qreal start = starts[x];
      const qreal end = lookup(ends, x + mainWidth - 1);
      // A floating window over the far side leaves only the near one to go by.
      if (start < (end < 0 ? 0.8 : kMinEdge) || (end >= 0 && end < kMinEdge))
        continue;
      score = start + std::max<qreal>(0, end);
    }
    for (int candidate = 0; candidate <= kMaxGap; ++candidate) {
      qreal total = score;
      for (const Column &column : columns) {
        if (column.gaps == 0)
          continue;
        const int at = x + physical(column.x + column.gaps * candidate);
        for (const qreal edge :
             {lookup(starts, at),
              lookup(ends, at + physical(column.size.width()) - 1)})
          total += edge < 0 ? 0 : edge - 0.5;
      }
      if (total > best) {
        best = total;
        left = x;
        gap = candidate;
      }
    }
  }
  if (best <= 0 && !(fillsWidth && columns.size() == 1))
    return {};
  const bool gapKnown = best > (fillsWidth ? 0
                                       : starts[left] +
                                             std::max<qreal>(0, lookup(ends, left + mainWidth - 1)));

  QHash<quint64, QPointF> result;
  for (const Column &column : columns) {
    const qreal x = left / scale + column.x + column.gaps * gap;
    const qreal right = x + column.size.width();
    if (right <= 0 || x >= outputSize.width())
      continue;
    const int from = std::max(0, physical(x + column.size.width() * 0.1));
    const int to =
        std::min(edges.width(), physical(right - column.size.width() * 0.1));
    int top = -1;
    int spacing = gap;
    qreal bestTop = 0;
    for (int y = 0; y < edges.height() / 2; ++y) {
      const qreal first = edges.horizontal(y, 1, from, to);
      // A tile right at the top edge has nothing above it to differ from.
      if (y > 0 && first < kMinEdge)
        continue;
      const bool search = column.tiles.size() > 1 && !gapKnown;
      for (int candidate = search ? 0 : gap;
           candidate <= (search ? kMaxGap : gap); ++candidate) {
        qreal total = std::max<qreal>(0, first);
        int seen = first >= kMinEdge;
        bool fits = true;
        qreal offset = 0;
        for (const NiriTile &tile : column.tiles) {
          const int start = y + physical(offset);
          const int end = start + physical(tile.size.height()) - 1;
          fits = fits && end <= edges.height() + 1;
          offset += tile.size.height() + candidate;
          for (const auto &[at, side] :
               {std::pair(start, 1), std::pair(end, -1)}) {
            if (at == y)
              continue;
            const qreal edge = std::max({edges.horizontal(at, side, from, to),
                                         edges.horizontal(at - 1, side, from, to) - 0.05,
                                         edges.horizontal(at + 1, side, from, to) - 0.05});
            if (edge < 0)
              continue;
            seen += edge >= kMinEdge;
            total += edge - 0.5;
          }
        }
        if (fits && seen > 0 && total > bestTop) {
          bestTop = total;
          top = y;
          spacing = candidate;
        }
      }
    }
    if (top < 0)
      continue;
    qreal y = top / scale;
    for (const NiriTile &tile : column.tiles) {
      result.insert(tile.id, QPointF(x, y));
      y += tile.size.height() + spacing;
    }
  }
  return result;
}

QVector<WindowTarget> niriWindowTargets(const QByteArray &windows,
                                        const QByteArray &workspaces,
                                        const MonitorInfo &monitor,
                                        const QImage &capture) {
  QJsonObject workspace;
  for (const QJsonValue value : QJsonDocument::fromJson(workspaces).array()) {
    const QJsonObject object = value.toObject();
    if (object.value(QStringLiteral("output")).toString() == monitor.name &&
        object.value(QStringLiteral("is_active")).toBool())
      workspace = object;
  }
  if (workspace.isEmpty())
    return {};

  struct Shown {
    quint64 id;
    WindowTarget target;
    QPointF offset;
    std::optional<QPointF> position;
    qreal focusedAt;
  };
  QVector<Shown> shown;
  QVector<NiriTile> tiles;
  QVector<QRect> floating;
  const auto size = [](const QJsonValue &value) {
    return QSizeF(value.toArray().at(0).toDouble(),
                  value.toArray().at(1).toDouble());
  };
  const auto point = [](const QJsonValue &value) {
    return QPointF(value.toArray().at(0).toDouble(),
                   value.toArray().at(1).toDouble());
  };
  const qint64 activeWindow =
      workspace.value(QStringLiteral("active_window_id")).toInteger(-1);
  for (const QJsonValue value : QJsonDocument::fromJson(windows).array()) {
    const QJsonObject object = value.toObject();
    if (object.value(QStringLiteral("workspace_id")).toInteger(-1) !=
        workspace.value(QStringLiteral("id")).toInteger(-2))
      continue;
    const QJsonObject layout = object.value(QStringLiteral("layout")).toObject();
    const QJsonObject focus =
        object.value(QStringLiteral("focus_timestamp")).toObject();
    Shown window;
    window.id = object.value(QStringLiteral("id")).toInteger();
    window.offset = point(layout.value(QStringLiteral("window_offset_in_tile")));
    window.focusedAt = focus.value(QStringLiteral("secs")).toDouble() +
                       focus.value(QStringLiteral("nanos")).toDouble() / 1e9;
    window.target.rect.setSize(
        size(layout.value(QStringLiteral("window_size"))).toSize());
    window.target.stableId = QString::number(window.id);
    window.target.appClass = object.value(QStringLiteral("app_id")).toString();
    window.target.title = object.value(QStringLiteral("title")).toString();
    if (window.target.title.isEmpty())
      window.target.title = window.target.appClass.isEmpty()
                                ? QStringLiteral("window")
                                : window.target.appClass;

    const QJsonValue position =
        layout.value(QStringLiteral("tile_pos_in_workspace_view"));
    const QJsonArray cell =
        layout.value(QStringLiteral("pos_in_scrolling_layout")).toArray();
    const QSizeF tile = size(layout.value(QStringLiteral("tile_size")));
    if (position.isArray()) {
      window.position = point(position);
      floating.push_back(QRectF(*window.position, tile).toAlignedRect());
    } else if (cell.size() == 2) {
      tiles.push_back({window.id, cell.at(0).toInt(), cell.at(1).toInt(), tile,
                       static_cast<qint64>(window.id) == activeWindow,
                       window.focusedAt});
    }
    shown.push_back(std::move(window));
  }

  const QHash<quint64, QPointF> located =
      locateNiriTiles(capture, monitor.geometry.size(), tiles, floating);
  const bool fullscreen =
      std::ranges::any_of(tiles, [&](const NiriTile &tile) {
        return tile.active &&
               tile.size.width() >= monitor.geometry.width() - 0.5 &&
               tile.size.height() >= monitor.geometry.height() - 0.5;
      });
  // Floating windows are above all tiles, the last used one on top.
  std::ranges::stable_sort(shown, {}, [](const Shown &window) {
    return std::pair(window.position.has_value(), window.focusedAt);
  });
  QVector<WindowTarget> result;
  for (Shown &window : shown) {
    if (!window.position && !located.contains(window.id))
      continue;
    // While the active tile is fullscreen, nothing else is on screen.
    if (fullscreen && static_cast<qint64>(window.id) != activeWindow)
      continue;
    const QPointF tile =
        window.position ? *window.position : located.value(window.id);
    window.target.rect.moveTo((tile + window.offset).toPoint());
    window.target.rect = window.target.rect.intersected(
        QRect(QPoint(), monitor.geometry.size()));
    if (!window.target.rect.isEmpty())
      result.push_back(std::move(window.target));
  }
  return result;
}

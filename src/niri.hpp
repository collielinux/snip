/** @fileoverview Asks Niri for its outputs and windows, and finds the tiled
 *  windows it doesn't give a position for. */
#pragma once

#include "capture.hpp"

#include <QByteArray>
#include <QByteArrayList>
#include <QHash>
#include <QImage>
#include <QJsonObject>
#include <QPointF>
#include <QSizeF>
#include <QString>
#include <QStringList>
#include <QVector>

/** Runs one `niri msg --json` request per entry at the same time and returns
 *  the replies in order. A request that fails or outlasts `timeoutMs` leaves
 *  an empty reply. Blocks: call it on a worker. */
[[nodiscard]] QByteArrayList niriQuery(const QStringList &requests,
                                       int timeoutMs = 500);
/** Runs `niri msg action` with `arguments`. Blocks: call it on a worker. */
[[nodiscard]] bool niriAction(const QStringList &arguments);

/** One output from Niri's JSON. False when it is disabled or malformed. */
[[nodiscard]] bool parseNiriOutput(const QJsonObject &object,
                                   MonitorInfo &monitor);
[[nodiscard]] bool parseNiriFocusedOutput(const QByteArray &json,
                                          MonitorInfo &monitor, QString &error);

/** Where each tile of a scrolling workspace is on its output, by window id. */
struct NiriTile {
  quint64 id = 0;
  int column = 0;
  int row = 0;
  QSizeF size;
  bool active = false;
  /// Orders the tiles of a tabbed column: only the last focused one shows.
  qreal focusedAt = 0;
};

/** Niri reports the size and order of tiled windows but not how far their
 *  workspace is scrolled, so that is read off the capture: the tiles' sizes
 *  and order are matched against the straight edges in the picture. `covered`
 *  holds floating windows, whose pixels say nothing about the tiles below.
 *  Everything is logical and output-local. Tiles that cannot be placed with
 *  confidence are left out rather than guessed. */
[[nodiscard]] QHash<quint64, QPointF>
locateNiriTiles(const QImage &capture, const QSize &outputSize,
                const QVector<NiriTile> &tiles, const QVector<QRect> &covered);

/** The windows showing on `monitor`, bottom to top, from Niri's `windows` and
 *  `workspaces` replies and the capture they were taken with. */
[[nodiscard]] QVector<WindowTarget>
niriWindowTargets(const QByteArray &windows, const QByteArray &workspaces,
                  const MonitorInfo &monitor, const QImage &capture);

/** @fileoverview Tests Wayland capture transforms and object cleanup. */
#include "transform-smoke.hpp"

#include "capture.hpp"
#include "niri.hpp"
#include "surface-capture-smoke.hpp"

#include <QDir>
#include <QFile>
#include <QImage>
#include <QPainter>
#include <QTemporaryDir>
#include <QVector>

#include <wayland-client-protocol.h>

namespace {
/** Writes an executable helper used to replace an external command. */
bool writeExecutable(const QString &path, const QByteArray &contents) {
  QFile file(path);
  if (!file.open(QIODevice::WriteOnly) ||
      file.write(contents) != contents.size())
    return false;
  file.close();
  return QFile::setPermissions(path, QFileDevice::ReadOwner |
                                         QFileDevice::WriteOwner |
                                         QFileDevice::ExeOwner);
}

/** Creates a small image whose red channel stores easy-to-check values. */
QImage indexedImage(const QVector<QVector<int>> &rows) {
  QImage image(rows.constFirst().size(), rows.size(), QImage::Format_RGB32);
  for (int y = 0; y < rows.size(); ++y) {
    for (int x = 0; x < rows.at(y).size(); ++x)
      image.setPixelColor(x, y, QColor(rows.at(y).at(x), 0, 0));
  }
  return image;
}
/** Draws bordered tiles over noise and checks they are found by their edges. */
bool runTileChecks(QString &error) {
  // Two pixels per logical one: 800x500 holding three columns scrolled by an
  // amount only the picture knows, the last one split in two.
  constexpr qreal scale = 2;
  const QSize output(800, 500);
  QImage screen(1600, 1000, QImage::Format_RGB32);
  quint32 noise = 1;
  for (int y = 0; y < screen.height(); ++y) {
    for (int x = 0; x < screen.width(); ++x) {
      noise = noise * 1664525 + 1013904223;
      screen.setPixel(x, y, noise >> 8);
    }
  }
  const auto draw = [&](const QRectF &tile) {
    QPainter painter(&screen);
    const QRectF pixels(tile.topLeft() * scale, tile.size() * scale);
    painter.fillRect(pixels, QColor(QStringLiteral("#72696a")));
    painter.fillRect(pixels.adjusted(4, 4, -4, -4), QColor(QStringLiteral("#181414")));
  };
  const QVector<NiriTile> tiles{{1, 1, 1, {300, 450}, false, 1},
                                {2, 2, 1, {380, 450}, true, 2},
                                {3, 3, 1, {400, 222}, false, 3},
                                {4, 3, 2, {400, 222}, false, 4}};
  const QHash<quint64, QPointF> expected{{1, {-163, 38}},
                                         {2, {143, 38}},
                                         {3, {529, 38}},
                                         {4, {529, 266}}};
  for (const NiriTile &tile : tiles)
    draw({expected.value(tile.id), tile.size});
  if (locateNiriTiles(screen, output, tiles, {}) != expected) {
    error = QStringLiteral("Tiles were not found by their edges");
    return false;
  }
  // The same tiles with nothing drawn must be left out, not guessed.
  screen.fill(Qt::black);
  if (!locateNiriTiles(screen, output, tiles, {}).isEmpty()) {
    error = QStringLiteral("Tiles were placed without any evidence");
    return false;
  }
  return true;
}
} // namespace

bool runTransformSmoke(QString &error) {
  if (!runTileChecks(error))
    return false;
  if (!runWaylandCleanupChecks()) {
    error =
        QStringLiteral("Wayland capture objects were not released in order");
    return false;
  }
  QTemporaryDir fakeCommands;
  if (!fakeCommands.isValid()) {
    error = QStringLiteral("Could not create transform-test directory");
    return false;
  }
  const QByteArray niriScript = QByteArrayLiteral(
      "#!/usr/bin/env bash\n"
      "set -euo pipefail\n"
      "size='\"width\":200,\"height\":300'\n"
      "[[ $SNIP_TEST_TRANSFORM == Normal ]] && size='\"width\":300,\"height\":200'\n"
      "case \"$3\" in\n"
      "focused-output) printf '{\"name\":\"TEST-ROTATED\",\"current_mode\":0,"
      "\"modes\":[{\"width\":300,\"height\":200}],\"logical\":{\"x\":0,\"y\":0,"
      "%s,\"scale\":1.0,\"transform\":\"%s\"}}\\n' \"$size\" "
      "\"$SNIP_TEST_TRANSFORM\" ;;\n"
      "workspaces) printf '[{\"id\":7,\"output\":\"TEST-ROTATED\","
      "\"is_active\":true,\"active_window_id\":1}]\\n' ;;\n"
      "windows) printf '[{\"id\":1,\"title\":\"Test window\",\"workspace_id\":7,"
      "\"layout\":{\"tile_size\":[100,100],\"window_size\":[100,100],"
      "\"tile_pos_in_workspace_view\":[0,0],\"window_offset_in_tile\":[0,0]}}]\\n' ;;\n"
      "esac\n");
  if (!writeExecutable(QDir(fakeCommands.path()).filePath(QStringLiteral("niri")),
                       niriScript)) {
    error = QStringLiteral("Could not create transform-test commands");
    return false;
  }
  QImage rotatedSource(300, 200, QImage::Format_RGB32);
  rotatedSource.fill(QColor(QStringLiteral("#123456")));
  const QString capturePath =
      QDir(fakeCommands.path()).filePath(QStringLiteral("source.png"));
  if (!rotatedSource.save(capturePath, "PNG")) {
    error = QStringLiteral("Could not create transform-test capture");
    return false;
  }

  const QByteArray originalPath = qgetenv("PATH");
  qputenv("PATH", fakeCommands.path().toUtf8() + ':' + originalPath);
  qputenv("SNIP_TEST_CAPTURE", capturePath.toUtf8());
  const auto restoreEnvironment = [&originalPath] {
    qputenv("PATH", originalPath);
    qunsetenv("SNIP_TEST_CAPTURE");
    qunsetenv("SNIP_TEST_TRANSFORM");
  };
  for (const char *transform : {"90", "270", "Flipped90", "Flipped270"}) {
    qputenv("SNIP_TEST_TRANSFORM", transform);
    CaptureData rotatedCapture;
    if (!captureFocusedMonitor(rotatedCapture, true, error) ||
        rotatedCapture.monitor.geometry.size() != QSize(200, 300) ||
        rotatedCapture.previewSize != QSize(200, 300) ||
        rotatedCapture.windows.size() != 1) {
      if (error.isEmpty())
        error = QStringLiteral("Quarter-turn monitor geometry was not swapped");
      restoreEnvironment();
      return false;
    }
  }

  // Callers that never show the overlay skip window discovery entirely.
  qputenv("SNIP_TEST_TRANSFORM", QByteArrayLiteral("Normal"));
  CaptureData withoutWindows;
  if (!captureFocusedMonitor(withoutWindows, false, error) ||
      withoutWindows.source.size() != QSize(300, 200) ||
      withoutWindows.previewSize != QSize(300, 200) ||
      !withoutWindows.windows.isEmpty()) {
    if (error.isEmpty())
      error = QStringLiteral("Capture without window discovery was incorrect");
    restoreEnvironment();
    return false;
  }

  // Without a test capture, missing output-capture protocol must fail clearly.
  qunsetenv("SNIP_TEST_CAPTURE");
  CaptureData missingProtocol;
  QString protocolError;
  const bool captured =
      captureFocusedMonitor(missingProtocol, false, protocolError);
  if (captured || protocolError.isEmpty()) {
    error = QStringLiteral("Missing output capture did not report an error");
    restoreEnvironment();
    return false;
  }

  restoreEnvironment();

  const QImage upright = indexedImage({{1, 2}, {3, 4}, {5, 6}});
  const QVector<QPair<std::uint32_t, QImage>> transformedImages{
      {WL_OUTPUT_TRANSFORM_NORMAL, upright},
      {WL_OUTPUT_TRANSFORM_90, indexedImage({{2, 4, 6}, {1, 3, 5}})},
      {WL_OUTPUT_TRANSFORM_180, indexedImage({{6, 5}, {4, 3}, {2, 1}})},
      {WL_OUTPUT_TRANSFORM_270, indexedImage({{5, 3, 1}, {6, 4, 2}})},
      {WL_OUTPUT_TRANSFORM_FLIPPED, indexedImage({{2, 1}, {4, 3}, {6, 5}})},
      {WL_OUTPUT_TRANSFORM_FLIPPED_90, indexedImage({{1, 3, 5}, {2, 4, 6}})},
      {WL_OUTPUT_TRANSFORM_FLIPPED_180, indexedImage({{5, 6}, {3, 4}, {1, 2}})},
      {WL_OUTPUT_TRANSFORM_FLIPPED_270, indexedImage({{6, 4, 2}, {5, 3, 1}})},
  };
  for (const auto &[transform, transformed] : transformedImages) {
    if (normalizeWaylandCapture(transformed, transform) != upright) {
      error = QStringLiteral("Captured Wayland buffer was not upright");
      return false;
    }
  }
  return true;
}

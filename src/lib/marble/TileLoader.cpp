/*
 * This file is part of the Marble Virtual Globe.
 *
 * Copyright 2010 Jens-Michael Hoffmann <jmho@c-xx.com>
 * Copyright 2010-2012 Bernhard Beschow <bbeschow@cs.tu-berlin.de>
 *
 * This library is free software; you can redistribute it and/or
 * modify it under the terms of the GNU Lesser General Public
 * License as published by the Free Software Foundation; either
 * version 2.1 of the License, or (at your option) any later version.
 *
 * This library is distributed in the hope that it will be useful,
 * but WITHOUT ANY WARRANTY; without even the implied warranty of
 * MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE. See the GNU
 * Lesser General Public License for more details.
 *
 * You should have received a copy of the GNU Lesser General Public
 * License along with this library. If not, see <http://www.gnu.org/licenses/>.
 */

#include "TileLoader.h"

#include <QDateTime>
#include <QFileInfo>
#include <QMetaType>
#include <QImage>
#include <QUrl>
#include <QtConcurrent/QtConcurrent>

#include "GeoSceneTextureTileDataset.h"
#include "GeoSceneTileDataset.h"
#include "GeoSceneTypes.h"
#include "GeoSceneVectorTileDataset.h"
#include "GeoDataDocument.h"
#include "GeoDataContainer.h"
#include "HttpDownloadManager.h"
#include "MarbleDebug.h"
#include "MarbleDirs.h"
#include "TileLoaderHelper.h"
#include "ParseRunnerPlugin.h"
#include "ParsingRunner.h"

Q_DECLARE_METATYPE(Marble::DownloadUsage)

namespace Marble {

struct TileLoader::TileImageResult
{
  QImage image;
  bool exact = false;
  bool expired = false;
};

TileLoader::TileLoader(HttpDownloadManager * const downloadManager, const PluginManager *pluginManager) :
  m_pluginManager(pluginManager)
{
  qRegisterMetaType<DownloadUsage>("DownloadUsage");
  connect(this, SIGNAL(downloadTile(QUrl,QString,QString,DownloadUsage)),
          downloadManager, SLOT(addJob(QUrl,QString,QString,DownloadUsage)));
  connect(downloadManager, SIGNAL(downloadComplete(QString,QString)),
          SLOT(updateTile(QString,QString)));
  connect(downloadManager, SIGNAL(downloadComplete(QByteArray,QString)),
          SLOT(updateTile(QByteArray,QString)));
  m_imageCache.setMaxCost(64 * 1024);
}

TileLoader::~TileLoader()
{
  for(auto watcher : std::as_const(m_diskWatchers))
  {
    disconnect(watcher, nullptr, this, nullptr);
    delete watcher;
  }
  for(auto watcher : std::as_const(m_decodeWatchers))
  {
    disconnect(watcher, nullptr, this, nullptr);
    delete watcher;
  }
}

// Return cached imagery immediately and load disk images or ancestors asynchronously.
QImage TileLoader::loadTileImage(GeoSceneTextureTileDataset const *textureLayer, TileId const& tileId, DownloadUsage const usage,
                                 QHash<QString, QString> keys)
{
  if(QImage *image = m_imageCache.object(tileId))
    return *image;

  if(!m_pendingDownloads.contains(tileId))
  {
    QList<QPair<QString, TileId>> candidates;
    candidates.append(qMakePair(tileFileName(textureLayer, tileId, true), tileId));

    const int minimumLevel = textureLayer->minimumTileLevel();
    for(int level = qMax(0, tileId.zoomLevel() - 1); level >= 0; --level)
    {
      if(level > 0 && level < minimumLevel)
        continue;
      const int deltaLevel = tileId.zoomLevel() - level;
      const TileId parentId(tileId.mapThemeIdHash(), level, tileId.x() >> deltaLevel, tileId.y() >> deltaLevel);
      candidates.append(qMakePair(tileFileName(textureLayer, parentId, true), parentId));
      candidates.append(qMakePair(tileFileName(textureLayer, parentId, false), parentId));
    }

    const DownloadRequest request = downloadRequest(textureLayer, tileId, usage, keys);
    m_pendingDownloads.insert(tileId, request);
    auto watcher = new QFutureWatcher<TileImageResult>(this);
    m_diskWatchers.insert(watcher, tileId);
    connect(watcher, &QFutureWatcher<TileImageResult>::finished, this, [this, watcher]() {
      const TileId id = m_diskWatchers.take(watcher);
      const TileImageResult result = watcher->result();
      const DownloadRequest request = m_pendingDownloads.take(id);
      watcher->deleteLater();

      if(!result.image.isNull() && !m_imageCache.contains(id))
      {
        m_imageCache.insert(id, new QImage(result.image), qMax(1, static_cast<int>(result.image.sizeInBytes() / 1024)));
        emit tileCompleted(id, result.image);
      }
      if((!result.exact || result.expired) && !request.sourceUrl.isEmpty())
        emit downloadTile(request.sourceUrl, request.destinationFileName, request.id, request.usage);
    });

    const int expireSeconds = textureLayer->expire();
    watcher->setFuture(QtConcurrent::run([candidates, requestedId = tileId, expireSeconds]() {
      TileImageResult result;
      for(const auto& candidate : candidates)
      {
        const QFileInfo info(candidate.first);
        if(!info.exists())
          continue;
        QImage image(candidate.first);
        if(image.isNull())
          continue;

        result.exact = candidate.second == requestedId;
        result.expired = result.exact && info.lastModified().secsTo(QDateTime::currentDateTime()) >= expireSeconds;
        if(result.exact)
        {
          result.image = image;
          return result;
        }

        const int deltaLevel = requestedId.zoomLevel() - candidate.second.zoomLevel();
        const int restTileX = requestedId.x() % (1 << deltaLevel);
        const int restTileY = requestedId.y() % (1 << deltaLevel);
        const int partWidth = qMax(1, image.width() >> deltaLevel);
        const int partHeight = qMax(1, image.height() >> deltaLevel);
        result.image = image.copy(restTileX * partWidth, restTileY * partHeight, partWidth, partHeight).
                       scaled(image.size(), Qt::IgnoreAspectRatio, Qt::FastTransformation);
        return result;
      }
      return result;
    }));
  }

  return scaledLowerLevelTile(textureLayer, tileId);
}

GeoDataDocument *TileLoader::loadTileVectorData(GeoSceneVectorTileDataset const *textureLayer, TileId const& tileId,
                                                DownloadUsage const usage, QHash<QString, QString> keys)
{
  // FIXME: textureLayer->fileFormat() could be used in the future for use just that parser, instead of all available parsers

  QString const fileName = tileFileName(textureLayer, tileId, true /* cache */);

  TileStatus status = tileStatus(textureLayer, tileId);
  if(status != Missing)
  {
    // check if an update should be triggered

    if(status == Available)
    {
      mDebug() << Q_FUNC_INFO << tileId << "StateUptodate";
    }
    else
    {
      Q_ASSERT(status == Expired);
      mDebug() << Q_FUNC_INFO << tileId << "StateExpired";
      triggerDownload(textureLayer, tileId, usage, keys);
    }

    QFile file(fileName);
    if(file.exists())
    {

      // File is ready, so parse and return the vector data in any case
      GeoDataDocument *document = openVectorFile(fileName);
      if(document)
      {
        return document;
      }
    }
  }

  // tile was not locally available => trigger download
  triggerDownload(textureLayer, tileId, usage, keys);
  return nullptr;
}

// This method triggers a download of the given tile (without checking
// expiration). It is called by upper layer (StackedTileLoader) when the tile
// that should be reloaded is currently loaded in memory.
//
// post condition
// - download is triggered
void TileLoader::downloadTile(GeoSceneTileDataset const *tileData, TileId const& tileId, DownloadUsage const usage,
                              QHash<QString, QString> keys)
{
  triggerDownload(tileData, tileId, usage, keys);
}

int TileLoader::maximumTileLevel(GeoSceneTileDataset const& tileData)
{
  // if maximum tile level is configured in the DGML files,
  // then use it, otherwise use old detection code.
  if(tileData.maximumTileLevel() >= 0)
  {
    return tileData.maximumTileLevel();
  }

  int maximumTileLevel = -1;
  const QFileInfo themeStr(tileData.themeStr());
  const QString tilepath = themeStr.isAbsolute() ? themeStr.absoluteFilePath() : MarbleDirs::path(tileData.themeStr());
  // mDebug() << "StackedTileLoader::maxPartialTileLevel tilepath" << tilepath;
  QStringList leveldirs = QDir(tilepath).entryList(QDir::AllDirs | QDir::NoSymLinks |
                                                   QDir::NoDotAndDotDot);

  QStringList::const_iterator it = leveldirs.constBegin();
  QStringList::const_iterator const end = leveldirs.constEnd();
  for(; it != end; ++it )
  {
    bool ok = true;
    const int value = (*it).toInt(&ok, 10);

    if(ok && value > maximumTileLevel)
      maximumTileLevel = value;
  }

  // mDebug() << "Detected maximum tile level that contains data: "
  // << maxtilelevel;
  return maximumTileLevel + 1;
}

bool TileLoader::baseTilesAvailable(GeoSceneTileDataset const& tileData)
{
  const int levelZeroColumns = tileData.levelZeroColumns();
  const int levelZeroRows = tileData.levelZeroRows();

  bool result = true;

  // Check whether the tiles from the lowest texture level are available
  //
  for( int column = 0; result && column < levelZeroColumns; ++column )
  {
    for( int row = 0; result && row < levelZeroRows; ++row )
    {
      const TileId id(0, 0, column, row);
      const QString tilepath = tileFileName(&tileData, id, false /* cache */);
      result &= QFile::exists(tilepath);
      if(!result)
      {
        mDebug() << "Base tile " << tileData.relativeTileFileName(id) << " is missing for source dir " << tileData.sourceDir();
      }
    }
  }

  return result;
}

TileLoader::TileStatus TileLoader::tileStatus(GeoSceneTileDataset const *tileData, const TileId& tileId)
{
  QString const fileName = tileFileName(tileData, tileId, true /* cache */);
  QFileInfo fileInfo(fileName);
  if(!fileInfo.exists())
  {
    return Missing;
  }

  const QDateTime lastModified = fileInfo.lastModified();
  const int expireSecs = tileData->expire();
  const bool isExpired = lastModified.secsTo(QDateTime::currentDateTime()) >= expireSecs;
  return isExpired ? Expired : Available;
}

void TileLoader::updateTile(QByteArray const& data, QString const& idStr)
{
  QStringList const components = idStr.split(':', Qt::SkipEmptyParts);
  Q_ASSERT(components.size() == 5);

  QString const origin = components[0];
  QString const sourceDir = components[1];
  int const zoomLevel = components[2].toInt();
  int const tileX = components[3].toInt();
  int const tileY = components[4].toInt();

  TileId const id = TileId(sourceDir, zoomLevel, tileX, tileY);

  if(origin == GeoSceneTypes::GeoSceneTextureTileType && !m_decodingTiles.contains(id))
  {
    m_decodingTiles.insert(id);
    auto watcher = new QFutureWatcher<QImage>(this);
    m_decodeWatchers.insert(watcher, id);
    connect(watcher, &QFutureWatcher<QImage>::finished, this, [this, watcher]() {
      const TileId id = m_decodeWatchers.take(watcher);
      m_decodingTiles.remove(id);
      const QImage image = watcher->result();
      watcher->deleteLater();
      if(image.isNull())
        return;

      m_imageCache.insert(id, new QImage(image), qMax(1, static_cast<int>(image.sizeInBytes() / 1024)));
      emit tileCompleted(id, image);
    });
    watcher->setFuture(QtConcurrent::run([data]() {
      return QImage::fromData(data);
    }));
  }
}

void TileLoader::updateTile(const QString& fileName, const QString& idStr)
{
  QStringList const components = idStr.split(':', Qt::SkipEmptyParts);
  Q_ASSERT(components.size() == 5);

  QString const origin = components[0];
  QString const sourceDir = components[1];
  int const zoomLevel = components[2].toInt();
  int const tileX = components[3].toInt();
  int const tileY = components[4].toInt();

  TileId const id = TileId(sourceDir, zoomLevel, tileX, tileY);
  if(origin == GeoSceneTypes::GeoSceneVectorTileType)
  {
    GeoDataDocument *document = openVectorFile(MarbleDirs::path(fileName));
    if(document)
    {
      emit tileCompleted(id, document);
    }
  }
}

QString TileLoader::tileFileName(const GeoSceneTileDataset *tileData, const TileId& tileId, bool cache)
{
  if(cache)
  {
    QString const fileName = tileData->relativeTileFileName(tileId);
    QFileInfo const dirInfo(fileName);
    return dirInfo.isAbsolute() ? fileName : MarbleDirs::path(fileName);
  }
  else
  {
    // "/home/USER/Projekte/build-littlenavmap-debug/data/maps/earth/openflightmaps"
    // "/home/USER/Dokumente/Little Navmap Files/Map Themes/openflightmaps"
    // documentPath

    // Fix path for DGML files having a sub-path in their sourceDir element
    // Add sub-path if detected

    // docDirName = "openflightmaps"
    QString docDirName = QDir(tileData->documentPath()).dirName();

    // tileData->sourceDir() = "earth/openflightmaps/base"
    QString sourceDir = QDir::cleanPath(tileData->sourceDir());
    if(sourceDir.startsWith("earth/", Qt::CaseInsensitive))
      // sourceDir = "openflightmaps/base"
      sourceDir.remove(0, 6);

    if(sourceDir.startsWith(docDirName, Qt::CaseInsensitive))
      // sourceDir = "base"
      sourceDir.remove(0, docDirName.size());

    if(!sourceDir.isEmpty())
      // There is a sub-path in sourceDir
      // .../maps/earth/openflightmaps/base/0/0/0.jpg
      return QDir::cleanPath(tileData->documentPath() + QDir::separator() + sourceDir + QDir::separator() +
                             tileData->relativeTileFileNameNoPath(tileId));
    else
      // No sub-path in sourceDir
      return QDir::cleanPath(tileData->documentPath() + QDir::separator() + tileData->relativeTileFileNameNoPath(tileId));
  }
}

void TileLoader::triggerDownload(GeoSceneTileDataset const *tileData, TileId const& id, DownloadUsage const usage,
                                 QHash<QString, QString> keys)
{
  const DownloadRequest request = downloadRequest(tileData, id, usage, keys);
  if(!request.sourceUrl.isEmpty())
    emit downloadTile(request.sourceUrl, request.destinationFileName, request.id, request.usage);
}

TileLoader::DownloadRequest TileLoader::downloadRequest(GeoSceneTileDataset const *tileData, TileId const& id,
                                                        DownloadUsage const usage, QHash<QString, QString> keys) const
{
  DownloadRequest request;
  if(id.zoomLevel() > 0)
  {
    const int minValue = tileData->maximumTileLevel() == -1 ? id.zoomLevel() : qMin(id.zoomLevel(), tileData->maximumTileLevel());
    if(id.zoomLevel() != qMax(tileData->minimumTileLevel(), minValue))
      return request;
  }

  request.sourceUrl = tileData->downloadUrl(id, keys);
  request.destinationFileName = tileData->relativeTileFileName(id);
  request.id = QString("%1:%2:%3:%4:%5").arg(tileData->nodeType()).arg(tileData->sourceDir()).arg(id.zoomLevel()).arg(id.x()).arg(id.y());
  request.usage = usage;
  return request;
}

QImage TileLoader::scaledLowerLevelTile(const GeoSceneTextureTileDataset *textureData, TileId const& id) const
{
  const int minimumLevel = textureData->minimumTileLevel();
  for(int level = qMax(0, id.zoomLevel() - 1); level >= 0; --level)
  {
    if(level > 0 && level < minimumLevel)
      continue;
    const int deltaLevel = id.zoomLevel() - level;
    const TileId parentId(id.mapThemeIdHash(), level, id.x() >> deltaLevel, id.y() >> deltaLevel);
    const QImage *parent = m_imageCache.object(parentId);
    if(parent == nullptr)
      continue;

    const int restTileX = id.x() % (1 << deltaLevel);
    const int restTileY = id.y() % (1 << deltaLevel);
    const int partWidth = qMax(1, parent->width() >> deltaLevel);
    const int partHeight = qMax(1, parent->height() >> deltaLevel);
    return parent->copy(restTileX * partWidth, restTileY * partHeight, partWidth, partHeight).
           scaled(parent->size(), Qt::IgnoreAspectRatio, Qt::FastTransformation);
  }

  QImage placeholder(textureData->tileSize(), QImage::Format_ARGB32_Premultiplied);
  placeholder.fill(Qt::transparent);
  return placeholder;
}

GeoDataDocument *TileLoader::openVectorFile(const QString& fileName) const
{
  QList<const ParseRunnerPlugin *> plugins = m_pluginManager->parsingRunnerPlugins();
  const QFileInfo fileInfo(fileName);
  const QString suffix = fileInfo.suffix().toLower();
  const QString completeSuffix = fileInfo.completeSuffix().toLower();

  foreach(const ParseRunnerPlugin * plugin, plugins)
  {
    QStringList const extensions = plugin->fileExtensions();
    if(extensions.contains(suffix) || extensions.contains(completeSuffix))
    {
      ParsingRunner *runner = plugin->newRunner();
      QString error;
      GeoDataDocument *document = runner->parseFile(fileName, UserDocument, error);
      if(!document && !error.isEmpty())
      {
        mDebug() << QString("Failed to open vector tile %1: %2").arg(fileName).arg(error);
      }
      delete runner;
      return document;
    }
  }

  mDebug() << "Unable to open vector tile " << fileName << ": No suitable plugin registered to parse this file format";
  return nullptr;
}

}

#include "moc_TileLoader.cpp"

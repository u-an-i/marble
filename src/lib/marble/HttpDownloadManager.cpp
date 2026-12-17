//
// This file is part of the Marble Virtual Globe.
//
// This program is free software licensed under the GNU LGPL. You can
// find a copy of this license in LICENSE.txt in the top directory of
// the source code.
//
// Copyright 2006-2007 Torsten Rahn <tackat@kde.org>
// Copyright 2007      Inge Wallin  <ingwa@kde.org>
// Copyright 2008,2009 Jens-Michael Hoffmann <jensmh@gmx.de>
//

#include "HttpDownloadManager.h"

#include <QList>
#include <QMap>
#include <QTimer>
#include <QThread>
#include <QNetworkAccessManager>

#include "DownloadPolicy.h"
#include "DownloadQueueSet.h"
#include "HttpJob.h"
#include "MarbleDebug.h"
#include "StoragePolicy.h"

using namespace Marble;

QString HttpDownloadManager::userAgentOverride;

class Q_DECL_HIDDEN HttpDownloadManager::Private : public QObject
{
public:
  Private(HttpDownloadManager *parent, StoragePolicy *policy);
  ~Private();

  void connectDefaultQueueSets();
  void connectQueueSet(DownloadQueueSet *);
  bool hasDownloadPolicy(const DownloadPolicy& policy) const;
  void finishJob(const QByteArray&, const QString&, const QString& id);

  DownloadQueueSet *findQueues(const QString& hostName, const DownloadUsage usage);

  HttpDownloadManager *m_downloadManager;
  /**
   * Contains per download policy a queue set containing of
   * - a queue where jobs are waiting for being activated (=downloaded)
   * - a queue containing currently being downloaded
   * - a queue for retries of failed downloads */
  QList<QPair<DownloadPolicyKey, DownloadQueueSet *> > m_queueSets;
  QMap<DownloadUsage, DownloadQueueSet *> m_defaultQueueSets;
  StoragePolicy *const m_storagePolicy;
  QNetworkAccessManager m_networkAccessManager;
  QThread m_thread;
  bool m_acceptJobs;

};

HttpDownloadManager::Private::Private(HttpDownloadManager *parent, StoragePolicy *policy)
  : m_downloadManager(parent),
  m_storagePolicy(policy),
  m_networkAccessManager(),
  m_acceptJobs(true)
{
  // setup default download policy and associated queue set
  DownloadPolicy defaultBrowsePolicy;
  defaultBrowsePolicy.setMaximumConnections(2);
  m_defaultQueueSets[DownloadBrowse] = new DownloadQueueSet(defaultBrowsePolicy);
}

HttpDownloadManager::Private::~Private()
{
  QMap<DownloadUsage, DownloadQueueSet *>::iterator pos = m_defaultQueueSets.begin();
  QMap<DownloadUsage, DownloadQueueSet *>::iterator const end = m_defaultQueueSets.end();
  for(; pos != end; ++pos )
    delete pos.value();
}

DownloadQueueSet *HttpDownloadManager::Private::findQueues(const QString& hostName,
                                                           const DownloadUsage usage)
{
  DownloadQueueSet *result = 0;
  QList<QPair<DownloadPolicyKey, DownloadQueueSet *> >::iterator pos = m_queueSets.begin();
  QList<QPair<DownloadPolicyKey, DownloadQueueSet *> >::iterator const end = m_queueSets.end();
  for(; pos != end; ++pos )
  {
    if((*pos).first.matches(hostName, usage))
    {
      result = (*pos).second;
      break;
    }
  }
  if(!result)
  {
    mDebug() << "No download policy found for" << hostName << usage
             << ", using default policy.";
    result = m_defaultQueueSets[usage];
  }
  return result;
}

HttpDownloadManager::HttpDownloadManager(StoragePolicy *policy)
  : d(new Private(this, policy))
{
  d->connectDefaultQueueSets();
  d->moveToThread(&d->m_thread);
  d->m_thread.start();
}

HttpDownloadManager::~HttpDownloadManager()
{
  d->m_thread.quit();
  d->m_thread.wait();
  delete d;
}

void HttpDownloadManager::setDownloadEnabled(const bool enable)
{
  QMetaObject::invokeMethod(d, [this, enable]() {
    d->m_acceptJobs = enable;
    for(const auto& queue : std::as_const(d->m_queueSets))
      queue.second->purgeJobs();
    for(DownloadQueueSet *queue : std::as_const(d->m_defaultQueueSets))
      queue->purgeJobs();
  }, Qt::QueuedConnection);
}

void HttpDownloadManager::addDownloadPolicy(const DownloadPolicy& policy)
{
  QMetaObject::invokeMethod(d, [this, policy]() {
    if(d->hasDownloadPolicy(policy))
      return;
    DownloadQueueSet * const queueSet = new DownloadQueueSet(policy, d);
    d->connectQueueSet(queueSet);
    d->m_queueSets.append(QPair<DownloadPolicyKey, DownloadQueueSet *>(queueSet->downloadPolicy().key(), queueSet));
  }, Qt::QueuedConnection);
}

void HttpDownloadManager::addJob(const QUrl& sourceUrl, const QString& destFileName,
                                 const QString& id, const DownloadUsage usage)
{
  QMetaObject::invokeMethod(d, [this, sourceUrl, destFileName, id, usage]() {
    if(!d->m_acceptJobs)
    {
      mDebug() << Q_FUNC_INFO << "Working offline, not adding job";
      return;
    }

    DownloadQueueSet * const queueSet = d->findQueues(sourceUrl.host(), usage);
    if(queueSet->canAcceptJob(sourceUrl, destFileName))
    {
      HttpJob * const job = new HttpJob(sourceUrl, destFileName, id, &d->m_networkAccessManager);
      job->setUserAgentPluginId("QNamNetworkPlugin");
      job->setDownloadUsage(usage);
      mDebug() << "adding job " << sourceUrl;
      queueSet->addJob(job);
    }
  }, Qt::QueuedConnection);
}

void HttpDownloadManager::Private::finishJob(const QByteArray& data, const QString& destinationFileName,
                                             const QString& id)
{
  mDebug() << "emitting downloadComplete( QByteArray, " << id << ")";
  emit m_downloadManager->downloadComplete(data, id);
  if(m_storagePolicy)
  {
    const bool saved = m_storagePolicy->updateFile(destinationFileName, data);
    if(saved)
    {
      mDebug() << "emitting downloadComplete( " << destinationFileName << ", " << id << ")";
      emit m_downloadManager->downloadComplete(destinationFileName, id);
    }
    else
    {
      qWarning() << "Could not save:" << destinationFileName;
    }
  }
}

void HttpDownloadManager::Private::connectDefaultQueueSets()
{
  QMap<DownloadUsage, DownloadQueueSet *>::iterator pos = m_defaultQueueSets.begin();
  QMap<DownloadUsage, DownloadQueueSet *>::iterator const end = m_defaultQueueSets.end();
  for(; pos != end; ++pos )
    connectQueueSet(pos.value());
}

void HttpDownloadManager::Private::connectQueueSet(DownloadQueueSet *queueSet)
{
  connect(queueSet, SIGNAL(jobFinished(QByteArray,QString,QString)),
          this, SLOT(finishJob(QByteArray,QString,QString)));
  connect(queueSet, &DownloadQueueSet::jobRedirected, m_downloadManager,
          [manager = m_downloadManager](const QUrl& url, const QString& fileName, const QString& id, DownloadUsage usage) {
    QMetaObject::invokeMethod(manager, [manager, url, fileName, id, usage]() {
      manager->addJob(url, fileName, id, usage);
    }, Qt::QueuedConnection);
  });
  // relay jobAdded/jobRemoved signals (interesting for progress bar)
  connect(queueSet, SIGNAL(jobAdded()), m_downloadManager, SIGNAL(jobAdded()));
  connect(queueSet, SIGNAL(jobRemoved()), m_downloadManager, SIGNAL(jobRemoved()));
  connect(queueSet, SIGNAL(progressChanged(int,int)), m_downloadManager, SIGNAL(progressChanged(int,int)));
}

bool HttpDownloadManager::Private::hasDownloadPolicy(const DownloadPolicy& policy) const
{
  bool found = false;
  QList<QPair<DownloadPolicyKey, DownloadQueueSet *> >::const_iterator pos = m_queueSets.constBegin();
  QList<QPair<DownloadPolicyKey, DownloadQueueSet *> >::const_iterator const end = m_queueSets.constEnd();
  for(; pos != end; ++pos )
  {
    if((*pos).second->downloadPolicy() == policy)
    {
      found = true;
      break;
    }
  }
  return found;
}

QByteArray HttpDownloadManager::userAgent()
{
  // Mozilla/5.0 (compatible; Marble/23.8.5; DesktopDevice; Browser; QNamNetworkPlugin; marble)
  if(userAgentOverride.isEmpty())
    return QStringLiteral("Mozilla/5.0 (compatible; Marble/%1; DesktopDevice; Browser; QNamNetworkPlugin; marble)").
           arg(MarbleGlobal::getVersionNumber()).toLatin1();
  else
    return userAgentOverride.toLatin1();
}

#include "moc_HttpDownloadManager.cpp"

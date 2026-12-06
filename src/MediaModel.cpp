#include "MediaModel.h"
#include "ThumbnailLoader.h"
#include "ThumbnailCache.h"
#include "ThumbnailDiskCache.h"
#include "MetadataService.h"
#include "MetadataCache.h"
#include "SlideTrace.h"

#include <QBuffer>
#include <QDebug>
#include <QDirIterator>
#include <QFile>
#include <QFileInfo>
#include <QDateTime>
#include <QGuiApplication>
#include <QSize>
#include <QIcon>
#include <QImageReader>
#include <QLocale>
#include <QMap>
#include <QDir>
#include <QMimeData>
#include <QSet>
#include <QUrl>
#include <QImage>
#include <QImageReader>
#include <QRunnable>
#include <QThread>
#include <algorithm>
#include <limits>
#include <QtConcurrentRun>
#include <QElapsedTimer>

static const QSet<QString> VIDEO_EXT = {
    "mp4","mkv","avi","mov","webm"
};

// Visible-wave delivery batching (see MediaModel::handleThumbnailReady).
// kThumbDeliverMs: how long completed wave items are held at most before
// they are painted together — the cadence a cold page fills in. 200 ms is
// a starting point (150–250 are all reasonable); lower paints sooner but in
// more, smaller steps, higher gives bigger top-down blocks at the price of
// a longer first wait. kThumbFirstDeliverMs is the hold of a wave's FIRST
// batch only: the user is looking at a white page right after the scroll
// stop, so the first block of thumbnails goes out sooner (the batch is
// smaller, the perceived response faster); every further batch waits the
// full cadence. A wave smaller than kThumbBatchMinItems is not batched at
// all: a handful of items is painted as it arrives.
static constexpr int kThumbDeliverMs = 200;
static constexpr int kThumbFirstDeliverMs = 120;
static constexpr int kThumbBatchMinItems = 10;

// Recognised image extensions are whatever the Qt image plugins present at
// runtime can actually decode -- QImageReader is asked instead of a list being
// maintained here. Installing more plugins (kimageformats and friends) widens
// the coverage without a rebuild; a system without them degrades silently to
// Qt's built-in formats.
//
// supportedImageFormats() returns format identifiers, not the full set of
// spellings a file may carry, so a few common suffix aliases are added.
//
// Initialised on first use rather than at namespace scope: the plugin lookup
// needs a live QCoreApplication for its plugin paths. Function-local statics
// are thread-safe, and the scan runs on a worker thread.
static const QSet<QString>& imageExtensions()
{
    static const QSet<QString> exts = [] {
        QSet<QString> s;
        const QList<QByteArray> formats = QImageReader::supportedImageFormats();
        for (const QByteArray& f : formats)
            s.insert(QString::fromLatin1(f).toLower());
        s += QSet<QString>{ "jpe", "jfi" };
        return s;
    }();
    return exts;
}

static QString formatSize(qint64 bytes)
{
    if (bytes < 1024) return QString("%1 B").arg(bytes);
    if (bytes < 1024*1024) return QString("%1 KB").arg(bytes/1024);
    if (bytes < 1024LL*1024*1024) return QString("%1 MB").arg(bytes/(1024*1024));
    return QString("%1 GB").arg(bytes/(1024LL*1024*1024));
}

static QString formatDuration(qint64 ms)
{
    if (ms <= 0) return QString();
    qint64 s  = ms / 1000;
    qint64 m  = s / 60;
    qint64 h  = m / 60;
    s %= 60; m %= 60;
    if (h > 0)
        return QString("%1:%2:%3").arg(h).arg(m,2,10,QLatin1Char('0')).arg(s,2,10,QLatin1Char('0'));
    return QString("%1:%2").arg(m).arg(s,2,10,QLatin1Char('0'));
}

MediaModel::MediaModel(QObject* parent) : QAbstractTableModel(parent)
{
    // Decode pool: fewer threads than the loader pool — decodes are short
    // (ms range) and must not starve the extraction workers.
    m_decodePool.setMaxThreadCount(qBound(2, QThread::idealThreadCount() / 2, 8));

    m_loader = new ThumbnailLoader(this);
    m_loader->setThumbnailSize(m_thumbSize);
    connect(m_loader, &ThumbnailLoader::thumbnailReady,
            this,     &MediaModel::onThumbnailReady);
    connect(m_loader, &ThumbnailLoader::waveThumbnailReady,
            this,     &MediaModel::onWaveThumbnailReady);
    // Emitted from worker threads under the loader mutex: QUEUED, and it
    // is posted after the wave's last waveThumbnailReady (ThumbnailLoader.h).
    connect(m_loader, &ThumbnailLoader::urgentWaveDone,
            this,     &MediaModel::onUrgentWaveDone, Qt::QueuedConnection);
    connect(m_loader, &ThumbnailLoader::thumbnailFailed,
            this,     &MediaModel::onThumbnailFailed);
    connect(&MetadataService::instance(), &MetadataService::metadataReady,
            this,     &MediaModel::onMetadataReady);
    connect(&MetadataService::instance(), &MetadataService::readBatchFinished,
            this,     &MediaModel::onMetadataBatchFinished);

    // Coalesced metadata re-sort (see maybeResort)
    m_resortTimer = new QTimer(this);
    m_resortTimer->setSingleShot(true);
    m_resortTimer->setInterval(kResortCoalesceMs);
    connect(m_resortTimer, &QTimer::timeout, this, [this]() {
        if (resortNeeded())
            resortNow();
        else
            m_resortChanged.clear();
    });

    // Bounded wait for metadata after a scan (see onScanFinished)
    m_metaSettleTimer = new QTimer(this);
    m_metaSettleTimer->setSingleShot(true);
    m_metaSettleTimer->setInterval(kMetaSettleMs);
    connect(m_metaSettleTimer, &QTimer::timeout, this, [this]() {
        if (m_heldScan)
            releaseHeldScan("expired");
    });

    m_scrollDebounce = new QTimer(this);
    m_scrollDebounce->setSingleShot(true);
    m_scrollDebounce->setInterval(kScrollSettleMs);
    connect(m_scrollDebounce, &QTimer::timeout,
            this,             &MediaModel::onScrollDebounced);

    m_backgroundPrefetch = new QTimer(this);
    m_backgroundPrefetch->setSingleShot(false);
    m_backgroundPrefetch->setInterval(100);
    connect(m_backgroundPrefetch, &QTimer::timeout,
            this,             &MediaModel::onBackgroundPrefetch);

    if (slideTraceEnabled()) {
        m_decodeWatchdog = new QTimer(this);
        m_decodeWatchdog->setInterval(200);
        connect(m_decodeWatchdog, &QTimer::timeout,
                this,             &MediaModel::checkDecodeStall);
        m_decodeWatchdog->start();
    }

    // Ready notifications arrive one per item from the "instant preview"
    // promotion inside the loader workers — hundreds per second on large
    // libraries. The per-notification bookkeeping stays inline (cheap), but
    // the expensive tail (decode requests, visible-range re-evaluation,
    // cache bounding) is coalesced into one pass per tick.
    m_readyCoalesce = new QTimer(this);
    m_readyCoalesce->setSingleShot(true);
    m_readyCoalesce->setInterval(40);
    connect(m_readyCoalesce, &QTimer::timeout,
            this,            &MediaModel::flushThumbnailReady);

    // Visible-wave batch (header): held items go out at the latest this
    // long after the first of them arrived.
    m_waveDeliver = new QTimer(this);
    m_waveDeliver->setSingleShot(true);
    m_waveDeliver->setInterval(kThumbDeliverMs);
    connect(m_waveDeliver, &QTimer::timeout,
            this,          &MediaModel::deliverWaveBatch);

    // Directory watches are registered in time-boxed slices — see
    // rebuildDirectoryWatches for why they cannot go in one call.
    m_watchAddTimer = new QTimer(this);
    m_watchAddTimer->setSingleShot(false);
    m_watchAddTimer->setInterval(0);
    connect(m_watchAddTimer, &QTimer::timeout,
            this,            &MediaModel::addPendingWatches);

    // Tag filters depend on asynchronously arriving metadata — re-evaluate
    // at most every kResortCoalesceMs instead of resetting per batch. A
    // THROTTLE (started only while not running), not a debounce: batches
    // land every ~100 ms for the whole read, and a restarted debounce never
    // fired until the last one.
    m_refilterDebounce = new QTimer(this);
    m_refilterDebounce->setSingleShot(true);
    m_refilterDebounce->setInterval(kResortCoalesceMs);
    connect(m_refilterDebounce, &QTimer::timeout, this, [this]() {
        if (!m_filterTags.isEmpty())
            applyFilter();
    });

    // Sync mode: directoryChanged fires on add/remove/rename within a
    // watched dir; fileChanged fires for the (small, viewport-bounded) set
    // of currently visible files. Both are coalesced into one debounced
    // rescan — see onFsPathChanged / m_syncDebounce.
    m_fsWatcher = new QFileSystemWatcher(this);
    connect(m_fsWatcher, &QFileSystemWatcher::directoryChanged,
            this,        &MediaModel::onFsPathChanged);
    connect(m_fsWatcher, &QFileSystemWatcher::fileChanged,
            this,        &MediaModel::onFsPathChanged);

    m_syncDebounce = new QTimer(this);
    m_syncDebounce->setSingleShot(true);
    m_syncDebounce->setInterval(1000);
    connect(m_syncDebounce, &QTimer::timeout, this, [this]() {
        if (!m_syncEnabled)
            return;
        if (m_lastRecursiveRoots.isEmpty() && m_lastIndividualRoots.isEmpty())
            return;
        TRACE_SLIDE("sync reload");
        loadDirectories(m_lastRecursiveRoots, m_lastIndividualRoots);
    });
}

void MediaModel::cancelBackgroundWork()
{
    const qint64 t0 = slideTraceMs();
    m_scrollDebounce->stop();
    m_backgroundPrefetch->stop();
    m_readyCoalesce->stop();
    m_watchAddTimer->stop();
    m_pendingWatchAdds.clear();
    m_refilterDebounce->stop();
    m_syncDebounce->stop();
    m_resortTimer->stop();
    m_metaSettleTimer->stop();
    m_heldScan.reset();
    m_heldIndex.clear();
    clearReadyState();

    m_loader->cancelAll();
    m_decodePool.clear();
    m_decodeQueued.store(0, std::memory_order_relaxed);

    // The scan/prime futures are deliberately NOT cancelled: QtConcurrent::run
    // is not interruptible, so a cancel would not shorten anything — it would
    // only make the finished() handlers see an empty result store. They run
    // out on their own; their handlers no-op once the window is gone.

    TRACE_SLIDE("shutdown cancelBackgroundWork dur=%lldms",
                (long long)(slideTraceMs() - t0));
}

MediaModel::~MediaModel()
{
    const qint64 t0 = slideTraceMs();
    m_decodePool.clear();
    m_decodePool.waitForDone();
    TRACE_SLIDE("shutdown decodePool dur=%lldms", (long long)(slideTraceMs() - t0));
}

int MediaModel::rowCount(const QModelIndex& parent) const
{
    return parent.isValid() ? 0 : m_items.size();
}

int MediaModel::columnCount(const QModelIndex& parent) const
{
    return parent.isValid() ? 0 : Col_COUNT;
}

QVariant MediaModel::data(const QModelIndex& index, int role) const
{
    if (!index.isValid() || index.row() >= m_items.size())
        return {};

    const MediaItem& item = m_items.at(index.row());
    const int col = index.column();

    if (role == Qt::DecorationRole && col == Col_Thumbnail) {
        auto it = m_decodedCache.constFind(item.filePath);
        if (it != m_decodedCache.constEnd() && !it->pixmap.isNull())
            return it->pixmap;   // any size — the delegate scales stale keys
        // No decoded pixmap yet: request one asynchronously (deduped); the
        // delivery emits dataChanged and the repaint picks it up.
        if (m_loadedPaths.contains(item.filePath))
            const_cast<MediaModel*>(this)->requestDecode({item.filePath});
        return QVariant();
    }

    if (role == Qt::DisplayRole) {
        switch (col) {
        case Col_Thumbnail:    return QVariant();
        case Col_FileName:     return item.fileName;
        case Col_FileSize:     return formatSize(item.fileSize);
        case Col_ModifiedDate: return item.modifiedDate.toString(Qt::ISODate);
        case Col_CreatedDate:  return item.createdDate.toString(Qt::ISODate);
        case Col_Resolution:
            if (!item.resolution.isEmpty())
                return QString("%1 \xc3\x97 %2").arg(item.resolution.width()).arg(item.resolution.height());
            return QVariant();
        case Col_Duration:     return formatDuration(item.duration);
        case Col_FileType:     return item.fileType;
        case Col_Taken:
            return item.takenDate.isValid()
                ? item.takenDate.toString(Qt::ISODate) : QVariant();
        }
    }

    if (role == Qt::UserRole) {
        return item.filePath;
    }

    if (role == Qt::UserRole + 1) {
        return index.row();
    }

    if (role == Qt::UserRole + 3) {
        return item.isVideo;
    }

    if (role == Qt::UserRole + 4) {
        // Pre-scaled thumbnail
        auto it = m_decodedCache.constFind(item.filePath);
        if (it != m_decodedCache.constEnd() && !it->pixmap.isNull())
            return it->pixmap;   // any size — the delegate scales stale keys
        // No decoded pixmap yet: async request, see DecorationRole above
        if (m_loadedPaths.contains(item.filePath))
            const_cast<MediaModel*>(this)->requestDecode({item.filePath});
        return QVariant();
    }

    if (role == Qt::UserRole + 5) {
        auto it = m_decodedCache.constFind(item.filePath);
        if (it != m_decodedCache.constEnd())
            return it->sizeKey;
        return 0;
    }

    if (role == Qt::UserRole + 6) {
        // Tags (mirrored from MetadataCache, may lag async metadata loads)
        return item.tags;
    }

    if (role == Qt::SizeHintRole && col == Col_Thumbnail) {
        return QSize(m_thumbSize.width() + 4, m_thumbSize.height() + 4);
    }

    return {};
}

QVariant MediaModel::headerData(int section, Qt::Orientation orientation, int role) const
{
    if (orientation != Qt::Horizontal || role != Qt::DisplayRole)
        return {};
    switch (section) {
    case Col_Thumbnail:    return tr("Preview");
    case Col_FileName:     return tr("Filename");
    case Col_FileSize:     return tr("Size");
    case Col_ModifiedDate: return tr("Modified");
    case Col_CreatedDate:  return tr("Created");
    case Col_Resolution:   return tr("Resolution");
    case Col_Duration:     return tr("Duration");
    case Col_FileType:     return tr("Type");
    case Col_Taken:        return tr("Taken");
    }
    return {};
}

Qt::ItemFlags MediaModel::flags(const QModelIndex& index) const
{
    Qt::ItemFlags f = QAbstractTableModel::flags(index);
    if (index.isValid())
        f |= Qt::ItemIsDragEnabled;
    return f;
}

QStringList MediaModel::mimeTypes() const
{
    return {QStringLiteral("text/uri-list")};
}

QMimeData* MediaModel::mimeData(const QModelIndexList& indexes) const
{
    QList<QUrl> urls;
    QSet<int> seen;
    for (const auto& idx : indexes) {
        if (!idx.isValid() || seen.contains(idx.row()))
            continue;
        seen.insert(idx.row());
        urls.append(QUrl::fromLocalFile(m_items.at(idx.row()).filePath));
    }
    if (urls.isEmpty())
        return nullptr;
    auto* mime = new QMimeData;
    mime->setUrls(urls);
    return mime;
}

Qt::DropActions MediaModel::supportedDragActions() const
{
    return Qt::CopyAction;
}

bool MediaModel::lessThan(const MediaItem& a, const MediaItem& b,
                           int column, Qt::SortOrder order)
{
    bool asc = (order == Qt::AscendingOrder);
    switch (column) {
    case MediaModel::Col_FileName:     return asc ? a.fileName     < b.fileName     : a.fileName     > b.fileName;
    case MediaModel::Col_FileSize:     return asc ? a.fileSize     < b.fileSize     : a.fileSize     > b.fileSize;
    case MediaModel::Col_ModifiedDate: return asc ? a.modifiedDate < b.modifiedDate : a.modifiedDate > b.modifiedDate;
    case MediaModel::Col_CreatedDate:  return asc ? a.createdDate  < b.createdDate  : a.createdDate  > b.createdDate;
    case MediaModel::Col_FileType:     return asc ? a.fileType     < b.fileType     : a.fileType     > b.fileType;
    case MediaModel::Col_Taken: {
        // Missing capture time sorts by its best stand-in, the mtime
        const QDateTime ta = a.takenDate.isValid() ? a.takenDate : a.modifiedDate;
        const QDateTime tb = b.takenDate.isValid() ? b.takenDate : b.modifiedDate;
        return asc ? ta < tb : ta > tb;
    }
    default: return false;
    }
}

void MediaModel::sortItemsInPlace()
{
    if (m_sortColumn < 0 || m_items.isEmpty())
        return;
    const int column = m_sortColumn;
    const Qt::SortOrder order = m_sortOrder;
    std::stable_sort(m_items.begin(), m_items.end(),
        [column, order](const MediaItem& a, const MediaItem& b) {
            return lessThan(a, b, column, order);
        });
}

void MediaModel::resetPriorityLoadingState()
{
    m_visiblePriorityActive = false;
    m_visiblePriorityFirst = -1;
    m_visiblePriorityLast = -1;
    m_visiblePrioritySizeKey = 0;
    m_loader->cancelPending();
}

void MediaModel::sort(int column, Qt::SortOrder order)
{
    m_sortColumn = column;
    m_sortOrder  = order;
    // Whatever a pending metadata re-sort wanted to fix is sorted now
    m_resortTimer->stop();
    m_resortChanged.clear();
    m_resortChangedCount = 0;

    if (m_items.isEmpty()) return;

    resetPriorityLoadingState();

    beginResetModel();
    sortItemsInPlace();
    rebuildRowIndex();
    endResetModel();
}

void MediaModel::loadDirectory(const QString& path, bool recursive)
{
    loadDirectories(QStringList{path}, recursive);
}

void MediaModel::loadDirectories(const QStringList& paths, bool recursive)
{
    ++m_scanGeneration;

    // Loading DIFFERENT roots clears the filter; a rescan of the same roots
    // (after rename/metadata edit/delete) keeps it
    const QStringList loadRoots = QStringList{QStringLiteral("flat:%1").arg(recursive)} + paths;
    if (loadRoots != m_lastLoadRoots && isFiltered()) {
        m_filterPaths.clear();
        m_filterTags.clear();
        emit filterChanged();
    }
    m_lastLoadRoots = loadRoots;
    m_lastRecursiveRoots = recursive ? paths : QStringList{};
    m_lastIndividualRoots = recursive ? QStringList{} : paths;

    beginResetModel();
    m_items.clear();
    m_masterItems.clear();
    m_rowByPath.clear();
    m_loadedPaths.clear();
    m_failedPaths.clear();
    m_decodedCache.clear();
    m_displaySizes.clear();
    m_decodePending.clear();
    clearReadyState();
    m_unloadedCount = 0;
    m_visiblePriorityActive = false;
    m_visiblePriorityFirst = -1;
    m_visiblePriorityLast = -1;
    m_visiblePrioritySizeKey = 0;
    m_freshnessChecked.clear();
    if (!m_watchedVisibleFiles.isEmpty()) {
        m_fsWatcher->removePaths(QStringList(m_watchedVisibleFiles.cbegin(), m_watchedVisibleFiles.cend()));
        m_watchedVisibleFiles.clear();
    }
    m_loader->cancelAll();
    m_backgroundPrefetch->stop();
    // A held scan or pending re-sort belongs to the previous list
    m_metaSettleTimer->stop();
    m_heldScan.reset();
    m_heldIndex.clear();
    m_resortTimer->stop();
    m_resortChanged.clear();
    m_resortChangedCount = 0;
    m_rowsReordered = false;
    const QStringList staleReads(m_metaOutstanding.cbegin(), m_metaOutstanding.cend());
    setMetadataOutstanding({});
    endResetModel();

    // The previous list's unanswered reads: whatever the service has not
    // batched yet is dropped so the new folder's reads do not wait behind
    // them (in-flight batches run on; their results no longer match an
    // outstanding path here and change nothing — see metadataArrived).
    if (!staleReads.isEmpty())
        MetadataService::instance().dropQueued(staleReads);

    emit loadingFinished(0);
    m_scanning = true;
    m_scanFound = std::make_shared<std::atomic<int>>(0);
    emit scanningStarted();

    const quint64 generation = m_scanGeneration;

    if (!m_scanWatcher) {
        m_scanWatcher = new QFutureWatcher<MediaScanResult>(this);
        connect(m_scanWatcher, &QFutureWatcher<MediaScanResult>::finished,
                this, &MediaModel::onScanFinished);
    }

    if (m_scanWatcher->isRunning())
        m_scanWatcher->cancel();

    QFuture<MediaScanResult> future = QtConcurrent::run(
        [paths, recursive, found = m_scanFound]() -> MediaScanResult {
            const qint64 t0 = slideTraceMs();
            MediaScanResult result;
            QSet<QString> seen;
            for (const QString& path : paths) {
                if (path.isEmpty())
                    continue;
                result.visitedDirs.insert(QFileInfo(path).absoluteFilePath());

                QDirIterator::IteratorFlags flags = recursive
                    ? QDirIterator::Subdirectories | QDirIterator::FollowSymlinks
                    : QDirIterator::NoIteratorFlags;
                QDirIterator it(path, QDir::Files | QDir::Dirs | QDir::NoDotAndDotDot, flags);

                while (it.hasNext()) {
                    it.next();
                    const QFileInfo fi = it.fileInfo(); // reuses iterator stat data
                    if (fi.isDir()) {
                        if (recursive)
                            result.visitedDirs.insert(fi.absoluteFilePath());
                        continue;
                    }
                    QString ext = fi.suffix().toLower();

                    bool isVideo = VIDEO_EXT.contains(ext);
                    bool isImage = !isVideo && imageExtensions().contains(ext);
                    if (!isImage && !isVideo)
                        continue;

                    QString absPath = fi.absoluteFilePath();
                    if (seen.contains(absPath))
                        continue;
                    seen.insert(absPath);

                    MediaItem item;
                    item.filePath     = absPath;
                    item.fileName     = fi.fileName();
                    item.fileSize     = fi.size();
                    item.modifiedDate = fi.lastModified();
                    item.createdDate  = fi.birthTime();
                    item.fileType     = ext;
                    item.isVideo      = isVideo;
                    result.items.append(item);
                    found->fetch_add(1, std::memory_order_relaxed);
                }
            }
            TRACE_SLIDE("scan walk files=%d dirs=%d dur=%lldms",
                        int(result.items.size()), int(result.visitedDirs.size()),
                        (long long)(slideTraceMs() - t0));
            return result;
        });

    m_scanWatcher->setFuture(future);
}

void MediaModel::loadDirectories(const QStringList& recursive, const QStringList& individual)
{
    ++m_scanGeneration;

    // Loading DIFFERENT roots clears the filter; a rescan of the same roots
    // (after rename/metadata edit/delete) keeps it
    const QStringList loadRoots = QStringList{QStringLiteral("r:")} + recursive
                                + QStringList{QStringLiteral("i:")} + individual;
    if (loadRoots != m_lastLoadRoots && isFiltered()) {
        m_filterPaths.clear();
        m_filterTags.clear();
        emit filterChanged();
    }
    m_lastLoadRoots = loadRoots;
    m_lastRecursiveRoots = recursive;
    m_lastIndividualRoots = individual;

    beginResetModel();
    m_items.clear();
    m_masterItems.clear();
    m_rowByPath.clear();
    m_loadedPaths.clear();
    m_failedPaths.clear();
    m_decodedCache.clear();
    m_displaySizes.clear();
    m_decodePending.clear();
    clearReadyState();
    m_unloadedCount = 0;
    m_visiblePriorityActive = false;
    m_visiblePriorityFirst = -1;
    m_visiblePriorityLast = -1;
    m_visiblePrioritySizeKey = 0;
    m_freshnessChecked.clear();
    if (!m_watchedVisibleFiles.isEmpty()) {
        m_fsWatcher->removePaths(QStringList(m_watchedVisibleFiles.cbegin(), m_watchedVisibleFiles.cend()));
        m_watchedVisibleFiles.clear();
    }
    m_loader->cancelAll();
    m_backgroundPrefetch->stop();
    // A held scan or pending re-sort belongs to the previous list
    m_metaSettleTimer->stop();
    m_heldScan.reset();
    m_heldIndex.clear();
    m_resortTimer->stop();
    m_resortChanged.clear();
    m_resortChangedCount = 0;
    m_rowsReordered = false;
    const QStringList staleReads(m_metaOutstanding.cbegin(), m_metaOutstanding.cend());
    setMetadataOutstanding({});
    endResetModel();

    // The previous list's unanswered reads: whatever the service has not
    // batched yet is dropped so the new folder's reads do not wait behind
    // them (in-flight batches run on; their results no longer match an
    // outstanding path here and change nothing — see metadataArrived).
    if (!staleReads.isEmpty())
        MetadataService::instance().dropQueued(staleReads);

    emit loadingFinished(0);
    m_scanning = true;
    m_scanFound = std::make_shared<std::atomic<int>>(0);
    emit scanningStarted();

    if (!m_scanWatcher) {
        m_scanWatcher = new QFutureWatcher<MediaScanResult>(this);
        connect(m_scanWatcher, &QFutureWatcher<MediaScanResult>::finished,
                this, &MediaModel::onScanFinished);
    }
    if (m_scanWatcher->isRunning())
        m_scanWatcher->cancel();

    QFuture<MediaScanResult> future = QtConcurrent::run(
        [recursive, individual, found = m_scanFound]() -> MediaScanResult {
            const qint64 t0 = slideTraceMs();
            MediaScanResult result;
            QSet<QString> seen;

            auto scan = [&](const QString& path, bool isRecursive) {
                if (path.isEmpty()) return;
                result.visitedDirs.insert(QFileInfo(path).absoluteFilePath());

                QDirIterator::IteratorFlags flags = isRecursive
                    ? QDirIterator::Subdirectories | QDirIterator::FollowSymlinks
                    : QDirIterator::NoIteratorFlags;
                QDirIterator it(path, QDir::Files | QDir::Dirs | QDir::NoDotAndDotDot, flags);
                while (it.hasNext()) {
                    it.next();
                    const QFileInfo fi = it.fileInfo(); // reuses iterator stat data
                    if (fi.isDir()) {
                        if (isRecursive)
                            result.visitedDirs.insert(fi.absoluteFilePath());
                        continue;
                    }
                    QString ext = fi.suffix().toLower();
                    const bool isVideo = VIDEO_EXT.contains(ext);
                    if (!isVideo && !imageExtensions().contains(ext))
                        continue;
                    QString absPath = fi.absoluteFilePath();
                    if (seen.contains(absPath)) continue;
                    seen.insert(absPath);
                    MediaItem item;
                    item.filePath     = absPath;
                    item.fileName     = fi.fileName();
                    item.fileSize     = fi.size();
                    item.modifiedDate = fi.lastModified();
                    item.createdDate  = fi.birthTime();
                    item.fileType     = ext;
                    item.isVideo      = isVideo;
                    result.items.append(item);
                    found->fetch_add(1, std::memory_order_relaxed);
                }
            };

            for (const QString& path : recursive)  scan(path, true);
            for (const QString& path : individual)  scan(path, false);
            TRACE_SLIDE("scan walk files=%d dirs=%d dur=%lldms recursive=[%s] individual=[%s]",
                        int(result.items.size()), int(result.visitedDirs.size()),
                        (long long)(slideTraceMs() - t0),
                        qPrintable(recursive.join(QLatin1Char('|'))),
                        qPrintable(individual.join(QLatin1Char('|'))));
            return result;
        });

    m_scanWatcher->setFuture(future);
}

void MediaModel::onScanFinished()
{
    if (!m_scanWatcher)
        return;

    // finished() also fires for a CANCELLED future (window closing, a new
    // load starting while this scan still runs). QtConcurrent::run cannot
    // actually be interrupted, so the cancel only marks the future — its
    // result store stays EMPTY and result() would dereference null.
    if (m_scanWatcher->isCanceled() || m_scanWatcher->future().resultCount() == 0)
        return;

    MediaScanResult result = m_scanWatcher->result();

    // Bounded wait: when the view depends on metadata (sort by Taken, tag
    // filter), hold the scan while the prime warms MetadataCache from disk
    // — a warm cache answers within the window and the view appears sorted
    // once, with no re-sort and no visible reload churn; a cold one lets the
    // timer expire and the view appears with mtime stand-ins as before.
    // Sorted by name etc. nothing is held: the first wave timing is as it
    // was.
    if (viewDependsOnMetadata() && !result.items.isEmpty()) {
        m_heldScan = std::move(result);
        m_heldIndex.clear();
        m_heldIndex.reserve(m_heldScan->items.size());
        QStringList paths;
        paths.reserve(m_heldScan->items.size());
        for (int i = 0; i < m_heldScan->items.size(); ++i) {
            m_heldIndex.insert(m_heldScan->items.at(i).filePath, i);
            paths.append(m_heldScan->items.at(i).filePath);
        }
        TRACE_SLIDE("scan hold n=%d (%s) max=%dms", int(paths.size()),
                    m_sortColumn == Col_Taken ? "sort=taken" : "filter=tags",
                    kMetaSettleMs);
        m_heldSince.start();
        m_metaSettleTimer->start();
        primeMetadataAsync(paths);
        return;
    }
    applyScan(std::move(result));
}

bool MediaModel::viewDependsOnMetadata() const
{
    return m_sortColumn == Col_Taken || !m_filterTags.isEmpty();
}

void MediaModel::releaseHeldScan(const char* reason)
{
    if (!m_heldScan)
        return;
    m_metaSettleTimer->stop();
    MediaScanResult result = std::move(*m_heldScan);
    m_heldScan.reset();
    m_heldIndex.clear();
    TRACE_SLIDE("scan hold release reason=%s after=%lldms outstanding=%d", reason,
                (long long)m_heldSince.elapsed(), int(m_metaOutstanding.size()));
    // Everything the prime and the batches delivered so far is in the
    // cache; the held items carry what arrived while holding, the rest is
    // read here (applyScan's items come straight from the scan)
    for (MediaItem& item : result.items) {
        if (auto meta = MetadataCache::instance().peek(item.filePath)) {
            if (meta->taken.isValid())
                item.takenDate = meta->taken;
            item.tags = meta->tags;
        }
    }
    applyScan(std::move(result));
}

void MediaModel::applyScan(MediaScanResult&& result)
{
    const qint64 tApply = slideTraceMs();

    resetPriorityLoadingState();

    beginResetModel();
    m_masterItems = std::move(result.items);

    // Check ThumbnailCache over the FULL master list (reuse!)
    auto& cache = ThumbnailCache::instance();
    m_loadedPaths.clear();
    m_decodedCache.clear();
    for (const MediaItem& item : std::as_const(m_masterItems)) {
        if (cache.has(item.filePath)) {
            m_loadedPaths.insert(item.filePath);
            cache.touch(item.filePath); // mark as current generation
        }
    }

    // A surviving filter (same-roots rescan) applies to the fresh scan
    m_items.clear();
    m_unloadedCount = 0;
    for (const MediaItem& item : std::as_const(m_masterItems)) {
        if (!matchesFilter(item))
            continue;
        m_items.append(item);
        if (!m_loadedPaths.contains(item.filePath))
            ++m_unloadedCount;
    }
    sortItemsInPlace();
    rebuildRowIndex();
    m_visibleRangeChanged.invalidate();   // first wave of the new list: immediate
    m_scrollSettlePending = false;
    endResetModel();
    TRACE_SLIDE("scan apply n=%d dur=%lldms", int(m_items.size()),
                (long long)(slideTraceMs() - tApply));

    m_scanning = false;
    emit scanningFinished();
    emit loadingFinished(m_items.size());

    // Evict stale entries from ThumbnailCache
    cache.evict();

    // Sync mode: watch every directory the scan just walked (add/remove/
    // rename detection). A no-op (empty visitedDirs) when sync is off —
    // rebuildDirectoryWatches still clears any watches left from before.
    const qint64 tWatch = slideTraceMs();
    rebuildDirectoryWatches(result.visitedDirs);
    updateVisibleFileWatches();
    TRACE_SLIDE("scan watches n=%d dur=%lldms", int(m_watchedDirs.size()),
                (long long)(slideTraceMs() - tWatch));

    if (!m_items.isEmpty()) {
        m_backgroundPrefetch->start();
        // A held scan was primed before the hold; its prime (or its misses)
        // may still be running — only a fresh list needs the prime now
        if (m_metaPrimeGeneration != m_scanGeneration) {
            QStringList paths;
            paths.reserve(m_items.size());
            for (const MediaItem& item : std::as_const(m_items))
                paths.append(item.filePath);
            primeMetadataAsync(paths);
        }
    }
}

void MediaModel::filterToPaths(const QStringList& paths)
{
    // The tag filter stays: criteria combine as an intersection. The
    // selection this comes from is already a subset of the displayed
    // (possibly tag-filtered) list, so narrowing is the natural semantics.
    m_filterPaths = QSet<QString>(paths.cbegin(), paths.cend());
    applyFilter();
}

void MediaModel::filterToTags(const QStringList& tags)
{
    m_filterTags = tags;   // empty just removes the tag criterion
    applyFilter();
}

void MediaModel::clearFilter()
{
    if (!isFiltered())
        return;
    m_filterPaths.clear();
    m_filterTags.clear();
    applyFilter();
}

bool MediaModel::matchesFilter(const MediaItem& item) const
{
    if (!m_filterPaths.isEmpty() && !m_filterPaths.contains(item.filePath))
        return false;

    if (!m_filterTags.isEmpty()) {
        // Metadata arrives asynchronously — unread items count as
        // non-matching and appear via the refilter debounce once read
        const auto meta = MetadataCache::instance().peek(item.filePath);
        if (!meta)
            return false;
        bool any = false;
        for (const QString& t : m_filterTags)
            if (meta->tags.contains(t)) { any = true; break; }
        if (!any)
            return false;
    }
    return true;
}

void MediaModel::applyFilter()
{
    resetPriorityLoadingState();

    beginResetModel();
    m_items.clear();
    for (const MediaItem& item : std::as_const(m_masterItems)) {
        if (!matchesFilter(item))
            continue;
        MediaItem copy = item;
        // The master copy may predate async metadata/renames — takenDate and
        // tags are authoritative in MetadataCache
        if (auto meta = MetadataCache::instance().peek(copy.filePath)) {
            if (meta->taken.isValid())
                copy.takenDate = meta->taken;
            copy.tags = meta->tags;
        }
        m_items.append(copy);
    }
    sortItemsInPlace();
    rebuildRowIndex();

    m_unloadedCount = 0;
    for (const MediaItem& item : std::as_const(m_items))
        if (!m_loadedPaths.contains(item.filePath))
            ++m_unloadedCount;
    endResetModel();

    if (m_unloadedCount > 0 && !m_backgroundPrefetch->isActive())
        m_backgroundPrefetch->start();

    emit filterChanged();
    emit loadingFinished(m_items.size());
}

QStringList MediaModel::tagsInDirectory() const
{
    QSet<QString> tags;
    // Trace only: files per tag and the scope's metadata coverage — a tag
    // missing from the dialog is either absent from the cache entries or
    // on files whose metadata has not arrived (missing=)
    const bool trace = slideTraceEnabled();
    QMap<QString, int> filesPerTag;
    int scope = 0, missing = 0;
    QStringList missingNames;
    for (const MediaItem& item : std::as_const(m_masterItems)) {
        // Offer tags of the path-filtered scope (NOT tag-filtered — the
        // menu must keep showing unchecked siblings and checked entries)
        if (!m_filterPaths.isEmpty() && !m_filterPaths.contains(item.filePath))
            continue;
        ++scope;
        if (auto meta = MetadataCache::instance().peek(item.filePath)) {
            for (const QString& t : meta->tags)
                tags.insert(t);
            if (trace) {
                const QSet<QString> fileTags(meta->tags.cbegin(), meta->tags.cend());
                for (const QString& t : fileTags)
                    ++filesPerTag[t];
            }
        } else if (trace && ++missing <= 5) {
            missingNames.append(item.fileName);
        }
    }
    for (const QString& t : m_filterTags)
        tags.insert(t);
    QStringList out(tags.cbegin(), tags.cend());
    out.sort(Qt::CaseInsensitive);
    if (trace) {
        QStringList counts;
        for (auto it = filesPerTag.cbegin(); it != filesPerTag.cend(); ++it)
            counts.append(QStringLiteral("%1:%2").arg(it.key()).arg(it.value()));
        TRACE_SLIDE("tag offer master=%d pathFilter=%d scope=%d missing=%d%s%s active=[%s] tags=[%s]",
                    int(m_masterItems.size()), int(m_filterPaths.size()), scope, missing,
                    missingNames.isEmpty() ? "" : " e.g. ",
                    qPrintable(missingNames.join(QLatin1Char('|'))),
                    qPrintable(m_filterTags.join(QLatin1Char('|'))),
                    qPrintable(counts.join(QLatin1Char(' '))));
    }
    return out;
}

void MediaModel::primeMetadataAsync(const QStringList& primePaths)
{
    if (!m_metaPrimeWatcher) {
        m_metaPrimeWatcher = new QFutureWatcher<QStringList>(this);
        connect(m_metaPrimeWatcher, &QFutureWatcher<QStringList>::finished,
                this, [this]() {
            // Cancelled prime (window closing / new load): no result to read
            // — same empty-result-store trap as in onScanFinished.
            if (m_metaPrimeWatcher->isCanceled()
                || m_metaPrimeWatcher->future().resultCount() == 0)
                return;

            // A new directory was loaded while priming: redo for the new list
            if (m_metaPrimeGeneration != m_scanGeneration) {
                QStringList paths;
                if (m_heldScan) {
                    paths.reserve(m_heldScan->items.size());
                    for (const MediaItem& item : std::as_const(m_heldScan->items))
                        paths.append(item.filePath);
                } else {
                    paths.reserve(m_items.size());
                    for (const MediaItem& item : std::as_const(m_items))
                        paths.append(item.filePath);
                }
                if (!paths.isEmpty())
                    primeMetadataAsync(paths);
                return;
            }

            // A miss may have been cached since the prime looked: the
            // loader's fast path reads the visible JPEGs meanwhile, and its
            // publish() can reach the model BEFORE the outstanding set
            // exists (metadataArrived ignores it then), while request()
            // skips cached paths — such a path would stay outstanding
            // forever and the "Reading metadata…" progress never end.
            // Re-checked here on the GUI thread: every put from now on is
            // announced after this point and clears its path normally.
            QStringList misses = m_metaPrimeWatcher->result();
            const qsizetype cachedMeanwhile = misses.removeIf([](const QString& fp) {
                return MetadataCache::instance().peek(fp).has_value();
            });
            TRACE_SLIDE("metadata prime misses n=%d cachedMeanwhile=%d",
                        int(misses.size()), int(cachedMeanwhile));
            setMetadataOutstanding(misses);

            if (m_heldScan) {
                // releaseHeldScan reads the cache into the items itself.
                // Nothing missing: the view appears fully sorted right now.
                // Otherwise keep holding until the batches answer or the
                // window expires (onMetadataReady / m_metaSettleTimer).
                if (misses.isEmpty())
                    releaseHeldScan("complete");
            } else {
                // Apply everything the disk cache had
                for (int i = 0; i < m_items.size(); ++i) {
                    if (auto meta = MetadataCache::instance().peek(m_items.at(i).filePath)) {
                        if (m_items[i].takenDate != meta->taken)
                            noteTakenChanged(m_items.at(i).filePath);
                        m_items[i].takenDate = meta->taken;
                        m_items[i].tags = meta->tags;
                    }
                }
                if (!m_items.isEmpty()) {
                    emit dataChanged(index(0, Col_Taken),
                                     index(m_items.size() - 1, Col_Taken));
                    maybeResort();
                }
            }
            // Misses go to the service at once. Its own JPEG fast path
            // (exiflite, metadata only) is cheaper than the loader's EXIF
            // stage and both skip cached paths, so there is nothing to wait
            // for — the 2 s deferral that used to hold JPEG/video misses
            // back for the loader only delayed the Taken sort.
            MetadataService::instance().request(misses);
        });
    }
    if (m_metaPrimeWatcher->isRunning())
        return;  // finished handler re-triggers if the generation moved on

    const QStringList paths = primePaths;
    m_metaPrimeGeneration = m_scanGeneration;
    m_metaPrimeWatcher->setFuture(QtConcurrent::run(
        [paths]() -> QStringList {
            QStringList misses;
            for (const QString& fp : paths) {
                if (!MetadataCache::instance().get(fp)) // pulls disk → memory
                    misses.append(fp);
            }
            return misses;
        }));
}

void MediaModel::onMetadataReady(const QStringList& filePaths)
{
    const bool completed = metadataArrived(filePaths);

    if (m_heldScan) {
        // Still holding the scan: the items are read from the cache on
        // release; only the "everything arrived" exit matters here — and
        // only when THIS notification emptied the current load's
        // outstanding set (metadataArrived). Before the prime has set that
        // set it is empty too, and a late batch of the PREVIOUS folder
        // would otherwise release the hold onto a cold cache.
        if (completed)
            releaseHeldScan("complete");
        return;
    }

    // An active tag filter may match differently now — throttled, see the
    // constructor
    if (!m_filterTags.isEmpty() && !m_refilterDebounce->isActive())
        m_refilterDebounce->start();

    QList<int> changedRows;
    for (const QString& fp : filePaths) {
        const int row = m_rowByPath.value(fp, -1);
        if (row < 0)
            continue;
        if (auto meta = MetadataCache::instance().peek(fp)) {
            if (m_items[row].takenDate != meta->taken)
                noteTakenChanged(fp);
            m_items[row].takenDate = meta->taken;
            m_items[row].tags = meta->tags;
            changedRows.append(row);
        }
    }
    if (changedRows.isEmpty())
        return;

    // The Taken column updates promptly (cheap); the re-sort is coalesced
    const auto [minIt, maxIt] = std::minmax_element(changedRows.begin(), changedRows.end());
    emit dataChanged(index(*minIt, Col_Taken), index(*maxIt, Col_Taken));

    maybeResort();
}

void MediaModel::onMetadataBatchFinished(const QStringList& filePaths)
{
    // Covers the paths a batch left uncached (unreadable files): they would
    // otherwise keep the progress text pending forever
    if (metadataArrived(filePaths) && m_heldScan)
        releaseHeldScan("complete");
}

void MediaModel::setMetadataOutstanding(const QStringList& misses)
{
    m_metaOutstanding = QSet<QString>(misses.cbegin(), misses.cend());
    m_metaTotal = m_metaOutstanding.size();
    emit metadataProgress(0, m_metaTotal);
}

// Returns true when these paths took the outstanding set from non-empty to
// empty — the only "everything arrived" that may release a held scan. Paths
// that are not outstanding (another folder's late batch, a path announced
// twice) change nothing and return false; so does an empty set, which is
// also the state before the prime has reported its misses.
bool MediaModel::metadataArrived(const QStringList& paths)
{
    if (m_metaOutstanding.isEmpty())
        return false;
    int dropped = 0;
    for (const QString& fp : paths)
        dropped += m_metaOutstanding.remove(fp) ? 1 : 0;
    if (dropped == 0)
        return false;
    if (m_metaOutstanding.isEmpty()) {
        TRACE_SLIDE("metadata complete n=%d", m_metaTotal);
        const int total = m_metaTotal;
        m_metaTotal = 0;
        emit metadataProgress(total, 0);
        return true;
    }
    emit metadataProgress(m_metaTotal - m_metaOutstanding.size(), m_metaTotal);
    return false;
}

void MediaModel::noteTakenChanged(const QString& path)
{
    if (m_sortColumn != Col_Taken)
        return;
    if (!m_resortChanged.contains(path)) {
        m_resortChanged.insert(path);
        ++m_resortChangedCount;
    }
}

// Is any row whose sort key changed out of order with a neighbour? The
// list was sorted before the keys changed, so every other adjacent pair is
// still in order — the check is exact, and a folder whose capture times
// match the mtime stand-ins never re-sorts at all.
bool MediaModel::resortNeeded() const
{
    if (m_sortColumn != Col_Taken || m_resortChanged.isEmpty() || m_items.size() < 2)
        return false;
    for (const QString& fp : m_resortChanged) {
        const int row = m_rowByPath.value(fp, -1);
        if (row < 0)
            continue;
        if (row > 0 && lessThan(m_items.at(row), m_items.at(row - 1), m_sortColumn, m_sortOrder))
            return true;
        if (row + 1 < m_items.size()
            && lessThan(m_items.at(row + 1), m_items.at(row), m_sortColumn, m_sortOrder))
            return true;
    }
    return false;
}

void MediaModel::maybeResort()
{
    if (m_sortColumn != Col_Taken || m_resortChanged.isEmpty())
        return;
    // Everything arrived (small directory, warm cache): sort at once.
    // Otherwise one re-sort per kResortCoalesceMs at most.
    if (m_metaOutstanding.isEmpty()) {
        m_resortTimer->stop();
        if (resortNeeded())
            resortNow();
        else
            m_resortChanged.clear();
        return;
    }
    if (!m_resortTimer->isActive())
        m_resortTimer->start();
}

// Re-sorts the displayed rows IN PLACE as a layout change (persistent
// indexes remapped by path), not as a model reset: a reset dropped the
// views' hover, pending click, zoom gesture, reflow and scroll animations
// — ten times a second while a folder's capture times arrived. The views
// anchor their viewport on an unchanged visible item (reorderedPaths()).
void MediaModel::resortNow()
{
    const qint64 t0 = slideTraceMs();
    const int changed = m_resortChangedCount;
    m_resortChangedCount = 0;

    emit layoutAboutToBeChanged({}, QAbstractItemModel::VerticalSortHint);

    const QModelIndexList oldPersistent = persistentIndexList();
    QStringList oldPaths;
    oldPaths.reserve(oldPersistent.size());
    for (const QModelIndex& idx : oldPersistent)
        oldPaths.append(idx.row() >= 0 && idx.row() < m_items.size()
                        ? m_items.at(idx.row()).filePath : QString());

    sortItemsInPlace();
    rebuildRowIndex();

    QModelIndexList newPersistent;
    newPersistent.reserve(oldPersistent.size());
    for (int i = 0; i < oldPersistent.size(); ++i) {
        const int row = m_rowByPath.value(oldPaths.at(i), -1);
        newPersistent.append(row >= 0 ? index(row, oldPersistent.at(i).column()) : QModelIndex());
    }
    changePersistentIndexList(oldPersistent, newPersistent);

    // The views re-report their (anchored) range right after layoutChanged;
    // the range numbers may match the active priority range while the rows
    // behind them do not — setVisibleRows must look once.
    m_rowsReordered = true;
    emit layoutChanged({}, QAbstractItemModel::VerticalSortHint);
    m_rowsReordered = false;
    m_resortChanged.clear();

    TRACE_SLIDE("metadata re-sort n=%d dur=%lldms", changed,
                (long long)(slideTraceMs() - t0));
}

void MediaModel::rebuildRowIndex()
{
    m_rowByPath.clear();
    for (int i = 0; i < m_items.size(); ++i)
        m_rowByPath.insert(m_items.at(i).filePath, i);
}

namespace {
struct AsyncDecoded {
    QString path;
    QImage  image;
    QSize   scaledSize;
    int     sizeKey = 0;
    bool    sharp = false;
};

// Worker-side twin of decodeFromCache for items with KNOWN oriented
// dimensions (every extraction path stores them; without them the display
// size depends on UI-side fallback state — those rare items stay on the
// synchronous path to preserve the pixel-shift invariant). Touches only
// the thread-safe ThumbnailCache.
bool decodeThumbOffThread(const QString& path, int targetKey, qreal dpr, AsyncDecoded& out)
{
    auto& cache = ThumbnailCache::instance();
    const QSize oriented = cache.orientedSize(path);
    if (!oriented.isValid() || oriented.isEmpty())
        return false;

    const QSize targetBox(targetKey, targetKey);
    const QSize scaledSize = oriented.scaled(targetBox, Qt::KeepAspectRatio);

    // Same source selection as decodeFromCache (one helper, by size key).
    bool sharp = false;
    QByteArray jpeg = cache.getDisplaySource(path, qRound(targetKey * dpr), &sharp);
    if (jpeg.isEmpty())
        return false;

    QBuffer buffer(&jpeg);
    buffer.open(QIODevice::ReadOnly);
    QImageReader reader(&buffer, "jpeg");
    reader.setScaledSize(scaledSize * dpr);
    QImage img = reader.read();
    if (img.isNull())
        return false;
    img.setDevicePixelRatio(dpr);

    out = AsyncDecoded{path, std::move(img), scaledSize, targetKey, sharp};
    return true;
}
} // namespace

// See the m_decodePool member comment: decoding must not run on the UI
// thread. Requests are deduped by (path, sizeKey), sliced across the pool,
// and delivered back as queued batches that fill m_decodedCache and emit
// dataChanged. Until delivery the delegate scales the previous pixmap (or
// paints the placeholder for never-decoded items).
//
// Scheduling: the visible range must never wait behind stale work. Every
// call starts its slices with a HIGHER pool priority than all earlier ones
// (newest viewport first), and each worker re-checks the row of every item
// against the keep window the UI thread publishes in setVisibleRows —
// items that scrolled out of it are reported back as skipped (their pending
// key is released so data() can re-request them if they return) instead
// of being decoded for evictDecodedCache() to throw away. Rows are
// captured at request time; a re-sort only costs one harmless skip since
// the skip releases the pending key.
void MediaModel::requestDecode(const QStringList& paths)
{
    const int targetKey = m_thumbSize.width();
    const QString keySuffix = QLatin1Char('|') + QString::number(targetKey);

    struct Job { QString path; int row; };
    QList<Job> batch;
    batch.reserve(paths.size());
    for (const QString& fp : paths) {
        // Held for the visible wave's batch (handleThumbnailReady): the
        // item is in the RAM cache and in m_loadedPaths already, so every
        // lazy path — data() on the next paint, the setVisibleRows
        // pre-decode loop, a background notification of the same path —
        // would decode and reveal it NOW, one cell per frame at disk pace,
        // and the batch would then find nothing left to paint (traced: 60
        // `decode done n=1` per page, `white=` dropping by one per frame).
        // The decode is requested when deliverWaveBatch flushes the batch;
        // until then the cell stays as it is (white, or its preview).
        if (m_waveHeld.contains(fp))
            continue;
        const QString pendingKey = fp + keySuffix;
        if (m_decodePending.contains(pendingKey))
            continue;
        m_decodePending.insert(pendingKey);
        batch.append(Job{fp, m_rowByPath.value(fp, -1)});
    }
    if (batch.isEmpty())
        return;

    const qreal dpr = qGuiApp->devicePixelRatio();
    const int priority = ++m_decodeSeq;
    m_decodeQueued.fetch_add(int(batch.size()), std::memory_order_relaxed);

    const int slices = qBound(1, int(batch.size() / 16) + 1,
                              m_decodePool.maxThreadCount());
    const int per = (int(batch.size()) + slices - 1) / slices;
    for (int off = 0; off < batch.size(); off += per) {
        const QList<Job> slice = batch.mid(off, per);
        auto* task = QRunnable::create([this, slice, targetKey, dpr]() {
            QElapsedTimer timer;
            timer.start();
            const SlideTraceRusage ru0 = SlideTraceRusage::now();
            m_decodeInflight.fetch_add(1, std::memory_order_relaxed);
            {
                qint64 expected = 0;
                m_decodeOldestStart.compare_exchange_strong(expected, slideTraceMs());
            }
            QList<AsyncDecoded> results;
            QStringList syncFallback;
            QStringList skipped;
            results.reserve(slice.size());
            for (const Job& job : slice) {
                const int keepFirst = m_decodeKeepFirst.load(std::memory_order_relaxed);
                const int keepLast  = m_decodeKeepLast.load(std::memory_order_relaxed);
                if (job.row < keepFirst || job.row > keepLast) {
                    skipped.append(job.path);
                    continue;
                }
                AsyncDecoded r;
                if (decodeThumbOffThread(job.path, targetKey, dpr, r))
                    results.append(std::move(r));
                else
                    syncFallback.append(job.path);
            }
            m_decodeQueued.fetch_sub(int(slice.size()), std::memory_order_relaxed);
            if (m_decodeInflight.fetch_sub(1, std::memory_order_relaxed) == 1)
                m_decodeOldestStart.store(0);
            const qint64 decodeMs = timer.elapsed();
            const SlideTraceRusage ru = SlideTraceRusage::now().since(ru0);

            QMetaObject::invokeMethod(this,
                [this, results, syncFallback, skipped, targetKey, decodeMs, ru]() {
                    const QString suffix = QLatin1Char('|') + QString::number(targetKey);
                    const bool current = (targetKey == m_thumbSize.width());
                    QList<int> rows;

                    for (const QString& fp : skipped)
                        m_decodePending.remove(fp + suffix);

                    TRACE_SLIDE("decode done n=%d sync=%d skip=%d left=%d dur=%lldms "
                                "cpu=%lldms majflt=%ld minflt=%ld nivcsw=%ld "
                                "(visible %d..%d key=%d%s)",
                                int(results.size()), int(syncFallback.size()),
                                int(skipped.size()),
                                m_decodeQueued.load(std::memory_order_relaxed),
                                (long long)decodeMs, ru.cpuMs, ru.majflt, ru.minflt,
                                ru.nivcsw,
                                m_visibleFirst, m_visibleLast,
                                targetKey, current ? "" : " STALE");

                    for (const AsyncDecoded& r : results) {
                        m_decodePending.remove(r.path + suffix);
                        if (!current)
                            continue;   // size changed — re-requested by the new pass
                        const int row = m_rowByPath.value(r.path, -1);
                        if (row < 0)
                            continue;
                        m_displaySizes[r.path] = r.scaledSize;
                        m_decodedCache[r.path] =
                            DecodedThumb{QPixmap::fromImage(r.image), r.sizeKey, r.sharp};
                        rows.append(row);
                    }
                    for (const QString& fp : syncFallback) {
                        m_decodePending.remove(fp + suffix);
                        if (!current)
                            continue;
                        const int row = m_rowByPath.value(fp, -1);
                        if (row < 0)
                            continue;
                        decodeFromCache(fp, row);
                        rows.append(row);
                    }
                    if (rows.isEmpty())
                        return;

                    evictDecodedCache();

                    std::sort(rows.begin(), rows.end());
                    int runStart = rows.first();
                    int runEnd = runStart;
                    for (int i = 1; i < rows.size(); ++i) {
                        const int row = rows.at(i);
                        if (row == runEnd + 1) { runEnd = row; continue; }
                        emit dataChanged(index(runStart, Col_Thumbnail),
                                         index(runEnd, Col_Thumbnail),
                                         {Qt::DecorationRole, Qt::UserRole + 4, Qt::UserRole + 5});
                        runStart = runEnd = row;
                    }
                    emit dataChanged(index(runStart, Col_Thumbnail),
                                     index(runEnd, Col_Thumbnail),
                                     {Qt::DecorationRole, Qt::UserRole + 4, Qt::UserRole + 5});
                }, Qt::QueuedConnection);
        });
        m_decodePool.start(task, priority);
    }
}

// Trace-only: see m_decodeWatchdog. Reads /proc/self/task/<tid>/{comm,wchan,
// stat} — no ptrace, no root — and prints a histogram of (thread name,
// state, wait point) so a stalled decode slice can be attributed.
void MediaModel::checkDecodeStall()
{
    static const int stallMs = [] {
        bool ok = false;
        const int v = qEnvironmentVariableIntValue("BLITZVIEW_STALL_MS", &ok);
        return ok ? v : 400;
    }();
    const qint64 now = slideTraceMs();
    const qint64 oldest = m_decodeOldestStart.load();
    // A negative threshold dumps once unconditionally (self-test of the
    // dump itself — a healthy decode slice is too short to be caught).
    const bool forced = stallMs < 0 && m_lastStallDump == 0;
    if (!forced) {
        if (oldest == 0)
            return;
        if (now - oldest < stallMs || now - m_lastStallDump < 1000)
            return;
    }
    const qint64 age = oldest ? now - oldest : 0;
    m_lastStallDump = now;

    QMap<QString, int> histogram;
#ifdef Q_OS_LINUX
    const QDir tasks(QStringLiteral("/proc/self/task"));
    const QStringList tids = tasks.entryList(QDir::Dirs | QDir::NoDotAndDotDot);
    for (const QString& tid : tids) {
        auto readOne = [&](const char* name) {
            QFile f(tasks.filePath(tid) + QLatin1Char('/') + QLatin1String(name));
            if (!f.open(QIODevice::ReadOnly))
                return QString();
            return QString::fromLatin1(f.readAll()).trimmed();
        };
        const QString comm = readOne("comm");
        const QString wchan = readOne("wchan");
        const QString stat = readOne("stat");
        // state is the field after the parenthesised comm
        const int paren = stat.lastIndexOf(QLatin1Char(')'));
        const QString state = paren >= 0 ? stat.mid(paren + 2, 1) : QStringLiteral("?");
        ++histogram[comm + QLatin1Char('/') + state + QLatin1Char('/') + wchan];
    }
#endif
    QString text;
    for (auto it = histogram.cbegin(); it != histogram.cend(); ++it)
        text += QStringLiteral(" %1x[%2]").arg(it.value()).arg(it.key());
    TRACE_SLIDE("decode STALL age=%lldms inflight=%d queued=%d:%s",
                (long long)age, m_decodeInflight.load(),
                m_decodeQueued.load(), qUtf8Printable(text));
}

void MediaModel::decodeFromCache(const QString& filePath, int /*row*/) const
{
    auto& cache = ThumbnailCache::instance();

    const int targetKey = m_thumbSize.width();
    const QSize targetBox(targetKey, targetKey);
    const qreal dpr = qGuiApp->devicePixelRatio();

    // Pixel-shift prevention:
    // 1. Compute display size from the ORIENTED ACTUAL IMAGE DIMENSIONS stored
    //    in ThumbnailCache.  Both EXIF and full-decode workers store the same
    //    oriented dimensions, so this is always consistent.
    // 2. Fall back to m_displaySizes (persistent across decoded-cache eviction).
    // 3. Last resort: compute from the raw JPEG dimensions (header read only).
    QSize scaledSize;

    const QSize oriented = cache.orientedSize(filePath);
    if (oriented.isValid() && !oriented.isEmpty()) {
        scaledSize = oriented.scaled(targetBox, Qt::KeepAspectRatio);
    } else {
        auto dsIt = m_displaySizes.constFind(filePath);
        if (dsIt != m_displaySizes.constEnd() && dsIt->isValid()) {
            scaledSize = *dsIt;
        } else {
            QByteArray best = cache.getBest(filePath);
            if (best.isEmpty()) return;
            QBuffer probe(&best);
            probe.open(QIODevice::ReadOnly);
            QImageReader probeReader(&probe, "jpeg");
            const QSize raw = probeReader.size();
            if (!raw.isValid() || raw.isEmpty()) return;
            scaledSize = raw.scaled(targetBox, Qt::KeepAspectRatio);
        }
    }
    m_displaySizes[filePath] = scaledSize;

    // Pick the SMALLEST cached source that still covers the display size:
    // at small cell sizes, decoding the 45 px pixmap from the small tier is
    // an order of magnitude cheaper than from a 1300 px large thumb — and
    // quality is identical once the source covers the target. Coverage is
    // decided by the cache SIZE KEYS (device pixels, see
    // invalidateThumbnails), the same predicate as coversSize.
    bool sharp = false;
    QByteArray jpeg = cache.getDisplaySource(filePath, qRound(targetKey * dpr), &sharp);
    if (jpeg.isEmpty()) return;

    // Decode directly at display size: the JPEG handler uses libjpeg DCT
    // scaling, which is far cheaper than full decode + SmoothTransformation.
    // Decoding happens at DEVICE resolution and the pixmap carries the
    // screen scale — logical geometry stays scaledSize, HiDPI screens get
    // real pixels instead of an upscale at paint time.
    QBuffer buffer(&jpeg);
    buffer.open(QIODevice::ReadOnly);
    QImageReader reader(&buffer, "jpeg");
    reader.setScaledSize(scaledSize * dpr);
    QImage img = reader.read();
    if (img.isNull()) return;
    img.setDevicePixelRatio(dpr);

    m_decodedCache[filePath] = DecodedThumb{QPixmap::fromImage(std::move(img)), targetKey, sharp};
}

void MediaModel::evictDecodedCache()
{
    if (m_decodedCache.size() <= kMaxDecodedEntries)
        return;

    const int keepFirst = qMax(0, m_visibleFirst - kDecodedMargin);
    const int keepLast = qMin(m_items.size() - 1, m_visibleLast + kDecodedMargin);

    QSet<QString> keepPaths;
    keepPaths.reserve(keepLast - keepFirst + 1);
    for (int i = keepFirst; i <= keepLast; ++i)
        keepPaths.insert(m_items.at(i).filePath);

    auto it = m_decodedCache.begin();
    while (it != m_decodedCache.end()) {
        if (!keepPaths.contains(it.key()))
            it = m_decodedCache.erase(it);
        else
            ++it;
    }
}

// Keeps the in-memory ThumbnailCache within its entry limit during a session
// (evict() alone only runs on directory switches). After LRU eviction,
// m_loadedPaths must be reconciled: evicted items are no longer decodable from
// the cache and have to count as unloaded again so the visible-priority path
// re-requests them when they scroll into view.
void MediaModel::boundThumbnailCache()
{
    auto& cache = ThumbnailCache::instance();
    if (cache.entryCount() <= cache.maxEntries())
        return;

    cache.evict();

    for (auto it = m_loadedPaths.begin(); it != m_loadedPaths.end(); ) {
        if (!cache.has(*it)) {
            it = m_loadedPaths.erase(it);
            ++m_unloadedCount;
        } else {
            ++it;
        }
    }
}

void MediaModel::onFsPathChanged(const QString& /*path*/)
{
    if (!m_syncEnabled)
        return;
    // Coalesce bursts (e.g. copying many files in one go) into one rescan.
    m_syncDebounce->start();
}

void MediaModel::setSyncModeEnabled(bool enabled)
{
    if (m_syncEnabled == enabled)
        return;
    m_syncEnabled = enabled;

    if (!enabled) {
        m_syncDebounce->stop();
        m_watchAddTimer->stop();
        m_pendingWatchAdds.clear();
        if (!m_watchedDirs.isEmpty()) {
            m_fsWatcher->removePaths(QStringList(m_watchedDirs.cbegin(), m_watchedDirs.cend()));
            m_watchedDirs.clear();
        }
        if (!m_watchedVisibleFiles.isEmpty()) {
            m_fsWatcher->removePaths(QStringList(m_watchedVisibleFiles.cbegin(), m_watchedVisibleFiles.cend()));
            m_watchedVisibleFiles.clear();
        }
        return;
    }

    // Re-enabled: catch up on anything that changed while sync was off.
    if (!m_lastRecursiveRoots.isEmpty() || !m_lastIndividualRoots.isEmpty()) {
        TRACE_SLIDE("sync reload (re-enabled)");
        loadDirectories(m_lastRecursiveRoots, m_lastIndividualRoots);
    }
}

// Re-derives the watched-directory set from the directories the most recent
// scan actually walked (see MediaScanResult::visitedDirs) — self-healing on
// every rescan, including newly appeared subdirectories.
void MediaModel::rebuildDirectoryWatches(const QSet<QString>& visitedDirs)
{
    m_pendingWatchAdds.clear();

    if (!m_syncEnabled || visitedDirs.isEmpty()) {
        if (!m_watchedDirs.isEmpty()) {
            m_fsWatcher->removePaths(QStringList(m_watchedDirs.cbegin(), m_watchedDirs.cend()));
            m_watchedDirs.clear();
        }
        m_watchAddTimer->stop();
        return;
    }

    // DIFF, never rebuild: QFileSystemWatcher::addPaths/removePaths are
    // QUADRATIC in the number of already watched paths (measured: 1.8 s each
    // for 18 000 directories). A rescan of the same roots — which is what
    // every sync reload is — sees an identical directory set, so the diff is
    // empty and costs nothing. Without it, each reload paid remove + add.
    QStringList toRemove;
    for (const QString& dir : std::as_const(m_watchedDirs))
        if (!visitedDirs.contains(dir))
            toRemove.append(dir);
    if (!toRemove.isEmpty()) {
        m_fsWatcher->removePaths(toRemove);
        for (const QString& dir : std::as_const(toRemove))
            m_watchedDirs.remove(dir);
    }

    for (const QString& dir : visitedDirs)
        if (!m_watchedDirs.contains(dir))
            m_pendingWatchAdds.append(dir);

    if (m_pendingWatchAdds.isEmpty()) {
        m_watchAddTimer->stop();
        return;
    }

    // Register in time-boxed chunks off the event loop: the first load of a
    // deeply nested library adds tens of thousands of directories, and doing
    // that in one call froze the GUI for seconds right after the grid
    // appeared (trace: "scan watches n=18181 dur=4318ms").
    m_watchAddTimer->start();
}

// One time-boxed slice of the pending watch registrations (see
// rebuildDirectoryWatches). Sync mode is simply not yet complete for the
// directories still queued — they are added within the next few 100 ms.
void MediaModel::addPendingWatches()
{
    if (m_pendingWatchAdds.isEmpty() || !m_syncEnabled) {
        m_pendingWatchAdds.clear();
        m_watchAddTimer->stop();
        return;
    }

    constexpr qint64 budgetMs = 15;
    constexpr int chunk = 128;
    QElapsedTimer budget;
    budget.start();
    int added = 0;

    while (!m_pendingWatchAdds.isEmpty() && budget.elapsed() < budgetMs) {
        const int n = qMin(chunk, int(m_pendingWatchAdds.size()));
        const QStringList slice = m_pendingWatchAdds.mid(0, n);
        m_pendingWatchAdds.remove(0, n);
        const QStringList failed = m_fsWatcher->addPaths(slice);
        const QSet<QString> failedSet(failed.cbegin(), failed.cend());
        for (const QString& dir : slice)
            if (!failedSet.contains(dir))
                m_watchedDirs.insert(dir);
        if (!failed.isEmpty())
            qWarning("MediaModel: sync mode could not watch %d directories "
                     "(OS watch-descriptor limit?)", int(failed.size()));
        added += n;
    }

    if (m_pendingWatchAdds.isEmpty()) {
        m_watchAddTimer->stop();
        TRACE_SLIDE("scan watches complete n=%d", int(m_watchedDirs.size()));
    }
}

// Bounds content-change (fileChanged) watching to the current viewport —
// scales with screen size, not library size. Directory-level watching (see
// rebuildDirectoryWatches) already covers add/remove/rename everywhere.
void MediaModel::updateVisibleFileWatches()
{
    if (!m_syncEnabled)
        return;

    QSet<QString> newVisible;
    if (m_visibleFirst <= m_visibleLast) {
        const int first = qMax(0, m_visibleFirst);
        const int last = qMin(m_visibleLast, m_items.size() - 1);
        for (int i = first; i <= last; ++i)
            newVisible.insert(m_items.at(i).filePath);
    }
    if (newVisible == m_watchedVisibleFiles)
        return;

    const QSet<QString> toRemove = m_watchedVisibleFiles - newVisible;
    const QSet<QString> toAdd = newVisible - m_watchedVisibleFiles;
    if (!toRemove.isEmpty())
        m_fsWatcher->removePaths(QStringList(toRemove.cbegin(), toRemove.cend()));
    if (!toAdd.isEmpty())
        m_fsWatcher->addPaths(QStringList(toAdd.cbegin(), toAdd.cend())); // best-effort
    m_watchedVisibleFiles = newVisible;
}

// Verifies items entering the visible range against their on-disk mtime/size
// (MediaItem's values are only as fresh as the last scan). Catches content
// changes that happened OFF-SCREEN — no directoryChanged fires for a plain
// same-name overwrite, and watching every file individually doesn't scale —
// so this lazy check-on-reveal is the only mechanism for that case, and it
// runs regardless of the sync-mode toggle (a correctness guarantee, not an
// auto-rescan feature).
void MediaModel::checkVisibleFreshness(int first, int last)
{
    if (m_items.isEmpty())
        return;
    first = qMax(0, first);
    last = qMin(last, m_items.size() - 1);

    for (int i = first; i <= last; ++i) {
        MediaItem& item = m_items[i];
        if (m_freshnessChecked.contains(item.filePath))
            continue;
        m_freshnessChecked.insert(item.filePath);

        QFileInfo fi(item.filePath);
        if (!fi.exists())
            continue; // handled by the directory watcher / next rescan
        fi.refresh();
        if (fi.size() == item.fileSize && fi.lastModified() == item.modifiedDate)
            continue;

        TRACE_SLIDE("freshness stale %s", qPrintable(item.filePath));
        item.fileSize = fi.size();
        item.modifiedDate = fi.lastModified();
        for (MediaItem& m : m_masterItems) {
            if (m.filePath == item.filePath) {
                m.fileSize = fi.size();
                m.modifiedDate = fi.lastModified();
                break;
            }
        }
        invalidateContentCache(item.filePath);
    }
}

// Drops every cache tier for a path whose CONTENT changed under an unchanged
// name (unlike renameItem, the old thumb/metadata is no longer valid) and
// immediately re-requests a fresh thumbnail.
void MediaModel::invalidateContentCache(const QString& filePath)
{
    ThumbnailCache::instance().remove(filePath);
    m_decodedCache.remove(filePath);
    m_displaySizes.remove(filePath);
    MetadataCache::instance().remove({filePath});
    m_decodePending.remove(filePath + QLatin1Char('|') + QString::number(m_thumbSize.width()));
    m_failedPaths.remove(filePath);

    if (m_loadedPaths.remove(filePath))
        ++m_unloadedCount;

    requestDecode({filePath});
    if (!m_backgroundPrefetch->isActive())
        m_backgroundPrefetch->start();

    const int row = m_rowByPath.value(filePath, -1);
    if (row >= 0)
        emit dataChanged(index(row, Col_Thumbnail), index(row, Col_Thumbnail),
                          {Qt::DecorationRole, Qt::UserRole + 4, Qt::UserRole + 5});
}

bool MediaModel::renameItem(int row, const QString& newFileName)
{
    if (row < 0 || row >= m_items.size() || newFileName.isEmpty()
        || newFileName.contains(QLatin1Char('/')))
        return false;

    MediaItem& item = m_items[row];
    const QString oldPath = item.filePath;
    const QString newPath = QFileInfo(oldPath).absolutePath()
                          + QLatin1Char('/') + newFileName;
    if (newPath == oldPath)
        return true;
    if (QFileInfo::exists(newPath))
        return false;

    // Disk-cache entries are keyed by (path, mtime, size) — capture them
    // BEFORE the rename (entryBase needs the old file to stat)
    auto& disk = ThumbnailDiskCache::instance();
    const ThumbnailDiskCache::Entry thumbs = disk.read(oldPath);
    const auto meta = MetadataCache::instance().get(oldPath);

    if (!QFile::rename(oldPath, newPath))
        return false;

    // Re-home the caches under the new path (content unchanged: no
    // re-extraction, no flicker). The old disk entries become orphans and
    // age out via the LRU trim.
    if (!thumbs.smallThumb.isEmpty())
        disk.writeSmall(newPath, thumbs.smallThumb, thumbs.oriented, thumbs.smallSizeKey);
    if (!thumbs.largeThumb.isEmpty())
        disk.writeLarge(newPath, thumbs.largeThumb, thumbs.largeSizeKey, thumbs.oriented);
    if (meta)
        MetadataCache::instance().put(newPath, *meta);
    MetadataCache::instance().remove({oldPath});
    ThumbnailCache::instance().renameEntry(oldPath, newPath);

    if (m_decodedCache.contains(oldPath))
        m_decodedCache.insert(newPath, m_decodedCache.take(oldPath));
    if (m_displaySizes.contains(oldPath))
        m_displaySizes.insert(newPath, m_displaySizes.take(oldPath));
    if (m_loadedPaths.remove(oldPath))
        m_loadedPaths.insert(newPath);
    if (m_failedPaths.remove(oldPath))
        m_failedPaths.insert(newPath);

    m_rowByPath.remove(oldPath);
    m_rowByPath.insert(newPath, row);
    item.filePath = newPath;
    item.fileName = newFileName;

    // Keep the master list in sync — clearing a filter rebuilds from it
    for (MediaItem& m : m_masterItems) {
        if (m.filePath == oldPath) {
            m.filePath = newPath;
            m.fileName = newFileName;
            break;
        }
    }
    // An active path filter must follow the rename, or the renamed file
    // would silently drop out of the filtered view
    if (m_filterPaths.remove(oldPath))
        m_filterPaths.insert(newPath);

    emit dataChanged(index(row, 0), index(row, Col_COUNT - 1));
    return true;
}

void MediaModel::invalidateThumbnails(const QSize& newSize)
{
    // The target size is LOGICAL (device-independent): size keys and cell
    // geometry stay in logical pixels. Only the extraction below runs at
    // device resolution (× screen scale) so HiDPI screens get real pixels.
    // No hard upper bound on the preview size (the grid's zoom has none —
    // one column in a wide window is a huge preview); 4096 is a sanity
    // clamp against pathological viewport values only.
    const int targetEdge = qBound(32, qMax(newSize.width(), newSize.height()), 4096);
    const QSize target(targetEdge, targetEdge);
    if (target == m_thumbSize)
        return;
    TRACE_SLIDE("invalidateThumbnails %d -> %d (visible %d..%d)",
                m_thumbSize.width(), target.width(), m_visibleFirst,
                m_visibleLast);

    // ±px refits within the same quantized extraction bucket (scrollbar
    // gutter appearing, panel width) change the DISPLAY size but produce
    // IDENTICAL extraction work — cancelling and re-requesting there only
    // disrupted the in-flight queue (visible cells then finished a wave
    // later). Only a bucket change invalidates the loader state.
    const bool sameExtraction =
        ThumbnailLoader::quantizedSizeKey(m_thumbSize.width())
        == ThumbnailLoader::quantizedSizeKey(target.width());

    m_thumbSize = target;
    if (!sameExtraction) {
        m_visiblePriorityActive = false;
        m_visiblePriorityFirst = -1;
        m_visiblePriorityLast = -1;
        m_visiblePrioritySizeKey = 0;
        m_loader->cancelPending();
    }
    m_loader->setThumbnailSize(target * qGuiApp->devicePixelRatio());

    // KEEP m_decodedCache: the stale-size pixmaps are the paint fallback
    // (the delegate scales entries whose sizeKey mismatches) while the
    // async re-decode replaces them. Display sizes are size-dependent and
    // recomputed per delivery; pending decodes are for the old size.
    m_displaySizes.clear();
    m_decodePending.clear();

    if (!m_items.isEmpty()) {
        emit dataChanged(index(0, Col_Thumbnail),
                         index(m_items.size() - 1, Col_Thumbnail),
                         {Qt::DecorationRole, Qt::UserRole + 4, Qt::UserRole + 5});

        if (m_visibleFirst <= m_visibleLast) {
            setVisibleRows(m_visibleFirst, m_visibleLast);
        }

        if (!m_backgroundPrefetch->isActive()) {
            m_backgroundPrefetch->start();
        }
    }
}

void MediaModel::setVisibleRows(int first, int last)
{
    if (m_items.isEmpty()) {
        m_visibleFirst = 0;
        m_visibleLast = -1;
        m_visiblePriorityActive = false;
        m_visiblePriorityFirst = -1;
        m_visiblePriorityLast = -1;
        m_visiblePrioritySizeKey = 0;
        return;
    }

    first = qMax(0, first);
    last = qMin(last, m_items.size() - 1);
    if (first > last)
        return;

    if (first < m_visibleFirst)
        m_scrollDirection = -1;
    else if (first > m_visibleFirst)
        m_scrollDirection = +1;
    else
        m_scrollDirection = 0;

    // Scroll in progress = this range change lands less than kScrollSettleMs
    // after the previous one (a scrollbar drag reports a new range every
    // ~4 ms). Only range changes are stamped. A same-range re-evaluation
    // (the 40 ms ready flush, a size jitter right after the load) joins the
    // deferral only while one is pending — the flush used to issue the wave
    // for a mid-drag viewport that the per-event deferral had just
    // withheld — and stays immediate otherwise, so the first wave of a
    // fresh directory and its key-jitter re-issue are untouched.
    const bool rangeChanged = (first != m_visibleFirst || last != m_visibleLast);
    const bool scrolling = (rangeChanged || m_scrollSettlePending)
                           && m_visibleRangeChanged.isValid()
                           && m_visibleRangeChanged.elapsed() < kScrollSettleMs;
    if (rangeChanged)
        m_visibleRangeChanged.start();

    m_visibleFirst = first;
    m_visibleLast  = last;

    // Publish the decode keep window for the pool workers (see requestDecode)
    // BEFORE queuing anything for the new range.
    m_decodeKeepFirst.store(qMax(0, first - kDecodedMargin), std::memory_order_relaxed);
    m_decodeKeepLast.store(qMin(int(m_items.size()) - 1, last + kDecodedMargin),
                           std::memory_order_relaxed);

    // Queue visible items lacking a current-size pixmap for the ASYNC
    // decode (stale-size entries keep painting scaled until the fresh one
    // lands — the decode itself must never run on the UI thread here)
    const int targetKey = m_thumbSize.width();
    bool hasMissingVisible = false;
    QStringList decodeBatch;
    for (int i = first; i <= last; ++i) {
        const QString& fp = m_items.at(i).filePath;
        if (m_loadedPaths.contains(fp)) {
            auto it = m_decodedCache.constFind(fp);
            if (it == m_decodedCache.constEnd() || it->sizeKey != targetKey)
                decodeBatch.append(fp);
        } else if (!m_failedPaths.contains(fp)) {
            hasMissingVisible = true;
        }
    }
    requestDecode(decodeBatch);

    // The pre-decode loop is the only decoded-cache producer that can run
    // without a subsequent thumbnailReady (fully loaded directory), so the
    // cache bound must be enforced here as well.
    evictDecodedCache();

    // Also check if visible items need a larger thumbnail
    if (!hasMissingVisible) {
        auto& cache = ThumbnailCache::instance();
        for (int i = first; i <= last; ++i) {
            const QString& fp = m_items.at(i).filePath;
            if (m_failedPaths.contains(fp))
                continue;
            if (!cache.coversSize(fp, targetKey)) {
                hasMissingVisible = true;
                break;
            }
        }
    }

    if (hasMissingVisible) {
        const int sizeKey = m_thumbSize.width();
        if (scrolling) {
            // Pages the user is scrolling PAST: no new disk reads for them.
            // Traced on a USB disk: a scrollbar drag produced a `visible
            // reload` per 4 ms scroll event, each cancelling the last and
            // queueing a fresh wave, so the two read slots spent the whole
            // drag on headers of rows that were already gone. The cells
            // that have cached thumbnails were decoded above and paint as
            // before; the wave for the FINAL range is issued once the
            // viewport has been still for kScrollSettleMs (onScrollDebounced,
            // `visible settle`). A wave still active for a range we left is
            // stopped now rather than at the settle (same rule as below).
            if (m_visiblePriorityActive) {
                m_loader->cancelPending();
                m_visiblePriorityActive = false;
                m_visiblePriorityFirst = -1;
                m_visiblePriorityLast = -1;
                m_visiblePrioritySizeKey = 0;
            }
            m_scrollSettlePending = true;
            // Every scroll event restarts the settle clock; a same-range
            // re-evaluation only makes sure it is running.
            if (rangeChanged || !m_scrollDebounce->isActive())
                m_scrollDebounce->start();
            return;
        }
        // Rows reordered under an anchored viewport (metadata re-sort): the
        // range numbers are the same, the rows behind them mostly too. Top
        // up the visible wave for the few items that moved in — no
        // cancelPending: the keys already queued or in progress are
        // dropped by the loader's dedupe, so a wave that is right stays
        // untouched (the old `visible reload` per re-sort restarted it).
        if (m_rowsReordered) {
            m_rowsReordered = false;   // one top-up per re-sort (the anchoring
                                       // scroll and the final range report both land here)
            TRACE_SLIDE("visible refresh %d..%d (re-sort) key=%d", first, last, sizeKey);
            m_lastWaveKind = "reload";
            m_visiblePriorityActive = true;
            m_visiblePriorityFirst = first;
            m_visiblePriorityLast = last;
            m_visiblePrioritySizeKey = sizeKey;
            requestVisibleThumbnails(first, last, true);
            return;
        }
        // Same range AND same quantized extraction bucket = the queued work
        // is already exactly right — re-issuing would only clear and
        // re-order the in-flight queue (display-size deltas are handled by
        // the async re-decode above).
        const bool samePriorityRange = m_visiblePriorityActive &&
                                       m_visiblePriorityFirst == first &&
                                       m_visiblePriorityLast == last &&
                                       ThumbnailLoader::quantizedSizeKey(m_visiblePrioritySizeKey)
                                           == ThumbnailLoader::quantizedSizeKey(sizeKey);
        if (!samePriorityRange) {
            TRACE_SLIDE("visible reload %d..%d key=%d", first, last, sizeKey);
            m_lastWaveKind = "reload";
            m_visiblePriorityActive = true;
            m_visiblePriorityFirst = first;
            m_visiblePriorityLast = last;
            m_visiblePrioritySizeKey = sizeKey;
            // cancelPending, not clearQueue: the epoch bump also stops the
            // chunks ALREADY RUNNING after their current item. A scrollbar
            // drag otherwise leaves every worker busy for seconds with
            // full extractions of rows that are long gone, and the new
            // visible wave waits for a free thread. Items of the old range
            // still visible are simply part of the new wave.
            m_loader->cancelPending();
            requestVisibleThumbnails(first, last, true);
        }
        return;
    }

    if (m_visiblePriorityActive) {
        // Nothing visible is missing, but a priority wave for a range the
        // viewport has left is still queued/running — all of it off-screen
        // now. Stop it; the debounced prefetch below re-issues whatever the
        // new neighbourhood actually needs.
        m_loader->cancelPending();
    }
    m_visiblePriorityActive = false;
    m_visiblePriorityFirst = -1;
    m_visiblePriorityLast = -1;
    m_visiblePrioritySizeKey = 0;

    m_scrollDebounce->start();
}

void MediaModel::onScrollDebounced()
{
    // Set when setVisibleRows deferred the visible wave of a scroll in
    // progress; this tick issues it for the final range.
    const bool settle = m_scrollSettlePending;
    m_scrollSettlePending = false;

    if (m_items.isEmpty() || m_visibleFirst > m_visibleLast)
        return;

    const int first = qMax(0, m_visibleFirst);
    const int last = qMin(m_visibleLast, m_items.size() - 1);
    if (first > last)
        return;

    updateVisibleFileWatches();
    checkVisibleFreshness(first, last);

    const int targetKey = m_thumbSize.width();
    auto& cache = ThumbnailCache::instance();
    bool hasMissingVisible = false;
    for (int i = first; i <= last; ++i) {
        const QString& fp = m_items.at(i).filePath;
        if (m_failedPaths.contains(fp))
            continue;
        if (!m_loadedPaths.contains(fp) || !cache.coversSize(fp, targetKey)) {
            hasMissingVisible = true;
            break;
        }
    }

    if (hasMissingVisible) {
        const bool samePriorityRange = m_visiblePriorityActive &&
                                       m_visiblePriorityFirst == first &&
                                       m_visiblePriorityLast == last &&
                                       ThumbnailLoader::quantizedSizeKey(m_visiblePrioritySizeKey)
                                           == ThumbnailLoader::quantizedSizeKey(targetKey);
        if (!samePriorityRange) {
            if (settle) {
                TRACE_SLIDE("visible settle %d..%d after=%lldms key=%d", first, last,
                            (long long)m_visibleRangeChanged.elapsed(), targetKey);
                m_lastWaveKind = "settle";
            } else {
                TRACE_SLIDE("debounce reload %d..%d key=%d", first, last, targetKey);
                m_lastWaveKind = "reload";
            }
            m_visiblePriorityActive = true;
            m_visiblePriorityFirst = first;
            m_visiblePriorityLast = last;
            m_visiblePrioritySizeKey = targetKey;
            m_loader->cancelPending();   // see setVisibleRows
            requestVisibleThumbnails(first, last, true);
        }
        return;
    }

    m_visiblePriorityActive = false;
    m_visiblePriorityFirst = -1;
    m_visiblePriorityLast = -1;
    m_visiblePrioritySizeKey = 0;
    requestVisibleThumbnails(first, last, false);
}

void MediaModel::requestVisibleThumbnails(int first, int last, bool visibleOnly)
{
    if (first < 0) first = 0;
    if (last >= m_items.size()) last = m_items.size() - 1;
    if (first > last) return;

    if (visibleOnly)
        m_waveFirstBatchPending = true;   // a new wave: its first batch is the quick one

    const int targetKey = m_thumbSize.width();
    auto& cache = ThumbnailCache::instance();

    auto needsTarget = [&](int i) {
        const QString& fp = m_items.at(i).filePath;
        if (m_failedPaths.contains(fp)) return false;
        return !cache.coversSize(fp, targetKey);
    };
    auto needsPrefetch = [&](int i) {
        const QString& fp = m_items.at(i).filePath;
        return !m_failedPaths.contains(fp) && !m_loadedPaths.contains(fp);
    };

    int priority = std::numeric_limits<int>::max();
    bool queueFull = false;

    auto enqueueChunk = [&](int cfirst, int clast, int sizeKey, bool forceQueue,
                            auto&& predicate) -> bool {
        QStringList paths;
        QList<bool> isVideos;
        for (int i = cfirst; i <= clast; ++i) {
            if (!predicate(i)) continue;
            paths.append(m_items.at(i).filePath);
            isVideos.append(m_items.at(i).isVideo);
        }
        if (paths.isEmpty()) return true;
        return m_loader->requestChunk(paths, isVideos, priority--, QSize(sizeKey, sizeKey), forceQueue);
    };

    struct Chunk { int first; int last; };
    QList<Chunk> chunks;
    chunks.reserve(64);
    chunks.append({first, last});

    if (!visibleOnly) {
        // Prefetch in BLOCKS, not single items: one chunk = one pool task =
        // one ready notification — per-item chunks made the UI churn
        // through thousands of one-item notifications on large directories.
        constexpr int prefetchBlock = 8;
        const int maxDistance = qMax(m_items.size(), 500);
        for (int dist = 1; dist <= maxDistance; dist += prefetchBlock) {
            const int leftHi = first - dist;                          // nearest
            const int leftLo = qMax(0, first - (dist + prefetchBlock - 1));
            const int rightLo = last + dist;                          // nearest
            const int rightHi = qMin(int(m_items.size()) - 1,
                                     last + dist + prefetchBlock - 1);
            const bool hasLeft = (leftHi >= 0);
            const bool hasRight = (rightLo < m_items.size());
            if (!hasLeft && !hasRight) break;

            const Chunk leftChunk{leftLo, qMax(leftLo, leftHi)};
            const Chunk rightChunk{rightLo, rightHi};
            if (m_scrollDirection < 0) {
                if (hasLeft)  chunks.append(leftChunk);
                if (hasRight) chunks.append(rightChunk);
            } else if (m_scrollDirection > 0) {
                if (hasRight) chunks.append(rightChunk);
                if (hasLeft)  chunks.append(leftChunk);
            } else {
                if (hasLeft)  chunks.append(leftChunk);
                if (hasRight) chunks.append(rightChunk);
            }
        }
    }

    int basePriority = std::numeric_limits<int>::max();

    for (int chunkIdx = 0; chunkIdx < chunks.size(); ++chunkIdx) {
        if (queueFull) break;
        const Chunk& c = chunks.at(chunkIdx);
        const bool isVisibleChunk = (c.first == first && c.last == last);
        const bool forceQueue = visibleOnly && isVisibleChunk;

        if (isVisibleChunk) {
            // EXIF prefetch for visible JPEGs without any thumbnail
            {
                QStringList exifPaths;
                QList<bool> exifIsVideos;
                for (int i = c.first; i <= c.last; ++i) {
                    const MediaItem& item = m_items.at(i);
                    if (m_loadedPaths.contains(item.filePath)) continue;
                    if (m_failedPaths.contains(item.filePath)) continue;
                    if (hasExifStage(item)) {
                        exifPaths.append(item.filePath);
                        exifIsVideos.append(false);
                    }
                }
                if (!exifPaths.isEmpty())
                    m_loader->requestExifPrefetch(exifPaths, exifIsVideos, priority--);
            }
            // Items with NO cheap preview stage first (videos, non-JPEG
            // formats, known EXIF misses): their cells stay WHITE until the
            // full extraction lands, while JPEGs show the EXIF small almost
            // immediately.
            // Extracting the white cells before the JPEG sharpening makes
            // the grid visually complete much earlier on cold starts
            // (previously the videos queued BEHIND all JPEG fulls and
            // trickled in white for hundreds of ms).
            auto hasPreview = [&](int i) { return hasExifStage(m_items.at(i)); };
            const bool okNoPreview = enqueueChunk(c.first, c.last, targetKey, forceQueue,
                [&](int i) { return needsTarget(i) && !hasPreview(i); });
            const bool okJpeg = enqueueChunk(c.first, c.last, targetKey, forceQueue,
                [&](int i) { return needsTarget(i) && hasPreview(i); });
            if (!okNoPreview || !okJpeg) { queueFull = true; break; }
        } else {
            // EXIF prefetch for non-visible items
            {
                QStringList exifPaths;
                QList<bool> exifIsVideos;
                for (int i = c.first; i <= c.last; ++i) {
                    if (!needsPrefetch(i)) continue;
                    const MediaItem& item = m_items.at(i);
                    if (hasExifStage(item)) {
                        exifPaths.append(item.filePath);
                        exifIsVideos.append(false);
                    }
                }
                if (!exifPaths.isEmpty())
                    m_loader->requestExifPrefetch(exifPaths, exifIsVideos, basePriority - chunkIdx);
            }
            // Full decode for items without an EXIF stage (non-JPEG, known
            // EXIF misses) that have no thumbnail. NOT videos: those are
            // the background timer's last pass (continueBackgroundPrefetch),
            // after the window's images — a video extraction ties up a
            // worker for 0.3–1 s on a disk, and off-screen ones used to be
            // queued by the dozen here, ahead of the images.
            auto needsNonJpegPrefetch = [&](int i) {
                const MediaItem& item = m_items.at(i);
                if (item.isVideo) return false;
                if (m_loadedPaths.contains(item.filePath)) return false;
                if (m_failedPaths.contains(item.filePath)) return false;
                return !hasExifStage(item);
            };
            const bool ok = enqueueChunk(c.first, c.last, 128, false, needsNonJpegPrefetch);
            if (!ok) { queueFull = true; break; }
        }
    }
}

bool MediaModel::hasExifStage(const MediaItem& item) const
{
    return !item.isVideo
           && (item.fileType == QLatin1String("jpg") || item.fileType == QLatin1String("jpeg"))
           && !m_loader->isKnownExifMiss(item.filePath);
}

void MediaModel::onThumbnailReady(const QStringList& filePaths)
{
    handleThumbnailReady(filePaths, false);
}

void MediaModel::onWaveThumbnailReady(const QStringList& filePaths)
{
    handleThumbnailReady(filePaths, true);
}

void MediaModel::handleThumbnailReady(const QStringList& filePaths, bool waveItems)
{
    if (filePaths.isEmpty())
        return;

    // Hold completed items of a visible wave of at least kThumbBatchMinItems
    // while the wave is still open: they are delivered together, in row
    // order, by deliverWaveBatch (kThumbDeliverMs cadence, or the wave's
    // end). Everything else — cache hits, the background prefetch, small
    // waves — takes the 40 ms coalescing path as before.
    const ThumbnailLoader::WaveState wave = waveItems ? m_loader->urgentWaveState()
                                                      : ThumbnailLoader::WaveState{};
    const bool hold = waveItems && wave.open > 0 && wave.size >= kThumbBatchMinItems;

    // Cheap, exact bookkeeping runs immediately — request predicates and the
    // unloaded counter must never lag behind the cache. Everything expensive
    // is deferred to flushThumbnailReady().
    for (const QString& fp : filePaths) {
        const int row = m_rowByPath.value(fp, -1);
        if (row < 0 || row >= m_items.size())
            continue;

        const bool wasLoaded = m_loadedPaths.contains(fp);
        m_loadedPaths.insert(fp);
        if (!wasLoaded)
            --m_unloadedCount;

        if (hold)
            m_waveHeld.insert(fp);
        else
            m_readyPending.insert(fp);
    }

    if (!m_readyPending.isEmpty() && !m_readyCoalesce->isActive())
        m_readyCoalesce->start();
    if (!m_waveHeld.isEmpty() && !m_waveDeliver->isActive()) {
        m_waveHoldStart = slideTraceMs();
        // The wave's first batch goes out sooner than the rest (constants
        // above): m_waveFirstBatchPending is set by every issued wave and
        // cleared by the first delivery.
        m_waveDeliver->start(m_waveFirstBatchPending ? kThumbFirstDeliverMs
                                                     : kThumbDeliverMs);
    }
}

void MediaModel::onUrgentWaveDone()
{
    // The wave's last item is delivered (its notification was posted before
    // this one): paint what is held now instead of waiting out the timer.
    if (!m_waveHeld.isEmpty())
        deliverWaveBatch();
}

void MediaModel::deliverWaveBatch()
{
    m_waveDeliver->stop();
    if (m_waveHeld.isEmpty())
        return;
    m_readyPending.unite(m_waveHeld);
    m_waveHeld.clear();   // before the flush: requestDecode skips held paths
    m_waveFirstBatchPending = false;
    m_flushReason = "wave batch";
    flushThumbnailReady();
    m_flushReason = nullptr;
}

void MediaModel::clearReadyState()
{
    m_readyPending.clear();
    m_waveHeld.clear();
    if (m_waveDeliver)
        m_waveDeliver->stop();
}

void MediaModel::flushThumbnailReady()
{
    if (m_readyPending.isEmpty())
        return;

    const QSet<QString> pending = std::move(m_readyPending);
    m_readyPending.clear();

    const int currentKey = m_thumbSize.width();

    // Only items inside the decoded-cache keep window are worth decoding:
    // anything outside is dropped by evictDecodedCache() right away, so
    // decoding it would burn a pool task, a UI-thread QPixmap conversion and
    // a dataChanged repaint for a pixmap nobody ever paints. The delegate
    // requests a decode lazily (data(), UserRole+4) once such an item
    // actually scrolls into view.
    const int keepFirst = qMax(0, m_visibleFirst - kDecodedMargin);
    const int keepLast  = qMin(int(m_items.size()) - 1, m_visibleLast + kDecodedMargin);

    struct Ready { QString path; int row; };
    QList<Ready> readyRows;
    int firstRow = std::numeric_limits<int>::max();
    int lastRow = -1;

    for (const QString& fp : pending) {
        const int row = m_rowByPath.value(fp, -1);
        if (row < keepFirst || row > keepLast)
            continue;

        // EXIF and full-decode notifications overlap for the same file —
        // skip the re-decode when the existing pixmap is already sharp at
        // the current size: a second decode cannot improve on a source
        // that covered the display size. The decode itself runs ASYNC; the
        // delivery emits dataChanged, so no repaint is triggered here.
        auto decoded = m_decodedCache.constFind(fp);
        if (decoded != m_decodedCache.constEnd()
            && decoded->sizeKey == currentKey && decoded->sharp)
            continue;

        readyRows.append({fp, row});
        firstRow = qMin(firstRow, row);
        lastRow = qMax(lastRow, row);
    }

    if (!readyRows.isEmpty()) {
        // Row order: the decode pool works the batch top-down, so a held
        // wave batch fills the page from the top instead of in random spots.
        std::sort(readyRows.begin(), readyRows.end(),
                  [](const Ready& a, const Ready& b) { return a.row < b.row; });
        QStringList decodeBatch;
        decodeBatch.reserve(readyRows.size());
        for (const Ready& r : readyRows)
            decodeBatch.append(r.path);
        // None of the delivered rows lies within the visible range: this is
        // a background/neighbourhood delivery, not the visible page still
        // filling — label it so a trace reader does not mistake it for the
        // latter (see the "page complete"/"page incomplete" trace lines).
        bool anyVisible = false;
        for (const Ready& r : readyRows) {
            if (r.row >= m_visibleFirst && r.row <= m_visibleLast) {
                anyVisible = true;
                break;
            }
        }
        const char* prefetchTag = anyVisible ? "" : " (prefetch)";
        if (m_flushReason)
            TRACE_SLIDE("thumbs ready%s n=%d rows=%d..%d (visible %d..%d key=%d) (%s after=%lldms)",
                        prefetchTag, int(decodeBatch.size()), firstRow, lastRow,
                        m_visibleFirst, m_visibleLast, currentKey, m_flushReason,
                        (long long)(slideTraceMs() - m_waveHoldStart));
        else
            TRACE_SLIDE("thumbs ready%s n=%d rows=%d..%d (visible %d..%d key=%d)",
                        prefetchTag, int(decodeBatch.size()), firstRow, lastRow,
                        m_visibleFirst, m_visibleLast, currentKey);
        requestDecode(decodeBatch);
    }

    // Re-evaluate visible range
    if (m_visibleFirst <= m_visibleLast) {
        const int vf = qMax(0, m_visibleFirst);
        const int vl = qMin(m_visibleLast, m_items.size() - 1);
        setVisibleRows(vf, vl);
    }

    if (m_unloadedCount > 0 && !m_backgroundPrefetch->isActive()) {
        m_backgroundPrefetch->start();
    }

    boundThumbnailCache();
    evictDecodedCache();
}

void MediaModel::onThumbnailFailed(const QStringList& filePaths)
{
    for (const QString& fp : filePaths) {
        if (!m_rowByPath.contains(fp) || m_failedPaths.contains(fp))
            continue;
        // Also marked when a small (EXIF) thumb exists: the item then keeps its
        // blurry thumb, but the full decode is never retried this session.
        m_failedPaths.insert(fp);
        if (!m_loadedPaths.contains(fp))
            --m_unloadedCount;
    }
}

void MediaModel::onBackgroundPrefetch()
{
    continueBackgroundPrefetch();
}

void MediaModel::continueBackgroundPrefetch()
{
    if (m_items.isEmpty()) {
        m_backgroundPrefetch->stop();
        return;
    }

    const int targetKey = m_thumbSize.width();
    const int n = m_items.size();

    const int center = (m_visibleFirst >= 0 && m_visibleLast >= m_visibleFirst)
        ? (m_visibleFirst + m_visibleLast) / 2
        : n / 2;

    constexpr int batchLimit = 128;
    // Videos per tick once the window's images are done: ONE background
    // video extraction in flight at the video gate's background slot plus
    // one queued behind it (the in-flight one is dropped by the loader's
    // m_inProgress dedupe on the next tick), so no more than two workers
    // ever sit in the video slot queue (a 128-video chunk used to park
    // every worker there, starving the image prefetch). A visible video
    // does not wait for either: the gate keeps a second slot reserved for
    // urgent readers (MediaReadGate.h).
    constexpr int videoBatchLimit = 2;

    QStringList exifPaths;
    QList<bool> exifIsVideos;
    QStringList fullPaths;
    QList<bool> fullIsVideos;
    exifPaths.reserve(batchLimit);
    fullPaths.reserve(batchLimit);

    int collected = 0;

    // Prefetch only a window around the visible center instead of the whole
    // list. Without this bound, huge selections would ping-pong forever with
    // the LRU eviction in boundThumbnailCache(): prefetch loads everything,
    // eviction removes it, prefetch reloads it. Half the cache capacity is
    // reserved for the window, the rest keeps recently visited history.
    const int prefetchRadius = ThumbnailCache::instance().maxEntries() / 4;
    const int maxDist = qMin(qMax(center, n - 1 - center), prefetchRadius);

    // Two passes over the window, nearest first: images, and only when no
    // image is left, videos. A video extraction holds a worker and the
    // video read slot for 0.3–1 s on a disk (FFmpeg opens the container at
    // the file end and decodes a frame); interleaved with the images it
    // produced 92 s of extraction far ahead of the viewport on a USB
    // folder while the screenful's JPEG headers waited.
    auto collect = [&](bool videos, int limit) {
        for (int dist = 0; dist <= maxDist && collected < limit; ++dist) {
            for (int side = 0; side < 2 && collected < limit; ++side) {
                const int idx = (side == 0) ? center - dist : center + dist;
                if (idx < 0 || idx >= n) continue;
                if (side == 1 && dist == 0) continue;

                const MediaItem& item = m_items.at(idx);
                if (item.isVideo != videos) continue;
                if (!m_loadedPaths.contains(item.filePath)
                    && !m_failedPaths.contains(item.filePath)) {
                    if (hasExifStage(item)) {
                        exifPaths.append(item.filePath);
                        exifIsVideos.append(false);
                    } else {
                        fullPaths.append(item.filePath);
                        fullIsVideos.append(item.isVideo);
                    }
                    ++collected;
                }
            }
        }
    };
    collect(false, batchLimit);
    if (collected == 0)
        collect(true, videoBatchLimit);

    // Window fully loaded (or only failed items left): stop the timer. It is
    // restarted from onThumbnailReady when scrolling brings unloaded items
    // into view and shifts the window.
    if (collected == 0) {
        m_backgroundPrefetch->stop();
        return;
    }

    if (!exifPaths.isEmpty()) {
        m_loader->requestExifPrefetch(exifPaths, exifIsVideos, -1000);
    }
    if (!fullPaths.isEmpty()) {
        m_loader->requestChunk(fullPaths, fullIsVideos, -1001, QSize(targetKey, targetKey), false);
    }
}

#pragma once

#include <QAbstractTableModel>
#include <QList>
#include <QSize>
#include <QTimer>
#include <QElapsedTimer>
#include <QHash>
#include <QSet>
#include <QStringList>
#include <QPixmap>
#include <QFutureWatcher>
#include <QThreadPool>
#include <QFileSystemWatcher>
#include <atomic>
#include <limits>
#include <optional>
#include "MediaItem.h"

class ThumbnailLoader;

// Result of an async directory scan: the matched media items, plus every
// directory the scan descended into (including empty ones) — the latter is
// what sync mode watches for filesystem changes (see rebuildDirectoryWatches).
struct MediaScanResult {
    QList<MediaItem> items;
    QSet<QString>    visitedDirs;
};

class MediaModel : public QAbstractTableModel
{
    Q_OBJECT
public:
    enum Column {
        Col_Thumbnail    = 0,
        Col_FileName     = 1,
        Col_FileSize     = 2,
        Col_ModifiedDate = 3,
        Col_CreatedDate  = 4,
        Col_Resolution   = 5,
        Col_Duration     = 6,
        Col_FileType     = 7,
        Col_Taken        = 8,  // appended last: stored col-hidden settings stay valid
        Col_COUNT
    };

    explicit MediaModel(QObject* parent = nullptr);
    ~MediaModel() override;

    // QAbstractTableModel interface
    int rowCount(const QModelIndex& parent = {}) const override;
    int columnCount(const QModelIndex& parent = {}) const override;
    QVariant data(const QModelIndex& index, int role = Qt::DisplayRole) const override;
    QVariant headerData(int section, Qt::Orientation orientation, int role = Qt::DisplayRole) const override;
    Qt::ItemFlags flags(const QModelIndex& index) const override;
    QStringList mimeTypes() const override;
    QMimeData* mimeData(const QModelIndexList& indexes) const override;
    Qt::DropActions supportedDragActions() const override;
    void sort(int column, Qt::SortOrder order = Qt::AscendingOrder) override;

    // Loading
    void loadDirectory(const QString& path, bool recursive);
    void loadDirectories(const QStringList& paths, bool recursive);
    void loadDirectories(const QStringList& recursive, const QStringList& individual);

    // Thumbnail priority hint
    void setVisibleRows(int first, int last);

    // Discard decoded pixmaps and reload at new size
    void invalidateThumbnails(const QSize& newSize);

    // Renames the file on disk and migrates all cache entries (RAM + disk
    // thumbs, metadata) — no rescan and no thumbnail regeneration needed.
    // newFileName is a bare name (no path). Returns false on failure.
    bool renameItem(int row, const QString& newFileName);

    // Filtering: the model displays a subset of the scanned MASTER list.
    // Path filter and tag filter are independent criteria that COMBINE as an
    // intersection (an item must pass both). Rescans of the SAME root set
    // keep the filter; loading different roots clears it.
    void filterToPaths(const QStringList& paths);  // keeps the tag filter
    void filterToTags(const QStringList& tags);    // ANY-match; keeps the path filter
    void clearFilter();
    bool isFiltered() const { return !m_filterPaths.isEmpty() || !m_filterTags.isEmpty(); }
    QStringList activeTagFilter() const { return m_filterTags; }
    QStringList activeFilterPaths() const
    { return QStringList(m_filterPaths.cbegin(), m_filterPaths.cend()); }
    int masterCount() const { return m_masterItems.size(); }
    // Tags offered for filtering: union over the items passing the PATH
    // filter, plus the currently active tags (so they stay uncheckable)
    QStringList tagsInDirectory() const;

    const MediaItem& item(int row) const { return m_items.at(row); }
    const QList<MediaItem>& items() const { return m_items; }
    int rowOf(const QString& path) const { return m_rowByPath.value(path, -1); }
    int unloadedCount() const { return m_unloadedCount; }

    // Metadata re-sort (sorted by Taken while capture times arrive): rows
    // are REORDERED in place and announced as layoutAboutToBeChanged /
    // layoutChanged with persistent indexes, not as a reset. During that
    // layoutChanged the views may ask which paths had their sort key
    // changed since the previous re-sort — a view anchoring its viewport on
    // an item must not pick one that just jumped somewhere else.
    const QSet<QString>& reorderedPaths() const { return m_resortChanged; }

    // Capture times / tags still being read for the displayed items (the
    // prime's disk-cache misses the service has not answered yet) — the
    // status bar shows "Reading metadata… done/total" while this is > 0.
    int metadataOutstanding() const { return m_metaOutstanding.size(); }
    int metadataTotal() const { return m_metaTotal; }

    static QSize thumbnailSize() { return {128, 128}; }

    // Page-completion trace (BLITZVIEW_TRACE_SLIDE, see GridView::paintEvent
    // "page complete" trace): elapsed time since the visible range
    // last changed, and whether the wave that filled it was issued
    // immediately ("reload") or after a scroll settle ("settle"). GridView
    // reports a page's completion/abandonment through reportPageComplete/
    // reportPageIncomplete, which only forward the numbers via signal —
    // MainWindow decides whether to show them (status bar, trace active).
    qint64 visibleRangeChangedMs() const {
        return m_visibleRangeChanged.isValid() ? m_visibleRangeChanged.elapsed() : 0;
    }
    const char* lastWaveKind() const { return m_lastWaveKind ? m_lastWaveKind : "reload"; }
    void reportPageComplete(int first, int last, int cells, qint64 ms) {
        emit pageComplete(first, last, cells, ms);
    }
    void reportPageIncomplete(int first, int last, int white, qint64 ms) {
        emit pageIncomplete(first, last, white, ms);
    }

    // Sync mode: watches the loaded directories for filesystem changes
    // (add/remove/rename) and automatically rescans. Independent of this,
    // MediaModel always verifies file freshness (mtime/size) for items as
    // they enter the visible range.
    void setSyncModeEnabled(bool enabled);
    bool syncModeEnabled() const { return m_syncEnabled; }

    // Stops every background producer (loader queue, decode pool, timers,
    // pending scan/prime futures). Called when the window closes so a huge
    // library does not keep the process busy after the UI is gone.
    void cancelBackgroundWork();

signals:
    void loadingFinished(int count);
    void scanningStarted();
    void scanningFinished();
    void filterChanged();
    // Outstanding metadata reads for the displayed items changed
    // (done = total - outstanding); total 0 = nothing pending.
    void metadataProgress(int done, int total);
    // Page-completion trace (see visibleRangeChangedMs() above): emitted by
    // GridView's paint diagnostics, not by this model — it only relays the
    // numbers so MainWindow's status bar has one place to pick them up.
    void pageComplete(int first, int last, int cells, qint64 ms);
    void pageIncomplete(int first, int last, int white, qint64 ms);

private slots:
    void onThumbnailReady(const QStringList& filePaths);
    void onWaveThumbnailReady(const QStringList& filePaths);
    void onUrgentWaveDone();
    void flushThumbnailReady();
    void deliverWaveBatch();
    void onThumbnailFailed(const QStringList& filePaths);
    void onMetadataReady(const QStringList& filePaths);
    void onMetadataBatchFinished(const QStringList& filePaths);
    void onScrollDebounced();
    void onBackgroundPrefetch();

    void onFsPathChanged(const QString& path);

private:
    static bool lessThan(const MediaItem& a, const MediaItem& b,
                          int column, Qt::SortOrder order);
    void sortItemsInPlace();          // sorts m_items per m_sortColumn/-Order, no-op if none active
    void resetPriorityLoadingState(); // cancels in-flight priority loads, clears visible-priority state
    void rebuildRowIndex();
    void decodeFromCache(const QString& filePath, int row) const;
    void requestDecode(const QStringList& paths);
    void evictDecodedCache();
    void boundThumbnailCache();

    // Sync mode: filesystem watcher on directory add/remove/rename +
    // freshness check for visible items.
    void rebuildDirectoryWatches(const QSet<QString>& visitedDirs);
    void addPendingWatches();   // one time-boxed slice of m_pendingWatchAdds
    void updateVisibleFileWatches();
    void checkVisibleFreshness(int first, int last);
    void invalidateContentCache(const QString& filePath);
    bool                 m_syncEnabled = true;
    QFileSystemWatcher*  m_fsWatcher = nullptr;
    QTimer*              m_syncDebounce = nullptr;   // debounces watcher events
    QStringList          m_lastRecursiveRoots, m_lastIndividualRoots; // for self-reload
    QSet<QString>        m_watchedDirs;          // directories of the last scan
    QStringList          m_pendingWatchAdds;     // directories still to be registered
    QTimer*              m_watchAddTimer = nullptr;
    QSet<QString>        m_watchedVisibleFiles;   // currently visible files (content watch)
    QSet<QString>        m_freshnessChecked;      // paths already checked while visible --
                                                   // not re-checked on every scroll

    QList<MediaItem>         m_items;        // DISPLAYED (filtered) list
    QList<MediaItem>         m_masterItems;  // full scan result
    QHash<QString, int>      m_rowByPath;    // displayed rows

    QSet<QString> m_filterPaths;   // empty = no path criterion
    QStringList   m_filterTags;    // empty = no tag criterion
    QStringList   m_lastLoadRoots; // detects same-roots rescans (keep filter)
    QTimer*       m_refilterDebounce = nullptr;  // tag filter + async metadata
    void applyFilter();  // rebuild m_items from m_masterItems (model reset)
    bool matchesFilter(const MediaItem& item) const;
    ThumbnailLoader*         m_loader = nullptr;
    QSize                    m_thumbSize{128, 128};
    QTimer*                  m_scrollDebounce = nullptr;
    QTimer*                  m_backgroundPrefetch = nullptr;
    // Scroll settle rule (see setVisibleRows): a range change that lands
    // less than kScrollSettleMs after the previous one is a scroll IN
    // PROGRESS — the visible wave is then deferred to m_scrollDebounce
    // (one request for the final range) instead of being issued per event.
    // Invalid until the first range change after a load, so the first wave
    // of a fresh directory is never delayed.
    QElapsedTimer            m_visibleRangeChanged;
    bool                     m_scrollSettlePending = false;
    // Which kind of request last (re-)issued the visible wave for the
    // CURRENT range — "reload" (immediate) or "settle" (after a scroll
    // settle). Read by GridView's "page complete" trace via lastWaveKind().
    const char*              m_lastWaveKind = nullptr;
    static constexpr int     kScrollSettleMs = 80;
    // Coalesces the loader's per-item ready notifications: the flood of
    // single-path signals (instant-preview promotion inside the workers) used
    // to run one full decode/visible-range/eviction pass EACH — hundreds per
    // second, which is what made large libraries feel sluggish.
    QTimer*                  m_readyCoalesce = nullptr;
    QSet<QString>            m_readyPending;
    // Batched delivery of the VISIBLE WAVE (see handleThumbnailReady): while
    // the loader's urgent wave of at least kThumbBatchMinItems items is
    // still open, its completed items are held here and delivered together
    // — when kThumbDeliverMs have passed since the first held item or when
    // the wave is done, whichever comes first — sorted by row, so the page
    // fills top-down in a few steps instead of ~20 scattered trickles. Only
    // wave items are held: cache hits and the background prefetch keep the
    // 40 ms coalescing above.
    // While a path is held here, requestDecode refuses it: the lazy decode
    // paths (data(), the setVisibleRows pre-decode loop) would otherwise
    // paint the item the moment its small lands in the RAM cache and the
    // batch would be invisible. A wave's FIRST batch is delivered after
    // kThumbFirstDeliverMs (m_waveFirstBatchPending, set by every issued
    // wave), the following ones after kThumbDeliverMs.
    QTimer*                  m_waveDeliver = nullptr;
    QSet<QString>            m_waveHeld;
    qint64                   m_waveHoldStart = 0;
    bool                     m_waveFirstBatchPending = false;
    const char*              m_flushReason = nullptr;   // trace tag of the running flush
    void handleThumbnailReady(const QStringList& filePaths, bool waveItems);
    void clearReadyState();
    int                      m_visibleFirst = 0;
    int                      m_visibleLast = 0;
    int                      m_scrollDirection = 0;
    int                      m_unloadedCount = 0;
    bool                     m_visiblePriorityActive = false;
    int                      m_visiblePriorityFirst = -1;
    int                      m_visiblePriorityLast = -1;
    int                      m_visiblePrioritySizeKey = 0;

    // Tracks which items have ThumbnailCache entries (no mutex needed, UI thread only)
    QSet<QString>            m_loadedPaths;

    // Items whose full decode failed permanently (corrupt/unreadable).
    // Never re-requested until the next directory load.
    QSet<QString>            m_failedPaths;

    // Decoded pixmap cache for fast painting (UI thread only)
    struct DecodedThumb {
        QPixmap pixmap;       // scaled to current display size
        int     sizeKey = 0;  // display size it was scaled for
        bool    sharp = false; // decode source covered the display size —
                               // a re-decode cannot improve this pixmap
    };
    mutable QHash<QString, DecodedThumb> m_decodedCache;
    static constexpr int kMaxDecodedEntries = 600;
    // Items kept/decoded around the visible range (see evictDecodedCache)
    static constexpr int kDecodedMargin = 300;

    // Async decode pipeline: JPEG→pixmap decoding runs on this pool, NOT on
    // the UI thread — one 1900 px preview costs 200+ ms and a zoomed-out
    // screenful is 300 decodes in one gulp; both froze the event loop.
    // Pending keys are "path|sizeKey"; cleared on invalidate/reload (stale
    // deliveries are dropped by their request key).
    QThreadPool              m_decodePool;
    QSet<QString>            m_decodePending;
    // Decode scheduling (see requestDecode): tasks start with a rising
    // priority so the NEWEST request runs first (the latest viewport), and
    // workers skip items whose row has left the keep window
    // [visibleFirst - kDecodedMargin, visibleLast + kDecodedMargin] by the
    // time their slice runs — a scrollbar drag queues thousands of decodes
    // for rows nobody will see, and FIFO let them starve the visible ones.
    std::atomic<int>         m_decodeKeepFirst{0};
    std::atomic<int>         m_decodeKeepLast{std::numeric_limits<int>::max()};
    std::atomic<int>         m_decodeQueued{0};   // items in pool-queued slices
    int                      m_decodeSeq = 0;     // priority counter
    // Trace-only stall watchdog (BLITZVIEW_TRACE_SLIDE): a decode slice is
    // milliseconds of work; when the oldest in-flight slice exceeds
    // BLITZVIEW_STALL_MS (default 400) the UI timer dumps every thread's
    // kernel wait point (/proc/self/task/*/wchan) so a trace shows WHAT the
    // workers wait on (futex = lock, io_schedule = disk, ...).
    std::atomic<int>         m_decodeInflight{0};
    std::atomic<qint64>      m_decodeOldestStart{0};
    QTimer*                  m_decodeWatchdog = nullptr;
    qint64                   m_lastStallDump = 0;
    void checkDecodeStall();

    // Persistent display-size map: remembers the pixel dimensions for each
    // (filePath, sizeKey) pair so that replacing an EXIF thumb with a full-decode
    // cannot shift the thumbnail, even if the decoded-cache entry was evicted.
    mutable QHash<QString, QSize> m_displaySizes;

    void requestVisibleThumbnails(int first, int last, bool visibleOnly = false);
    void continueBackgroundPrefetch();
    // JPEG whose embedded EXIF thumb is still worth trying: the cheap
    // preview stage. A known EXIF miss is routed like a non-JPEG (full
    // decode) instead of being re-requested as EXIF in every prefetch round.
    bool hasExifStage(const MediaItem& item) const;
    void onScanFinished();

    // Remembered sort so it can be re-applied after async scan
    int               m_sortColumn = -1;
    Qt::SortOrder     m_sortOrder  = Qt::AscendingOrder;

    // Async directory scanning
    QFutureWatcher<MediaScanResult>* m_scanWatcher = nullptr;
    quint64 m_scanGeneration = 0;
    // Applies a finished scan to the model (the reset that populates the
    // view): cache reconciliation, filter, sort, row index, watches,
    // prefetch. Split from onScanFinished for the bounded metadata wait.
    void applyScan(MediaScanResult&& result);

    // Bounded wait for metadata (sort by Taken / tag filter active): the
    // scan result is HELD here while the prime runs, for at most
    // kMetaSettleMs — a warm cache answers everything inside the window
    // and the view appears sorted once, without a single re-sort; a cold
    // one expires the wait and the view appears with mtime stand-ins as
    // before. Not used when the view does not depend on metadata (sort by
    // name …): nothing is delayed there.
    bool viewDependsOnMetadata() const;
    void releaseHeldScan(const char* reason);
    std::optional<MediaScanResult> m_heldScan;
    QHash<QString, int>            m_heldIndex;    // path → row in m_heldScan->items
    QElapsedTimer                  m_heldSince;
    QTimer*                        m_metaSettleTimer = nullptr;
    static constexpr int           kMetaSettleMs = 300;

    // Metadata priming: warms MetadataCache from disk for all items off the
    // UI thread, returns the paths that are still missing (→ MetadataService)
    void primeMetadataAsync(const QStringList& paths);
    QFutureWatcher<QStringList>* m_metaPrimeWatcher = nullptr;
    quint64 m_metaPrimeGeneration = 0;
    // Prime misses the service has not reported back yet (ready or failed)
    QSet<QString>                m_metaOutstanding;
    int                          m_metaTotal = 0;
    void setMetadataOutstanding(const QStringList& misses);
    // Drops from outstanding; true when the set just became empty — the one
    // event that may release a held scan (a path of another load, or one
    // arriving before the prime set the outstanding set, changes nothing)
    bool metadataArrived(const QStringList& paths);

    // Coalesced metadata re-sort: onMetadataReady updates the rows and the
    // Taken column promptly (cheap) but re-sorts at most every
    // kResortCoalesceMs — one re-sort per published chunk reordered the
    // rows under the viewport ten times a second (traced: 684 re-sorts,
    // 166 visible reloads without a scroll). The re-sort runs at once when
    // nothing is outstanding any more (small directory, everything arrived
    // in one go), and not at all when no changed row is out of order.
    void noteTakenChanged(const QString& path);
    void maybeResort();
    bool resortNeeded() const;
    void resortNow();
    QTimer*                m_resortTimer = nullptr;
    QSet<QString>          m_resortChanged;       // paths with a new sort key since the last re-sort
    int                    m_resortChangedCount = 0;
    static constexpr int   kResortCoalesceMs = 250;
    // Set by resortNow for the views' next setVisibleRows: the range
    // numbers may be unchanged while the rows behind them are not, so the
    // samePriorityRange shortcut must not apply once.
    bool                   m_rowsReordered = false;

};

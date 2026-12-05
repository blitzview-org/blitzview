#pragma once

#include <QObject>
#include <QRunnable>
#include <QSemaphore>
#include <QThreadPool>
#include <QSize>
#include <QMutex>
#include <QSet>
#include <QHash>
#include <QStringList>
#include <atomic>

class ThumbnailLoader : public QObject
{
    Q_OBJECT
public:
    explicit ThumbnailLoader(QObject* parent = nullptr);
    ~ThumbnailLoader() override;

    void setThumbnailSize(const QSize& size);

    // The quantized extraction key a request of this display key maps to
    // (32er buckets, see quantizeExtractionEdge). Two display keys in the
    // same bucket produce IDENTICAL extraction work — callers use this to
    // skip cancel/reload cycles for ±px refits (scrollbar gutter etc.).
    static int quantizedSizeKey(int px);
    QSize thumbnailSize() const { return m_thumbSize; }

    bool requestChunk(const QStringList& filePaths,
                      const QList<bool>& isVideos,
                      int priority,
                      const QSize& size = QSize(),
                      bool forceQueue = false);
    bool requestExifPrefetch(const QStringList& filePaths,
                             const QList<bool>& isVideos,
                             int priority);
    void cancelAll();
    void cancelPending();
    void clearQueue();

    // Called from worker threads. notifyWaveReady is the visible wave's
    // (urgent) delivery: the model may hold those for a batched, top-down
    // fill (waveThumbnailReady), everything else goes out as thumbnailReady.
    void notifyBatchReady(const QStringList& filePaths);
    void notifyWaveReady(const QStringList& filePaths);
    void notifyBatchFailed(const QStringList& filePaths);
    // Processing step hand-over (see the pools below): a reader acquires a
    // backlog permit BEFORE queueing the processing runnable and the
    // runnable releases it when done, so a reader never runs further ahead
    // of the processing than the backlog allows.
    void startProcessing(QRunnable* task, bool urgent);
    void releaseProcessingPermit();
    // A full request for one item from a worker thread (the reader's cover
    // prediction did not hold, or a stale urgent holder gave the key up
    // while a newer wave wanted it).
    void rerequestFull(const QString& path, int acceptKey, bool urgent);
    // The stale urgent holder of `key` will not read the full. Returns true
    // when a current-epoch wave asked for the key meanwhile — the caller
    // then re-requests it (rerequestFull, outside the loader mutex).
    bool urgentGaveUp(const QString& key);
    // beginItem: the worker is about to work on this key (it moves from
    // "queued" to "in progress"); removePending: it is done with it. Both
    // take the task's urgency: several tasks may hold one key (an urgent
    // one joining a background one), and the key stays in progress until
    // the LAST of them is done.
    // epoch: the task's cancel epoch — an urgent request may JOIN a key
    // whose urgent holder belongs to a stale epoch (see requestChunk).
    void beginItem(const QString& key, bool urgent, quint64 epoch);
    void removePending(const QString& key, bool urgent);
    // The urgent task has finished the LAST file read of this item (the
    // decode still follows): releases the item's urgent read claim early so
    // background readers do not wait for the decode too. removePending
    // releases it as well (idempotent), for every other exit path.
    void urgentReadDone(const QString& key);
    bool isEpochCurrent(quint64 epoch) const;

    // Visible wave bookkeeping for the model's batched delivery: how many
    // urgent items are still open (queued or in progress, read AND
    // processing) and how many items the current wave holds open at its
    // start (set by every urgent request, so overlapping waves do not add
    // up). One getter, one lock.
    struct WaveState { int open = 0; int size = 0; };
    WaveState urgentWaveState() const;

    // EXIF-miss memory: JPEGs without a usable embedded thumbnail. Without
    // it every prefetch round re-requested their EXIF stage forever (the
    // item never became "loaded"). Recorded with the file's mtime + size.
    // isKnownExifMiss: path-only lookup, cheap enough for the UI thread's
    // request routing (a known miss is requested as a full decode instead).
    // exifMissStillValid: worker side, re-stats the file — a changed file
    // drops the entry and gets its EXIF stage tried again.
    bool isKnownExifMiss(const QString& path) const;
    bool exifMissStillValid(const QString& path);
    void recordExifMiss(const QString& path);

signals:
    void thumbnailReady(const QStringList& filePaths);
    // Items of the visible wave (urgent requests), one notification per
    // item, posted BEFORE the item's removePending — so urgentWaveDone can
    // never overtake the last item's delivery.
    void waveThumbnailReady(const QStringList& filePaths);
    // Full decode failed permanently (corrupt/unreadable file). EXIF prefetch
    // misses are not failures — a full decode may still succeed.
    void thumbnailFailed(const QStringList& filePaths);
    // The last open item of the visible wave is done (or was cancelled).
    // Emitted under the loader mutex from worker threads: connect QUEUED.
    void urgentWaveDone();

private:
    void onThumbnailCompleted(const QStringList& filePaths);

    QThreadPool m_pool;          // background chunks: every worker
    // The visible wave's chunks run on their OWN pool. On the shared pool
    // every worker could sit in a background MediaReadGate::acquire —
    // waiting for the wave's urgent claims to drain — while the wave's
    // chunks waited in the queue for one of those workers: a deadlock (hit
    // once in eleven runs on the slow-medium mount, every worker and the
    // metadata service parked at the gate). Urgent chunks never wait for
    // background work, so a pool of their own cannot wedge. Sized at twice
    // the read-slot count: requestVisibleThumbnails issues two urgent
    // requests per wave (no-preview items first, then JPEGs), each cut into
    // slotCount chunks, and all of them must be able to run while a
    // cancelled wave's chunks finish their current item.
    QThreadPool m_urgentPool;
    // Reading and processing are SPLIT. A reader task (m_pool / m_urgentPool)
    // only touches the storage: it takes the read slot, reads the prefix or
    // the whole file, releases the slot and hands the bytes over as a
    // processing runnable on this pool, then continues with the next item's
    // read. Processing (exiflite result → small tier, full decode, scale,
    // encode, cache writes, delivery) runs here on every core. Before the
    // split a visible-wave task did read → process → read sequentially per
    // item, so the read slots sat idle during every decode while the other
    // cores had nothing to do. Its own pool, not m_pool: readers block on
    // the backlog permit and on the read gate, and a pool whose workers can
    // all be parked that way would never run the processing that frees them
    // (the same deadlock shape that gave the urgent chunks their own pool).
    // Processing runnables never block on the gate — no reads happen here —
    // and are never cleared by cancel (their items are in progress and
    // deliver). The backlog permit bounds buffered-but-unprocessed items
    // to one per processing worker — counted in items, not bytes: EXIF
    // items hold a 64–256 KB prefix, full-decode items the whole file, so
    // the worst case is workers × one original (a few hundred KB per
    // screenful of phone JPEGs, ~100 MB if every buffered item is a 12 MB
    // original on 8 cores); a reader waits when it is hit.
    QThreadPool m_processPool;
    QSemaphore  m_processBacklog;
    QSize       m_thumbSize{128, 128};
    mutable QMutex m_mutex;
    int         m_workerCount = 4;
    int         m_maxPendingJobs = 64;
    std::atomic<quint64> m_cancelEpoch{1};
    QSet<QString> m_pending;          // queued, not yet started by a worker
    // Items a worker is working on RIGHT NOW (key → how many background and
    // urgent tasks hold it). cancelPending clears m_pending but cannot stop
    // the current item of a running task, which still delivers; without
    // this set the next request wave re-queued that item and the file was
    // extracted twice (traced: 5 videos, 0.5–1 s each). A request for a key
    // in progress is dropped — unless it is urgent and only background
    // tasks hold the key: the visible wave must not wait behind a
    // background reader's slot queue. Counted per task, not a flag: the
    // background task finishing first must not erase the urgent task's
    // claim, or a third request for the key would be queued.
    // urgentEpoch: the cancel epoch of the urgent task holding the key. A
    // visible wave may join a key whose urgent holder is STALE (its task
    // saw cancelPending and will only deliver what it has — the EXIF
    // preview — then release the key): without that, a settle wave that
    // overlaps the cancelled one skipped the key ("it will deliver") and
    // the full tier was never read while the cell stayed visible.
    // gaveUp: the stale urgent holder announced it will deliver only its
    // EXIF preview (urgentGaveUp); rejoinWanted: a current-epoch wave asked
    // for the key while its stale holder had not decided yet — the holder
    // re-requests the full when it gives up. Joining only AFTER the holder
    // gave up keeps a wave from re-reading every item a stale task would
    // have delivered anyway (most of them: the stale check sits after the
    // EXIF read only).
    struct InProgress {
        int     background = 0;
        int     urgent = 0;
        quint64 urgentEpoch = 0;
        bool    gaveUp = false;
        bool    rejoinWanted = false;
    };
    QHash<QString, InProgress> m_inProgress;

    // Urgent read claims (key -> isVideo): the visible-wave items whose
    // read is still to come, mirrored 1:1 into the read gates' "urgent
    // outstanding" count (MediaReadGate.h), which makes background readers
    // yield the storage for the whole wave. A claim is made in requestChunk
    // for every urgent item that passed the RAM-cache filter (there is at
    // most one urgent task per key: m_pending and the m_inProgress urgent
    // count dedupe). It is released by exactly one of: urgentReadDone (the
    // item's last read is through), removePending(key, urgent=true) (any
    // other exit of the item — disk-cache hit, EXIF small covers, stale
    // epoch, done/failed), or the cancel paths for a key still in m_pending
    // (a queued item that no worker will pick up — the running task sees
    // the stale epoch before beginItem; if it did begin, its later
    // removePending finds no claim and does nothing). Mutating under
    // m_mutex keeps the gate count equal to the claims at every moment.
    QHash<QString, bool> m_urgentClaims;
    void dropUrgentClaimLocked(const QString& key);   // m_mutex held
    void dropPendingUrgentClaimsLocked();             // before m_pending.clear()

    // The visible wave's OPEN items (keys), inserted with the claim and
    // erased by the item's removePending(urgent) or by the cancel of a
    // still-queued key — unlike the claim, which goes when the READ is
    // done, this one lasts until the item is delivered. The transition to
    // empty emits urgentWaveDone (the model's batched delivery releases
    // its held items then). m_urgentWaveSize counts the claims of the
    // current wave (reset on that transition) so the model can tell a
    // screenful from a handful.
    QSet<QString> m_urgentOpen;
    int           m_urgentWaveSize = 0;   // open count after the latest urgent request
    void closeUrgentOpenLocked(const QString& key);   // m_mutex held

    struct ExifMissStamp { qint64 mtimeMs = 0; qint64 size = 0; };
    mutable QMutex m_exifMissMutex;   // own lock: m_mutex is worker-contended
    QHash<QString, ExifMissStamp> m_exifMisses;
};

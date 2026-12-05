#include "MetadataCache.h"
#include "AppSettings.h"
#include "ThumbnailDiskCache.h"
#include "SlideTrace.h"
#include "AppShutdown.h"

#include <QDeadlineTimer>
#include <QMutexLocker>
#include <QtConcurrentRun>

MetadataCache& MetadataCache::instance()
{
    static MetadataCache cache;
    return cache;
}

std::optional<MediaMetadata> MetadataCache::get(const QString& filePath)
{
    {
        QMutexLocker lk(&m_mutex);
        auto it = m_entries.constFind(filePath);
        if (it != m_entries.constEnd())
            return *it;
    }

    auto disk = ThumbnailDiskCache::instance().readMeta(filePath);
    if (disk) {
        QMutexLocker lk(&m_mutex);
        m_entries.insert(filePath, *disk);
        collectTags(disk->tags);
    }
    return disk;
}

std::optional<MediaMetadata> MetadataCache::peek(const QString& filePath) const
{
    QMutexLocker lk(&m_mutex);
    auto it = m_entries.constFind(filePath);
    if (it != m_entries.constEnd())
        return *it;
    return std::nullopt;
}

void MetadataCache::put(const QString& filePath, const MediaMetadata& meta)
{
    bool startWorker = false;
    {
        QMutexLocker lk(&m_mutex);
        m_entries.insert(filePath, meta);
        collectTags(meta.tags);
        if (m_pendingWrites.isEmpty())
            m_pendingSince = slideTraceMs();
        m_pendingWrites.append({filePath, meta});
        if (!m_flushRunning) {
            m_flushRunning = true;   // claimed under the lock; the worker resets it
            startWorker = true;
        } else if (m_pendingWrites.size() >= kFlushBatch) {
            m_flushWake.wakeAll();   // the worker may be sitting out the delay
        }
    }
    if (startWorker)
        scheduleFlush();
}

// Writes the batch; stops early when the app is quitting (the worker's
// case — the remainder goes back to the queue for flushNow()) unless forced.
// Returns the number written.
int MetadataCache::writeBatch(const QList<QPair<QString, MediaMetadata>>& batch, bool force)
{
    const qint64 t0 = slideTraceMs();
    int written = 0;
    for (const auto& [path, meta] : batch) {
        if (!force && appShuttingDown())
            break;
        ThumbnailDiskCache::instance().writeMeta(path, meta);
        ++written;
    }
    TRACE_SLIDE("meta flush n=%d/%d dur=%lldms", written, int(batch.size()),
                (long long)(slideTraceMs() - t0));
    return written;
}

// The flush worker (one at a time, see the member comment). It waits until
// the first queued entry is kFlushDelayMs old or kFlushBatch entries have
// piled up — or flushNow() asks — then writes EVERYTHING queued in one
// pass, and repeats while entries keep arriving. All queue inspection and
// the running-flag reset happen under the same lock as put()'s append, so
// no entry can slip between "queue looks empty" and "worker exits".
void MetadataCache::scheduleFlush()
{
    auto future = QtConcurrent::run([this]() {
        for (;;) {
            QList<QPair<QString, MediaMetadata>> batch;
            {
                QMutexLocker lk(&m_mutex);
                for (;;) {
                    if (m_pendingWrites.isEmpty() || appShuttingDown()) {
                        // Quitting: leave the queue to flushNow() instead of
                        // holding the global pool (and the process) open.
                        m_flushRunning = false;
                        m_flushIdle.wakeAll();
                        return;
                    }
                    if (m_flushNow || m_pendingWrites.size() >= kFlushBatch)
                        break;
                    const qint64 waited = slideTraceMs() - m_pendingSince;
                    if (waited >= kFlushDelayMs)
                        break;
                    m_flushWake.wait(&m_mutex, static_cast<unsigned long>(kFlushDelayMs - waited));
                }
                batch = std::move(m_pendingWrites);
                m_pendingWrites.clear();
            }
            const int written = writeBatch(batch, false);
            if (written < batch.size()) {
                // Shutdown interrupted the pass: the unwritten tail goes back
                // to the head of the queue, in order, for flushNow().
                QMutexLocker lk(&m_mutex);
                QList<QPair<QString, MediaMetadata>> rest = batch.mid(written);
                rest += m_pendingWrites;
                m_pendingWrites = std::move(rest);
            }
        }
    });
    Q_UNUSED(future);
}

void MetadataCache::flushNow()
{
    QList<QPair<QString, MediaMetadata>> batch;
    {
        QMutexLocker lk(&m_mutex);
        m_flushNow = true;
        m_flushWake.wakeAll();
        // A running worker writes immediately while m_flushNow is set and
        // exits once the queue is empty (or because the app is quitting).
        // BOUNDED: m_flushRunning is claimed in put() before the QtConcurrent
        // task has a thread — on a saturated global pool it may not get one
        // for a while, and the quit must not hang on it. After the wait the
        // queue is drained here regardless; a worker that starts later finds
        // it empty and exits.
        QDeadlineTimer deadline(kFlushNowWaitMs);
        while (m_flushRunning && !deadline.hasExpired())
            m_flushIdle.wait(&m_mutex, deadline);
        if (m_flushRunning)
            TRACE_SLIDE("meta flush worker not idle after %dms, draining inline",
                        kFlushNowWaitMs);
        // Whatever is still queued (nothing, the tail the worker left at
        // shutdown, or everything when the worker never ran) goes now, on
        // this thread.
        batch = std::move(m_pendingWrites);
        m_pendingWrites.clear();
        m_flushNow = false;
    }
    if (!batch.isEmpty())
        writeBatch(batch, true);
}

void MetadataCache::remove(const QStringList& filePaths)
{
    QMutexLocker lk(&m_mutex);
    for (const QString& fp : filePaths)
        m_entries.remove(fp);

    // Also drop queued disk writes for these paths: remove() runs after a
    // metadata edit changed the file's mtime — a late flush would persist
    // the PRE-edit values under the POST-edit disk key.
    const QSet<QString> removed(filePaths.cbegin(), filePaths.cend());
    m_pendingWrites.removeIf([&removed](const QPair<QString, MediaMetadata>& p) {
        return removed.contains(p.first);
    });
}

QStringList MetadataCache::knownTags() const
{
    QMutexLocker lk(&m_mutex);
    if (!m_knownTagsLoaded) {
        auto* self = const_cast<MetadataCache*>(this);
        const QStringList stored = AppSettings::knownTags();
        for (const QString& t : stored)
            self->m_knownTags.insert(t);
        self->m_knownTagsLoaded = true;
    }
    QStringList out(m_knownTags.cbegin(), m_knownTags.cend());
    out.sort(Qt::CaseInsensitive);
    return out;
}

// Caller holds m_mutex
void MetadataCache::collectTags(const QStringList& tags)
{
    if (tags.isEmpty())
        return;
    if (!m_knownTagsLoaded) {
        const QStringList stored = AppSettings::knownTags();
        for (const QString& t : stored)
            m_knownTags.insert(t);
        m_knownTagsLoaded = true;
    }
    bool changed = false;
    for (const QString& t : tags)
        if (!m_knownTags.contains(t)) {
            m_knownTags.insert(t);
            changed = true;
        }
    if (changed)
        AppSettings::setKnownTags(QStringList(m_knownTags.cbegin(), m_knownTags.cend()));
}

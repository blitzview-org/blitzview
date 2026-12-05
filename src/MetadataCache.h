#pragma once

#include <QHash>
#include <QList>
#include <QMutex>
#include <QPair>
#include <QSet>
#include <QString>
#include <QStringList>
#include <QWaitCondition>
#include <atomic>
#include <optional>

#include "MediaMetadata.h"

// Thread-safe metadata cache: in-memory hash backed by the .bvm entries in
// ThumbnailDiskCache. Filled by MetadataService and the loader's fast paths
// (and by get() pulling disk entries into memory); read by the model and
// the details panel.
class MetadataCache
{
public:
    static MetadataCache& instance();

    // Memory first, then disk (a hit is promoted into memory). An entry
    // whose disk write is still pending is in memory, so neither get() nor
    // peek() can miss it.
    std::optional<MediaMetadata> get(const QString& filePath);

    // Memory-only lookup — no disk I/O, safe for hot paths.
    std::optional<MediaMetadata> peek(const QString& filePath) const;

    void put(const QString& filePath, const MediaMetadata& meta);

    // Drops in-memory entries (after a metadata write: the file's mtime
    // changed, so the disk entry misses automatically and a fresh read runs).
    void remove(const QStringList& filePaths);

    // Writes every queued entry to disk NOW and returns when the queue is
    // empty: waits a bounded kFlushNowWaitMs for a running flush worker,
    // then drains whatever is left on the calling thread (also the whole
    // queue when the worker never got a thread of the global pool). Called
    // once at shutdown (main.cpp, after MetadataService::shutdown so no
    // worker is still putting). Nothing else needs it: RAM is the source of
    // truth and get()/peek() see pending entries.
    void flushNow();

    // Every tag ever seen by put(), persisted across sessions — offered as
    // completion choices when adding tags.
    QStringList knownTags() const;

private:
    void collectTags(const QStringList& tags);
    void scheduleFlush();
    int  writeBatch(const QList<QPair<QString, MediaMetadata>>& batch, bool force);
    MetadataCache() = default;
    MetadataCache(const MetadataCache&) = delete;
    MetadataCache& operator=(const MetadataCache&) = delete;

    mutable QMutex               m_mutex;
    QHash<QString, MediaMetadata> m_entries;
    QSet<QString>                m_knownTags;
    bool                         m_knownTagsLoaded = false;

    // put() persists to disk ASYNCHRONOUSLY and COALESCED: entries queue
    // here and one QtConcurrent worker drains the queue, but only after
    // kFlushDelayMs have passed since the first queued entry or kFlushBatch
    // entries have accumulated — then everything queued goes in one pass.
    // The per-entry drain it replaced wrote 7357 one-entry flushes for
    // 8167 entries on a cold folder (the fast paths put one file at a
    // time, so the worker always found exactly one entry). RAM stays the
    // source of truth; the disk tier is only a warm-start optimization, so
    // a write lost to a crash merely re-reads the file next session.
    QList<QPair<QString, MediaMetadata>> m_pendingWrites;
    qint64                       m_pendingSince = 0;   // slideTraceMs() of the first queued entry
    bool                         m_flushRunning = false;
    bool                         m_flushNow = false;   // flushNow() waiting: write immediately
    QWaitCondition               m_flushWake;          // worker: queue changed / flushNow
    QWaitCondition               m_flushIdle;          // flushNow(): queue drained

    static constexpr int kFlushDelayMs   = 200;
    static constexpr int kFlushBatch     = 200;
    static constexpr int kFlushNowWaitMs = 2000;
};

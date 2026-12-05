#include "MetadataService.h"
#include "ExifThumbExtractor.h"
#include "LexiftoolSessionPool.h"
#include "MediaReadGate.h"
#include "MetadataCache.h"
#include "MetadataParse.h"
#include "SlideTrace.h"

#include <QDebug>
#include <QFileInfo>
#include <QThread>

#include <lexiftool.h>

#include <vector>

namespace {

// The tags one read asks for, as lexiftool_image_info takes them. Group
// qualifiers pick the right source (Keys:* are the phone videos' capture-site
// clues, XMP:Subject/IPTC:Keywords the two tag stores); the results carry the
// bare tag names MetadataParse works on.
const char* const kReadTags[] = {
    "DateTimeOriginal", "CreateDate", "MediaCreateDate",
    "Keys:AndroidTimeZone", "Keys:CreationDate",
    "XMP:Subject", "IPTC:Keywords",
};

// ListSep of the pool's sessions: list values arrive as one string joined by
// this byte (LexiftoolSessionPool.h).
constexpr char kListSep = '\x1f';

unsigned long long traceTid()
{
    return (unsigned long long)(quintptr)QThread::currentThreadId();
}

enum class ReadStatus { Ok, Transient, SessionBroken };

// The same decision the loader makes for its EXIF stage (MediaModel::
// hasExifStage): the extension says JPEG. exiflite itself verifies the SOI.
bool isJpegPath(const QString& path)
{
    const QString s = QFileInfo(path).suffix().toLower();
    return s == QLatin1String("jpg") || s == QLatin1String("jpeg");
}

// File names for lexiftool are UTF-8 bytes on every platform: the pool's
// sessions declare CharsetFileName=UTF8 (Windows), and on Linux/macOS the
// file system names are UTF-8 in practice (a name that is not valid UTF-8
// cannot round-trip through QString anyway). QFile::encodeName would give
// the ANSI code page on Windows, which the session would then misread.
QByteArray lexiftoolPath(const QString& path)
{
    return path.toUtf8();
}

// Reads one file in the given session. A file that cannot be read or has no
// metadata is still Ok (empty tags, cached as such). Transient = out of
// memory for this call, nothing cached, session kept; SessionBroken = the
// session itself failed and must be discarded.
ReadStatus readFile(lexiftool_session* s, const QString& path, MetadataTags& tags)
{
    lexiftool_info info{};
    const QByteArray file = lexiftoolPath(path);
    const int rc = lexiftool_image_info(s, file.constData(), kReadTags,
                                        int(sizeof(kReadTags) / sizeof(kReadTags[0])),
                                        0, &info);
    if (rc != LEXIFTOOL_OK) {
        qWarning() << "MetadataService: lexiftool_image_info failed rc=" << rc
                   << lexiftool_last_error(s) << path;
        lexiftool_info_free(&info);
        return rc == LEXIFTOOL_E_NOMEM ? ReadStatus::Transient : ReadStatus::SessionBroken;
    }
    for (size_t i = 0; i < info.count; ++i) {
        const lexiftool_tag& t = info.tags[i];
        // Error/Warning of the read are tags too (group ExifTool); a file
        // without metadata simply yields no other entries, like the JSON
        // reader's "no entry" case — an empty but valid result gets cached.
        if (t.group[0] && qstrcmp(t.group[0], "ExifTool") == 0)
            continue;
        if (!t.name || t.binary == LEXIFTOOL_BINARY_HIDDEN)
            continue;
        QStringList values;
        for (const QByteArray& part :
             QByteArray::fromRawData(t.value, int(t.value_len)).split(kListSep)) {
            const QString v = QString::fromUtf8(part).trimmed();
            if (!v.isEmpty())
                values.append(v);
        }
        tags.insert(QString::fromUtf8(t.name), values);
    }
    lexiftool_info_free(&info);
    return ReadStatus::Ok;
}

} // namespace

MetadataService& MetadataService::instance()
{
    static MetadataService service;
    return service;
}

MetadataService::MetadataService()
{
    // One worker per session; a third thread would only wait for a session.
    m_pool.setMaxThreadCount(LexiftoolSessionPool::instance().capacity());

    m_publishTimer.setSingleShot(true);
    m_publishTimer.setInterval(kPublishCoalesceMs);
    connect(&m_publishTimer, &QTimer::timeout, this, [this]() {
        if (m_shutdown.load() || m_publishPending.isEmpty())
            return;
        const QStringList paths = std::move(m_publishPending);
        m_publishPending = QStringList();
        TRACE_SLIDE("metadata published n=%d tid=%llu", int(paths.size()), traceTid());
        emit metadataReady(paths);
    });
}

MetadataService::~MetadataService()
{
    shutdown();
}

void MetadataService::request(const QStringList& filePaths)
{
    if (filePaths.isEmpty() || m_shutdown.load())
        return;

    auto& cache = MetadataCache::instance();
    for (const QString& fp : filePaths) {
        if (!cache.peek(fp) && !m_queuedSet.contains(fp) && !m_inFlightSet.contains(fp)) {
            m_queue.append(fp);
            m_queuedSet.insert(fp);
        }
    }
    pumpQueue();
}

void MetadataService::requestNow(const QString& filePath)
{
    if (m_shutdown.load())
        return;
    if (MetadataCache::instance().peek(filePath) || m_inFlightSet.contains(filePath))
        return;
    if (m_queuedSet.remove(filePath))
        m_queue.removeAll(filePath);
    if (m_writeActive || !m_writeJobs.isEmpty()) {
        // Reads must not race a write: back to the head of the queue, the
        // write's completion pumps it.
        m_queue.prepend(filePath);
        m_queuedSet.insert(filePath);
        return;
    }
    startReadBatch({filePath}, true);
}

void MetadataService::publish(const QStringList& filePaths)
{
    // Worker-thread caller; the singleton itself was created on the GUI
    // thread (MediaModel connects to it in its constructor), so the queued
    // call lands there.
    if (filePaths.isEmpty() || m_shutdown.load())
        return;
    QMetaObject::invokeMethod(this, [this, filePaths]() {
        if (m_shutdown.load())
            return;
        m_publishPending += filePaths;
        if (!m_publishTimer.isActive())
            m_publishTimer.start();
    }, Qt::QueuedConnection);
}

void MetadataService::dropQueued(const QStringList& filePaths)
{
    if (filePaths.isEmpty() || m_queuedSet.isEmpty() || m_shutdown.load())
        return;
    QStringList dropped;
    for (const QString& fp : filePaths)
        if (m_queuedSet.remove(fp))
            dropped.append(fp);
    if (dropped.isEmpty())
        return;
    const QSet<QString> gone(dropped.cbegin(), dropped.cend());
    m_queue.removeIf([&gone](const QString& fp) { return gone.contains(fp); });
    TRACE_SLIDE("metadata dropped queued n=%d left=%d", int(dropped.size()), int(m_queue.size()));
    emit readBatchFinished(dropped);
}

bool MetadataService::isAvailable()
{
    if (m_shutdown.load())
        return false;
    return LexiftoolSessionPool::instance().ensureAvailable();
}

void MetadataService::queueWrite(const QStringList& filePaths, const QStringList& args)
{
    if (filePaths.isEmpty() || args.isEmpty() || m_shutdown.load())
        return;
    m_writeJobs.append({filePaths, args});
    pumpQueue();
}

void MetadataService::pumpQueue()
{
    if (m_shutdown.load())
        return;

    // Writes first — user-initiated and small — and exclusively (header).
    if (!m_writeJobs.isEmpty()) {
        if (m_writeActive || m_activeReads > 0)
            return;
        startWrite(m_writeJobs.takeFirst());
        return;
    }
    if (m_writeActive)
        return;

    auto& cache = MetadataCache::instance();
    while (!m_queue.isEmpty() && m_activeReads < m_pool.maxThreadCount()) {
        // Paths cached while they waited (the loader's fast paths publish
        // into the cache directly) are dropped here instead of being read.
        QStringList batch;
        while (!m_queue.isEmpty() && batch.size() < kBatchSize) {
            const QString fp = m_queue.takeFirst();
            m_queuedSet.remove(fp);
            if (!cache.peek(fp))
                batch.append(fp);
        }
        if (!batch.isEmpty())
            startReadBatch(batch, false);
    }
}

void MetadataService::startReadBatch(const QStringList& paths, bool urgent)
{
    for (const QString& fp : paths)
        m_inFlightSet.insert(fp);
    ++m_activeReads;
    TRACE_SLIDE("metadata batch start n=%d urgent=%d queued=%d active=%d",
                int(paths.size()), int(urgent), int(m_queue.size()), m_activeReads);

    m_pool.start([this, paths, urgent]() {
        const qint64 t0 = slideTraceMs();
        const SlideTraceRusage ru0 = SlideTraceRusage::now();
        qint64 waitMs = 0;
        int fast = 0, lx = 0, incomplete = 0;
        QStringList ready;
        auto& cache = MetadataCache::instance();
        const bool jpegFastPath = m_jpegFastPath.load();

        for (const QString& path : paths) {
            if (m_shutdown.load())
                break;
            // Cached since the batch was queued (the loader's fast path got
            // there first, or a prime from disk): nothing to read.
            if (cache.peek(path)) {
                ready.append(path);
                continue;
            }
            // JPEG: exiflite first — a 64 KB sequential read and a parse of
            // tens of microseconds against lexiftool's ~2 ms. Complete is
            // cached as is (the Complete rule in the metadata doc makes it
            // exactly lexiftool's answer); Incomplete, None (unreadable,
            // not really a JPEG) and non-JPEGs take the lexiftool read.
            if (jpegFastPath && isJpegPath(path)) {
                const ExifThumbResult r = extractExifMetadata(path, urgent);
                waitMs += r.waitMs;
                if (r.metaState == ExifThumbResult::MetaState::Complete) {
                    cache.put(path, metadataFromTags(r.metaTags));
                    ready.append(path);
                    ++fast;
                    continue;
                }
                if (r.metaState == ExifThumbResult::MetaState::Incomplete)
                    ++incomplete;
            }
            MetadataTags tags;
            ReadStatus st = ReadStatus::Transient;
            {
                // Hold the read slot only around the file access. Slot before
                // session: every session holder also holds a slot, so the two
                // gates of equal size cannot deadlock each other.
                MediaReadSlot slot(urgent);
                waitMs += slot.waitMs();
                LexiftoolSessionLease lease;
                if (!lease)
                    break;   // no session (shutdown or open failed) — leave uncached
                st = readFile(lease.session(), path, tags);
                if (st == ReadStatus::SessionBroken)
                    lease.markBroken();
            }
            if (st != ReadStatus::Ok)
                continue;   // left uncached, so a later request() retries it
            cache.put(path, metadataFromTags(tags));
            ready.append(path);
            ++lx;
        }

        // fast= files answered by exiflite, lx= by lexiftool, incomplete= of
        // the JPEGs exiflite declined (they are part of lx); the rest of n
        // was cached while the batch waited.
        const SlideTraceRusage ru = SlideTraceRusage::now().since(ru0);
        TRACE_SLIDE("metadata batch done n=%d/%d fast=%d lx=%d incomplete=%d dur=%lldms "
                    "cpu=%lldms wait=%lldms majflt=%ld tid=%llu",
                    int(ready.size()), int(paths.size()), fast, lx, incomplete,
                    (long long)(slideTraceMs() - t0), ru.cpuMs, (long long)waitMs,
                    ru.majflt, traceTid());

        QMetaObject::invokeMethod(this, [this, paths, ready]() {
            onReadDone(paths, ready);
        }, Qt::QueuedConnection);
    }, urgent ? 1 : 0);
}

void MetadataService::onReadDone(const QStringList& batch, const QStringList& ready)
{
    for (const QString& fp : batch)
        m_inFlightSet.remove(fp);
    --m_activeReads;
    if (m_shutdown.load())
        return;
    TRACE_SLIDE("metadata ready n=%d tid=%llu", int(ready.size()), traceTid());
    if (!ready.isEmpty())
        emit metadataReady(ready);
    emit readBatchFinished(batch);
    pumpQueue();
}

void MetadataService::startWrite(const WriteJob& job)
{
    m_writeActive = true;
    for (const QString& fp : job.paths)
        m_inFlightSet.insert(fp);
    TRACE_SLIDE("metadata write start files=%d args=%d", int(job.paths.size()),
                int(job.args.size()));

    m_pool.start([this, job]() {
        const qint64 t0 = slideTraceMs();

        // argv as exiftool would see it on its command line: our options,
        // the caller's arguments verbatim (they may carry "=" and spaces —
        // no argfile parsing happens here), then the files.
        std::vector<QByteArray> store;
        store.reserve(job.args.size() + job.paths.size() + 2);
        store.emplace_back("-q");
        store.emplace_back("-overwrite_original");
        for (const QString& a : job.args)
            store.emplace_back(a.toUtf8());
        for (const QString& p : job.paths)
            store.emplace_back(lexiftoolPath(p));
        std::vector<const char*> argv;
        argv.reserve(store.size());
        for (const QByteArray& a : store)
            argv.push_back(a.constData());

        // Empty = success. Every other outcome is reported to the caller as
        // a FAILED write (writeFailed), never as finished: a write that did
        // not happen must not be finalized as if it had.
        QString error;
        int status = -1;
        {
            LexiftoolSessionLease lease;
            if (lease) {
                lexiftool_result res{};
                const int rc = lexiftool_execute(lease.session(), int(argv.size()),
                                                 argv.data(), &res);
                if (rc != LEXIFTOOL_OK) {
                    const QString detail = QString::fromUtf8(lexiftool_last_error(lease.session()));
                    qWarning() << "MetadataService: lexiftool_execute failed rc=" << rc << detail;
                    error = QStringLiteral("The metadata write could not be run (lexiftool error %1: %2).")
                                .arg(rc).arg(detail);
                    if (rc != LEXIFTOOL_E_NOMEM)
                        lease.markBroken();
                } else {
                    status = res.status;
                    const QString stderrText =
                        QString::fromUtf8(res.stderr_data, int(res.stderr_len)).trimmed();
                    if (!stderrText.isEmpty())
                        qWarning().noquote() << "MetadataService: exiftool:" << stderrText;
                    if (res.status != 0) {
                        qWarning() << "MetadataService: write command exited with status"
                                   << res.status << "for" << job.paths.size() << "file(s)";
                        error = QStringLiteral("exiftool reported errors (exit status %1) writing %2 file(s).")
                                    .arg(res.status).arg(job.paths.size());
                        if (!stderrText.isEmpty())
                            error += QLatin1Char('\n') + stderrText;
                    }
                }
                lexiftool_result_free(&res);
            } else {
                qWarning() << "MetadataService: no lexiftool session for the write job";
                error = QStringLiteral("Metadata support is unavailable: lexiftool could not be started.");
            }
        }

        TRACE_SLIDE("metadata write done files=%d status=%d ok=%d dur=%lldms tid=%llu",
                    int(job.paths.size()), status, int(error.isEmpty()),
                    (long long)(slideTraceMs() - t0), traceTid());
        const QStringList paths = job.paths;
        QMetaObject::invokeMethod(this, [this, paths, error]() {
            onWriteDone(paths, error);
        }, Qt::QueuedConnection);
    }, 2);
}

void MetadataService::onWriteDone(const QStringList& paths, const QString& error)
{
    for (const QString& fp : paths)
        m_inFlightSet.remove(fp);
    m_writeActive = false;
    if (m_shutdown.load())
        return;
    if (error.isEmpty())
        emit writeFinished(paths);
    else
        emit writeFailed(paths, error);
    pumpQueue();
}

void MetadataService::shutdown()
{
    if (m_shutdown.exchange(true))
        return;
    m_queue.clear();
    m_queuedSet.clear();
    m_writeJobs.clear();
    m_publishTimer.stop();
    m_publishPending.clear();

    const qint64 t0 = slideTraceMs();
    m_pool.clear();            // jobs not yet started are dropped
    // Running read jobs stop at the next file (they poll m_shutdown); a
    // running write finishes — exiftool rewrites files via a temp copy and
    // rename, and tearing that down halfway is how originals get lost.
    m_pool.waitForDone(m_writeActive ? -1 : 5000);
    LexiftoolSessionPool::instance().shutdown();
    TRACE_SLIDE("shutdown metadataService dur=%lldms", (long long)(slideTraceMs() - t0));
}

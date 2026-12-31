#include "ThumbnailLoader.h"
#include "ThumbnailCache.h"
#include "ThumbnailDiskCache.h"
#include "ExifThumbExtractor.h"
#include "FfmpegThumbExtractor.h"
#include "PageBackground.h"
#include "SlideTrace.h"
#include "MemoryImageReader.h"
#include "MediaReadGate.h"
#include "MetadataCache.h"
#include "MetadataParse.h"
#include "MetadataService.h"

#include <QImage>
#include <QImageReader>
#include <QMutexLocker>
#include <QRunnable>
#include <QPainter>
#include <QThread>
#include <QFileInfo>
#include <QDateTime>
#include <QMetaObject>
#include <QBuffer>
#include <QtGlobal>

#include <memory>
#include <utility>

namespace {
constexpr int kJpegQuality = 85;
// Background deliveries are collected per reader task and flushed in
// groups of this many (and at the end of the task): one notification per
// item made the model churn on large libraries.
constexpr int kReadyBatchFlush = 8;


// Geometry jitter (scrollbar gutter appearing, panel width, ±px window
// resizes) moves the width-derived icon size by a few px. Extracting at
// the EXACT size would key the RAM/disk caches on that jitter — a 1 px
// difference between the startup and the settled viewport re-extracts a
// whole directory. Extraction sizes are therefore quantized UP to the
// next multiple of 32: every size within a bucket shares one cache entry,
// and the display decode scales down to the exact size anyway, so quality
// is unaffected. Model-side checks keep comparing against the exact
// display key (quantized >= exact always holds).
int quantizeExtractionEdge(int px)
{
    return ((qMax(1, px) + 31) / 32) * 32;
}

QSize quantizeExtractionSize(const QSize& s)
{
    const int edge = quantizeExtractionEdge(qMax(s.width(), s.height()));
    return QSize(edge, edge);
}

// Apply EXIF orientation transform to an image
QImage applyExifOrientation(const QImage& src, int orientation)
{
    if (orientation <= 1 || orientation > 8 || src.isNull())
        return src;

    QTransform t;
    switch (orientation) {
    case 2: t.scale(-1, 1); break;
    case 3: t.rotate(180); break;
    case 4: t.scale(1, -1); break;
    case 5: t.rotate(90); t.scale(-1, 1); break;
    case 6: t.rotate(90); break;
    case 7: t.rotate(-90); t.scale(-1, 1); break;
    case 8: t.rotate(-90); break;
    }
    return src.transformed(t);
}

// The embedded thumb cropped to the full image's aspect ratio (cameras
// letterbox a 3:2 photo into a 160x120 thumb). Pure geometry, shared by the
// reader's prediction of the small tier's key and the processing step's
// actual crop — the two must agree, or the reader skips a full read the
// processing step then cannot do.
QSize croppedThumbSize(const QSize& thumb, const QSize& actual)
{
    if (thumb.isEmpty() || !actual.isValid() || actual.isEmpty())
        return thumb;
    const qreal targetAr = qreal(actual.width()) / actual.height();
    const qreal thumbAr  = qreal(thumb.width()) / thumb.height();
    if (qAbs(targetAr - thumbAr) / qMax(targetAr, thumbAr) <= 0.02)
        return thumb;
    int cw = thumb.width(), ch = thumb.height();
    if (thumbAr > targetAr)
        cw = qRound(thumb.height() * targetAr);
    else
        ch = qRound(thumb.width() / targetAr);
    return QSize(cw, ch);
}

// Size key of a small tier made from a (cropped) thumb of this size: the
// extraction box edge, capped by the thumb's own resolution — an upscaled
// 160 px thumb must not count as covering a 192 px cell (see
// ThumbnailCache::coversSize). Orientation transposes, so max() is unchanged.
int smallTierKey(const QSize& croppedThumb, const QSize& box)
{
    return qMin(qMax(croppedThumb.width(), croppedThumb.height()), box.width());
}

QByteArray encodeJpeg(const QImage& img)
{
    QByteArray jpeg;
    QBuffer buffer(&jpeg);
    buffer.open(QIODevice::WriteOnly);
    img.save(&buffer, "JPEG", kJpegQuality);
    return jpeg;
}

// Deliveries of ONE reader task's background items, flushed in groups and
// when the last holder (the reader or a processing runnable) lets go.
// Visible-wave (urgent) items are not collected: they are announced one by
// one through notifyWaveReady, right before their removePending, so the
// loader's urgentWaveDone can never overtake a delivery.
struct ReadyBatch
{
    explicit ReadyBatch(ThumbnailLoader* l) : loader(l) {}
    ~ReadyBatch() { flush(); }
    ReadyBatch(const ReadyBatch&) = delete;
    ReadyBatch& operator=(const ReadyBatch&) = delete;

    void addReady(const QString& path)
    {
        QMutexLocker lk(&mutex);
        ready.append(path);
        if (ready.size() >= kReadyBatchFlush)
            flushLocked();
    }
    void addFailed(const QString& path)
    {
        QMutexLocker lk(&mutex);
        failed.append(path);
    }
    void addMeta(const QString& path)
    {
        QMutexLocker lk(&mutex);
        meta.append(path);
    }
    void flush()
    {
        QMutexLocker lk(&mutex);
        flushLocked();
    }

private:
    void flushLocked()
    {
        if (!ready.isEmpty())
            loader->notifyBatchReady(std::exchange(ready, {}));
        if (!failed.isEmpty())
            loader->notifyBatchFailed(std::exchange(failed, {}));
        if (!meta.isEmpty())
            MetadataService::instance().publish(std::exchange(meta, {}));
    }

    ThumbnailLoader* loader;
    QMutex mutex;
    QStringList ready, failed, meta;
};

// Everything the processing step needs for one item: the request, what the
// reader read, and the diagnostics for the trace lines. Built by the reader,
// moved into a ProcessThumbnailTask.
struct ItemWork
{
    QString path;
    QString pendingKey;
    bool    isVideo = false;
    bool    urgent = false;
    bool    exifOnly = false;     // EXIF prefetch task (no full decode ever)
    QSize   size;                 // extraction box (quantized)
    int     acceptKey = 0;        // exact display need (hit test)
    int     sizeKey = 0;          // large tier key = size.width()

    // EXIF stage (JPEG): the prefix read and its parse result
    bool            exifStage = false;
    ExifThumbResult exif;
    qint64          exifReadDurMs = 0;   // the read step's wall time (incl. wait)
    // QImageReader size fallback when exiflite found no SOF (reads the whole
    // file; rare): the dims it found, if any
    QSize           fallbackSize;
    // Stale epoch after the EXIF read: the small is stored and announced,
    // but no full read followed (the next wave requests the full if needed)
    bool            stopAfterExif = false;
    // The EXIF stage of an item whose full read FOLLOWS on the reader: this
    // work only stores and announces the small (instant preview); the key
    // and the delivery of the item stay with the full's work.
    bool            previewOnly = false;

    // Full decode: the file bytes (image) or the decoded frame (video, the
    // whole FFmpeg extraction runs inside the video slot on the reader)
    std::unique_ptr<MemoryImageReader> mem;
    QImage          videoImg;
    qint64          fullWaitMs = 0, fullReadMs = 0, fullReadBytes = 0;

    qint64          readDoneMs = 0;      // slideTraceMs() when the reader handed over
    qint64          processStartMs = 0;  // slideTraceMs() when the processing step picked it up
};

// The processing step. No file reads happen here (see ThumbnailLoader.h on
// why that matters for the pools).
class ItemProcessor
{
public:
    ItemProcessor(ThumbnailLoader* loader, std::shared_ptr<ReadyBatch> batch)
        : m_loader(loader), m_batch(std::move(batch)) {}

    void process(ItemWork& w)
    {
        auto& cache = ThumbnailCache::instance();
        w.processStartMs = slideTraceMs();

        if (w.previewOnly) {
            // Instant preview while the reader is on the full read; the
            // item itself (key, delivery) is finished by the full's
            // processing. Announced as a plain ready, not as a wave
            // completion — a preview must not wait for the wave batch.
            if (finishExifStage(w, cache))
                m_loader->notifyBatchReady({w.path});
            return;
        }

        // The key is released on EVERY exit of this function — also when
        // a decode throws (std::bad_alloc on a huge image): a key left in
        // m_inProgress/m_urgentOpen would block re-requests and keep the
        // wave from ever being "done".
        struct KeyGuard {
            ThumbnailLoader* loader; const ItemWork& w;
            ~KeyGuard() { loader->removePending(w.pendingKey, w.urgent); }
        } keyGuard{m_loader, w};

        if (w.exifOnly) {
            if (w.exifStage && finishExifStage(w, cache))
                deliverReady(w);
            return;
        }

        if (w.exifStage) {
            // Instant preview first: the small tier lands and is announced
            // before the (possible) full decode below starts.
            if (finishExifStage(w, cache)) {
                deliverReady(w);
                if (cache.coversSize(w.path, w.acceptKey))
                    return;
            }
        }
        if (!w.mem && !w.isVideo) {
            if (w.stopAfterExif) {
                // The epoch went stale after the EXIF read: the preview is
                // delivered, the full read is left to the wave that
                // replaced ours (the reader re-requested the key for it if
                // it asked — urgentGaveUp/rejoinWanted).
                TRACE_SLIDE("loader stale after exif %s", qUtf8Printable(QFileInfo(w.path).fileName()));
                return;
            }
            // The reader's prediction that the small would cover did not
            // come true (an embedded thumb whose header probed fine but did
            // not decode or came out smaller). Nothing re-requests a
            // visible item of an unchanged range, so re-request it here —
            // after the key is released (the guard runs first), as a plain
            // full request with our urgency.
            TRACE_SLIDE("loader predict miss %s accept=%d", qUtf8Printable(QFileInfo(w.path).fileName()),
                        w.acceptKey);
            m_loader->rerequestFull(w.path, w.acceptKey, w.urgent);
            return;
        }

        finishFull(w, cache);
    }

private:
    void deliverReady(const ItemWork& w)
    {
        if (w.urgent)
            m_loader->notifyWaveReady({w.path});
        else
            m_batch->addReady(w.path);
    }

    void deliverFailed(const ItemWork& w)
    {
        if (w.urgent)
            m_loader->notifyBatchFailed({w.path});
        else
            m_batch->addFailed(w.path);
    }

    // EXIF stage, processing half: embedded thumbnail → small tier in RAM
    // and on disk, Complete metadata → MetadataCache. Returns true when a
    // small was produced.
    bool finishExifStage(ItemWork& w, ThumbnailCache& cache)
    {
        const qint64 t0 = slideTraceMs();
        const ExifThumbResult& exif = w.exif;
        const char* metaName = exif.metaState == ExifThumbResult::MetaState::Complete ? "complete"
                             : exif.metaState == ExifThumbResult::MetaState::Incomplete ? "incomplete"
                             : "none";

        // Metadata from the same header read: a Complete result is what the
        // full reader would deliver, so it goes straight into the cache and
        // the lexiftool batch for this file never has to run (the service
        // skips cached paths). Incomplete/None: leave it to the service.
        // Published with the task's batch (one signal per chunk, not per
        // file).
        if (exif.metaState == ExifThumbResult::MetaState::Complete
            && !MetadataCache::instance().peek(w.path)) {
            MetadataCache::instance().put(w.path, metadataFromTags(exif.metaTags));
            m_batch->addMeta(w.path);
        }

        bool produced = false;
        if (!exif.data.isEmpty()) {
            QImage img;
            img.loadFromData(exif.data, "JPEG");
            if (!img.isNull()) {
                QSize actualSize(exif.imageWidth, exif.imageHeight);
                bool hasActualSize = actualSize.isValid()
                                         && actualSize.width() > 0
                                         && actualSize.height() > 0;
                if (!hasActualSize && w.fallbackSize.isValid() && !w.fallbackSize.isEmpty()) {
                    // QImageReader returns pre-orientation dims (same as
                    // SOF), so the orientation handling below stays correct.
                    actualSize = w.fallbackSize;
                    hasActualSize = true;
                }

                if (hasActualSize) {
                    const QSize cropped = croppedThumbSize(img.size(), actualSize);
                    if (cropped != img.size())
                        img = img.copy((img.width() - cropped.width()) / 2,
                                       (img.height() - cropped.height()) / 2,
                                       cropped.width(), cropped.height());
                }
                img = applyExifOrientation(img, exif.orientation);

                const int smallKey = smallTierKey(img.size(), w.size);

                // Compute oriented actual dimensions and store in cache
                QSize orientedActual;
                if (hasActualSize) {
                    orientedActual = actualSize;
                    if (exif.orientation >= 5 && exif.orientation <= 8)
                        orientedActual.transpose();
                    cache.setOrientedSize(w.path, orientedActual.width(), orientedActual.height());
                }

                // ALWAYS scale to target size -- even when actual dims
                // are unknown, use the (cropped+oriented) thumb's own
                // aspect ratio so the cached JPEG fits in the box.
                if (hasActualSize && orientedActual.isValid()) {
                    const QSize targetDims = orientedActual.scaled(w.size, Qt::KeepAspectRatio);
                    if (targetDims.isValid() && !targetDims.isEmpty())
                        img = img.scaled(targetDims, Qt::IgnoreAspectRatio, Qt::SmoothTransformation);
                } else {
                    const QSize targetDims = img.size().scaled(w.size, Qt::KeepAspectRatio);
                    if (targetDims.isValid() && !targetDims.isEmpty())
                        img = img.scaled(targetDims, Qt::KeepAspectRatio, Qt::SmoothTransformation);
                }

                const QByteArray jpegData = encodeJpeg(img);
                cache.putSmall(w.path, jpegData, smallKey);
                ThumbnailDiskCache::instance().writeSmall(w.path, jpegData, orientedActual, smallKey);
                produced = true;
            }
        }
        if (!produced)
            m_loader->recordExifMiss(w.path);

        // The read fields (wait/read/readx/extra/bytes) describe the READ
        // step this result came from (same as the `loader read` line);
        // dur= is the processing alone and q= the time the item waited
        // between the reader's hand-over and the start of its processing.
        // parse= is the exiflite pass itself with all file time taken out —
        // it must stay in the tens of microseconds.
        TRACE_SLIDE("loader exif extract %s ok=%d meta=%s%s%s dur=%lldms q=%lldms urgent=%d wait=%lldms "
                    "read=%lldms readx=%lldms parse=%lldus extra=%d bytes=%lld",
                    qUtf8Printable(QFileInfo(w.path).fileName()),
                    produced, metaName,
                    exif.metaReason ? " why=" : "", exif.metaReason ? exif.metaReason : "",
                    (long long)(slideTraceMs() - t0), (long long)(w.processStartMs - w.readDoneMs), int(w.urgent),
                    (long long)exif.waitMs, (long long)exif.readMs, (long long)exif.extraReadMs,
                    (long long)exif.parseUs, exif.extraReads, (long long)exif.bytesRead);
        return produced;
    }

    // Full decode from the bytes the reader fetched (image) or the frame it
    // extracted (video): large tier in RAM and on disk, the derived video
    // small, delivery.
    void finishFull(ItemWork& w, ThumbnailCache& cache)
    {
        const qint64 t0 = slideTraceMs();
        const SlideTraceRusage ru0 = SlideTraceRusage::now();
        QImage resultImg;
        QSize orientedFull;   // oriented full-image dimensions
        if (w.isVideo)
            resultImg = w.videoImg;
        else if (w.mem)
            resultImg = decodeImageThumb(*w.mem, w, &orientedFull);
        const SlideTraceRusage ru = SlideTraceRusage::now().since(ru0);
        // dur= the processing (decode/scale/encode), q= the hand-over wait;
        // wait= queued for a read slot, read= the file read itself, bytes=
        // its size — a read that dominates is the storage medium, not the
        // decoder.
        TRACE_SLIDE("loader full extract %s video=%d ok=%d key=%d dur=%lldms q=%lldms "
                    "urgent=%d wait=%lldms read=%lldms bytes=%lld cpu=%lldms majflt=%ld minflt=%ld nivcsw=%ld",
                    qUtf8Printable(QFileInfo(w.path).fileName()), int(w.isVideo),
                    !resultImg.isNull(), w.sizeKey,
                    (long long)(slideTraceMs() - t0), (long long)(w.processStartMs - w.readDoneMs), int(w.urgent),
                    (long long)w.fullWaitMs, (long long)w.fullReadMs, (long long)w.fullReadBytes,
                    ru.cpuMs, ru.majflt, ru.minflt, ru.nivcsw);
        w.mem.reset();   // the file bytes are not needed any more

        if (resultImg.isNull()) {
            deliverFailed(w);
            return;
        }

        // Store oriented full-image dimensions for consistent sizing
        if (orientedFull.isValid() && orientedFull.width() > 0 && orientedFull.height() > 0)
            cache.setOrientedSize(w.path, orientedFull.width(), orientedFull.height());

        const QByteArray jpegData = encodeJpeg(resultImg);
        cache.putLarge(w.path, jpegData, w.sizeKey);
        ThumbnailDiskCache::instance().writeLarge(w.path, jpegData, w.sizeKey, orientedFull);

        // Videos have no EXIF-thumb stage — derive the small tier from this
        // decode so future sessions/zooms get an instant preview even when
        // the large entry misses the size check.
        if (w.isVideo && !cache.hasSmall(w.path)) {
            QImage smallImg = resultImg;
            if (smallImg.width() > 256 || smallImg.height() > 256)
                smallImg = smallImg.scaled(256, 256, Qt::KeepAspectRatio,
                                           Qt::SmoothTransformation);
            const QByteArray smallJpeg = encodeJpeg(smallImg);
            // Keyed by its real resolution: the display decode picks tiers
            // by size key, and an unkeyed (0) small would never count as
            // covering a small cell.
            const int smallKey = qMax(smallImg.width(), smallImg.height());
            cache.putSmall(w.path, smallJpeg, smallKey);
            ThumbnailDiskCache::instance().writeSmall(w.path, smallJpeg, orientedFull, smallKey);
        }
        deliverReady(w);
    }

    static QImage decodeImageThumb(MemoryImageReader& mem, const ItemWork& w, QSize* orientedFull)
    {
        QImageReader& reader = *mem.reader;
        reader.setAutoTransform(true);
        applyPaperBackground(reader, QFileInfo(w.path).suffix().toLower());

        const QSize srcSize = reader.size();
        if (srcSize.isValid() && srcSize.width() > 0 && srcSize.height() > 0) {
            // QImageReader::size() returns pre-transform dims; account for
            // the EXIF orientation (same transform as autoTransform).
            QSize oriented = srcSize;
            const int orient = reader.transformation();
            if (orient & QImageIOHandler::TransformationRotate90)
                oriented.transpose();
            *orientedFull = oriented;

            QSize decodeSize = srcSize;
            decodeSize.scale(w.size, Qt::KeepAspectRatio);
            if (decodeSize.isValid())
                reader.setScaledSize(decodeSize);
        }

        QImage img = reader.read();
        if (img.isNull())
            return {};

        const Qt::TransformationMode mode =
            (w.size.width() <= 128) ? Qt::FastTransformation : Qt::SmoothTransformation;
        return img.scaled(w.size, Qt::KeepAspectRatio, mode);
    }

    ThumbnailLoader* m_loader;
    std::shared_ptr<ReadyBatch> m_batch;
};

class ProcessThumbnailTask : public QRunnable
{
public:
    ProcessThumbnailTask(std::unique_ptr<ItemWork> work, ThumbnailLoader* loader,
                         std::shared_ptr<ReadyBatch> batch)
        : m_work(std::move(work)), m_loader(loader), m_batch(std::move(batch))
    {
        setAutoDelete(true);
    }

    void run() override
    {
        // The permit goes back whatever happens inside (a throwing decode
        // must not leave the backlog one permit short for good).
        struct PermitGuard {
            ThumbnailLoader* loader;
            ~PermitGuard() { loader->releaseProcessingPermit(); }
        } permitGuard{m_loader};
        ItemProcessor(m_loader, std::move(m_batch)).process(*m_work);
        m_work.reset();
    }

private:
    std::unique_ptr<ItemWork> m_work;
    ThumbnailLoader* m_loader;
    std::shared_ptr<ReadyBatch> m_batch;
};

} // namespace

// The READER task: one chunk of items, in display order. Per item it does
// the cache checks and the storage reads only, then hands the item to a
// ProcessThumbnailTask and goes on to the next read. Videos are the
// exception: FFmpeg reads the container throughout the extraction, so the
// whole extraction runs here inside the video slot and only the encode and
// cache writes go through the processing step (inline).
class ChunkThumbnailTask : public QObject, public QRunnable
{
    Q_OBJECT
public:
    // size: EXTRACTION size (quantized); acceptKey: the exact display need —
    // an existing entry >= acceptKey is good enough to show and must count
    // as a hit even when it is below the quantized extraction size (legacy
    // exact-size entries stay valid forever, no transitional re-extraction).
    ChunkThumbnailTask(quint64 epoch,
                       QStringList paths,
                       QList<bool> isVideos,
                       const QSize& size,
                       int acceptKey,
                       ThumbnailLoader* loader,
                       bool exifOnly = false,
                       bool urgent = false)
        : m_epoch(epoch)
        , m_paths(std::move(paths))
        , m_isVideos(std::move(isVideos))
        , m_size(size)
        , m_acceptKey(acceptKey > 0 ? acceptKey : size.width())
        , m_loader(loader)
        , m_exifOnly(exifOnly)
        , m_urgent(urgent)
    {
        setAutoDelete(true);
    }

    void run() override
    {
        auto batch = std::make_shared<ReadyBatch>(m_loader);
        auto& cache = ThumbnailCache::instance();

        for (int i = 0; i < m_paths.size(); ++i) {
            // A cancelled epoch stops FUTURE work — results already produced
            // still get reported: the items are in the RAM cache, and
            // silently dropping the notification leaves the model unaware
            // of them (visible cells then stay white until some later
            // request happens to touch the same paths — user-visible as
            // stragglers filling in ~100 ms late).
            if (!m_loader->isEpochCurrent(m_epoch))
                break;

            const QString& path = m_paths.at(i);
            const bool isVideo = m_isVideos.at(i);

            if (m_exifOnly) {
                // EXIF prefetch: extract embedded thumbnail (JPEG only)
                const QString pendingKey = path + QLatin1String("|exif");
                m_loader->beginItem(pendingKey, m_urgent, m_epoch);

                if (cache.hasSmall(path)) {
                    deliverReady(path, *batch);
                    m_loader->removePending(pendingKey, m_urgent);
                    continue;
                }

                // Disk tier: reuse thumbs persisted in a previous session
                {
                    ThumbnailDiskCache::Entry de = ThumbnailDiskCache::instance().read(path);
                    TRACE_SLIDE("loader exif disk %s small=%d large=%d(key %d)",
                                qUtf8Printable(QFileInfo(path).fileName()),
                                !de.smallThumb.isEmpty(), !de.largeThumb.isEmpty(),
                                de.largeSizeKey);
                    if (!de.smallThumb.isEmpty() || !de.largeThumb.isEmpty()) {
                        if (de.oriented.isValid() && !de.oriented.isEmpty())
                            cache.setOrientedSize(path, de.oriented.width(), de.oriented.height());
                        if (!de.smallThumb.isEmpty())
                            cache.putSmall(path, de.smallThumb, de.smallSizeKey);
                        if (!de.largeThumb.isEmpty())
                            cache.putLarge(path, de.largeThumb, de.largeSizeKey);
                        deliverReady(path, *batch);
                        m_loader->removePending(pendingKey, m_urgent);
                        continue;
                    }
                }

                // Known miss: the model routes it to a full decode; a request
                // that still arrives (queued before the miss) must not re-read.
                if (isVideo || m_loader->exifMissStillValid(path)) {
                    m_loader->removePending(pendingKey, m_urgent);
                    continue;
                }
                auto work = newWork(path, pendingKey, isVideo);
                work->exifOnly = true;
                readExifStage(*work);
                handOver(std::move(work), batch);
            } else {
                // Full decode at target size
                const int sizeKey = m_size.width();
                const QString pendingKey = path + QLatin1Char('|') + QString::number(sizeKey);
                m_loader->beginItem(pendingKey, m_urgent, m_epoch);

                if (cache.coversSize(path, m_acceptKey)) {
                    deliverReady(path, *batch);
                    m_loader->removePending(pendingKey, m_urgent);
                    continue;
                }

                // Disk tier: a persisted tier that covers the display need
                // (large, or a small whose key covers it) avoids the decode.
                {
                    ThumbnailDiskCache::Entry de = ThumbnailDiskCache::instance().read(path);
                    const bool largeHit = !de.largeThumb.isEmpty() && de.largeSizeKey >= m_acceptKey;
                    const bool smallHit = !de.smallThumb.isEmpty() && de.smallSizeKey >= m_acceptKey;
                    TRACE_SLIDE("loader full disk %s large=%d(key %d) small=%d(key %d) req=%d accept=%d %s",
                                qUtf8Printable(QFileInfo(path).fileName()),
                                !de.largeThumb.isEmpty(), de.largeSizeKey,
                                !de.smallThumb.isEmpty(), de.smallSizeKey, sizeKey,
                                m_acceptKey, (largeHit || smallHit) ? "HIT" : "MISS");
                    if (de.oriented.isValid() && !de.oriented.isEmpty()
                        && (!de.smallThumb.isEmpty() || !de.largeThumb.isEmpty()))
                        cache.setOrientedSize(path, de.oriented.width(), de.oriented.height());
                    if (largeHit || smallHit) {
                        if (!de.smallThumb.isEmpty())
                            cache.putSmall(path, de.smallThumb, de.smallSizeKey);
                        if (!de.largeThumb.isEmpty())
                            cache.putLarge(path, de.largeThumb, de.largeSizeKey);
                        deliverReady(path, *batch);
                        m_loader->removePending(pendingKey, m_urgent);
                        continue;
                    }
                    // Miss, but a persisted small (or a too-small large)
                    // still gives an INSTANT preview while the full extraction
                    // runs — matters most for videos, whose extraction takes
                    // 100s of ms and which have no EXIF-thumb stage.
                    if (!cache.has(path)) {
                        if (!de.smallThumb.isEmpty())
                            cache.putSmall(path, de.smallThumb, de.smallSizeKey);
                        else if (!de.largeThumb.isEmpty())
                            cache.putLarge(path, de.largeThumb, de.largeSizeKey);
                        if (!de.smallThumb.isEmpty() || !de.largeThumb.isEmpty())
                            notifyInstant(path);
                    }
                }

                auto work = newWork(path, pendingKey, isVideo);

                if (isVideo) {
                    // FFmpeg reads the container itself throughout the
                    // extraction, so the whole call sits inside the slot;
                    // the encode and cache writes follow inline.
                    loadVideoThumb(*work, *batch);
                    if (m_urgent)   // the slot went with loadVideoThumb's scope
                        m_loader->urgentReadDone(pendingKey);
                    work->readDoneMs = slideTraceMs();
                    ItemProcessor(m_loader, batch).process(*work);
                    continue;
                }

                // Cold JPEG: the EXIF stage FIRST. A 64 KB header read puts
                // a preview on screen in milliseconds (a seek on a disk,
                // instead of the 3 MB original), and when the embedded
                // thumb covers the display need the original is never read
                // at all. The visible wave used to go straight to the full
                // decode and left cells white for seconds on a cold library.
                if (!cache.hasSmall(path) && !m_loader->exifMissStillValid(path)) {
                    readExifStage(*work);
                    if (predictedSmallKey(*work) >= m_acceptKey) {
                        // The small will cover: this item's last read is
                        // through (the urgent claim goes now, not after the
                        // processing).
                        if (m_urgent)
                            m_loader->urgentReadDone(pendingKey);
                        work->mem.reset();   // size-fallback bytes, not needed
                        handOver(std::move(work), batch);
                        continue;
                    }
                    // The small will not cover, so the full read follows —
                    // but the preview must not wait for it: the EXIF stage
                    // goes to the processing step NOW as preview-only work
                    // and the item's own work continues with the full.
                    if (!work->exif.data.isEmpty()) {
                        auto preview = newWork(path, pendingKey, isVideo);
                        preview->previewOnly = true;
                        preview->exifStage = true;
                        preview->exif = std::move(work->exif);
                        preview->fallbackSize = work->fallbackSize;
                        preview->exifReadDurMs = work->exifReadDurMs;
                        handOver(std::move(preview), batch);
                        work->exifStage = false;
                    }
                    if (!m_loader->isEpochCurrent(m_epoch)) {
                        // Preview delivered; the full read is stale work.
                        // The processing step releases the key. If the
                        // wave that replaced ours wants this key (the cell
                        // is still visible), it is re-requested for it now
                        // — that wave was told to wait for our decision.
                        work->stopAfterExif = true;
                        const QString path0 = work->path;
                        bool rejoin = false;
                        if (m_urgent) {
                            m_loader->urgentReadDone(pendingKey);
                            rejoin = m_loader->urgentGaveUp(pendingKey);
                        }
                        handOver(std::move(work), batch);
                        if (rejoin)
                            m_loader->rerequestFull(path0, m_acceptKey, true);
                        break;
                    }
                }

                // The full read: the whole file into memory, under the slot.
                readFull(*work);
                // The read slot is released now; the decode must not keep
                // background readers waiting (urgent claims, ThumbnailLoader.h).
                if (m_urgent)
                    m_loader->urgentReadDone(pendingKey);
                handOver(std::move(work), batch);
            }
        }
        // Background deliveries still collected go out when the last holder
        // of `batch` (this task or a processing runnable) is done.
    }

private:
    std::unique_ptr<ItemWork> newWork(const QString& path, const QString& pendingKey,
                                      bool isVideo) const
    {
        auto w = std::make_unique<ItemWork>();
        w->path = path;
        w->pendingKey = pendingKey;
        w->isVideo = isVideo;
        w->urgent = m_urgent;
        w->size = m_size;
        w->acceptKey = m_acceptKey;
        w->sizeKey = m_size.width();
        return w;
    }

    // Visible-wave items are announced one by one (the model batches them);
    // background items are collected per task.
    void deliverReady(const QString& path, ReadyBatch& batch) const
    {
        if (m_urgent)
            m_loader->notifyWaveReady({path});
        else
            batch.addReady(path);
    }

    // The instant-preview promotion of a disk-tier entry that does not
    // cover: a plain ready, never a wave completion — the model must not
    // hold a preview for the wave batch.
    void notifyInstant(const QString& path) const
    {
        m_loader->notifyBatchReady({path});
    }

    void handOver(std::unique_ptr<ItemWork> work, const std::shared_ptr<ReadyBatch>& batch) const
    {
        work->readDoneMs = slideTraceMs();
        // Blocks while the processing backlog is full (ThumbnailLoader.h).
        m_loader->startProcessing(new ProcessThumbnailTask(std::move(work), m_loader, batch),
                                  m_urgent);
    }

    // EXIF stage, read half: the prefix read + exiflite parse under the read
    // slot (the parse costs microseconds and decides how far to read), plus
    // the QImageReader size fallback when exiflite found no SOF.
    void readExifStage(ItemWork& w) const
    {
        const qint64 t0 = slideTraceMs();
        w.exifStage = true;
        w.exif = extractExifThumbnail(w.path, m_urgent);
        w.exifReadDurMs = slideTraceMs() - t0;
        // One line per read: chain= is where the metadata segments ended
        // and sof= where the SOF sits (0 = not reached) — together with
        // bytes= they say whether a prefix beyond 64 KB was spent on
        // metadata or only on reaching the dimensions.
        TRACE_SLIDE("loader read %s kind=exif urgent=%d dur=%lldms wait=%lldms read=%lldms "
                    "readx=%lldms extra=%d bytes=%lld chain=%lld sof=%lld",
                    qUtf8Printable(QFileInfo(w.path).fileName()), int(m_urgent),
                    (long long)w.exifReadDurMs, (long long)w.exif.waitMs,
                    (long long)w.exif.readMs, (long long)w.exif.extraReadMs,
                    w.exif.extraReads, (long long)w.exif.bytesRead,
                    (long long)w.exif.metaEndOffset, (long long)w.exif.sofOffset);

        if (!w.exif.data.isEmpty() && (w.exif.imageWidth <= 0 || w.exif.imageHeight <= 0)) {
            // Fallback: exiflite reported no SOF dimensions (segment chain
            // broken before the frame, or ImageWidth answered from a group
            // other than File) — QImageReader's header probe. Reads the whole
            // file — must stay rare; the trace line proves it. The bytes
            // are kept as the item's full read (w.mem), so a full decode
            // that follows does not read the file a second time.
            readFull(w);
            const QSize sz = w.mem->reader->size();
            TRACE_SLIDE("loader exif size fallback %s read=%lldms bytes=%lld",
                        qUtf8Printable(QFileInfo(w.path).fileName()),
                        (long long)w.fullReadMs, (long long)w.fullReadBytes);
            if (sz.isValid() && sz.width() > 0 && sz.height() > 0)
                w.fallbackSize = sz;
        }
    }

    // The small tier's size key as the processing step will compute it, from
    // the embedded thumb's header (a probe on the in-memory bytes — no
    // decode) and the known full-image dims. 0 when no small will come.
    static int predictedSmallKey(const ItemWork& w)
    {
        if (w.exif.data.isEmpty())
            return 0;
        QByteArray thumb = w.exif.data;
        QBuffer buf(&thumb);
        buf.open(QIODevice::ReadOnly);
        QImageReader probe(&buf, "jpeg");
        const QSize thumbSize = probe.size();
        if (!thumbSize.isValid() || thumbSize.isEmpty())
            return 0;
        QSize actual(w.exif.imageWidth, w.exif.imageHeight);
        if ((!actual.isValid() || actual.isEmpty()) && w.fallbackSize.isValid())
            actual = w.fallbackSize;
        return smallTierKey(croppedThumbSize(thumbSize, actual), w.size);
    }

    void readFull(ItemWork& w) const
    {
        if (w.mem)
            return;   // already read (size fallback)
        const qint64 t0 = slideTraceMs();
        w.mem = std::make_unique<MemoryImageReader>(w.path, m_urgent ? MemoryImageReader::Gate::Urgent
                                                                      : MemoryImageReader::Gate::Background);
        w.fullWaitMs = w.mem->waitMs;
        w.fullReadMs = w.mem->readMs;
        w.fullReadBytes = w.mem->bytes.size();
        TRACE_SLIDE("loader read %s kind=full urgent=%d dur=%lldms wait=%lldms read=%lldms bytes=%lld",
                    qUtf8Printable(QFileInfo(w.path).fileName()), int(m_urgent),
                    (long long)(slideTraceMs() - t0), (long long)w.fullWaitMs,
                    (long long)w.fullReadMs, (long long)w.fullReadBytes);
    }

    void loadVideoThumb(ItemWork& w, ReadyBatch& batch) const
    {
        // FFmpeg reads the container itself throughout the extraction, so
        // the whole call sits inside the slot.
        const qint64 t0 = slideTraceMs();
        const MediaReadSlot slot(m_urgent, MediaReadGate::Kind::Video);
        w.fullWaitMs = slot.waitMs();
        VideoMetaResult meta;
        w.videoImg = extractVideoThumbnail(w.path, m_size, &meta);
        w.fullReadMs = slideTraceMs() - t0 - w.fullWaitMs;
        TRACE_SLIDE("loader video meta %s state=%s%s%s",
                    qUtf8Printable(QFileInfo(w.path).fileName()),
                    meta.state == VideoMetaResult::State::Complete ? "complete" : "none",
                    meta.reason ? " why=" : "", meta.reason ? meta.reason : "");
        // Same rule as the JPEG EXIF stage: a Complete result is cached and
        // published with the task's batch; None goes to the full reader.
        if (meta.state == VideoMetaResult::State::Complete
            && !MetadataCache::instance().peek(w.path)) {
            MetadataCache::instance().put(w.path, metadataFromTags(meta.tags));
            batch.addMeta(w.path);
        }
    }

    quint64 m_epoch = 0;
    QStringList m_paths;
    QList<bool> m_isVideos;
    QSize m_size;
    int m_acceptKey = 0;
    ThumbnailLoader* m_loader = nullptr;
    bool m_exifOnly = false;
    bool m_urgent = false;   // visible wave: urgent MediaReadGate slots
};

#include "ThumbnailLoader.moc"

ThumbnailLoader::ThumbnailLoader(QObject* parent)
    : QObject(parent)
    , m_processBacklog(qMax(1, QThread::idealThreadCount()))   // one buffered item per processing worker (header)
{
    bool hasConfiguredWorkers = false;
    const int configuredWorkers = qEnvironmentVariableIntValue("BLITZVIEW_THUMB_WORKERS", &hasConfiguredWorkers);
    const int idealWorkers = qMax(1, QThread::idealThreadCount());
    m_workerCount = hasConfiguredWorkers ? configuredWorkers : idealWorkers;
    m_workerCount = qBound(1, m_workerCount, 32);

    m_pool.setMaxThreadCount(m_workerCount);
    m_urgentPool.setMaxThreadCount(2 * MediaReadGate::instance().slotCount());   // header
    m_processPool.setMaxThreadCount(idealWorkers);   // the CPU side: every core
    m_maxPendingJobs = m_workerCount * 32;

    connect(this, &ThumbnailLoader::thumbnailReady,
            this, &ThumbnailLoader::onThumbnailCompleted,
            Qt::QueuedConnection);
}

ThumbnailLoader::~ThumbnailLoader()
{
    const qint64 t0 = slideTraceMs();
    cancelAll();
    // Readers first (they may still hand items over), then the processing
    // they queued.
    m_urgentPool.waitForDone();
    m_pool.waitForDone();
    m_processPool.waitForDone();
    TRACE_SLIDE("shutdown loaderPool dur=%lldms", (long long)(slideTraceMs() - t0));
}

void ThumbnailLoader::setThumbnailSize(const QSize& size)
{
    m_thumbSize = quantizeExtractionSize(size);
}

int ThumbnailLoader::quantizedSizeKey(int px)
{
    return quantizeExtractionEdge(px);
}

bool ThumbnailLoader::isEpochCurrent(quint64 epoch) const
{
    return m_cancelEpoch.load(std::memory_order_relaxed) == epoch;
}

void ThumbnailLoader::startProcessing(QRunnable* task, bool urgent)
{
    m_processBacklog.acquire();
    // Urgent items ahead of background ones in the processing queue too.
    m_processPool.start(task, urgent ? 1 : 0);
}

void ThumbnailLoader::releaseProcessingPermit()
{
    m_processBacklog.release();
}

ThumbnailLoader::WaveState ThumbnailLoader::urgentWaveState() const
{
    QMutexLocker lk(&m_mutex);
    return WaveState{int(m_urgentOpen.size()), m_urgentWaveSize};
}

bool ThumbnailLoader::urgentGaveUp(const QString& key)
{
    QMutexLocker lk(&m_mutex);
    auto it = m_inProgress.find(key);
    if (it == m_inProgress.end() || it->urgent <= 0)
        return false;
    it->gaveUp = true;
    const bool wanted = it->rejoinWanted;
    it->rejoinWanted = false;
    return wanted;
}

void ThumbnailLoader::rerequestFull(const QString& path, int acceptKey, bool urgent)
{
    // From a processing thread: the same entry point the model uses; the
    // key was released a moment ago, so the request is not deduped away.
    requestChunk({path}, {false}, 0, QSize(acceptKey, acceptKey), urgent);
}

bool ThumbnailLoader::requestChunk(const QStringList& filePaths,
                                   const QList<bool>& isVideos,
                                   int priority,
                                   const QSize& size,
                                   bool forceQueue)
{
    if (filePaths.isEmpty() || filePaths.size() != isVideos.size())
        return true;

    // acceptKey: the exact display need (hit test); requestSize: the
    // quantized extraction size (what gets created on a miss).
    const int acceptKey = size.isValid() ? size.width() : m_thumbSize.width();
    const QSize requestSize = size.isValid() ? quantizeExtractionSize(size)
                                             : m_thumbSize;
    const int sizeKey = requestSize.width();

    // First pass: filter out items already cached at sufficient size
    auto& cache = ThumbnailCache::instance();
    QStringList uncachedPaths;
    QList<bool> uncachedIsVideos;
    QStringList alreadyCachedPaths;

    for (int i = 0; i < filePaths.size(); ++i) {
        const QString& fp = filePaths.at(i);
        if (cache.coversSize(fp, acceptKey)) {
            alreadyCachedPaths.append(fp);
        } else {
            uncachedPaths.append(fp);
            uncachedIsVideos.append(isVideos.at(i));
        }
    }

    // Notify about already-cached items so they get decoded
    if (!alreadyCachedPaths.isEmpty()) {
        QMetaObject::invokeMethod(this,
            [this, alreadyCachedPaths]() {
                emit thumbnailReady(alreadyCachedPaths);
            }, Qt::QueuedConnection);
    }

    if (uncachedPaths.isEmpty())
        return true;

    // Second pass: filter out pending items
    QStringList taskPaths;
    QList<bool> taskIsVideos;

    const quint64 epochNow = m_cancelEpoch.load(std::memory_order_relaxed);
    {
        QMutexLocker lk(&m_mutex);
        int available = forceQueue ? std::numeric_limits<int>::max()
                                   : qMax(0, m_maxPendingJobs - static_cast<int>(m_pending.size()));

        for (int i = 0; i < uncachedPaths.size(); ++i) {
            const QString key = uncachedPaths.at(i) + QLatin1Char('|') + QString::number(sizeKey);

            if (m_pending.contains(key))
                continue;
            // A worker is on it already: it will deliver (even under a stale
            // epoch) — unless we are urgent and no urgent task holds it, or
            // the urgent holder is stale and has GIVEN UP the full read
            // (header): then the full is ours. A stale holder that has not
            // decided yet is noted (rejoinWanted) and re-requests the key
            // itself if it gives up — most stale tasks deliver the full
            // regardless, and re-reading all of them would double a wave.
            const auto inProgress = m_inProgress.find(key);
            if (inProgress != m_inProgress.end()) {
                if (!forceQueue)
                    continue;
                if (inProgress->urgent > 0 && !inProgress->gaveUp) {
                    if (inProgress->urgentEpoch != epochNow)
                        inProgress->rejoinWanted = true;
                    continue;
                }
                inProgress->gaveUp = false;   // joining: the key has a live holder again
            }

            if (!forceQueue && available <= 0)
                return false;

            m_pending.insert(key);
            taskPaths.append(uncachedPaths.at(i));
            taskIsVideos.append(uncachedIsVideos.at(i));
            if (!forceQueue)
                --available;
            if (forceQueue) {
                // Urgent read claim (header): from here on background
                // readers yield until this item's read is through.
                const bool isVideo = uncachedIsVideos.at(i);
                if (!m_urgentClaims.contains(key)) {
                    m_urgentClaims.insert(key, isVideo);
                    (isVideo ? MediaReadGate::videoInstance() : MediaReadGate::instance())
                        .addUrgentOutstanding(1);
                }
                m_urgentOpen.insert(key);
            }
        }
        if (forceQueue && !taskPaths.isEmpty()) {
            // The wave's size is what is open NOW (the cancelled wave's
            // queued keys are gone, its running items still count) — not a
            // sum over overlapping waves.
            m_urgentWaveSize = m_urgentOpen.size();
            TRACE_SLIDE("loader urgent wave n=%d claims=%d open=%d", int(taskPaths.size()),
                        int(m_urgentClaims.size()), int(m_urgentOpen.size()));
        }
    }

    if (taskPaths.isEmpty())
        return true;

    // The visible wave is I/O-bound and goes through MediaReadGate anyway:
    // splitting it across all workers only makes 12 threads race for 2
    // read slots, serving the screen in random order and sending the disk
    // head all over the directory. As many chunks as read slots keeps the
    // reads in display order (top to bottom, files mostly contiguous on
    // disk). Background chunks still use every worker.
    const int sliceCap = forceQueue ? MediaReadGate::instance().slotCount() : m_workerCount;
    const int workerSlices = qMax(1, qMin(sliceCap, int(taskPaths.size())));
    const int basePerSlice = taskPaths.size() / workerSlices;
    const int extra = taskPaths.size() % workerSlices;

    const quint64 epoch = epochNow;

    int offset = 0;
    for (int slice = 0; slice < workerSlices; ++slice) {
        const int count = basePerSlice + (slice < extra ? 1 : 0);
        if (count <= 0)
            continue;

        auto* task = new ChunkThumbnailTask(epoch,
            taskPaths.mid(offset, count),
            taskIsVideos.mid(offset, count),
            requestSize, acceptKey, this,
            false /*exifOnly*/, forceQueue /*urgent: the visible wave*/);
        task->setAutoDelete(true);
        // Urgent chunks on their own pool (header): they must never queue
        // behind background workers parked at the read gate.
        (forceQueue ? m_urgentPool : m_pool).start(task, priority - slice);
        offset += count;
    }

    return true;
}

bool ThumbnailLoader::requestExifPrefetch(const QStringList& filePaths,
                                          const QList<bool>& isVideos,
                                          int priority)
{
    if (filePaths.isEmpty())
        return true;

    auto& cache = ThumbnailCache::instance();

    QStringList taskPaths;
    QList<bool> taskIsVideos;
    QStringList alreadyCachedPaths;

    {
        QMutexLocker lk(&m_mutex);
        int available = qMax(0, m_maxPendingJobs - static_cast<int>(m_pending.size()));

        for (int i = 0; i < filePaths.size(); ++i) {
            const QString& fp = filePaths.at(i);
            const bool isVideo = isVideos.at(i);

            if (isVideo) continue;

            const QString key = fp + QLatin1String("|exif");
            if (m_pending.contains(key) || m_inProgress.contains(key))
                continue;

            if (cache.hasSmall(fp)) {
                alreadyCachedPaths.append(fp);
                continue;
            }

            if (isKnownExifMiss(fp))
                continue;

            if (available <= 0)
                continue;

            m_pending.insert(key);
            taskPaths.append(fp);
            taskIsVideos.append(false);
            --available;
        }
    }

    if (!alreadyCachedPaths.isEmpty()) {
        QMetaObject::invokeMethod(this,
            [this, alreadyCachedPaths]() {
                emit thumbnailReady(alreadyCachedPaths);
            }, Qt::QueuedConnection);
    }

    if (taskPaths.isEmpty())
        return !alreadyCachedPaths.isEmpty();

    const int workerSlices = qMax(1, qMin(m_workerCount, taskPaths.size()));
    const int basePerSlice = taskPaths.size() / workerSlices;
    const int extra = taskPaths.size() % workerSlices;

    const quint64 epoch = m_cancelEpoch.load(std::memory_order_relaxed);

    int offset = 0;
    for (int slice = 0; slice < workerSlices; ++slice) {
        const int count = basePerSlice + (slice < extra ? 1 : 0);
        if (count <= 0)
            continue;

        auto* task = new ChunkThumbnailTask(epoch,
            taskPaths.mid(offset, count),
            taskIsVideos.mid(offset, count),
            m_thumbSize, 0, this, true /*exifOnly*/);
        task->setAutoDelete(true);
        m_pool.start(task, priority - slice);
        offset += count;
    }

    return true;
}

void ThumbnailLoader::cancelAll()
{
    m_cancelEpoch.fetch_add(1, std::memory_order_relaxed);
    QMutexLocker lk(&m_mutex);
    dropPendingUrgentClaimsLocked();
    m_pending.clear();
    m_pool.clear();
    m_urgentPool.clear();
    // m_processPool is NOT cleared: its runnables hold items that are in
    // progress (beginItem done) and must deliver and release their keys.
}

void ThumbnailLoader::cancelPending()
{
    m_cancelEpoch.fetch_add(1, std::memory_order_relaxed);
    QMutexLocker lk(&m_mutex);
    m_pool.clear();
    m_urgentPool.clear();
    dropPendingUrgentClaimsLocked();
    m_pending.clear();
}

void ThumbnailLoader::clearQueue()
{
    QMutexLocker lk(&m_mutex);
    m_pool.clear();
    m_urgentPool.clear();
    dropPendingUrgentClaimsLocked();
    m_pending.clear();
}

void ThumbnailLoader::dropUrgentClaimLocked(const QString& key)
{
    const auto it = m_urgentClaims.constFind(key);
    if (it == m_urgentClaims.constEnd())
        return;
    const bool isVideo = it.value();
    m_urgentClaims.erase(it);
    (isVideo ? MediaReadGate::videoInstance() : MediaReadGate::instance())
        .removeUrgentOutstanding(1);
    if (m_urgentClaims.isEmpty())
        TRACE_SLIDE("loader urgent wave drained");
}

void ThumbnailLoader::closeUrgentOpenLocked(const QString& key)
{
    if (!m_urgentOpen.remove(key) || !m_urgentOpen.isEmpty())
        return;
    TRACE_SLIDE("loader urgent wave done n=%d", m_urgentWaveSize);
    m_urgentWaveSize = 0;
    emit urgentWaveDone();   // queued receivers only (header)
}

void ThumbnailLoader::dropPendingUrgentClaimsLocked()
{
    // Only the claims of items still QUEUED go: a running task's current
    // item is not in m_pending any more (beginItem) and keeps its claim
    // until the task ends it — it will deliver (header). The same keys
    // leave the wave's open set: no worker will ever pick them up.
    if (m_urgentClaims.isEmpty() && m_urgentOpen.isEmpty())
        return;
    for (const QString& key : m_pending) {
        dropUrgentClaimLocked(key);
        closeUrgentOpenLocked(key);
    }
}

void ThumbnailLoader::urgentReadDone(const QString& key)
{
    QMutexLocker lk(&m_mutex);
    const auto it = m_inProgress.constFind(key);
    if (it != m_inProgress.constEnd() && it->urgent > 1)
        return;   // another urgent task still reads this key (removePending)
    dropUrgentClaimLocked(key);
}

void ThumbnailLoader::notifyBatchReady(const QStringList& filePaths)
{
    QMetaObject::invokeMethod(this,
        [this, filePaths]() {
            emit thumbnailReady(filePaths);
        }, Qt::QueuedConnection);
}

void ThumbnailLoader::notifyWaveReady(const QStringList& filePaths)
{
    QMetaObject::invokeMethod(this,
        [this, filePaths]() {
            emit waveThumbnailReady(filePaths);
        }, Qt::QueuedConnection);
}

void ThumbnailLoader::notifyBatchFailed(const QStringList& filePaths)
{
    QMetaObject::invokeMethod(this,
        [this, filePaths]() {
            emit thumbnailFailed(filePaths);
        }, Qt::QueuedConnection);
}

void ThumbnailLoader::beginItem(const QString& key, bool urgent, quint64 epoch)
{
    QMutexLocker lk(&m_mutex);
    m_pending.remove(key);
    InProgress& ip = m_inProgress[key];
    (urgent ? ip.urgent : ip.background)++;
    if (urgent)
        ip.urgentEpoch = epoch;   // the newest urgent holder's epoch
}

void ThumbnailLoader::removePending(const QString& key, bool urgent)
{
    QMutexLocker lk(&m_mutex);
    m_pending.remove(key);
    auto it = m_inProgress.find(key);
    // Claim and open entry are per KEY; when a second urgent task has
    // joined the key (stale holder + the wave that replaced it), the first
    // one's exit must leave them to the one still working.
    if (urgent && !(it != m_inProgress.end() && it->urgent > 1)) {
        dropUrgentClaimLocked(key);
        closeUrgentOpenLocked(key);
    }
    if (it == m_inProgress.end())
        return;
    int& n = urgent ? it->urgent : it->background;
    if (n > 0)
        --n;
    // The entry goes only with the LAST task on the key (header)
    if (it->urgent <= 0 && it->background <= 0)
        m_inProgress.erase(it);
}

bool ThumbnailLoader::isKnownExifMiss(const QString& path) const
{
    QMutexLocker lk(&m_exifMissMutex);
    return m_exifMisses.contains(path);
}

bool ThumbnailLoader::exifMissStillValid(const QString& path)
{
    ExifMissStamp stamp;
    {
        QMutexLocker lk(&m_exifMissMutex);
        auto it = m_exifMisses.constFind(path);
        if (it == m_exifMisses.constEnd())
            return false;
        stamp = *it;
    }
    const QFileInfo fi(path);   // stat only, outside the lock
    if (fi.exists() && fi.lastModified().toMSecsSinceEpoch() == stamp.mtimeMs
        && fi.size() == stamp.size)
        return true;
    QMutexLocker lk(&m_exifMissMutex);
    m_exifMisses.remove(path);
    return false;
}

void ThumbnailLoader::recordExifMiss(const QString& path)
{
    const QFileInfo fi(path);
    if (!fi.exists())
        return;   // unreadable/vanished: not a property of the content
    const ExifMissStamp stamp{fi.lastModified().toMSecsSinceEpoch(), fi.size()};
    QMutexLocker lk(&m_exifMissMutex);
    m_exifMisses.insert(path, stamp);
}

void ThumbnailLoader::onThumbnailCompleted(const QStringList& /*filePaths*/)
{
    // Pending entries are already removed by workers via removePending().
    // This slot exists for any future post-delivery bookkeeping.
}

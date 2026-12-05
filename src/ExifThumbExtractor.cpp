#include "ExifThumbExtractor.h"

#include <QElapsedTimer>
#include <QFile>
#include <cstring>

#include "MediaReadGate.h"
#include "exiflite.h"

// Adapter between the Qt-side readers and the plain-C exiflite parser: owns
// the file handle and the read slot, feeds the parser the 64 KB header plus
// a read callback for what lies beyond, and maps the C result onto
// ExifThumbResult / MetadataTags. All JPEG knowledge lives in exiflite.c.

namespace {

constexpr qint64 kFirstRead  = 64 * 1024;          // the header read
constexpr qint64 kMaxPrefix  = 1024 * 1024;        // sequential growth cap
constexpr size_t kTagBufCap  = 16 * 1024;          // dc:subject + IPTC keywords, UTF-8

// The file prefix the parser works on. exiflite gets the first 64 KB as its
// buffer and asks the callback for anything beyond; the callback does NOT
// seek-read those few bytes but extends the prefix sequentially (next chunk
// = current size, i.e. 64 → 128 → 256 → 512 KB → 1 MB) and serves from it.
// Phone JPEGs put the SOF behind ~100 KB of vendor APPn blobs: the old
// per-segment seeks (`extra=6..12` four-byte reads per file) cost more on
// a disk than the header read itself; one sequential 64 KB append does not.
// Requests beyond the cap fall back to a direct read (counted too).
struct PrefixReader {
    QFile*     file;
    QByteArray buf;
    int        reads = 0;   // file reads beyond the first chunk
    qint64     bytes = 0;   // bytes read in total
    qint64     readNs = 0;  // wall time of those further reads (diagnostics)

    // Grow the prefix until it covers [0, end) or EOF / cap stops it.
    void grow(qint64 end)
    {
        while (buf.size() < end && buf.size() < kMaxPrefix) {
            const qint64 chunk = qMax<qint64>(kFirstRead, buf.size());
            const qint64 want = qMin(qMax(chunk, end - buf.size()), kMaxPrefix - buf.size());
            QElapsedTimer t;
            t.start();
            if (!file->seek(buf.size()))
                return;
            const QByteArray more = file->read(want);
            readNs += t.nsecsElapsed();
            ++reads;
            bytes += more.size();
            if (more.isEmpty())
                return;
            buf.append(more);
            if (more.size() < want)
                return;   // EOF
        }
    }

    // Reads [offset, offset+len) into dst; false on a short read.
    bool readAt(qint64 offset, char* dst, qint64 len)
    {
        const qint64 end = offset + len;
        if (end > buf.size() && end <= kMaxPrefix)
            grow(end);
        if (end <= buf.size()) {
            memcpy(dst, buf.constData() + offset, size_t(len));
            return true;
        }
        QElapsedTimer t;
        t.start();
        if (!file->seek(offset))
            return false;
        const qint64 n = file->read(dst, len);
        readNs += t.nsecsElapsed();
        ++reads;
        bytes += qMax<qint64>(0, n);
        return n == len;
    }
};

size_t readAtPrefix(void* user, uint64_t offset, void* buf, size_t len)
{
    auto* r = static_cast<PrefixReader*>(user);
    return r->readAt(qint64(offset), static_cast<char*>(buf), qint64(len)) ? len : 0;
}

QStringList unpackTags(const char* p, int count)
{
    QStringList out;
    out.reserve(count);
    for (int i = 0; i < count; ++i) {
        const QString v = QString::fromUtf8(p).trimmed();
        if (!v.isEmpty())
            out.append(v);
        p += strlen(p) + 1;
    }
    return out;
}

ExifThumbResult readExif(const QString& filePath, bool urgent, bool wantThumb)
{
    ExifThumbResult result;
    exiflite qi{};
    char tagbuf[kTagBufCap];
    QFile file(filePath);
    PrefixReader prefix{&file};

    {
        const MediaReadSlot slot(urgent);   // storage access only, see MediaReadGate.h
        result.waitMs = slot.waitMs();
        QElapsedTimer timer;
        timer.start();
        if (!file.open(QIODevice::ReadOnly))
            return result;
        prefix.buf = file.read(kFirstRead);
        prefix.bytes = prefix.buf.size();
        result.readMs = timer.elapsed();

        // Parse while the file is open: the parser sees the 64 KB header as
        // its buffer; segment headers and segments past it (SOF sits there
        // on phone JPEGs) come through the callback, which grows the prefix.
        // The parser's own buffer pointer stays valid: QByteArray::append
        // may reallocate, but exiflite only reads [0, 64 KB) through it.
        timer.restart();
        const QByteArray header = prefix.buf;   // shared, not copied, until grow()
        exiflite_parse(reinterpret_cast<const uint8_t*>(header.constData()),
                        size_t(header.size()), readAtPrefix, &prefix,
                        tagbuf, sizeof tagbuf, &qi);
        if (wantThumb && qi.thumb_length) {
            const qint64 off = qint64(qi.thumb_offset);
            const qint64 len = qi.thumb_length;
            result.data.resize(int(len));
            if (!prefix.readAt(off, result.data.data(), len))
                result.data.clear();
            // A thumbnail must itself be a JPEG (the previous parser's rule)
            if (result.data.size() < 2 || quint8(result.data[0]) != 0xFF
                || quint8(result.data[1]) != 0xD8)
                result.data.clear();
        }
        // parse= is the parser's own time: the callback reads happen inside
        // exiflite_parse (and the thumbnail fetch), so their wall time is
        // taken out again and reported as readx= — a Nikon header that needs
        // 256 KB showed "parse=2-3ms" that was all disk.
        result.parseUs = (timer.nsecsElapsed() - prefix.readNs) / 1000;
        result.extraReadMs = prefix.readNs / 1000000;
    }

    result.imageWidth  = int(qi.image_width);
    result.imageHeight = int(qi.image_height);
    if (qi.orientation)
        result.orientation = qi.orientation;
    result.extraReads = prefix.reads;
    result.bytesRead  = prefix.bytes;
    result.metaEndOffset = qint64(qi.meta_end);
    result.sofOffset  = qint64(qi.sof_offset);
    result.metaReason = qi.reason;

    if (qi.state == EXIFLITE_NOT_JPEG)
        return result;   // MetaState::None: the full reader decides

    if (qi.state == EXIFLITE_COMPLETE) {
        // The parser guarantees the raw values; the one thing it cannot
        // judge is whether DateTimeOriginal is a date metadataFromTags
        // accepts. If it is not, the full reader's CreateDate fallback would
        // apply — which the fast path does not have, so hand over.
        if (qi.date_time_original[0]
            && !parseExifDateTime(QString::fromLatin1(qi.date_time_original)).isValid()) {
            result.metaState = ExifThumbResult::MetaState::Incomplete;
            result.metaReason = "DateTimeOriginal not a parseable date";
            return result;
        }
        result.metaState = ExifThumbResult::MetaState::Complete;
        if (qi.date_time_original[0])
            result.metaTags.insert(QStringLiteral("DateTimeOriginal"),
                                   {QString::fromLatin1(qi.date_time_original)});
        if (qi.offset_time_original[0])
            result.metaTags.insert(QStringLiteral("OffsetTimeOriginal"),
                                   {QString::fromLatin1(qi.offset_time_original)});
        const char* p = qi.tags;
        if (qi.subject_count) {
            result.metaTags.insert(QStringLiteral("Subject"), unpackTags(p, qi.subject_count));
            for (int i = 0; i < qi.subject_count; ++i)
                p += strlen(p) + 1;
        }
        if (qi.keyword_count)
            result.metaTags.insert(QStringLiteral("Keywords"), unpackTags(p, qi.keyword_count));
        return result;
    }

    result.metaState = ExifThumbResult::MetaState::Incomplete;
    return result;
}

} // namespace

ExifThumbResult extractExifThumbnail(const QString& filePath, bool urgent)
{
    return readExif(filePath, urgent, true);
}

ExifThumbResult extractExifMetadata(const QString& filePath, bool urgent)
{
    return readExif(filePath, urgent, false);
}

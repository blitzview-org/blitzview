#include "ExifThumbExtractor.h"

#include <QElapsedTimer>
#include <QFile>
#include <iterator>
#include <memory>

#include <exiflite.h>

#include "MediaReadGate.h"

// Adapter between the Qt-side readers and the exiflite library: owns the
// file and the read slot, serves the byte ranges the library asks for, and
// maps the library's per-tag result onto ExifThumbResult / MetadataTags. All
// JPEG knowledge (and the read-ahead policy) lives in exiflite; the rules
// below are BlitzView's own — which slots must be exact, and what
// metadataFromTags needs beyond them.

namespace {

// The request, in slot order. The seven metadata slots are what
// MetadataService asks lexiftool for on a JPEG (kReadTags there) and what
// metadataFromTags reads: the capture time (DateTimeOriginal, then the
// CreationDate / MediaCreateDate / CreateDate fallbacks), its offset, and
// the two tag stores. The rest is for the preview.
enum Slot {
    kDto, kOto, kSubject, kKeywords, kCreateDate, kMediaCreateDate, kCreationDate,
    kOrientation, kWidth, kHeight, kThumb
};
constexpr exiflite_tagid kTags[] = {
    EXIFLITE_DateTimeOriginal, EXIFLITE_OffsetTimeOriginal,
    EXIFLITE_XMP_Subject, EXIFLITE_IPTC_Keywords,
    EXIFLITE_CreateDate, EXIFLITE_MediaCreateDate, EXIFLITE_CreationDate,
    EXIFLITE_Orientation, EXIFLITE_ImageWidth, EXIFLITE_ImageHeight,
    EXIFLITE_ThumbnailImage,
};
constexpr int kMetaSlots = kCreationDate + 1;   // kDto..kCreationDate: decide Complete/Incomplete

struct HandleFree {
    void operator()(exiflite* h) const { exiflite_free(h); }
};
using Handle = std::unique_ptr<exiflite, HandleFree>;

// One handle per thread and request kind: a handle is not thread-safe, the
// library has no global state, and a handle reused for file after file
// keeps its buffers. The thumbnail request is a handle of its own because
// the request (and the BINARY flag) is fixed at creation; the metadata-only
// one never asks for the thumbnail's bytes.
exiflite* handleFor(bool wantThumb)
{
    thread_local Handle meta;
    thread_local Handle thumb;
    Handle& h = wantThumb ? thumb : meta;
    if (!h) {
        const int n = wantThumb ? int(std::size(kTags)) : int(std::size(kTags)) - 1;
        h.reset(exiflite_new(n, kTags, wantThumb ? EXIFLITE_BINARY : 0u));
    }
    return h.get();
}

QString itemText(const exiflite_value& v)
{
    return QString::fromUtf8(v.s, qsizetype(v.len)).trimmed();
}

// The slot's items as BlitzView's MetadataTags values: trimmed, empty items
// dropped (the lexiftool reader in MetadataService does the same).
QStringList items(const exiflite_tag& t)
{
    QStringList out;
    out.reserve(int(t.count));
    for (size_t i = 0; i < t.count; ++i) {
        const QString v = itemText(t.value[i]);
        if (!v.isEmpty())
            out.append(v);
    }
    return out;
}

// A numeric slot (Orientation, ImageWidth/ImageHeight) as an int, from the
// ValueConv form (`exiftool -n`): Orientation's `value` is PrintConv text
// ("Rotate 90 CW"). 0 = absent or not a number.
int numberOf(const exiflite_tag& t)
{
    if (t.count < 1)
        return 0;
    const exiflite_value& v = t.num ? t.num[0] : t.value[0];
    bool ok = false;
    const int n = QByteArray::fromRawData(v.s, qsizetype(v.len)).trimmed().toInt(&ok);
    return ok ? n : 0;
}

ExifThumbResult readExif(const QString& filePath, bool urgent, bool wantThumb)
{
    ExifThumbResult result;
    exiflite* h = handleFor(wantThumb);
    if (!h)
        return result;   // out of memory: MetaState::None, the full reader decides

    QFile file(filePath);
    int rc = EXIFLITE_E_IO;
    {
        const MediaReadSlot slot(urgent);   // storage access only, see MediaReadGate.h
        result.waitMs = slot.waitMs();
        QElapsedTimer timer;
        timer.start();
        if (!file.open(QIODevice::ReadOnly))
            return result;

        // The read loop: the library says which bytes it needs, we read
        // them. The needs are shaped for sequential reading (head first,
        // then continuations with read-ahead; a real jump only for a
        // thumbnail far behind), so a plain seek+read per need is right.
        // A short read is fed as such; read() returning nothing (EOF, or
        // an error) is fed as 0 and the library finishes with what it has.
        // read=/readx= are the file reads, parse= the library calls alone.
        qint64 parseNs = 0;
        qint64 extraNs = 0;
        exiflite_need need;
        QElapsedTimer t;
        t.start();
        rc = exiflite_begin(h, file.size(), &need);
        parseNs += t.nsecsElapsed();
        bool first = true;
        while (rc == EXIFLITE_NEED) {
            t.restart();
            qint64 got = 0;
            if (file.pos() == need.offset || file.seek(need.offset))
                got = qMax<qint64>(0, file.read(static_cast<char*>(need.buf), qint64(need.len)));
            const qint64 readNs = t.nsecsElapsed();
            result.bytesRead += got;
            if (first) {
                result.readMs = readNs / 1000000;
                first = false;
            } else {
                extraNs += readNs;
                ++result.extraReads;
            }
            t.restart();
            rc = exiflite_feed(h, size_t(got), &need);
            parseNs += t.nsecsElapsed();
        }
        result.parseUs = parseNs / 1000;
        result.extraReadMs = extraNs / 1000000;
    }

    const exiflite_info* r = exiflite_result(h);
    const exiflite_diag* d = exiflite_diag_info(h);
    result.metaEndOffset = qint64(d->meta_end);
    result.sofOffset = qint64(d->frame_offset);

    if (rc < 0 || r->state == EXIFLITE_UNSUPPORTED || !r->format
        || qstrcmp(r->format, "JPEG") != 0 || r->ntags < (wantThumb ? kThumb + 1 : kThumb)) {
        // Not a JPEG (or unreadable): MetaState::None, the full reader decides.
        result.metaReason = r->reason;
        return result;
    }
    const exiflite_tag* tags = r->tags;

    // Preview fields, used regardless of exactness (as with the previous
    // parser): a wrong rotation or size hint costs a thumbnail, not data.
    // The dimensions are the SOF's (group File); an ImageWidth answered
    // from elsewhere is not the frame size the loader crops by.
    if (const int o = numberOf(tags[kOrientation]))
        result.orientation = o;
    if (tags[kWidth].group[0] && qstrcmp(tags[kWidth].group[0], "File") == 0
        && tags[kHeight].group[0] && qstrcmp(tags[kHeight].group[0], "File") == 0) {
        result.imageWidth = numberOf(tags[kWidth]);
        result.imageHeight = numberOf(tags[kHeight]);
    }
    if (wantThumb && tags[kThumb].count > 0 && tags[kThumb].value[0].len >= 2) {
        const exiflite_value& v = tags[kThumb].value[0];
        // A thumbnail must itself be a JPEG (the previous parsers' rule)
        if (quint8(v.s[0]) == 0xFF && quint8(v.s[1]) == 0xD8)
            result.data = QByteArray(v.s, qsizetype(v.len));
    }

    // Completeness is decided PER TAG, never by r->state: the thumbnail
    // slot is never exact by design (ExifTool's ThumbnailImage is a binary
    // placeholder), so the overall state is INCOMPLETE whenever it is
    // requested. The seven metadata slots must be exact — present with
    // ExifTool's value, or certainly absent.
    result.metaState = ExifThumbResult::MetaState::Incomplete;
    for (int i = 0; i < kMetaSlots; ++i) {
        if (!tags[i].exact) {
            result.metaReason = tags[i].reason ? tags[i].reason : r->reason;
            return result;
        }
    }

    // BlitzView's own rule on top of exiflite's guarantees: a present
    // DateTimeOriginal must be a date parseExifDateTime understands.
    // (With every date slot exact, metadataFromTags would fall back to the
    // other dates exactly as it does on lexiftool's identical answer; the
    // rule keeps such odd files on the full reader all the same.)
    // DateTimeOriginal ABSENT is fine: CreateDate, MediaCreateDate and
    // CreationDate are exact too, so the fallback sees what lexiftool gives.
    // Keys:AndroidTimeZone, the remaining input of that fallback, is a
    // QuickTime tag lexiftool cannot find in a JPEG.
    const exiflite_tag& dto = tags[kDto];
    if (dto.count > 0 && !parseExifDateTime(itemText(dto.value[0])).isValid()) {
        result.metaReason = "DateTimeOriginal not a parseable date";
        return result;
    }

    result.metaState = ExifThumbResult::MetaState::Complete;
    result.metaReason = nullptr;
    // The slots by the bare names metadataFromTags works on; an absent
    // slot (or one whose items are all empty) gets no entry, as in the
    // lexiftool reader.
    static const struct { Slot slot; const char* name; } kMetaNames[] = {
        {kDto, "DateTimeOriginal"}, {kOto, "OffsetTimeOriginal"},
        {kSubject, "Subject"}, {kKeywords, "Keywords"},
        {kCreateDate, "CreateDate"}, {kMediaCreateDate, "MediaCreateDate"},
        {kCreationDate, "CreationDate"},
    };
    for (const auto& m : kMetaNames) {
        if (tags[m.slot].count == 0)
            continue;
        const QStringList v = items(tags[m.slot]);
        if (!v.isEmpty())
            result.metaTags.insert(QLatin1String(m.name), v);
    }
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

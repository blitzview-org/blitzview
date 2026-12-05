#pragma once

#include <QByteArray>
#include <QString>

#include "MetadataParse.h"

struct ExifThumbResult {
    QByteArray data;       // embedded JPEG thumbnail bytes (empty in metadata-only mode)
    int orientation = 1;   // EXIF orientation tag (1-8), 1 = normal
    int imageWidth  = 0;   // full image width from SOF marker (0 = unknown)
    int imageHeight = 0;   // full image height from SOF marker (0 = unknown)

    // Metadata read in the same pass (the exiflite parser). Complete means
    // taken/tags derived from metaTags are exactly what the full reader
    // would produce and may be cached as such; Incomplete means the header
    // held something the fast parser does not fully understand and the file
    // must go to the full reader; None = not a JPEG (or unreadable).
    enum class MetaState { None, Complete, Incomplete };
    MetaState    metaState = MetaState::None;
    MetadataTags metaTags;          // "DateTimeOriginal", "OffsetTimeOriginal", "Subject", "Keywords"
    const char*  metaReason = nullptr;  // why Incomplete (static text), diagnostics only

    qint64 waitMs = 0;     // diagnostics: queued for a media read slot
    qint64 readMs = 0;     // diagnostics: the first (64 KB) read itself
    qint64 extraReadMs = 0; // diagnostics: the further reads (prefix extensions, thumb)
    qint64 parseUs = 0;    // diagnostics: the parser alone, file reads excluded (microseconds)
    int    extraReads = 0; // diagnostics: file reads beyond the first 64 KB chunk
    qint64 bytesRead = 0;  // diagnostics: bytes read from the file in total
    // Layout diagnostics: where the metadata segments ended (offset of the
    // first DQT/DHT/SOF/... segment) and where the SOF sits; 0 = not reached.
    // Says whether a prefix beyond 64 KB was spent on metadata or only on
    // reaching the dimensions.
    qint64 metaEndOffset = 0;
    qint64 sofOffset = 0;
};

// Extracts the embedded EXIF thumbnail, the image dimensions and the fast
// metadata (capture time, user tags) from a JPEG file without decoding the
// image. Thin adapter over exiflite.h: one 64 KB read under a MediaReadSlot;
// whatever the parser needs beyond that (segment headers, a long metadata
// segment, the SOF, the thumbnail) is fetched by extending the prefix
// SEQUENTIALLY — the next chunk is appended to the buffer, doubling up to
// 1 MB — never by seeking for a few bytes (on a disk a seek costs more than
// the 64 KB read itself; Samsung JPEGs needed ~10 of them for the SOF).
// urgent: the read takes an urgent MediaReadGate slot (visible wave).
ExifThumbResult extractExifThumbnail(const QString& filePath, bool urgent = false);

// Same read path, metadata only: the thumbnail is located but its bytes are
// never fetched or returned (`data` stays empty). For readers that want
// taken/tags without a preview (MetadataService); parity with
// extractExifThumbnail's metaState/metaTags is by construction — one code
// path.
ExifThumbResult extractExifMetadata(const QString& filePath, bool urgent = false);

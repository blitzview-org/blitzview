#pragma once

#include <QByteArray>
#include <QString>

#include "MetadataParse.h"

struct ExifThumbResult {
    QByteArray data;       // embedded JPEG thumbnail bytes (empty in metadata-only mode)
    int orientation = 1;   // EXIF orientation tag (1-8), 1 = normal
    int imageWidth  = 0;   // full image width from SOF marker (0 = unknown)
    int imageHeight = 0;   // full image height from SOF marker (0 = unknown)

    // Metadata read in the same pass (exiflite). Complete means taken/tags
    // derived from metaTags are exactly what the full reader would produce
    // and may be cached as such: the seven metadata slots are exact in
    // exiflite's sense, and a present DateTimeOriginal is parseable.
    // Incomplete means the file must go to the full reader; None = not a
    // JPEG (or unreadable).
    enum class MetaState { None, Complete, Incomplete };
    MetaState    metaState = MetaState::None;
    // "DateTimeOriginal", "OffsetTimeOriginal", "Subject", "Keywords",
    // "CreateDate", "MediaCreateDate", "CreationDate" -- the present ones
    MetadataTags metaTags;
    const char*  metaReason = nullptr;  // why Incomplete (static text), diagnostics only

    qint64 waitMs = 0;     // diagnostics: queued for a media read slot
    qint64 readMs = 0;     // diagnostics: the first read (exiflite's head need, 64 KB)
    qint64 extraReadMs = 0; // diagnostics: the further reads (continuations, thumb)
    qint64 parseUs = 0;    // diagnostics: the exiflite calls alone, file reads excluded (microseconds)
    int    extraReads = 0; // diagnostics: file reads beyond the first
    qint64 bytesRead = 0;  // diagnostics: bytes read from the file in total
    // Layout diagnostics (exiflite_diag_info): where the metadata segments
    // ended (offset of the first DQT/DHT/SOF/... segment) and where the SOF
    // sits; 0 = not reached. Says whether bytes beyond the head were spent
    // on metadata or only on reaching the dimensions.
    qint64 metaEndOffset = 0;
    qint64 sofOffset = 0;
};

// Extracts the embedded EXIF thumbnail, the image dimensions and the fast
// metadata (capture time, user tags) from a JPEG file without decoding the
// image. Thin adapter over the exiflite library: the library asks for the
// byte ranges it needs (the 64 KB head, then sequential continuations with
// read-ahead, a seek only for a far jump), the adapter reads them with QFile
// under ONE MediaReadSlot.
// urgent: the read takes an urgent MediaReadGate slot (visible wave).
ExifThumbResult extractExifThumbnail(const QString& filePath, bool urgent = false);

// Same read path, metadata only: the thumbnail is not requested, its bytes
// are never fetched or returned (`data` stays empty). For readers that want
// taken/tags without a preview (MetadataService); parity with
// extractExifThumbnail's metaState/metaTags is by construction — one code
// path.
ExifThumbResult extractExifMetadata(const QString& filePath, bool urgent = false);

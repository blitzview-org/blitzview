#pragma once

#include <QImage>
#include <QSize>
#include <QString>

#include "MetadataParse.h"

// Format-level metadata of a QuickTime-family container (MP4/MOV/3GP), read
// from the demuxer context that is open for the thumbnail anyway — no second
// pass over the file, no own parser. Complete means the tags are what the
// full reader (lexiftool) reports for this file: creation_time → "CreateDate"
// (UTC instant), com.apple.quicktime.creationdate → "CreationDate",
// com.samsung.android.utc_offset → "AndroidTimeZone", the exported XMP
// packet's dc:subject → "Subject". None means "leave it to the full reader":
// another container, no creation time at all, a track whose creation time
// differs from the movie's (the full reader prefers the track's
// MediaCreateDate), an XMP packet the dc:subject scanner does not fully
// understand, or a demuxer without the export_xmp option.
struct VideoMetaResult {
    enum class State { None, Complete };
    State        state = State::None;
    MetadataTags tags;
    const char*  reason = nullptr;   // why None (static text), diagnostics only
};

// Extract a video thumbnail using FFmpeg libraries directly.
// Much faster than QMediaPlayer (~10-50ms vs 100-3000ms).
// First checks for attached_pic (cover art), then decodes first keyframe.
// Returns a null QImage on failure. With `meta`, the container's metadata
// is read as well (see VideoMetaResult) — filled even when no frame could
// be decoded, as long as the container opened.
QImage extractVideoThumbnail(const QString& filePath, const QSize& targetSize,
                             VideoMetaResult* meta = nullptr);

// Metadata only: opens the container, reads the format-level tags, closes
// it. Same rules as the thumbnail path's `meta`.
VideoMetaResult extractVideoMetadata(const QString& filePath);

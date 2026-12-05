#pragma once

#include <QDateTime>
#include <QHash>
#include <QStringList>
#include <optional>

#include "MediaMetadata.h"

// Tag name (exiftool name without group, e.g. "DateTimeOriginal", "Subject",
// "Keywords", "AndroidTimeZone", "CreationDate", "MediaCreateDate",
// "CreateDate") -> values (list tags carry several entries). Shared by every
// reader that can produce these tag names (MetadataService's lexiftool reads
// today, any further reader next) so the taken/tags semantics live in exactly
// one place (the metadata doc explains the conventions).
using MetadataTags = QHash<QString, QStringList>;

// exiftool timestamps: "YYYY:MM:DD HH:MM:SS" with optional subseconds and
// timezone suffix ("+02:00" / "Z"). Local time when no zone is given.
QDateTime parseExifDateTime(QString s);

// "+0100" / "-0530" / "+01:00" → offset seconds; nullopt when unparseable
std::optional<int> parseTzOffsetSeconds(QString s);

// The wall clock at the capture site, represented as a LOCAL QDateTime —
// the same convention as naive EXIF DateTimeOriginal, so photos and videos
// display and sort consistently.
QDateTime toCaptureWallClock(const QDateTime& instant, int siteOffsetSeconds);

// Derives the capture-site wall clock and the user tags from the raw tags.
// Sets valid = true.
MediaMetadata metadataFromTags(const MetadataTags& tags);

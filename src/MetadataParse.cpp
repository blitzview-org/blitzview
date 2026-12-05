#include "MetadataParse.h"

namespace {

// Single-valued tags are looked up by their first (only) entry.
QString tagValue(const MetadataTags& tags, const char* key)
{
    const QStringList vals = tags.value(QLatin1String(key));
    return vals.isEmpty() ? QString() : vals.first();
}

} // namespace

QDateTime parseExifDateTime(QString s)
{
    s = s.trimmed();
    if (s.isEmpty() || s.startsWith(QLatin1String("0000")))
        return {};

    // Normalize "YYYY:MM:DD" date part to ISO so QDateTime can parse it
    if (s.size() >= 10 && s[4] == QLatin1Char(':') && s[7] == QLatin1Char(':')) {
        s[4] = QLatin1Char('-');
        s[7] = QLatin1Char('-');
    }
    s.replace(QLatin1Char(' '), QLatin1Char('T'));

    QDateTime dt = QDateTime::fromString(s, Qt::ISODateWithMs);
    if (!dt.isValid())
        dt = QDateTime::fromString(s.left(19), Qt::ISODate);
    return dt;
}

std::optional<int> parseTzOffsetSeconds(QString s)
{
    s = s.trimmed().remove(QLatin1Char(':'));
    if (s.size() != 5 || (s[0] != QLatin1Char('+') && s[0] != QLatin1Char('-')))
        return std::nullopt;
    bool okH = false, okM = false;
    const int h = s.mid(1, 2).toInt(&okH);
    const int m = s.mid(3, 2).toInt(&okM);
    if (!okH || !okM)
        return std::nullopt;
    const int secs = h * 3600 + m * 60;
    return (s[0] == QLatin1Char('-')) ? -secs : secs;
}

QDateTime toCaptureWallClock(const QDateTime& instant, int siteOffsetSeconds)
{
    const QDateTime onSite = instant.toOffsetFromUtc(siteOffsetSeconds);
    return QDateTime(onSite.date(), onSite.time());
}

MediaMetadata metadataFromTags(const MetadataTags& tags)
{
    MediaMetadata meta;
    meta.valid = true;

    // Goal: the wall clock AT THE CAPTURE SITE, consistently for photos
    // and videos.
    // Images: DateTimeOriginal is that wall clock by definition (naive).
    // Videos: the QuickTime dates are UTC instants — convert them using
    // the capture-site offset when the phone recorded one:
    //   iPhone:  Keys:CreationDate carries the full local date incl.
    //            offset — its wall clock is what we want.
    //   Android: Keys:AndroidTimeZone ("+0100") + the UTC instant.
    // Without either, fall back to the instant in viewer-local time.
    meta.taken = parseExifDateTime(tagValue(tags, "DateTimeOriginal"));
    if (!meta.taken.isValid()) {
        const QDateTime creation = parseExifDateTime(tagValue(tags, "CreationDate"));
        QDateTime instant;
        for (const char* key : {"MediaCreateDate", "CreateDate"}) {
            instant = parseExifDateTime(tagValue(tags, key));
            if (instant.isValid())
                break;
        }
        const auto siteOffset = parseTzOffsetSeconds(tagValue(tags, "AndroidTimeZone"));

        if (creation.isValid()) {
            // Parsed with OffsetFromUTC spec: date()/time() are the
            // as-written on-site values — exactly the wanted wall clock
            meta.taken = QDateTime(creation.date(), creation.time());
        } else if (instant.isValid() && siteOffset) {
            meta.taken = toCaptureWallClock(instant, *siteOffset);
        } else if (instant.isValid()) {
            // No capture-site clue: the instant shown in viewer-local time,
            // as a LOCAL-NAIVE QDateTime like every other branch. The two
            // readers spell the same instant differently — lexiftool
            // (QuickTimeUTC) as local time with offset "…16:26:44+02:00",
            // FFmpeg as "…14:26:44Z" — and a QDateTime kept in its parsed
            // spec would display date()/time() differently per reader.
            const QDateTime local = instant.toLocalTime();
            meta.taken = QDateTime(local.date(), local.time());
        }
    }

    // AVES convention: XMP dc:subject primary, IPTC keywords merged in
    meta.tags = tags.value(QLatin1String("Subject"));
    const QStringList iptc = tags.value(QLatin1String("Keywords"));
    for (const QString& t : iptc)
        if (!meta.tags.contains(t))
            meta.tags.append(t);

    return meta;
}

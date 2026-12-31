#include "FfmpegThumbExtractor.h"

extern "C" {
#include <libavformat/avformat.h>
#include <libavcodec/avcodec.h>
#include <libswscale/swscale.h>
#include <libavutil/display.h>
#include <libavutil/imgutils.h>
}

#include <QRegularExpression>
#include <QTransform>
#include <cmath>
#include <memory>

#include <exiflite.h>

namespace {

struct ExifliteFree {
    void operator()(exiflite* h) const { exiflite_free(h); }
};

// The handle that reads a video's exported XMP packet for XMP:Subject — one
// per thread (a handle is not thread-safe; the library has no global state),
// created lazily, reused for packet after packet.
exiflite* xmpSubjectHandle()
{
    static constexpr exiflite_tagid kTags[] = { EXIFLITE_XMP_Subject };
    thread_local std::unique_ptr<exiflite, ExifliteFree> h(exiflite_new(1, kTags, 0));
    return h.get();
}

// The format-level metadata (see VideoMetaResult in the header).
void readFormatMetadata(AVFormatContext* fmt, bool xmpExported, VideoMetaResult& meta)
{
    meta.state = VideoMetaResult::State::None;
    meta.tags.clear();

    // Only the QuickTime family: these keys and the UTC convention are its.
    const QByteArray demuxer = fmt->iformat && fmt->iformat->name ? fmt->iformat->name : "";
    if (!demuxer.split(',').contains("mov")) {
        meta.reason = "not a QuickTime-family container";
        return;
    }
    if (!xmpExported) {
        meta.reason = "demuxer did not take export_xmp";
        return;
    }

    auto tag = [](AVDictionary* d, const char* key) -> QString {
        const AVDictionaryEntry* e = av_dict_get(d, key, nullptr, 0);
        return e && e->value ? QString::fromUtf8(e->value) : QString();
    };

    // creation_time: FFmpeg prints the mvhd time as "YYYY-MM-DDTHH:MM:SS.ffffffZ".
    // Pass it on in ISO form (the date parser takes ISO and exiftool's
    // colon form alike); the 6-digit fraction is cut to 3 for QDateTime.
    static const QRegularExpression isoUtc(
        QStringLiteral("^(\\d{4}-\\d{2}-\\d{2}T\\d{2}:\\d{2}:\\d{2})(?:\\.(\\d{1,6}))?Z$"));
    const QString created = tag(fmt->metadata, "creation_time");
    QString createDate;
    if (!created.isEmpty()) {
        const auto m = isoUtc.match(created);
        if (!m.hasMatch()) {
            meta.reason = "creation_time in an unexpected form";
            return;
        }
        createDate = m.captured(1);
        const QString frac = m.captured(2).left(3);
        if (!frac.isEmpty() && frac.toInt() != 0)
            createDate += QLatin1Char('.') + frac;
        createDate += QLatin1Char('Z');
    }

    // The full reader prefers the track's MediaCreateDate (mdhd) over the
    // movie's CreateDate (mvhd). They are the same instant on every file we
    // know; when a track disagrees the fast path cannot know which the full
    // reader would pick first, so it steps aside.
    for (unsigned i = 0; i < fmt->nb_streams; ++i) {
        const QString st = tag(fmt->streams[i]->metadata, "creation_time");
        if (!st.isEmpty() && st != created) {
            meta.reason = "track creation_time differs from the movie's";
            return;
        }
    }

    // iPhone: the on-site wall clock incl. offset, stored as ISO text
    // ("2024-05-01T12:34:56+0200"); exiftool shows it as
    // "2024:05:01 12:34:56+02:00" — rewrite to that exact text so both
    // readers parse identical strings.
    static const QRegularExpression isoOffset(
        QStringLiteral("^(\\d{4})-(\\d{2})-(\\d{2})T(\\d{2}:\\d{2}:\\d{2})(?:\\.\\d+)?([+-])(\\d{2}):?(\\d{2})$"));
    const QString creationdate = tag(fmt->metadata, "com.apple.quicktime.creationdate");
    QString creationDate;
    if (!creationdate.isEmpty()) {
        const auto m = isoOffset.match(creationdate);
        if (!m.hasMatch()) {
            meta.reason = "com.apple.quicktime.creationdate in an unexpected form";
            return;
        }
        creationDate = m.captured(1) + QLatin1Char(':') + m.captured(2) + QLatin1Char(':')
                     + m.captured(3) + QLatin1Char(' ') + m.captured(4)
                     + m.captured(5) + m.captured(6) + QLatin1Char(':') + m.captured(7);
    }

    const QString androidTz = tag(fmt->metadata, "com.samsung.android.utc_offset");

    if (createDate.isEmpty() && creationDate.isEmpty()) {
        meta.reason = "no creation time";
        return;
    }

    QStringList subjects;
    const AVDictionaryEntry* xmp = av_dict_get(fmt->metadata, "xmp", nullptr, 0);
    if (xmp && xmp->value) {
        // The packet is read the way ExifTool reads an .xmp file; Subject
        // must be exact (present with ExifTool's value, or certainly absent)
        // — otherwise the file goes to lexiftool.
        exiflite* h = xmpSubjectHandle();
        const int rc = h ? exiflite_read_mem(h, xmp->value, strlen(xmp->value)) : EXIFLITE_E_NOMEM;
        const exiflite_info* r = h ? exiflite_result(h) : nullptr;
        if (rc < 0 || rc == EXIFLITE_UNSUPPORTED || !r || r->ntags < 1 || !r->tags[0].exact) {
            meta.reason = r && r->ntags > 0 && r->tags[0].reason ? r->tags[0].reason
                                                                   : "XMP not understood";
            return;
        }
        const exiflite_tag& t = r->tags[0];
        for (size_t i = 0; i < t.count; ++i) {
            const QString v = QString::fromUtf8(t.value[i].s, qsizetype(t.value[i].len)).trimmed();
            if (!v.isEmpty())
                subjects.append(v);
        }
    }

    if (!createDate.isEmpty())
        meta.tags.insert(QStringLiteral("CreateDate"), {createDate});
    if (!creationDate.isEmpty())
        meta.tags.insert(QStringLiteral("CreationDate"), {creationDate});
    if (!androidTz.isEmpty())
        meta.tags.insert(QStringLiteral("AndroidTimeZone"), {androidTz.trimmed()});
    if (!subjects.isEmpty())
        meta.tags.insert(QStringLiteral("Subject"), subjects);
    meta.state = VideoMetaResult::State::Complete;
    meta.reason = nullptr;
}

// avformat_open_input with the mov demuxer's export_xmp option (the XMP
// packet of the uuid/XMP_ box then appears as fmt->metadata["xmp"]). Returns
// false when the container did not open. *xmpExported says whether the
// demuxer consumed the option — one that does not know it leaves it in the
// dictionary. The path is UTF-8 on every platform: FFmpeg's file protocol
// converts it to a wide path on Windows itself, so QFile::encodeName (the
// ANSI code page there) would break non-ASCII names.
bool openInput(const QByteArray& pathUtf8, AVFormatContext** fmtCtx, bool* xmpExported)
{
    AVDictionary* opts = nullptr;
    av_dict_set(&opts, "export_xmp", "1", 0);
    const int rc = avformat_open_input(fmtCtx, pathUtf8.constData(), nullptr, &opts);
    *xmpExported = av_dict_get(opts, "export_xmp", nullptr, 0) == nullptr;
    av_dict_free(&opts);
    return rc >= 0;
}

// Display rotation from the stream's display-matrix side data (phone videos
// store portrait orientation this way). Returns the clockwise angle the
// decoded frame must be rotated by for upright display (0/90/180/270).
//
// Two ways to reach the side data, because we must not be tied to one FFmpeg
// version: on Windows the FFmpeg that Qt Multimedia ships is what we link
// against, and its major is whatever the Qt release picked.
int displayRotationCW(const AVStream* stream)
{
#if LIBAVCODEC_VERSION_MAJOR >= 61   // FFmpeg 7.0+
    const AVCodecParameters* codecPar = stream->codecpar;
    const AVPacketSideData* sd = av_packet_side_data_get(
        codecPar->coded_side_data, codecPar->nb_coded_side_data,
        AV_PKT_DATA_DISPLAYMATRIX);
    const uint8_t* data = sd ? sd->data : nullptr;
    const size_t   size = sd ? sd->size : 0;
#else                                // deprecated in 7.0, the only way before
    size_t size = 0;
    const uint8_t* data = av_stream_get_side_data(
        stream, AV_PKT_DATA_DISPLAYMATRIX, &size);
#endif
    if (!data || size < 9 * sizeof(int32_t))
        return 0;

    // av_display_rotation_get returns counterclockwise degrees; players
    // rotate by the negative to display upright
    const double theta = av_display_rotation_get(
        reinterpret_cast<const int32_t*>(data));
    if (std::isnan(theta))
        return 0;

    int cw = static_cast<int>(std::lround(-theta)) % 360;
    if (cw < 0)
        cw += 360;
    return cw;
}

} // namespace

VideoMetaResult extractVideoMetadata(const QString& filePath)
{
    VideoMetaResult meta;
    AVFormatContext* fmtCtx = nullptr;
    bool xmpExported = false;
    if (!openInput(filePath.toUtf8(), &fmtCtx, &xmpExported)) {
        meta.reason = "container did not open";
        return meta;
    }
    // Stream creation times (mdhd) are read by the demuxer's header parse;
    // find_stream_info is not needed for them.
    readFormatMetadata(fmtCtx, xmpExported, meta);
    avformat_close_input(&fmtCtx);
    return meta;
}

QImage extractVideoThumbnail(const QString& filePath, const QSize& targetSize,
                             VideoMetaResult* meta)
{
    const QByteArray pathUtf8 = filePath.toUtf8();

    AVFormatContext* fmtCtx = nullptr;
    bool xmpExported = false;
    if (!openInput(pathUtf8, &fmtCtx, &xmpExported)) {
        if (meta) meta->reason = "container did not open";
        return {};
    }
    if (meta)
        readFormatMetadata(fmtCtx, xmpExported, *meta);

    if (avformat_find_stream_info(fmtCtx, nullptr) < 0) {
        avformat_close_input(&fmtCtx);
        return {};
    }

    // Check for attached_pic (cover art) first — instant extraction
    for (unsigned i = 0; i < fmtCtx->nb_streams; ++i) {
        if (fmtCtx->streams[i]->disposition & AV_DISPOSITION_ATTACHED_PIC) {
            const AVPacket& pkt = fmtCtx->streams[i]->attached_pic;
            if (pkt.size > 0) {
                QImage img;
                if (img.loadFromData(pkt.data, pkt.size)) {
                    avformat_close_input(&fmtCtx);
                    if (img.size() != targetSize)
                        img = img.scaled(targetSize, Qt::KeepAspectRatio, Qt::SmoothTransformation);
                    return img;
                }
            }
        }
    }

    // Find video stream
    int videoIdx = -1;
    for (unsigned i = 0; i < fmtCtx->nb_streams; ++i) {
        if (fmtCtx->streams[i]->codecpar->codec_type == AVMEDIA_TYPE_VIDEO) {
            videoIdx = static_cast<int>(i);
            break;
        }
    }

    if (videoIdx < 0) {
        avformat_close_input(&fmtCtx);
        return {};
    }

    AVCodecParameters* codecPar = fmtCtx->streams[videoIdx]->codecpar;
    const AVCodec* codec = avcodec_find_decoder(codecPar->codec_id);
    if (!codec) {
        avformat_close_input(&fmtCtx);
        return {};
    }

    AVCodecContext* codecCtx = avcodec_alloc_context3(codec);
    if (!codecCtx) {
        avformat_close_input(&fmtCtx);
        return {};
    }

    avcodec_parameters_to_context(codecCtx, codecPar);
    if (avcodec_open2(codecCtx, codec, nullptr) < 0) {
        avcodec_free_context(&codecCtx);
        avformat_close_input(&fmtCtx);
        return {};
    }

    const int rotationCW = displayRotationCW(fmtCtx->streams[videoIdx]);

    AVPacket* pkt = av_packet_alloc();
    AVFrame* frame = av_frame_alloc();
    QImage result;

    // Read packets until we decode a frame
    while (av_read_frame(fmtCtx, pkt) >= 0) {
        if (pkt->stream_index != videoIdx) {
            av_packet_unref(pkt);
            continue;
        }

        if (avcodec_send_packet(codecCtx, pkt) >= 0) {
            if (avcodec_receive_frame(codecCtx, frame) >= 0) {
                // Got a frame — convert to RGB
                const int srcW = frame->width;
                const int srcH = frame->height;
                const int dstW = targetSize.width();
                const int dstH = targetSize.height();

                // Compute aspect-correct target size
                double scale = qMin(static_cast<double>(dstW) / srcW,
                                    static_cast<double>(dstH) / srcH);
                int outW = qMax(1, static_cast<int>(srcW * scale));
                int outH = qMax(1, static_cast<int>(srcH * scale));

                SwsContext* swsCtx = sws_getContext(
                    srcW, srcH, static_cast<AVPixelFormat>(frame->format),
                    outW, outH, AV_PIX_FMT_RGB24,
                    SWS_BILINEAR, nullptr, nullptr, nullptr);

                if (swsCtx) {
                    QImage img(outW, outH, QImage::Format_RGB888);
                    uint8_t* dstData[1] = { img.bits() };
                    int dstLinesize[1] = { static_cast<int>(img.bytesPerLine()) };
                    sws_scale(swsCtx, frame->data, frame->linesize, 0, srcH,
                              dstData, dstLinesize);
                    sws_freeContext(swsCtx);
                    result = img;
                }

                av_packet_unref(pkt);
                break;
            }
        }
        av_packet_unref(pkt);
    }

    av_frame_free(&frame);
    av_packet_free(&pkt);
    avcodec_free_context(&codecCtx);
    avformat_close_input(&fmtCtx);

    if (!result.isNull() && rotationCW != 0)
        result = result.transformed(QTransform().rotate(rotationCW));

    return result;
}

/* exiflite — a fast, read-only JPEG metadata pre-pass in plain C.
 *
 * Reads what a media browser needs from a JPEG header without decoding the
 * image and, in the common case, without touching the file beyond the bytes
 * the caller already has:
 *
 *   - the embedded EXIF thumbnail (IFD1 JPEGInterchangeFormat/-Length),
 *   - Orientation, the SOF image dimensions,
 *   - DateTimeOriginal and OffsetTimeOriginal (Exif sub-IFD),
 *   - user tags: XMP dc:subject items and IPTC 2:25 Keywords.
 *
 * It is NOT a metadata library and never guesses. The result carries a
 * completeness state: COMPLETE means the values are exactly what a full
 * reader (exiftool/lexiftool) would report for these tags, INCOMPLETE means
 * the parser saw something it does not fully understand (a truncated or
 * malformed segment, Extended XMP, an unusual XMP form, an undeclared IPTC
 * character set, ...) and the caller must use the full reader instead.
 * The rules behind COMPLETE are deliberately strict; relaxing one needs a
 * parity test against the full reader on a real corpus.
 *
 * Portability: this file pair has no dependencies beyond the C standard
 * library (malloc/free for a scratch buffer, memcpy, memcmp). It is meant to
 * be shared verbatim between projects, so keep it free of any framework
 * includes and keep the interface to plain C types.
 *
 * Usage: the caller hands over the first bytes of the file (typically 64 KB)
 * plus a read callback for bytes beyond that buffer. The parser walks the
 * JPEG segment chain from SOI to SOS; segments inside the buffer are parsed
 * in place, a metadata segment that extends beyond it is fetched with ONE
 * read_at call (into a malloc'd scratch buffer), and segment headers beyond
 * the buffer cost one small read each. Without a callback, anything beyond
 * the buffer makes the result INCOMPLETE.
 */
#ifndef EXIFLITE_H
#define EXIFLITE_H

#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/* Reads up to `len` bytes at absolute file `offset` into `buf`; returns the
 * number of bytes read (fewer than `len` = short read, treated as a
 * failure). `user` is the opaque pointer given to exiflite_parse(). */
typedef size_t (*exiflite_read_fn)(void* user, uint64_t offset, void* buf, size_t len);

enum {
    EXIFLITE_NOT_JPEG   = 0,   /* no SOI marker: not a JPEG file at all   */
    EXIFLITE_INCOMPLETE = 1,   /* parsed what it could; values NOT final  */
    EXIFLITE_COMPLETE   = 2    /* values are authoritative                */
};

/* Error codes of exiflite_xmp_subjects(). */
enum {
    EXIFLITE_XMP_OK        = 0,
    EXIFLITE_XMP_MALFORMED = -1,   /* not well-formed, or a form not handled */
    EXIFLITE_XMP_EXTENDED  = -2,   /* xmpNote:HasExtendedXMP present         */
    EXIFLITE_XMP_NOSPACE   = -3    /* output buffer too small                */
};

typedef struct exiflite {
    int         state;              /* EXIFLITE_NOT_JPEG/INCOMPLETE/COMPLETE */
    const char* reason;             /* static text: why INCOMPLETE, else NULL */

    /* Preview. thumb_offset/thumb_length locate the embedded JPEG thumbnail
     * in the FILE (0/0 = none). It may lie partly or wholly beyond the
     * caller's buffer — check against the buffer length before using it in
     * place. Its first two bytes are not verified here. */
    uint64_t    thumb_offset;
    uint32_t    thumb_length;
    int         orientation;        /* EXIF Orientation as stored, 0 = absent */
    uint32_t    image_width;        /* from the first SOF marker, 0 = none    */
    uint32_t    image_height;

    /* Taken. ASCII as stored, truncated at the first NUL, ASCII whitespace
     * trimmed; empty = absent. */
    char        date_time_original[32];
    char        offset_time_original[32];

    /* Tags: NUL-terminated UTF-8 strings packed back to back in the caller's
     * buffer — first the XMP dc:subject items in document order, then the
     * IPTC Keywords. tags_len counts all bytes including the NULs. */
    const char* tags;
    size_t      tags_len;
    int         subject_count;
    int         keyword_count;

    /* Diagnostics */
    int         reads;              /* read_at calls made                    */
    int         has_exif;           /* an "Exif\0\0" APP1 segment was seen   */
    int         has_xmp;            /* a standard XMP APP1 segment was seen  */
    int         has_iptc;           /* an APP13 "Photoshop 3.0" segment seen */
    /* Layout: file offset of the first frame segment (DQT/DHT/DAC/DRI/SOF/
     * SOS — where the run of APPn/COM metadata segments ended) and of the
     * SOF marker; 0 = not reached. Tells how far a reader has to go for
     * the metadata alone versus for the dimensions. */
    uint64_t    meta_end;
    uint64_t    sof_offset;
} exiflite;

/* Parses the JPEG whose first `len` bytes are in `buf`. `tagbuf`/`tagcap`
 * receive the tag strings (see exiflite.tags). Returns out->state. Never
 * fails hard: on any problem the state is INCOMPLETE and `reason` says why;
 * the preview fields are filled as far as they were parsed regardless. */
int exiflite_parse(const uint8_t* buf, size_t len,
                    exiflite_read_fn read_at, void* user,
                    char* tagbuf, size_t tagcap,
                    exiflite* out);

/* The dc:subject items of one XMP packet (rdf:Bag or rdf:Seq of rdf:li),
 * for callers that get an XMP packet from elsewhere (e.g. an MP4 demuxer).
 * Items are written NUL-terminated into `out`, *count receives their number
 * and *out_len the bytes used. Returns EXIFLITE_XMP_OK or an error code —
 * on error nothing about the packet should be trusted. */
int exiflite_xmp_subjects(const char* xmp, size_t len,
                           char* out, size_t cap,
                           int* count, size_t* out_len);

#ifdef __cplusplus
}
#endif

#endif /* EXIFLITE_H */

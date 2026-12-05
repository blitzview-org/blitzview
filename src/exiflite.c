/* exiflite — fast JPEG metadata pre-pass. See exiflite.h for the contract.
 *
 * Structure:
 *   1. byte helpers, the output tag buffer
 *   2. XMP scanner: a minimal, namespace-aware XML tokenizer that extracts
 *      the rdf:li items of dc:subject and refuses everything it does not
 *      fully understand
 *   3. IPTC (APP13 / Photoshop IRB 0x0404) Keywords
 *   4. TIFF/EXIF walk: IFD0 -> Exif sub-IFD (dates), IFD1 (thumbnail)
 *   5. the JPEG segment walk that ties it together
 *
 * Every "this is unusual" branch ends in fail(), which records the first
 * reason and makes the result INCOMPLETE. The preview fields (dims,
 * orientation, thumbnail) stay usable regardless of the state.
 */
#include "exiflite.h"

#include <stdlib.h>
#include <string.h>

/* ------------------------------------------------------------------ 1 --- */

static uint16_t be16(const uint8_t* p) { return (uint16_t)((p[0] << 8) | p[1]); }
static uint32_t be32(const uint8_t* p)
{
    return ((uint32_t)p[0] << 24) | ((uint32_t)p[1] << 16) | ((uint32_t)p[2] << 8) | p[3];
}
static uint16_t rd16(const uint8_t* p, int be)
{
    return be ? be16(p) : (uint16_t)((p[1] << 8) | p[0]);
}
static uint32_t rd32(const uint8_t* p, int be)
{
    return be ? be32(p)
              : (((uint32_t)p[3] << 24) | ((uint32_t)p[2] << 16) | ((uint32_t)p[1] << 8) | p[0]);
}

static int is_ws(int c) { return c == ' ' || c == '\t' || c == '\n' || c == '\r'; }

/* Copies src[0..n) into dst (capacity cap), truncating at the first NUL
 * (EXIF ASCII values carry a terminating NUL) and trimming ASCII whitespace.
 * Returns -1 when the trimmed value does not fit. */
static int copy_trimmed(char* dst, size_t cap, const uint8_t* src, size_t n)
{
    size_t i, b = 0;
    for (i = 0; i < n && src[i] != 0; ++i) {}
    n = i;
    while (b < n && is_ws(src[b])) ++b;
    while (n > b && is_ws(src[n - 1])) --n;
    if (n - b + 1 > cap)
        return -1;
    memcpy(dst, src + b, n - b);
    dst[n - b] = 0;
    return 0;
}

/* Validates a UTF-8 byte sequence (no overlongs, no surrogates, <= U+10FFFF). */
static int utf8_valid(const uint8_t* s, size_t n)
{
    size_t i = 0;
    while (i < n) {
        uint8_t c = s[i];
        size_t k;
        uint32_t cp, min;
        if (c < 0x80) { ++i; continue; }
        if ((c & 0xE0) == 0xC0) { k = 1; cp = c & 0x1F; min = 0x80; }
        else if ((c & 0xF0) == 0xE0) { k = 2; cp = c & 0x0F; min = 0x800; }
        else if ((c & 0xF8) == 0xF0) { k = 3; cp = c & 0x07; min = 0x10000; }
        else return 0;
        if (i + k >= n) return 0;
        for (size_t j = 1; j <= k; ++j) {
            if ((s[i + j] & 0xC0) != 0x80) return 0;
            cp = (cp << 6) | (s[i + j] & 0x3F);
        }
        if (cp < min || cp > 0x10FFFF || (cp >= 0xD800 && cp <= 0xDFFF)) return 0;
        i += k + 1;
    }
    return 1;
}

/* Output buffer for the NUL-separated tag strings. */
typedef struct {
    char*  buf;
    size_t cap;
    size_t len;
    int    overflow;
} tagbuf;

static int tb_put(tagbuf* t, const char* s, size_t n)
{
    if (t->len + n > t->cap) { t->overflow = 1; return -1; }
    memcpy(t->buf + t->len, s, n);
    t->len += n;
    return 0;
}

static int tb_putc(tagbuf* t, char c) { return tb_put(t, &c, 1); }

/* Trims ASCII whitespace off the open item [start, len) in place; returns
 * its length afterwards. */
static size_t tb_trim_item(tagbuf* t, size_t start)
{
    size_t b = start, e = t->len;
    while (b < e && is_ws((unsigned char)t->buf[b])) ++b;
    while (e > b && is_ws((unsigned char)t->buf[e - 1])) --e;
    if (b > start)
        memmove(t->buf + start, t->buf + b, e - b);
    t->len = start + (e - b);
    return e - b;
}

static void reverse_bytes(char* a, char* b)
{
    for (--b; a < b; ++a, --b) { char t = *a; *a = *b; *b = t; }
}

/* Rotates [start, end) so that the block [mid, end) comes first. Used when
 * an IPTC segment precedes the XMP segment in the file: the output contract
 * is subjects first, keywords second. */
static void tb_rotate(tagbuf* t, size_t start, size_t mid, size_t end)
{
    reverse_bytes(t->buf + start, t->buf + mid);
    reverse_bytes(t->buf + mid, t->buf + end);
    reverse_bytes(t->buf + start, t->buf + end);
}

/* ------------------------------------------------------------------ 2 --- */

/* XMP scanner. Handles exactly the well-formed subset XMP packets use:
 * processing instructions, comments, CDATA, start/end/empty tags with
 * quoted attributes, the five predefined entities and numeric character
 * references, xmlns declarations with prefix scoping. Anything else is a
 * MALFORMED result. Element/attribute names are resolved to (namespace URI,
 * local name) so a packet that declares the Dublin Core namespace under a
 * prefix other than "dc" is read correctly. */

#define XS_DEPTH 64
#define XS_NS    128
#define XS_ATTRS 64

static const char kNsDc[]  = "http://purl.org/dc/elements/1.1/";
static const char kNsRdf[] = "http://www.w3.org/1999/02/22-rdf-syntax-ns#";

typedef struct { const char* p; size_t n; } xspan;

static int span_eq(xspan a, const char* lit)
{
    size_t n = strlen(lit);
    return a.n == n && memcmp(a.p, lit, n) == 0;
}
static int span_eq2(xspan a, xspan b) { return a.n == b.n && memcmp(a.p, b.p, a.n) == 0; }

typedef struct { xspan prefix, uri; } xs_ns;
typedef struct { xspan name, value; } xs_attr;

enum { K_OTHER = 0, K_SUBJECT, K_CONTAINER, K_LI };

typedef struct {
    const char* e;                 /* end of input */
    xs_ns  ns[XS_NS];
    int    nns;
    int    ns_mark[XS_DEPTH];      /* nns before the element's own decls */
    unsigned char kind[XS_DEPTH];
    xspan  ename[XS_DEPTH];        /* qualified name, for end-tag matching */
    int    depth;
    int    subjects;               /* dc:subject elements seen */
    int    in_li;
    size_t li_start;
    tagbuf* tb;
    int    count;
    int    err;                    /* first EXIFLITE_XMP_* error */
} xs;

static int xs_fail(xs* x, int code)
{
    if (x->err == 0)
        x->err = code;
    return -1;
}

static void xs_split(xspan q, xspan* prefix, xspan* local)
{
    const char* c = memchr(q.p, ':', q.n);
    if (!c) { prefix->p = q.p; prefix->n = 0; *local = q; return; }
    prefix->p = q.p; prefix->n = (size_t)(c - q.p);
    local->p = c + 1; local->n = q.n - prefix->n - 1;
}

/* Namespace URI of a prefix ("" = default namespace). Returns 0 when found,
 * 1 for the reserved "xml" prefix, -1 when undeclared. */
static int xs_resolve(const xs* x, xspan prefix, xspan* uri)
{
    for (int i = x->nns - 1; i >= 0; --i) {
        if (span_eq2(x->ns[i].prefix, prefix)) { *uri = x->ns[i].uri; return 0; }
    }
    if (span_eq(prefix, "xml")) { uri->p = ""; uri->n = 0; return 1; }
    if (prefix.n == 0) { uri->p = ""; uri->n = 0; return 0; }   /* no default ns */
    return -1;
}

static int xs_is_name_char(unsigned char c)
{
    return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9')
        || c == '_' || c == ':' || c == '-' || c == '.' || c >= 0x80;
}

static int xs_parse_name(xs* x, const char** pp, xspan* out)
{
    const char* p = *pp;
    const char* s = p;
    while (p < x->e && xs_is_name_char((unsigned char)*p)) ++p;
    if (p == s || *s == '-' || *s == '.' || (*s >= '0' && *s <= '9'))
        return xs_fail(x, EXIFLITE_XMP_MALFORMED);
    out->p = s; out->n = (size_t)(p - s);
    *pp = p;
    return 0;
}

static void xs_skip_ws(xs* x, const char** pp)
{
    while (*pp < x->e && is_ws((unsigned char)**pp)) ++*pp;
}

static int xs_put_utf8(xs* x, uint32_t cp)
{
    char b[4];
    size_t n;
    if (cp == 0 || cp > 0x10FFFF || (cp >= 0xD800 && cp <= 0xDFFF))
        return xs_fail(x, EXIFLITE_XMP_MALFORMED);
    if (cp < 0x80) { b[0] = (char)cp; n = 1; }
    else if (cp < 0x800) { b[0] = (char)(0xC0 | (cp >> 6)); b[1] = (char)(0x80 | (cp & 0x3F)); n = 2; }
    else if (cp < 0x10000) {
        b[0] = (char)(0xE0 | (cp >> 12)); b[1] = (char)(0x80 | ((cp >> 6) & 0x3F));
        b[2] = (char)(0x80 | (cp & 0x3F)); n = 3;
    } else {
        b[0] = (char)(0xF0 | (cp >> 18)); b[1] = (char)(0x80 | ((cp >> 12) & 0x3F));
        b[2] = (char)(0x80 | ((cp >> 6) & 0x3F)); b[3] = (char)(0x80 | (cp & 0x3F)); n = 4;
    }
    if (tb_put(x->tb, b, n) < 0)
        return xs_fail(x, EXIFLITE_XMP_NOSPACE);
    return 0;
}

/* Appends character data [p, q) to the open item, decoding entities. */
static int xs_append_text(xs* x, const char* p, const char* q)
{
    while (p < q) {
        if (*p == 0 || *p == '<')
            return xs_fail(x, EXIFLITE_XMP_MALFORMED);
        if (*p != '&') {
            if (tb_putc(x->tb, *p) < 0) return xs_fail(x, EXIFLITE_XMP_NOSPACE);
            ++p;
            continue;
        }
        const char* semi = memchr(p, ';', (size_t)(q - p));
        if (!semi || semi - p > 12)
            return xs_fail(x, EXIFLITE_XMP_MALFORMED);
        xspan ent = { p + 1, (size_t)(semi - p - 1) };
        if (span_eq(ent, "amp"))       { if (tb_putc(x->tb, '&') < 0) return xs_fail(x, EXIFLITE_XMP_NOSPACE); }
        else if (span_eq(ent, "lt"))   { if (tb_putc(x->tb, '<') < 0) return xs_fail(x, EXIFLITE_XMP_NOSPACE); }
        else if (span_eq(ent, "gt"))   { if (tb_putc(x->tb, '>') < 0) return xs_fail(x, EXIFLITE_XMP_NOSPACE); }
        else if (span_eq(ent, "quot")) { if (tb_putc(x->tb, '"') < 0) return xs_fail(x, EXIFLITE_XMP_NOSPACE); }
        else if (span_eq(ent, "apos")) { if (tb_putc(x->tb, '\'') < 0) return xs_fail(x, EXIFLITE_XMP_NOSPACE); }
        else if (ent.n >= 2 && ent.p[0] == '#') {
            uint32_t cp = 0;
            size_t i = 1;
            int hex = (ent.p[1] == 'x');
            if (hex) i = 2;
            if (i >= ent.n) return xs_fail(x, EXIFLITE_XMP_MALFORMED);
            for (; i < ent.n; ++i) {
                unsigned char c = (unsigned char)ent.p[i];
                uint32_t d;
                if (c >= '0' && c <= '9') d = c - '0';
                else if (hex && c >= 'a' && c <= 'f') d = c - 'a' + 10;
                else if (hex && c >= 'A' && c <= 'F') d = c - 'A' + 10;
                else return xs_fail(x, EXIFLITE_XMP_MALFORMED);
                cp = cp * (hex ? 16 : 10) + d;
                if (cp > 0x10FFFF) return xs_fail(x, EXIFLITE_XMP_MALFORMED);
            }
            if (xs_put_utf8(x, cp) < 0) return -1;
        } else {
            return xs_fail(x, EXIFLITE_XMP_MALFORMED);
        }
        p = semi + 1;
    }
    return 0;
}

/* Character data between tags. Inside an rdf:li it is the item text; inside
 * dc:subject or its container only whitespace may appear; elsewhere it is
 * ignored (NULs and packet padding included). */
static int xs_text(xs* x, const char* p, const char* q, int cdata)
{
    int k = x->depth ? x->kind[x->depth - 1] : K_OTHER;
    if (k == K_LI) {
        if (!cdata)
            return xs_append_text(x, p, q);
        for (; p < q; ++p) {
            if (*p == 0) return xs_fail(x, EXIFLITE_XMP_MALFORMED);
            if (tb_putc(x->tb, *p) < 0) return xs_fail(x, EXIFLITE_XMP_NOSPACE);
        }
        return 0;
    }
    if (k == K_SUBJECT || k == K_CONTAINER) {
        for (; p < q; ++p)
            if (!is_ws((unsigned char)*p)) return xs_fail(x, EXIFLITE_XMP_MALFORMED);
    }
    return 0;
}

static int xs_end(xs* x, xspan qname)
{
    if (x->depth == 0 || !span_eq2(x->ename[x->depth - 1], qname))
        return xs_fail(x, EXIFLITE_XMP_MALFORMED);
    if (x->kind[x->depth - 1] == K_LI) {
        if (tb_trim_item(x->tb, x->li_start) == 0)
            return xs_fail(x, EXIFLITE_XMP_MALFORMED);   /* empty item: not guessed */
        if (tb_putc(x->tb, 0) < 0)
            return xs_fail(x, EXIFLITE_XMP_NOSPACE);
        x->in_li = 0;
        x->count++;
    }
    x->depth--;
    x->nns = x->ns_mark[x->depth];
    return 0;
}

static int xs_start(xs* x, xspan qname, const xs_attr* attrs, int nattrs, int self_close)
{
    if (x->depth >= XS_DEPTH)
        return xs_fail(x, EXIFLITE_XMP_MALFORMED);
    int mark = x->nns;

    /* Namespace declarations of this element first: they scope its own name. */
    for (int i = 0; i < nattrs; ++i) {
        xspan n = attrs[i].name;
        if (span_eq(n, "xmlns")) {
            if (x->nns >= XS_NS) return xs_fail(x, EXIFLITE_XMP_MALFORMED);
            x->ns[x->nns].prefix.p = ""; x->ns[x->nns].prefix.n = 0;
            x->ns[x->nns].uri = attrs[i].value;
            x->nns++;
        } else if (n.n > 6 && memcmp(n.p, "xmlns:", 6) == 0) {
            if (x->nns >= XS_NS) return xs_fail(x, EXIFLITE_XMP_MALFORMED);
            x->ns[x->nns].prefix.p = n.p + 6; x->ns[x->nns].prefix.n = n.n - 6;
            x->ns[x->nns].uri = attrs[i].value;
            x->nns++;
        }
    }

    xspan prefix, local, uri;
    xs_split(qname, &prefix, &local);
    if (xs_resolve(x, prefix, &uri) < 0)
        return xs_fail(x, EXIFLITE_XMP_MALFORMED);
    if (span_eq(local, "HasExtendedXMP"))
        return xs_fail(x, EXIFLITE_XMP_EXTENDED);
    const int is_dc_subject = span_eq(uri, kNsDc) && span_eq(local, "subject");
    const int is_rdf = span_eq(uri, kNsRdf);

    int plain_attrs = 0;
    for (int i = 0; i < nattrs; ++i) {
        xspan n = attrs[i].name;
        if (span_eq(n, "xmlns") || (n.n > 6 && memcmp(n.p, "xmlns:", 6) == 0))
            continue;
        plain_attrs++;
        xspan ap, al, au;
        xs_split(n, &ap, &al);
        if (ap.n > 0 && xs_resolve(x, ap, &au) < 0)
            return xs_fail(x, EXIFLITE_XMP_MALFORMED);
        if (span_eq(al, "HasExtendedXMP"))
            return xs_fail(x, EXIFLITE_XMP_EXTENDED);
        if (ap.n > 0 && span_eq(au, kNsDc) && span_eq(al, "subject"))
            return xs_fail(x, EXIFLITE_XMP_MALFORMED);   /* attribute form: not handled */
    }

    int parent = x->depth ? x->kind[x->depth - 1] : K_OTHER;
    int kind;
    if (parent == K_LI) {
        return xs_fail(x, EXIFLITE_XMP_MALFORMED);       /* structured item */
    } else if (parent == K_CONTAINER) {
        if (!is_rdf || !span_eq(local, "li") || plain_attrs)
            return xs_fail(x, EXIFLITE_XMP_MALFORMED);
        kind = K_LI;
        x->in_li = 1;
        x->li_start = x->tb->len;
    } else if (parent == K_SUBJECT) {
        if (!is_rdf || !(span_eq(local, "Bag") || span_eq(local, "Seq")) || plain_attrs)
            return xs_fail(x, EXIFLITE_XMP_MALFORMED);
        kind = K_CONTAINER;
    } else if (is_dc_subject) {
        if (plain_attrs || ++x->subjects > 1)
            return xs_fail(x, EXIFLITE_XMP_MALFORMED);
        kind = K_SUBJECT;
    } else {
        kind = K_OTHER;
    }

    x->ns_mark[x->depth] = mark;
    x->kind[x->depth] = (unsigned char)kind;
    x->ename[x->depth] = qname;
    x->depth++;
    if (self_close)
        return xs_end(x, qname);
    return 0;
}

static const char* xs_find(const char* p, const char* e, const char* lit)
{
    size_t n = strlen(lit);
    while (p + n <= e) {
        if (memcmp(p, lit, n) == 0) return p;
        ++p;
    }
    return NULL;
}

static int xs_run(xs* x, const char* p)
{
    const char* e = x->e;
    if (e - p >= 3 && (unsigned char)p[0] == 0xEF && (unsigned char)p[1] == 0xBB
        && (unsigned char)p[2] == 0xBF)
        p += 3;   /* UTF-8 BOM */

    while (p < e) {
        const char* lt = memchr(p, '<', (size_t)(e - p));
        if (!lt) {
            if (xs_text(x, p, e, 0) < 0) return -1;
            break;
        }
        if (xs_text(x, p, lt, 0) < 0) return -1;
        p = lt + 1;
        if (p >= e) return xs_fail(x, EXIFLITE_XMP_MALFORMED);

        if (*p == '?') {
            const char* q = xs_find(p, e, "?>");
            if (!q) return xs_fail(x, EXIFLITE_XMP_MALFORMED);
            p = q + 2;
            continue;
        }
        if (*p == '!') {
            if (e - p >= 3 && memcmp(p, "!--", 3) == 0) {
                const char* q = xs_find(p + 3, e, "-->");
                if (!q) return xs_fail(x, EXIFLITE_XMP_MALFORMED);
                p = q + 3;
                continue;
            }
            if (e - p >= 8 && memcmp(p, "![CDATA[", 8) == 0) {
                const char* q = xs_find(p + 8, e, "]]>");
                if (!q) return xs_fail(x, EXIFLITE_XMP_MALFORMED);
                if (xs_text(x, p + 8, q, 1) < 0) return -1;
                p = q + 3;
                continue;
            }
            return xs_fail(x, EXIFLITE_XMP_MALFORMED);   /* DOCTYPE etc. */
        }
        if (*p == '/') {
            ++p;
            xspan name;
            if (xs_parse_name(x, &p, &name) < 0) return -1;
            xs_skip_ws(x, &p);
            if (p >= e || *p != '>') return xs_fail(x, EXIFLITE_XMP_MALFORMED);
            ++p;
            if (xs_end(x, name) < 0) return -1;
            continue;
        }

        /* start tag */
        xspan name;
        if (xs_parse_name(x, &p, &name) < 0) return -1;
        xs_attr attrs[XS_ATTRS];
        int nattrs = 0, self_close = 0;
        for (;;) {
            xs_skip_ws(x, &p);
            if (p >= e) return xs_fail(x, EXIFLITE_XMP_MALFORMED);
            if (*p == '>') { ++p; break; }
            if (*p == '/') {
                ++p;
                if (p >= e || *p != '>') return xs_fail(x, EXIFLITE_XMP_MALFORMED);
                ++p;
                self_close = 1;
                break;
            }
            if (nattrs >= XS_ATTRS) return xs_fail(x, EXIFLITE_XMP_MALFORMED);
            if (xs_parse_name(x, &p, &attrs[nattrs].name) < 0) return -1;
            xs_skip_ws(x, &p);
            if (p >= e || *p != '=') return xs_fail(x, EXIFLITE_XMP_MALFORMED);
            ++p;
            xs_skip_ws(x, &p);
            if (p >= e || (*p != '"' && *p != '\'')) return xs_fail(x, EXIFLITE_XMP_MALFORMED);
            char quote = *p++;
            const char* q = memchr(p, quote, (size_t)(e - p));
            if (!q) return xs_fail(x, EXIFLITE_XMP_MALFORMED);
            attrs[nattrs].value.p = p;
            attrs[nattrs].value.n = (size_t)(q - p);
            nattrs++;
            p = q + 1;
        }
        if (xs_start(x, name, attrs, nattrs, self_close) < 0) return -1;
    }
    if (x->depth != 0)
        return xs_fail(x, EXIFLITE_XMP_MALFORMED);
    return 0;
}

static int xmp_subjects_into(const char* xmp, size_t len, tagbuf* tb, int* count)
{
    xs x;
    memset(&x, 0, sizeof x);
    x.e = xmp + len;
    x.tb = tb;
    size_t start = tb->len;
    if (xs_run(&x, xmp) < 0) {
        tb->len = start;
        *count = 0;
        return x.err ? x.err : EXIFLITE_XMP_MALFORMED;
    }
    *count = x.count;
    return EXIFLITE_XMP_OK;
}

int exiflite_xmp_subjects(const char* xmp, size_t len, char* out, size_t cap,
                           int* count, size_t* out_len)
{
    tagbuf tb = { out, cap, 0, 0 };
    int n = 0;
    int rc = xmp_subjects_into(xmp, len, &tb, &n);
    if (count) *count = n;
    if (out_len) *out_len = tb.len;
    return rc;
}

/* ------------------------------------------------------------------ 3 --- */

/* IPTC-NAA datasets (Photoshop IRB resource 0x0404). Two passes: the
 * envelope record (1:90 CodedCharacterSet) decides how 2:25 Keywords are
 * encoded. Only UTF-8 (declared) or pure ASCII is accepted — an undeclared
 * 8-bit value could be Latin-1 or cp1252 and is not guessed. */
static const char* iptc_datasets(const uint8_t* p, size_t n, tagbuf* tb, exiflite* out)
{
    int utf8 = 0;
    for (int pass = 0; pass < 2; ++pass) {
        size_t pos = 0;
        while (pos < n) {
            if (p[pos] != 0x1C) {
                /* trailing padding is tolerated when it is all zero */
                for (size_t i = pos; i < n; ++i)
                    if (p[i] != 0) return "IPTC dataset sync lost";
                break;
            }
            if (pos + 5 > n) return "IPTC dataset truncated";
            const int rec = p[pos + 1], ds = p[pos + 2];
            const uint16_t l = be16(p + pos + 3);
            if (l & 0x8000) return "IPTC extended dataset length";
            const uint8_t* v = p + pos + 5;
            if (pos + 5 + l > n) return "IPTC dataset truncated";
            if (pass == 0 && rec == 1 && ds == 90) {
                if (l == 3 && memcmp(v, "\x1b%G", 3) == 0) utf8 = 1;
                else return "IPTC character set not UTF-8";
            }
            if (pass == 1 && rec == 2 && ds == 25) {
                size_t b = 0, e = l;
                while (e > b && (v[e - 1] == 0 || is_ws(v[e - 1]))) --e;
                while (b < e && is_ws(v[b])) ++b;
                if (e == b) return "empty IPTC keyword";
                if (utf8) {
                    if (!utf8_valid(v + b, e - b)) return "IPTC keyword not valid UTF-8";
                } else {
                    for (size_t i = b; i < e; ++i)
                        if (v[i] >= 0x80) return "IPTC keyword not ASCII, no charset declared";
                }
                if (tb_put(tb, (const char*)v + b, e - b) < 0 || tb_putc(tb, 0) < 0)
                    return "tag buffer too small";
                out->keyword_count++;
            }
            pos += 5 + l;
        }
    }
    return NULL;
}

static const char* iptc_parse_app13(const uint8_t* p, size_t n, tagbuf* tb, exiflite* out)
{
    size_t pos = 14;   /* "Photoshop 3.0\0" verified by the caller */
    int seen = 0;
    while (pos < n) {
        if (pos + 12 > n) return "IRB header truncated";
        if (memcmp(p + pos, "8BIM", 4) != 0) return "unknown IRB signature";
        const uint16_t id = be16(p + pos + 4);
        const size_t namelen = p[pos + 6];
        const size_t namefield = (1 + namelen + 1) & ~(size_t)1;   /* pascal string, even-padded */
        const size_t sizeoff = pos + 6 + namefield;
        if (sizeoff + 4 > n) return "IRB header truncated";
        const uint32_t size = be32(p + sizeoff);
        const size_t data = sizeoff + 4;
        if (size > n - data) return "IRB resource truncated";
        if (id == 0x0404) {
            if (seen++) return "second IPTC resource";
            const char* why = iptc_datasets(p + data, size, tb, out);
            if (why) return why;
        }
        pos = data + size + (size & 1);
    }
    return NULL;
}

/* ------------------------------------------------------------------ 4 --- */

enum { T_OK = 0, T_MORE = 1, T_BAD = -1 };

typedef struct {
    const uint8_t* d;      /* TIFF header */
    size_t avail;          /* bytes present after d */
    size_t total;          /* bytes the segment says it has */
    int    be;
} tiff;

/* Is [off, off+n) readable? T_MORE: inside the segment but not fetched yet. */
static int t_need(const tiff* t, uint64_t off, uint64_t n)
{
    if (off + n > t->total) return T_BAD;
    if (off + n > t->avail) return T_MORE;
    return T_OK;
}

typedef struct {
    uint32_t exif_ifd;
    uint32_t thumb_off, thumb_len;
    uint16_t compression;
    int      dto_elsewhere;     /* 0x9003 outside the Exif sub-IFD */
    int      dto_count;         /* 0x9003 entries in the Exif sub-IFD */
    char     make[32];          /* IFD0 Make, for the few make-specific rules */
    const char* makernote;      /* non-NULL: the maker note has its own DateTimeOriginal */
    const char* reason;
} tiff_out;

/* Maker notes whose tag tables define a DateTimeOriginal of their own. The
 * full reader lets a later tag of the same name replace the Exif one, so
 * such a file is not ours to answer. Detected the way exiftool detects the
 * maker note type: by the first bytes of the maker note value. */
static const char* makernote_with_date(const uint8_t* v, size_t n)
{
    if (n >= 6 && memcmp(v, "IIII", 4) == 0 && (v[4] == 2 || v[4] == 3) && v[5] == 0)
        return "Kodak type 9 maker note";
    if (n >= 2 && v[0] == 0x01 && v[1] == 0xf1)
        return "Reconyx maker note";
    if (n >= 7 && memcmp(v, "RECONYX", 7) == 0)
        return "Reconyx maker note";
    return NULL;
}

/* Walks one IFD. which: 0 = IFD0, 1 = Exif sub-IFD, 2 = IFD1. */
static int t_walk_ifd(const tiff* t, uint32_t off, int which, tiff_out* o, exiflite* q,
                      uint32_t* next)
{
    int rc = t_need(t, off, 2);
    if (rc) return rc;
    const uint16_t n = rd16(t->d + off, t->be);
    rc = t_need(t, off, 2 + 12u * n);
    if (rc) return rc;
    for (uint16_t i = 0; i < n; ++i) {
        const uint8_t* e = t->d + off + 2 + 12u * i;
        const uint16_t tag = rd16(e, t->be), type = rd16(e + 2, t->be);
        const uint32_t cnt = rd32(e + 4, t->be);
        const uint32_t v32 = rd32(e + 8, t->be);
        const uint32_t vshort = (type == 3) ? rd16(e + 8, t->be) : v32;
        if (tag == 0x9003 && which != 1)
            o->dto_elsewhere = 1;
        if (which == 0) {
            /* Metadata CONTAINERS inside the TIFF: the full reader reads
             * Keywords/Subject from IPTC-NAA (0x83BB), a Photoshop IRB
             * (0x8649, may hold IPTC) and an XMP packet (0x02BC) stored as
             * IFD0 tags too, not only from the APP13/APP1 segments. They
             * are not parsed here — a file carrying one is not ours. */
            if (tag == 0x83BB || tag == 0x8649 || tag == 0x02BC) {
                o->reason = tag == 0x83BB ? "IPTC-NAA in IFD0"
                          : tag == 0x8649 ? "Photoshop IRB in IFD0" : "XMP in IFD0";
                return T_BAD;
            }
            if (tag == 0x0112) q->orientation = (int)vshort;
            else if (tag == 0x8769) {
                if (cnt != 1 || o->exif_ifd) { o->reason = "odd ExifOffset entry"; return T_BAD; }
                o->exif_ifd = v32;
            } else if (tag == 0x010F && type == 2) {
                uint64_t voff = cnt <= 4 ? (uint64_t)(e + 8 - t->d) : v32;
                size_t mn = cnt < 31 ? cnt : 31;
                rc = t_need(t, voff, mn);
                if (rc) { if (rc == T_BAD) o->reason = "Make value out of segment"; return rc; }
                memcpy(o->make, t->d + voff, mn);
                o->make[mn] = 0;
            }
        } else if (which == 1) {
            if (tag == 0x927C) {
                uint64_t voff = cnt <= 4 ? (uint64_t)(e + 8 - t->d) : v32;
                size_t mn = cnt < 16 ? cnt : 16;
                rc = t_need(t, voff, mn);
                if (rc) { if (rc == T_BAD) o->reason = "MakerNote out of segment"; return rc; }
                o->makernote = makernote_with_date(t->d + voff, mn);
            }
            if (tag == 0x9003 || tag == 0x9011) {
                if (type != 2) { o->reason = "date tag not ASCII"; return T_BAD; }
                uint64_t voff = cnt <= 4 ? (uint64_t)(e + 8 - t->d) : v32;
                rc = t_need(t, voff, cnt);
                if (rc) { if (rc == T_BAD) o->reason = "date value out of segment"; return rc; }
                char* dst = tag == 0x9003 ? q->date_time_original : q->offset_time_original;
                if (tag == 0x9003 && o->dto_count++) { o->reason = "duplicate DateTimeOriginal"; return T_BAD; }
                if (copy_trimmed(dst, 32, t->d + voff, cnt) < 0) { o->reason = "date value too long"; return T_BAD; }
            }
        } else {
            if (tag == 0x0103) o->compression = (uint16_t)vshort;
            else if (tag == 0x0201) o->thumb_off = vshort;
            else if (tag == 0x0202) o->thumb_len = vshort;
        }
    }
    if (next) {
        /* The next-IFD link; a segment that ends right after the entries
         * (no link) simply has no IFD1. */
        rc = t_need(t, off + 2 + 12u * n, 4);
        if (rc == T_MORE) return rc;
        *next = rc == T_OK ? rd32(t->d + off + 2 + 12u * n, t->be) : 0;
    }
    return T_OK;
}

static int tiff_walk(const tiff* tin, tiff_out* o, exiflite* q)
{
    tiff t = *tin;
    int rc = t_need(&t, 0, 8);
    if (rc) return rc;
    if (t.d[0] == 'M' && t.d[1] == 'M') t.be = 1;
    else if (t.d[0] == 'I' && t.d[1] == 'I') t.be = 0;
    else { o->reason = "bad TIFF byte order"; return T_BAD; }
    if (rd16(t.d + 2, t.be) != 42) { o->reason = "bad TIFF magic"; return T_BAD; }
    const uint32_t ifd0 = rd32(t.d + 4, t.be);

    uint32_t ifd1 = 0;
    rc = t_walk_ifd(&t, ifd0, 0, o, q, &ifd1);
    if (rc) { if (rc == T_BAD && !o->reason) o->reason = "IFD0 out of segment"; return rc; }
    if (o->exif_ifd) {
        rc = t_walk_ifd(&t, o->exif_ifd, 1, o, q, NULL);
        if (rc) { if (rc == T_BAD && !o->reason) o->reason = "ExifIFD out of segment"; return rc; }
    }
    if (ifd1) {
        rc = t_walk_ifd(&t, ifd1, 2, o, q, NULL);
        if (rc) { if (rc == T_BAD && !o->reason) o->reason = "IFD1 out of segment"; return rc; }
    }
    return T_OK;
}

/* ------------------------------------------------------------------ 5 --- */

typedef struct {
    const uint8_t* buf;
    size_t len;
    exiflite_read_fn read_at;
    void* user;
    uint8_t* scratch;
    size_t scratch_cap;
    exiflite* out;
    char make[32];          /* IFD0 Make once the Exif segment was parsed */
} ctx;

static int fail(ctx* c, const char* why)
{
    if (c->out->state != EXIFLITE_INCOMPLETE) {
        c->out->state = EXIFLITE_INCOMPLETE;
        c->out->reason = why;
    }
    return -1;
}

/* Fetches [off, off+n) of the file: from the buffer when present, else via
 * read_at into `dst`. Returns a pointer to the bytes or NULL. */
static const uint8_t* fetch(ctx* c, uint64_t off, size_t n, uint8_t* dst)
{
    if (off + n <= c->len)
        return c->buf + off;
    if (!c->read_at)
        return NULL;
    c->out->reads++;
    if (c->read_at(c->user, off, dst, n) != n)
        return NULL;
    return dst;
}

/* The whole payload of a segment, fetched into the scratch buffer if needed. */
static const uint8_t* fetch_segment(ctx* c, uint64_t off, size_t n)
{
    if (off + n <= c->len)
        return c->buf + off;
    if (!c->read_at)
        return NULL;
    if (c->scratch_cap < n) {
        free(c->scratch);
        c->scratch = (uint8_t*)malloc(n);
        c->scratch_cap = c->scratch ? n : 0;
        if (!c->scratch) return NULL;
    }
    c->out->reads++;
    if (c->read_at(c->user, off, c->scratch, n) != n)
        return NULL;
    return c->scratch;
}

static int starts(const uint8_t* p, size_t n, const char* lit, size_t len)
{
    return n >= len && memcmp(p, lit, len) == 0;
}

/* Finds `lit` (len bytes) in [p, p+n). */
static int contains(const uint8_t* p, size_t n, const char* lit, size_t len)
{
    for (size_t i = 0; i + len <= n; ++i)
        if (memcmp(p + i, lit, len) == 0) return 1;
    return 0;
}

/* APPn payloads (other than the Exif, XMP and Photoshop segments parsed
 * here) that the full reader recognises and extracts tags from which can
 * carry a capture date or user tags — a file with one of these is not
 * decided by the fast path. The list mirrors exiftool's ProcessJPEG
 * dispatch (13.x); signatures it does not know are ignored there and are
 * therefore harmless here (phone JPEGs carry several such vendor blobs).
 * Returns the reason or NULL. `sig` holds the first `n` payload bytes. */
static const char* foreign_app(const ctx* c, uint8_t m, const uint8_t* sig, size_t n)
{
    switch (m) {
    case 0xE0:
        if (n >= 14 && (starts(sig, n, "II", 2) || starts(sig, n, "MM", 2))
            && memcmp(sig + 6, "HEAPJPGM", 8) == 0)
            return "Canon CIFF in APP0";
        break;
    case 0xE2:
        if (starts(sig, n, "FPXR\0", 5)) return "FlashPix (APP2)";
        if (n >= 10 && memcmp(sig + 4, "IJPEG\0", 6) == 0) return "InfiRay data";
        break;
    case 0xE3:
        if (starts(sig, n, "Meta\0\0", 6) || starts(sig, n, "META\0\0", 6)
            || starts(sig, n, "Exif\0\0", 6))
            return "Kodak Meta IFD (APP3)";
        if (starts(sig, n, "Stim\0", 5)) return "Stim (APP3)";
        break;
    case 0xE4:
        if (starts(sig, n, "FPXR\0", 5)) return "FlashPix (APP4)";
        if (starts((const uint8_t*)c->make, strlen(c->make), "DJI", 3)) return "DJI APP4 data";
        break;
    case 0xE5:
        if (starts(sig, n, "RMETA\0", 6)) return "Ricoh RMETA";
        break;
    case 0xE6:
        if (starts(sig, n, "EPPIM\0", 6)) return "Toshiba EPPIM";
        if (starts(sig, n, "NITF\0", 5)) return "NITF (APP6)";
        if (starts(sig, n, "GoPro\0", 6)) return "GoPro (APP6)";
        if (starts(sig, n, "DTAT\0\0", 6)) return "DTAT (APP6)";
        break;
    case 0xE7:
        if (starts(sig, n, "PENTAX \0", 8) || starts(sig, n, "RICOH\0", 6)) return "Pentax/Ricoh APP7";
        if (starts(sig, n, "HUAWEI\0\0", 8)) return "Huawei APP7";
        if (starts(sig, n, "DJI-DBG\0", 8)) return "DJI debug (APP7)";
        break;
    case 0xE8:
        if (starts(sig, n, "SEAL\0", 5)) return "SEAL (APP8)";
        break;
    case 0xE9:
        if (starts(sig, n, "Media Jukebox\0", 14)) return "Media Jukebox (APP9)";
        if (starts(sig, n, "SEAL\0", 5)) return "SEAL (APP9)";
        break;
    case 0xEB:
        if (starts(sig, n, "JP", 2)) return "JUMBF (APP11)";
        break;
    case 0xEC:
        if (!starts(sig, n, "Ducky", 5)) return "APP12 Picture Info";
        break;
    case 0xED:
        /* "Photoshop 3.0" is parsed by the caller; Adobe_CM carries nothing */
        if (starts(sig, n, "Photoshop", 9) || starts(sig, n, "Adobe_Photoshop", 15))
            return "non-standard Photoshop APP13";
        break;
    default:
        break;
    }
    return NULL;
}

static int is_sof(uint8_t m)
{
    return (m >= 0xC0 && m <= 0xC3) || (m >= 0xC5 && m <= 0xC7)
        || (m >= 0xC9 && m <= 0xCB) || (m >= 0xCD && m <= 0xCF);
}

/* Frame-structure segments: tables, restart interval, SOF, SOS. The first
 * of them marks where the metadata segments (APPn, COM) ended — diagnostic
 * only, nothing about completeness hangs on it. */
static int is_frame_segment(uint8_t m)
{
    return is_sof(m) || m == 0xDA || m == 0xDB || m == 0xC4 || m == 0xCC || m == 0xDD;
}

static int parse_exif_segment(ctx* c, uint64_t payload_off, size_t payload_len)
{
    exiflite* q = c->out;
    if (payload_len < 6 + 8)
        return fail(c, "Exif segment too short");
    const uint64_t tiff_off = payload_off + 6;
    const size_t tiff_len = payload_len - 6;

    tiff t;
    t.total = tiff_len;
    t.be = 0;
    tiff_out o;
    memset(&o, 0, sizeof o);

    /* Pass 1: what the caller's buffer already holds (the usual case: IFD0,
     * the Exif sub-IFD and the thumbnail all sit in the first 64 KB even
     * when the segment itself runs longer). */
    if (tiff_off < c->len) {
        t.d = c->buf + tiff_off;
        t.avail = c->len - tiff_off < tiff_len ? c->len - tiff_off : tiff_len;
    } else {
        t.d = NULL;
        t.avail = 0;
    }
    int rc = t.avail ? tiff_walk(&t, &o, q) : T_MORE;
    if (rc == T_MORE) {
        /* Pass 2: the complete segment, one read. */
        q->orientation = 0;
        q->date_time_original[0] = 0;
        q->offset_time_original[0] = 0;
        memset(&o, 0, sizeof o);
        const uint8_t* seg = fetch_segment(c, tiff_off, tiff_len);
        if (!seg) return fail(c, "Exif segment beyond buffer, no read");
        t.d = seg;
        t.avail = tiff_len;
        rc = tiff_walk(&t, &o, q);
    }
    if (rc != T_OK)
        return fail(c, o.reason ? o.reason : "TIFF structure out of bounds");
    if (o.dto_elsewhere)
        return fail(c, "DateTimeOriginal outside the Exif sub-IFD");
    if (o.makernote)
        return fail(c, o.makernote);
    memcpy(c->make, o.make, sizeof c->make);

    if (o.compression == 6 && o.thumb_off && o.thumb_len
        && (uint64_t)o.thumb_off + o.thumb_len <= tiff_len) {
        q->thumb_offset = tiff_off + o.thumb_off;
        q->thumb_length = o.thumb_len;
    }
    return 0;
}

int exiflite_parse(const uint8_t* buf, size_t len,
                    exiflite_read_fn read_at, void* user,
                    char* tagbuf_mem, size_t tagcap,
                    exiflite* out)
{
    memset(out, 0, sizeof *out);
    out->tags = tagbuf_mem;
    if (len < 4 || buf[0] != 0xFF || buf[1] != 0xD8) {
        out->state = EXIFLITE_NOT_JPEG;
        return out->state;
    }
    out->state = EXIFLITE_COMPLETE;   /* until proven otherwise */

    ctx c;
    memset(&c, 0, sizeof c);
    c.buf = buf; c.len = len; c.read_at = read_at; c.user = user; c.out = out;
    tagbuf tb = { tagbuf_mem, tagcap, 0, 0 };
    const uint64_t kMaxWalk = (uint64_t)16 * 1024 * 1024;
    uint64_t pos = 2;
    int reached_sos = 0;

    size_t kw_start = 0;   /* tag buffer position where IPTC keywords begin */

    for (int guard = 0; guard < 4096 && pos + 4 <= kMaxWalk; ++guard) {
        /* marker + length in one go: beyond the buffer that is one small
         * read per segment, the same walk parseSofDimensions used to do */
        uint8_t hdr[4];
        const uint8_t* h = fetch(&c, pos, 4, hdr);
        if (!h) { fail(&c, "segment header unreadable"); break; }
        if (h[0] != 0xFF) { fail(&c, "marker sync lost"); break; }
        const uint8_t m = h[1];
        if (m == 0xFF) { pos++; continue; }                            /* fill byte */
        if (m == 0xD8 || m == 0xD9) { fail(&c, m == 0xD8 ? "second SOI" : "EOI before SOS"); break; }
        if (m == 0x01 || (m >= 0xD0 && m <= 0xD7)) { pos += 2; continue; }  /* no length */
        const uint16_t seglen = be16(h + 2);
        if (seglen < 2) { fail(&c, "segment length below 2"); break; }
        const uint64_t payload_off = pos + 4;
        const size_t payload_len = seglen - 2u;

        if (!out->meta_end && is_frame_segment(m))
            out->meta_end = pos;
        if (m == 0xDA) { reached_sos = 1; break; }
        if (is_sof(m) && !out->image_width) {
            out->sof_offset = pos;
            uint8_t sof[5];
            const uint8_t* s = payload_len >= 5 ? fetch(&c, payload_off, 5, sof) : NULL;
            if (!s) { fail(&c, "SOF unreadable"); break; }
            out->image_height = be16(s + 1);
            out->image_width = be16(s + 3);
        } else if (m >= 0xE0 && m <= 0xEF) {
            uint8_t sigbuf[36];
            const size_t siglen = payload_len < sizeof sigbuf ? payload_len : sizeof sigbuf;
            const uint8_t* sig = fetch(&c, payload_off, siglen, sigbuf);
            if (!sig) { fail(&c, "segment signature unreadable"); break; }
            if (m == 0xE1) {
                if (siglen >= 6 && memcmp(sig, "Exif\0\0", 6) == 0) {
                    if (out->has_exif) { fail(&c, "second Exif segment"); break; }
                    out->has_exif = 1;
                    if (parse_exif_segment(&c, payload_off, payload_len) < 0) break;
                } else if (siglen >= 29 && memcmp(sig, "http://ns.adobe.com/xap/1.0/", 29) == 0) {
                    if (out->has_xmp) { fail(&c, "second XMP segment"); break; }
                    out->has_xmp = 1;
                    const uint8_t* seg = fetch_segment(&c, payload_off, payload_len);
                    if (!seg) { fail(&c, "XMP segment beyond buffer, no read"); break; }
                    int n = 0;
                    const size_t xmp_start = tb.len;
                    const int rc = xmp_subjects_into((const char*)seg + 29, payload_len - 29, &tb, &n);
                    if (rc == EXIFLITE_XMP_EXTENDED) { fail(&c, "Extended XMP"); break; }
                    if (rc == EXIFLITE_XMP_NOSPACE) { fail(&c, "tag buffer too small"); break; }
                    if (rc != EXIFLITE_XMP_OK) { fail(&c, "XMP not understood"); break; }
                    out->subject_count = n;
                    if (out->keyword_count && n)
                        tb_rotate(&tb, kw_start, xmp_start, tb.len);   /* subjects first */
                } else {
                    /* Any other APP1 the full reader knows carries dates or
                     * XMP: Exif behind junk bytes (matched case-insensitively
                     * there), Casio QVCI, FLIR, Parrot, non-standard XMP
                     * headers, or an XMP packet with no header at all. */
                    int foreign = starts(sig, siglen, "QVCI\0", 5) || starts(sig, siglen, "FLIR\0", 5)
                               || starts(sig, siglen, "PARROT\0", 7) || starts(sig, siglen, "http", 4)
                               || starts(sig, siglen, "XMP\0", 4);
                    for (size_t i = 0; !foreign && i + 5 <= siglen && i <= 4; ++i)
                        foreign = (sig[i] | 0x20) == 'e' && (sig[i + 1] | 0x20) == 'x'
                               && (sig[i + 2] | 0x20) == 'i' && (sig[i + 3] | 0x20) == 'f'
                               && sig[i + 4] == 0;
                    if (!foreign) {
                        const uint8_t* seg = fetch_segment(&c, payload_off, payload_len);
                        if (!seg) { fail(&c, "APP1 segment beyond buffer, no read"); break; }
                        foreign = contains(seg, payload_len, "<?xpacket", 9)
                               || contains(seg, payload_len, "<exif:", 6);
                    }
                    if (foreign) { fail(&c, "APP1 with a foreign signature"); break; }
                    /* unknown APP1: the full reader ignores it too */
                }
            } else if (m == 0xED && siglen >= 14 && memcmp(sig, "Photoshop 3.0\0", 14) == 0) {
                {
                    if (out->has_iptc) { fail(&c, "second APP13 segment"); break; }
                    out->has_iptc = 1;
                    kw_start = tb.len;
                    const uint8_t* seg = fetch_segment(&c, payload_off, payload_len);
                    if (!seg) { fail(&c, "APP13 segment beyond buffer, no read"); break; }
                    const char* why = iptc_parse_app13(seg, payload_len, &tb, out);
                    if (why) { fail(&c, why); break; }
                }
            } else {
                const char* why = foreign_app(&c, m, sig, siglen);
                if (why) { fail(&c, why); break; }
            }
        }
        pos += 2u + seglen;
    }
    free(c.scratch);

    out->tags_len = tb.len;
    if (out->state == EXIFLITE_COMPLETE) {
        if (!reached_sos)
            fail(&c, "no SOS reached");
        else if (!out->date_time_original[0] && (out->has_exif || out->has_xmp || out->has_iptc))
            fail(&c, "no DateTimeOriginal next to other metadata");
    }
    return out->state;
}

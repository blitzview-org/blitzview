#pragma once

#include <QDebug>
#include <QElapsedTimer>
#include <QMutex>
#include <QWaitCondition>
#include <QtGlobal>

// Bounds how many loader workers READ media files (the user's photos and
// videos) at the same time. Decoding stays fully parallel across all
// workers; only the storage access is funnelled through a few slots.
//
// Why: with 12 workers each reading its own file, a cold library on a slow
// medium was traced at 550 ms per 3 MB file (5 MB/s per worker, ~30 MB/s in
// total) and 300 ms for a 64 KB EXIF header read — the signature of a disk
// (or network share) servicing 12 interleaved streams: constant seeking,
// readahead defeated. Two sequential readers get the same medium to stream
// at its real rate (traced after: 46 ms per file, 63 MB/s per reader), while
// an SSD loses nothing measurable. BLITZVIEW_READ_SLOTS overrides the
// default of 2.
//
// Urgency: the gate is NOT first-come-first-served. The visible-priority
// wave takes URGENT slots and is served before any waiting background
// reader (EXIF prefetch, neighbourhood prefetch); traced without this, a
// visible item queued 932 ms behind prefetch readers that had arrived
// earlier. Background readers only proceed while no urgent reader waits
// AND no urgent read is OUTSTANDING (below).
//
// Outstanding urgent reads: "served before any WAITING background reader"
// alone was not enough. An urgent task holds a slot only for the read and
// releases it to decode; in that gap no urgent reader is waiting, a
// background reader takes the slot and holds it for its own 23–180 ms, and
// the next urgent read queues behind it. Traced on the USB disk: a scroll
// stop with 52 cold visible JPEGs took 2.2 s to fill although 2 slots x
// 23 ms per header would allow ~0.6 s — 102 background extractions ran
// inside that window, the visible page and the prefetch shared the disk
// about half/half. The loader therefore registers every visible-wave item
// that needs a read (`addUrgentOutstanding` when the wave is queued, after
// the RAM-cache filter) and unregisters it when the item's last read is
// done or the item is dropped (disk-cache hit, cancel, dedupe — see
// ThumbnailLoader's urgent claims, which own the exact bookkeeping);
// background `acquire` waits while the count is above zero. Background
// readers thus yield the storage ENTIRELY to a visible wave and resume the
// moment its last read is through — bounded by the wave, never starved:
// a wave is a screenful, and a new one replaces (cancels) the old. Urgent
// readers that are not loader items (the metadata service's visible
// batches) do not register; they simply keep their urgent priority.
//
// Stuck-counter guard: a decrement below zero is a bookkeeping bug — it is
// logged (qWarning) and clamped to zero rather than wedging background
// readers forever. There is deliberately NO reset on cancelPending: the
// items a cancelled task is still working on are legitimately outstanding
// (they deliver), and the loader's claims set — not the epoch — decides
// what is dropped there.
//
// Videos have their own gate: an FFmpeg extraction holds its slot for its
// whole run (0.3–1 s on the USB disk, it keeps reading the container), and
// one video in a screenful otherwise halves the photo readers' throughput
// for that long. The video gate has TWO slots, one of them RESERVED for
// urgent readers (`reserved` below): a background extraction may only
// start while both slots are free (so background videos never run two at
// a time — together with the prefetch's "one in flight, one queued" rule
// the background load on the medium is one FFmpeg stream, as before),
// while a visible video takes any free slot. A visible video therefore
// never waits behind a background extraction, not even one that started
// before the wave arrived; it waits only for a slot held by another
// VISIBLE video. Traced before this with the single slot: two visible
// videos in one wave serialised (the second waited 604 ms, the whole
// first extraction) — the "at most one background extraction" bound was
// not the problem, the one slot was. Trade-off: two FFmpeg streams read
// the medium at once exactly when a visible video arrives while a
// background one runs (or two visible videos land in one wave) — on the
// USB disk that slows both for the overlap, which is the price of the
// visible one not waiting for the whole background run.
//
// Hold a MediaReadSlot ONLY around the file access itself, never around the
// decode. Never take one on the UI thread (the viewer reads ungated).
class MediaReadGate
{
public:
    enum class Kind { Image, Video };

    static MediaReadGate& instance()
    {
        static MediaReadGate gate;
        return gate;
    }
    static MediaReadGate& videoInstance()
    {
        static MediaReadGate gate(2, 1);   // two slots, one reserved for urgent
        return gate;
    }

    int slotCount() const { return m_slots; }

    void acquire(bool urgent)
    {
        QMutexLocker lk(&m_mutex);
        if (urgent)
            ++m_urgentWaiting;
        // Background readers leave `m_reserved` slots untouched (they wait
        // until MORE than that many are free); urgent readers take any.
        while ((urgent ? m_free <= 0 : m_free <= m_reserved)
               || (!urgent && (m_urgentWaiting > 0 || m_urgentOutstanding > 0)))
            m_cond.wait(&m_mutex);
        if (urgent)
            --m_urgentWaiting;
        --m_free;
    }

    void release()
    {
        QMutexLocker lk(&m_mutex);
        ++m_free;
        m_cond.wakeAll();
    }

    // Urgent reads registered but not yet done (header). The loader calls
    // these under its own mutex (lock order loader -> gate; the gate never
    // calls out), one increment per visible-wave item that needs a read and
    // exactly one decrement per item on whichever path ends it.
    void addUrgentOutstanding(int n)
    {
        if (n <= 0)
            return;
        QMutexLocker lk(&m_mutex);
        m_urgentOutstanding += n;
    }

    void removeUrgentOutstanding(int n)
    {
        if (n <= 0)
            return;
        QMutexLocker lk(&m_mutex);
        if (n > m_urgentOutstanding) {
            qWarning("MediaReadGate: urgent outstanding count would go negative "
                     "(%d - %d) — bookkeeping bug, clamping to 0", m_urgentOutstanding, n);
            n = m_urgentOutstanding;
        }
        m_urgentOutstanding -= n;
        if (m_urgentOutstanding == 0)
            m_cond.wakeAll();   // background readers may proceed
    }

    int urgentOutstanding()
    {
        QMutexLocker lk(&m_mutex);
        return m_urgentOutstanding;
    }

private:
    MediaReadGate()
    {
        bool ok = false;
        const int v = qEnvironmentVariableIntValue("BLITZVIEW_READ_SLOTS", &ok);
        m_slots = ok ? qBound(1, v, 64) : 2;
        m_free = m_slots;
    }
    // NOT named `slots`: that is a Qt keyword macro (expands to nothing),
    // which silently turned m_free(slots) into m_free() — a gate with zero
    // slots and every video reader waiting forever.
    // reserved: slots background readers may never take (urgent only).
    explicit MediaReadGate(int count, int reserved)
        : m_slots(count), m_free(count), m_reserved(qBound(0, reserved, count - 1)) {}

    QMutex         m_mutex;
    QWaitCondition m_cond;
    int            m_slots = 2;
    int            m_free = 2;
    int            m_reserved = 0;
    int            m_urgentWaiting = 0;
    int            m_urgentOutstanding = 0;
};

class MediaReadSlot
{
public:
    explicit MediaReadSlot(bool urgent = false,
                           MediaReadGate::Kind kind = MediaReadGate::Kind::Image)
        : m_gate(kind == MediaReadGate::Kind::Video ? MediaReadGate::videoInstance()
                                                     : MediaReadGate::instance())
    {
        QElapsedTimer t;
        t.start();
        m_gate.acquire(urgent);
        m_waitMs = t.elapsed();
    }
    ~MediaReadSlot() { m_gate.release(); }
    MediaReadSlot(const MediaReadSlot&) = delete;
    MediaReadSlot& operator=(const MediaReadSlot&) = delete;

    qint64 waitMs() const { return m_waitMs; }   // time spent queued for a slot

private:
    MediaReadGate& m_gate;
    qint64 m_waitMs = 0;
};

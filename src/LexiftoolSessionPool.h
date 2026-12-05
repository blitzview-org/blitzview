#pragma once

#include <QList>
#include <QMutex>
#include <QWaitCondition>

struct lexiftool_session;

// A fixed-size pool of lexiftool sessions (exiftool as an in-process library:
// each session is its own Lua state plus one ExifTool object, ~5-8 MB RSS,
// ~6 ms to open). A session may be used by one thread at a time, different
// sessions by different threads concurrently — so the pool is what gives
// metadata reading its parallelism, replacing the single exiftool child
// process the app used to talk to over pipes.
//
// Capacity = MediaReadGate::instance().slotCount() (default 2,
// BLITZVIEW_READ_SLOTS overrides): a reader holds a media read slot while it
// reads, so more sessions than slots could never run at once. Sessions open
// lazily on first lease and stay open until shutdown().
//
// Options set on every session (they govern lexiftool_image_info; commands
// run through lexiftool_execute take theirs from their own arguments):
//   FastScan=1      exiftool -fast: stop at the first image data segment
//   QuickTimeUTC=1  QuickTime dates are stored in UTC — without this they are
//                   reported as naive local time, off by the viewer TZ
//   Duplicates=0    one value per tag name, highest priority wins, as on the
//                   command line without -a (the API default returns every
//                   duplicate as "Tag (N)")
//   ListSep=\x1f    list tags (Subject, Keywords) come back as ONE string
//                   joined by this separator; it cannot occur in a tag value
//
// Acquire with LexiftoolSessionLease (RAII). A session that reported
// LEXIFTOOL_E_FAILED/E_ENDED is unusable for good — the holder marks the
// lease broken and the pool closes that session instead of recycling it;
// the next lease opens a fresh one.
class LexiftoolSessionPool
{
public:
    static LexiftoolSessionPool& instance();

    int capacity() const { return m_capacity; }

    // Blocks until a session is free. nullptr after shutdown() or when a
    // session could not be opened (logged once).
    lexiftool_session* acquire();
    void release(lexiftool_session* session, bool broken);

    // Can a session be had? Opens the first one when none exists yet (a few
    // ms, GUI-thread callable), so the answer reflects a real lexiftool_open
    // — the edit dialog is guarded by it. false after shutdown() or when
    // opening failed (logged once). Never blocks on leased sessions.
    bool ensureAvailable();

    // Waits (bounded, kShutdownWaitMs) for leased sessions to come back,
    // then closes every idle one; a session still leased is leaked with a
    // warning rather than hanging the quit. Later acquire() calls return
    // nullptr. Called once from the application's aboutToQuit (after
    // MetadataService::shutdown has drained its workers).
    void shutdown();

private:
    LexiftoolSessionPool();
    ~LexiftoolSessionPool();
    LexiftoolSessionPool(const LexiftoolSessionPool&) = delete;
    LexiftoolSessionPool& operator=(const LexiftoolSessionPool&) = delete;

    lexiftool_session* openSession();

    QMutex                    m_mutex;
    QWaitCondition            m_cond;
    QList<lexiftool_session*> m_idle;
    int                       m_capacity = 2;
    int                       m_open = 0;       // idle + leased
    bool                      m_closed = false;
    bool                      m_openFailed = false;

    static constexpr int kShutdownWaitMs = 5000;
};

class LexiftoolSessionLease
{
public:
    LexiftoolSessionLease() : m_session(LexiftoolSessionPool::instance().acquire()) {}
    ~LexiftoolSessionLease()
    {
        if (m_session)
            LexiftoolSessionPool::instance().release(m_session, m_broken);
    }
    LexiftoolSessionLease(const LexiftoolSessionLease&) = delete;
    LexiftoolSessionLease& operator=(const LexiftoolSessionLease&) = delete;

    lexiftool_session* session() const { return m_session; }
    explicit operator bool() const { return m_session != nullptr; }

    // The session returned E_FAILED/E_ENDED: do not recycle it.
    void markBroken() { m_broken = true; }

private:
    lexiftool_session* m_session;
    bool               m_broken = false;
};

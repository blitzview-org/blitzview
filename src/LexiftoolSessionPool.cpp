#include "LexiftoolSessionPool.h"
#include "MediaReadGate.h"
#include "SlideTrace.h"

#include <QDeadlineTimer>
#include <QDebug>
#include <QMutexLocker>

#include <lexiftool.h>

LexiftoolSessionPool& LexiftoolSessionPool::instance()
{
    static LexiftoolSessionPool pool;
    return pool;
}

LexiftoolSessionPool::LexiftoolSessionPool()
    : m_capacity(MediaReadGate::instance().slotCount())
{
}

LexiftoolSessionPool::~LexiftoolSessionPool()
{
    shutdown();
}

lexiftool_session* LexiftoolSessionPool::openSession()
{
    const qint64 t0 = slideTraceMs();

    lexiftool_options opts{};
    opts.struct_size = sizeof(opts);
#ifdef Q_OS_WIN
    // File names are handed over as UTF-8 bytes (QString::toUtf8 — NOT
    // QFile::encodeName, which is the ANSI code page on Windows); exiftool
    // needs to be told so for every command. Not yet verified against a
    // Windows build.
    static const char* const kCommonArgs[] = {"-charset", "filename=utf8"};
    opts.common_argc = 2;
    opts.common_argv = kCommonArgs;
#endif

    lexiftool_session* s = lexiftool_open(&opts);
    if (!s || lexiftool_state(s) != LEXIFTOOL_OK) {
        qWarning() << "LexiftoolSessionPool: cannot open a lexiftool session —"
                   << (s ? lexiftool_last_error(s) : "out of memory");
        lexiftool_close(s);
        return nullptr;
    }
    lexiftool_set_option(s, "FastScan", "1");
    lexiftool_set_option(s, "QuickTimeUTC", "1");
    lexiftool_set_option(s, "Duplicates", "0");
    lexiftool_set_option(s, "ListSep", "\x1f");
#ifdef Q_OS_WIN
    lexiftool_set_option(s, "CharsetFileName", "UTF8");
#endif

    TRACE_SLIDE("lexiftool session open dur=%lldms version=%s",
                (long long)(slideTraceMs() - t0), lexiftool_version());
    return s;
}

lexiftool_session* LexiftoolSessionPool::acquire()
{
    QMutexLocker lk(&m_mutex);
    for (;;) {
        if (m_closed || m_openFailed)
            return nullptr;
        if (!m_idle.isEmpty())
            return m_idle.takeLast();
        if (m_open < m_capacity) {
            // Count it before opening so a concurrent acquire() does not
            // open one too many; open outside the lock (several ms).
            ++m_open;
            lk.unlock();
            lexiftool_session* s = openSession();
            lk.relock();
            if (!s) {
                --m_open;
                m_openFailed = true;
                m_cond.wakeAll();
                return nullptr;
            }
            return s;
        }
        m_cond.wait(&m_mutex);
    }
}

void LexiftoolSessionPool::release(lexiftool_session* session, bool broken)
{
    if (!session)
        return;
    QMutexLocker lk(&m_mutex);
    if (broken || m_closed) {
        --m_open;
        lk.unlock();
        if (broken)
            qWarning() << "LexiftoolSessionPool: discarding a failed session —"
                       << lexiftool_last_error(session);
        lexiftool_close(session);
        lk.relock();
    } else {
        m_idle.append(session);
    }
    m_cond.wakeAll();
}

bool LexiftoolSessionPool::ensureAvailable()
{
    QMutexLocker lk(&m_mutex);
    if (m_closed || m_openFailed)
        return false;
    if (m_open > 0)
        return true;   // a session exists (idle or leased): opening works
    ++m_open;
    lk.unlock();
    lexiftool_session* s = openSession();
    lk.relock();
    if (!s) {
        --m_open;
        m_openFailed = true;
        m_cond.wakeAll();
        return false;
    }
    if (m_closed) {
        --m_open;
        lk.unlock();
        lexiftool_close(s);
        return false;
    }
    m_idle.append(s);
    m_cond.wakeAll();
    return true;
}

void LexiftoolSessionPool::shutdown()
{
    QMutexLocker lk(&m_mutex);
    m_closed = true;
    m_cond.wakeAll();
    // Leased sessions are returned by their holders (MetadataService drains
    // its workers before this runs); a session mid-call cannot be
    // interrupted, so wait for it — but BOUNDED: a quit must never hang on
    // a stuck session. A session still leased after the wait is leaked (its
    // holder's release() closes it if that holder ever returns), not closed
    // under the holder's feet.
    QDeadlineTimer deadline(kShutdownWaitMs);
    while (m_open > m_idle.size() && !deadline.hasExpired())
        m_cond.wait(&m_mutex, deadline);
    if (m_open > m_idle.size())
        qWarning() << "LexiftoolSessionPool: " << (m_open - m_idle.size())
                   << "session(s) still leased after" << kShutdownWaitMs
                   << "ms at shutdown — leaking them";
    const QList<lexiftool_session*> idle = std::move(m_idle);
    m_idle.clear();
    m_open -= idle.size();
    lk.unlock();
    for (lexiftool_session* s : idle)
        lexiftool_close(s);
}

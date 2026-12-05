#pragma once

#include <QList>
#include <QObject>
#include <QSet>
#include <QStringList>
#include <QThreadPool>
#include <QTimer>
#include <atomic>

// Reads media metadata (capture time, user tags) and runs metadata WRITES
// through lexiftool — exiftool as an in-process library, no child process.
//
// Reads: request() takes whole directories; the paths are cut into batches
// that run as jobs on an own thread pool, one lexiftool session per worker
// (LexiftoolSessionPool, as many sessions as media read slots). Each file is
// read under a MediaReadSlot — a JPEG first by exiflite (metadata only, the
// same adapter the thumbnail loader uses), and by lexiftool when that says
// Incomplete or the file is no JPEG —, parsed by metadataFromTags
// (MetadataParse.h) and put into MetadataCache ON THE WORKER; metadataReady()
// is then emitted
// on the GUI thread with the batch's paths. Nothing is parsed on the GUI
// thread any more — the exiftool-JSON version did, and 100 files per batch
// showed up as event-loop stalls.
//
// Writes: queueWrite() runs one exiftool command (lexiftool_execute) on a
// worker. Writes keep their order and run EXCLUSIVELY: a write starts only
// after the in-flight read batches finished, and no read starts while a
// write is queued or running. That is the single-daemon FIFO the callers
// were written against (MainWindow queues "tags+shift" and then "mtime copy"
// as two jobs that must execute in that order, and a read racing a write
// would cache the pre-write values).
//
// All public methods are GUI-thread only except publish(); the signals
// arrive on the GUI thread.
class MetadataService : public QObject
{
    Q_OBJECT
public:
    static MetadataService& instance();

    // Queues paths for background metadata reading (skips paths already in
    // MetadataCache memory). Batches run FIFO, several at a time.
    void request(const QStringList& filePaths);

    // Single file ahead of everything queued (details panel showing "–"
    // right now): own urgent job, urgent media read slot.
    void requestNow(const QString& filePath);

    // Announces entries another reader already put into MetadataCache (the
    // thumbnail loader's JPEG/video fast paths): emits metadataReady for them
    // on the GUI thread, coalesced over kPublishCoalesceMs — the loader
    // publishes per task, often one path at a time, and every metadataReady
    // re-sorts the model when it is sorted by Taken. Callable from any
    // thread. A path may thereby be announced twice (once here, once by a
    // lexiftool batch that was already in flight when the fast path cached
    // it) — receivers re-read the cache on every notification, so a repeat
    // is harmless.
    void publish(const QStringList& filePaths);

    // Reads of JPEGs try exiflite (metadata only, ExifThumbExtractor) before
    // lexiftool: a Complete result is cached as is, anything else goes to
    // lexiftool. On by default; meta-parity switches it off so the service
    // stays the lexiftool REFERENCE the fast paths are compared against.
    void setJpegFastPath(bool enabled) { m_jpegFastPath.store(enabled); }

    // Drops paths that are still QUEUED (not yet in a batch) — a model that
    // loads another directory calls it with its previous list's unanswered
    // paths, so the new folder's reads do not wait behind thousands of
    // reads nobody displays any more. In-flight batches run on. Receivers
    // counting outstanding requests get readBatchFinished for the dropped
    // paths, exactly as for a batch that left them uncached.
    void dropQueued(const QStringList& filePaths);

    // Can metadata be written (and read) at all, i.e. can the session pool
    // open a lexiftool session? Opens the first one when needed (a few ms).
    // Guards the edit dialog: a write with no session would silently do
    // nothing. false after shutdown().
    bool isAvailable();

    // Queues a metadata WRITE: args are exiftool arguments (one per entry,
    // e.g. "-XMP-dc:Subject+=beach"), applied to all paths in one command
    // (-q -overwrite_original are prepended). writeFinished() fires when the
    // command completed without error, writeFailed() when it did not run
    // (no session) or exiftool reported errors — exactly one of the two per
    // queued write.
    void queueWrite(const QStringList& filePaths, const QStringList& args);

    // Drops queued work, lets the running jobs stop (reads stop at the next
    // file, a write runs to completion — rewriting a file cannot be
    // interrupted safely), closes the sessions and permanently disables the
    // service: a late request() after the app decided to quit must not start
    // new work. Called once from QApplication::aboutToQuit (main.cpp).
    void shutdown();

signals:
    // Paths whose metadata just arrived in MetadataCache
    void metadataReady(const QStringList& filePaths);
    // A read batch finished — EVERY path of it, including the ones left
    // uncached (unreadable file, no session). metadataReady only names the
    // successes; a receiver counting outstanding requests needs this one so
    // a broken file does not keep "reading metadata" pending forever.
    void readBatchFinished(const QStringList& filePaths);
    // A queued write command finished without error (files rewritten on disk)
    void writeFinished(const QStringList& filePaths);
    // A queued write command did NOT succeed: no session could be had, the
    // library call failed, or exiftool exited with errors (some files may
    // have been rewritten, others not). error is a user-presentable English
    // text; the caller must not treat the files as written.
    void writeFailed(const QStringList& filePaths, const QString& error);

private:
    MetadataService();
    ~MetadataService() override;

    struct WriteJob {
        QStringList paths;
        QStringList args;
    };

    void pumpQueue();
    void startReadBatch(const QStringList& paths, bool urgent);
    void startWrite(const WriteJob& job);
    void onReadDone(const QStringList& batch, const QStringList& ready);
    void onWriteDone(const QStringList& paths, const QString& error);

    QThreadPool       m_pool;
    std::atomic<bool> m_shutdown{false};
    std::atomic<bool> m_jpegFastPath{true};
    int               m_activeReads = 0;
    bool              m_writeActive = false;
    QStringList       m_queue;             // pending read paths
    // Membership mirror of m_queue/in-flight batches: request() is called
    // with the WHOLE directory (tens of thousands of paths) — a linear
    // contains() per path made queueing quadratic and blocked the UI thread
    // for seconds.
    QSet<QString>     m_queuedSet;
    QSet<QString>     m_inFlightSet;
    QList<WriteJob>   m_writeJobs;         // pending writes (run before reads)
    QStringList       m_publishPending;    // publish() paths awaiting one metadataReady
    QTimer            m_publishTimer;

    static constexpr int kBatchSize = 100;
    static constexpr int kPublishCoalesceMs = 50;
};

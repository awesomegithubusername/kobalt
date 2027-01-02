#pragma once
#include "kosync_position.h"
#include "kosync_progress.h"
#include "kosync_schedule.h"
#include "kosync_transport.h"
#include "storage/reader_storage.h"
#include <QSet>
#include <QDateTime>
#include <functional>
#include <memory>

namespace kobalt {
class ActivityRecordStore;
}

namespace kobalt::kosync {
namespace outbox {
struct Session;
struct Span;
struct Missing;
} // namespace outbox
enum class AnnotationChoice { Unset, Off, On };
enum class AnnotationResult { Failed, RequestFailed, Committed };
QUrl serverUrl(const QString &text);
QString loginError(const QString &server, const QString &username, const QString &password);
// Pauses automatic syncs for the whole process, so a performance run never
// reaches the network. The saved setting and manual syncs are unchanged.
void pauseAutomatic(bool paused);
bool automaticPaused();
// For the scenario player: clients created afterwards use this account
// instead of the saved one and never write it. An empty object restores the
// saved account. Call on the GUI thread.
void overrideAccount(const QJsonObject &account);
// The time between two automatic syncs while reading. A scenario account can
// shorten it with `interval_ms`, so a check does not wait 30 seconds for each
// sync; a saved account always uses its schedule.
int readingIntervalMilliseconds(const Schedule &schedule);

// One reader owns one client. Requests are bounded, cancellable and never redirect credentials.
class Client : public QObject
{
public:
    explicit Client(QString accountPath, QObject *parent = nullptr,
                    QNetworkAccessManager *network = nullptr, HostLookup *lookup = nullptr);
    ~Client() override;

    bool signedIn() const { return !key_.isEmpty(); }

    bool busy() const { return transport_.busy(); }

    bool probingLogin() const { return transport_.probingLogin(); }

    Mode mode() const { return mode_; }

    bool automatic() const { return !setup_.pending && mode_ == Mode::Automatic; }

    bool setupPending() const { return setup_.pending; }

    bool setupAnnotations() const { return setup_.pending && setup_.annotations; }

    bool setSetupAnnotations(bool enabled);
    bool finishSetup(bool annotations);

    QString server() const { return server_.toString(QUrl::EncodeSpaces); }

    QString username() const { return username_; }

    QString serverSystemLabel() const;

    ServerType serverType() const { return serverType_; }

    bool setServerType(ServerType type);
    void annotationRequestFailed();

    bool fallbackPending() const { return fallbackPending_; }

    void acknowledgeFallback();

    bool basicAuth() const { return key_.startsWith("Basic "); }

    // This device as the server knows it. BookOrbit refuses braces in the id
    // of reading sessions and names them by the id progress was sent with, so
    // both go without.
    QString deviceId() const
    {
        return bookOrbit() ? QString(deviceId_).remove('{').remove('}') : deviceId_;
    }

    QString deviceName() const { return deviceName_.isEmpty() ? defaultDeviceName_ : deviceName_; }

    QString customDeviceName() const { return deviceName_; }

    QString defaultDeviceName() const { return defaultDeviceName_; }

    void setDefaultDeviceName(const QString &name);
    // Sets both default names from the device's model.
    void setDeviceModel(const QString &model);
    bool setDeviceName(const QString &name);

    // The name for sessions from Kobo's own reader.
    QString koboDeviceName() const
    {
        return koboDeviceName_.isEmpty() ? defaultKoboDeviceName_ : koboDeviceName_;
    }

    QString customKoboDeviceName() const { return koboDeviceName_; }

    QString defaultKoboDeviceName() const { return defaultKoboDeviceName_; }

    bool setKoboDeviceName(const QString &name);

    // Whether sending a book is followed by its position and sessions.
    bool sendDataWithBooks() const { return sendDataWithBooks_; }

    bool setSendDataWithBooks(bool on);

    // Which of these documents BookOrbit has, asked in as few requests as it allows.
    void findBooks(const QList<QByteArray> &documents,
                   std::function<void(QSet<QByteArray> found, QString error)> done);

    // BookOrbit names a device by its id, so Kobo's sessions have their own.
    QString koboDeviceId() const;

    bool filenameMatching() const { return filenameMatching_; }

    bool setFilenameMatching(bool enabled);

    // Off unless the user turns it on. Uploads then carry the book's metadata.
    bool sendMetadata() const { return sendMetadata_; }

    bool setSendMetadata(bool enabled);

    QString storageError() const { return storageError_; }

    // Whether the server is a BookOrbit that accepts reading sessions.
    bool bookOrbit() const { return serverSystem_ == "bookorbit" && !basicAuth(); }

    bool sendKobaltSessions() const { return sendKobaltSessions_; }

    bool sendKoboSessions() const { return sendKoboSessions_; }

    bool setSendSessions(bool kobalt, bool kobo);

    using Done = std::function<void(QString error)>;
    using ServerDetected = std::function<void(const QString &label)>;
    enum class Login { Direct, ReviewSettings };
    void login(const QString &server, const QString &username, const QString &password, Done done,
               ServerDetected detected = {}, ServerType type = ServerType::Automatic,
               Login login = Login::Direct);
    // Returns true if a probe started. A completed probe calls finished even
    // when the server is unknown. Cancellation discards both callbacks.
    bool detectSavedServer(ServerDetected detected, std::function<void()> finished = {});
    bool setMode(Mode mode);

    Schedule schedule() const { return schedule_; }

    bool setSchedule(const Schedule &schedule);

    bool manualExplanation() const { return manualExplanation_; }

    bool setManualExplanation(bool enabled);
    bool logout();

    QDateTime lastSync() const;

    bool recordSyncSuccess();
    // Sleep and closing checkpoint the informational timestamp without
    // rewriting credentials. Writes nothing when no sync succeeded since.
    bool persistSyncTime();
    // Queues the same write on the account writer thread and does not wait,
    // for a sync that ends while the reader sleeps. The time stays unconfirmed
    // until the next persistSyncTime(), which then only reads the file.
    void queueSyncTime();
    // Account writes share one writer across readers. USB export must wait
    // for a running write, but can abandon a pending timestamp or label.
    static bool accountWritesPending();
    static bool releaseAccountWrites();
    QJsonObject deferredAccount() const;
    void cancel();
    void patchNote(detail::Transport &, const QByteArray &, const QString &, const QJsonObject &,
                   detail::Transport::Response);

    bool canSyncAnnotations() const
    {
        return signedIn() && serverSystem_ == "crosspoint" && !key_.startsWith("Basic ");
    }

    bool syncAnnotations() const
    {
        return !setup_.pending && canSyncAnnotations() && annotationChoice_ == AnnotationChoice::On;
    }

    bool needsAnnotationOffer() const
    {
        return !setup_.pending && canSyncAnnotations()
                && annotationChoice_ == AnnotationChoice::Unset;
    }

    void annotationOfferShown();

    bool setSyncAnnotations(bool enabled);

    // The book whose reading sessions are to be sent.
    struct SessionBook
    {
        QByteArray document; // binary digest
        QString identity; // in Kobalt's history
        // Places positions in the open book, as fractions; -1 when it cannot.
        // It may never answer, for example while the book closes.
        std::function<void(QStringList, std::function<void(QVector<double>)>)> locate;
        std::shared_ptr<const QVector<outbox::Span>> restore{};
    };

    // Sends the book's sessions that BookOrbit lacks. done runs whatever the
    // result. False means there is nothing to do and done will not run.
    bool uploadSessions(const SessionBook &book, std::function<void()> done);

    // A book that is not open, with what Kobalt saved about it.
    struct StoredBook
    {
        storage::Paths paths;
        QString identity; // in Kobalt's history
        QByteArray document, progressDocument;
        Metadata metadata;
        qint64 openedMs = 0;
        bool native = false;
        bool resend = false; // send again what was already sent
        // Set to send a second copy of the sessions none of these covers,
        // instead of syncing.
        std::shared_ptr<const QVector<outbox::Span>> restore{};
    };

    // What the last restore found: the sessions sent before, and of those the
    // ones it sent again.
    int restorable() const { return restorable_; }

    int restored() const { return restored_; }

    // Sends the book's sessions, and its saved position when the server has
    // nothing newer. Writes nothing to the book or its reading history.
    void syncStoredBook(const StoredBook &book, std::function<void(QString error)> done);

    // Drops a session upload that is still running; its done never runs. What
    // was not accepted goes with the next sync.
    void abandonSessions() { ++sessionScan_; }

    // Asks BookOrbit whether a book in the library has this binary digest.
    void findBook(const QByteArray &document, const QString &title, const QString &author,
                  std::function<void(bool found, int bookId, QString error)> done);
    // Independent transport so a clipping transfer cannot cancel a progress request.
    void clippings(detail::Transport &channel, const QByteArray &document, qint64 cursor,
                   const QJsonArray &uploads, detail::Transport::Response done,
                   bool bookmarks = false);
    void pull(const QByteArray &document, std::function<void(Progress, QString)> done,
              bool retryTransient = true);
    void push(const QByteArray &document, const Progress &progress, const Metadata &metadata,
              Done done);

private:
    void queueServerSystem();
    // Finds where the sessions without a known place were read, then sends.
    void placeSessions(const SessionBook &book, std::shared_ptr<QVector<outbox::Session>> sessions,
                       const QStringList &positions, const QVector<int> &unplaced,
                       std::function<void()> done);
    void nameDevice(const QString &id, const QString &name, std::function<void()> done);
    QString derivedDeviceId(const QByteArray &purpose) const;
    void sendRestored(const QByteArray &document, std::shared_ptr<QVector<outbox::Missing>> missing,
                      std::function<void()> done);
    int restorable_ = 0, restored_ = 0;
    void sendSessionBatch(const QByteArray &document,
                          std::shared_ptr<const QVector<outbox::Session>> sessions,
                          std::function<void()> done);
    bool sendKobaltSessions_ = true, sendKoboSessions_ = false;
    // Reads the saved sessions on the profile writer; made on first use.
    ActivityRecordStore *sessions_ = nullptr;
    quint64 sessionScan_ = 0;
    // The server was told the Kobo name during this upload.
    bool koboNamed_ = false;
    bool sendDataWithBooks_ = true;
    // The last session upload could not be read or was not accepted.
    bool sessionsFailed_ = false;
    void pushStoredPosition(const StoredBook &book, std::function<void(QString)> done);
    void loginAt(const QUrl &server, const QString &system, const QString &username,
                 const QString &password, Done done, ServerType type, bool probe, Login login);
    std::function<bool()> syncTimeWrite() const;
    bool save(const QUrl &server, const QString &username, const QByteArray &key, Mode mode,
              const QDateTime &lastSync, const QString &deviceName, bool filenameMatching,
              bool sendMetadata, bool manualExplanation, const Schedule &schedule,
              const QString &system, ServerType type);
    ServerType serverType_ = ServerType::Automatic;

    struct Setup
    {
        bool pending = false;
        bool annotations = true;
        bool metadataChosen = false;
    } setup_;

    bool fallbackPending_ = false;
    QString accountPath_, username_, deviceId_, storageError_, serverSystem_;
    QString deviceName_, defaultDeviceName_ = QStringLiteral("Kobalt");
    QString koboDeviceName_, defaultKoboDeviceName_ = QStringLiteral("Kobo");
    QUrl server_;
    QDateTime lastSync_;
    bool syncTimeDirty_ = false;
    QByteArray key_;
    Mode mode_ = Mode::Automatic;
    bool writable_ = true;
    bool filenameMatching_ = false;
    bool sendMetadata_ = false;
    AnnotationChoice annotationChoice_ = AnnotationChoice::Unset;
    bool manualExplanation_ = true;
    Schedule schedule_;
    detail::Transport transport_;
};
} // namespace kobalt::kosync

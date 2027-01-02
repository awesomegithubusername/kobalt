#pragma once
#include "kosync.h"
#include "platform/api/sync_network.h"
#include <QHash>
#include <QSet>
#include <QPointer>

class QNetworkReply;
class QHttpMultiPart;
class QJsonDocument;

namespace kobalt::kosync {
// Where Kobalt looks for the BookOrbit API key, beside the sync account. The
// account's own password is only good for progress, not for uploading.
QString bookOrbitKeyPath(const QString &accountPath);
// Empty when the file holds no key.
QByteArray readBookOrbitKey(const QString &path);
// The BookOrbit library that sent books go to. Empty means Book Dock.
QString readLibraryName(const QString &accountPath);
bool writeLibraryName(const QString &accountPath, const QString &name);

// Works on one book at a time with BookOrbit, without opening it: sends the
// file, or syncs its reading data.
class BookUpload : public QObject
{
public:
    // Repair sends again what was sent before, and then a copy of the
    // sessions the server still lacks.
    enum class Task { Send, Sync, Repair };
    enum class Outcome { Sent, Present, Synced, Missing, Failed };

    struct Result
    {
        Outcome outcome = Outcome::Failed;
        QString message;
        // The next book would fail the same way.
        bool stopsOthers = false;
        // Sessions a repair brought back.
        int restored = 0;
        // The book was sent, its reading still has to be synced.
        bool dataPending = false;
    };

    struct Book
    {
        QString path, name, title, author;
        // Only Sync uses these.
        storage::Paths paths{};
        QString identity{}; // in Kobalt's history
        qint64 opened = 0;
        bool native = false; // also listed by the device's own reader
    };

    BookUpload(const QString &accountPath, const QString &deviceModel,
               std::unique_ptr<QNetworkAccessManager> http, const SyncNetworkFactory &network,
               QObject *parent = nullptr);
    ~BookUpload() override;

    bool busy() const { return bool(done_); }

    // done does not run when this object is destroyed.
    // Whether a sent book is followed by its position and sessions. Off where
    // a reader syncs the book itself.
    void setSendData(bool on) { sendData_ = on; }

    // Which of these files BookOrbit already has.
    void check(const QStringList &paths,
               std::function<void(QSet<QString> present, QString error)> done);

    void start(const Book &book, Task task, std::function<void(Result)> done);

private:
    void markReachable();
    void check();
    void chooseTarget();
    void upload(const QUrl &url, const QString &sentMessage, bool toLibrary);
    void syncData();
    // After a send, the position and sessions once the server has the book.
    void sendData(const QString &sentMessage, int attempt);
    void hashNext();
    Client::StoredBook storedBook() const;
    // Reads the server's sessions of the book, then sends the missing ones.
    void listSessions(int page);
    void restore();
    // Sends an authorised request and gives its status and body.
    void request(const QUrl &url, QHttpMultiPart *parts,
                 std::function<void(int status, QByteArray body)> done);
    void finish(Outcome outcome, const QString &message, bool stopsOthers = false);
    void finish(const Result &result);
    void failStatus(int status, const QByteArray &body);

    const QString accountPath_;
    std::unique_ptr<QNetworkAccessManager> http_;
    std::unique_ptr<SyncNetwork> wifi_;
    Client client_;
    Book book_;
    Task task_ = Task::Send;
    bool sendData_ = false;
    QStringList checking_;
    QList<QByteArray> documents_;
    QHash<QByteArray, QStringList> paths_;
    std::function<void(QSet<QString>, QString)> checked_;
    int bookId_ = 0;
    QVector<outbox::Span> spans_;
    QString library_;
    QByteArray digest_, apiKey_;
    QPointer<QNetworkReply> reply_;
    std::function<void(Result)> done_;
};
} // namespace kobalt::kosync

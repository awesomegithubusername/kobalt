#include "book_upload.h"
#include "kosync_progress.h"
#include "session_outbox.h"
#include "support/diagnostics.h"
#include "support/qt_compat.h"
#include "support/strings.h"
#include <QDateTime>
#include <QDir>
#include <QFile>
#include <QFileInfo>
#include <QHttpMultiPart>
#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonObject>
#include <QNetworkAccessManager>
#include <QNetworkReply>
#include <QTimer>

namespace kobalt::kosync {
namespace {
// Pages of the session list; far more than one book collects.
constexpr int sessionPageSize = 100, maxSessionPages = 100;

qint64 seconds(const QJsonValue &time)
{
    // The server answers in UTC. Fractions and the zone mark are cut off.
    auto read = QDateTime::fromString(time.toString().left(19), Qt::ISODate);
    read.setTimeSpec(Qt::UTC);
    return read.isValid() ? read.toMSecsSinceEpoch() / 1000 : 0;
}

// Given up after this long without a byte moving either way.
constexpr int stallMilliseconds = 60000;

// Empty when the sync server's address does not lead to BookOrbit's API.
QUrl apiUrl(const QString &server, const QString &endpoint)
{
    auto url = serverUrl(server);
    auto path = url.path();
    const auto suffix = QStringLiteral("/koreader");
    if (!url.isValid() || !path.endsWith(suffix))
        return {};
    path.chop(suffix.size());
    url.setPath(path + endpoint);
    return url;
}

QString uploadFailure(int status, const QByteArray &body)
{
    if (status == 401)
        return strings::get("upload.key_refused");
    if (status == 403)
        return strings::get("upload.key_forbidden");
    if (status == 404)
        return strings::get("upload.no_book_dock");
    if (status == 413)
        return strings::get("upload.too_large");
    if (status == 0)
        return strings::get("upload.network_error");
    // BookOrbit explains a refused file, for example its type.
    const auto reason = QJsonDocument::fromJson(body).object().value("message").toString();
    if (status == 400 && !reason.isEmpty())
        return strings::get("upload.refused").arg(reason.left(200));
    return strings::get("upload.server_error").arg(status);
}
} // namespace

QString bookOrbitKeyPath(const QString &accountPath)
{
    return QFileInfo(accountPath).dir().filePath(QStringLiteral("bookorbit-api-key.txt"));
}

namespace {
QString libraryNamePath(const QString &accountPath)
{
    return QFileInfo(accountPath).dir().filePath(QStringLiteral("bookorbit-library.txt"));
}
} // namespace

QString readLibraryName(const QString &accountPath)
{
    QFile file(libraryNamePath(accountPath));
    if (!file.open(QIODevice::ReadOnly))
        return {};
    return QString::fromUtf8(file.read(1024)).trimmed();
}

bool writeLibraryName(const QString &accountPath, const QString &name)
{
    return storage::writeFileAtomically(libraryNamePath(accountPath), name.trimmed().toUtf8(),
                                        "BookOrbit library name");
}

QByteArray readBookOrbitKey(const QString &path)
{
    QFile file(path);
    if (!file.open(QIODevice::ReadOnly))
        return {};
    auto key = file.read(4096);
    // Windows Notepad can start a file with a byte order mark.
    if (key.startsWith("\xef\xbb\xbf"))
        key.remove(0, 3);
    key = key.trimmed();
    if (!key.startsWith("bok_") || key.size() < 20 || key.size() > 200)
        return {};
    for (const char byte : key) {
        if (byte <= ' ' || byte > '~')
            return {};
    }
    return key;
}

void BookUpload::markReachable()
{
#if QT_VERSION < QT_VERSION_CHECK(6, 0, 0) && !defined(QT_NO_BEARERMANAGEMENT)
    // Qt 5 can keep treating a connection that just came up as unavailable and
    // fail the request without sending it.
    http_->setNetworkAccessible(QNetworkAccessManager::Accessible);
#endif
}

BookUpload::BookUpload(const QString &accountPath, const QString &deviceModel,
                       std::unique_ptr<QNetworkAccessManager> http,
                       const SyncNetworkFactory &network, QObject *parent)
    : QObject(parent),
      accountPath_(accountPath),
      http_(http ? std::move(http) : std::make_unique<QNetworkAccessManager>()),
      wifi_(network ? network() : nullptr),
      client_(accountPath, nullptr, http_.get())
{
    // A position pushed from here carries the name, like one from the reader.
    client_.setDeviceModel(deviceModel);
}

BookUpload::~BookUpload()
{
    if (wifi_ && done_)
        wifi_->cancel();
    if (reply_) {
        reply_->disconnect(this);
        reply_->abort();
        delete reply_.data();
    }
    if (done_)
        holdNetwork(false);
}

void BookUpload::start(const Book &book, Task task, std::function<void(Result)> done)
{
    if (busy())
        return done({ Outcome::Failed, strings::get("upload.busy"), true, 0, false });
    done_ = std::move(done);
    book_ = book;
    task_ = task;
    holdNetwork(true);
    if (!client_.signedIn() || !client_.bookOrbit())
        return finish(Outcome::Failed, strings::get("upload.not_signed_in"), true);
    if (apiUrl(client_.server(), QStringLiteral("/libraries")).isEmpty())
        return finish(Outcome::Failed, strings::get("upload.no_book_dock"), true);
    if (!wifi_ || wifi_->connected()) {
        markReachable();
        return check();
    }
    // The user asked, so Wi-Fi may be turned on and stays on.
    QPointer<BookUpload> guard(this);
    wifi_->prepare(true, [guard](bool connected) {
        if (!guard || !guard->busy())
            return;
        if (connected) {
            guard->markReachable();
            guard->check();
        } else
            guard->finish(Outcome::Failed, strings::get("upload.offline"), true);
    });
}

void BookUpload::check(const QStringList &paths, std::function<void(QSet<QString>, QString)> done)
{
    if (busy())
        return done({}, strings::get("upload.busy"));
    checked_ = std::move(done);
    checking_ = paths;
    documents_.clear();
    paths_.clear();
    done_ = [this](const Result &result) {
        const auto report = std::move(checked_);
        checked_ = {};
        if (report)
            report({}, result.message);
    };
    holdNetwork(true);
    if (!client_.signedIn() || !client_.bookOrbit())
        return finish(Outcome::Failed, strings::get("upload.not_signed_in"), true);
    if (!wifi_ || wifi_->connected()) {
        markReachable();
        return hashNext();
    }
    QPointer<BookUpload> guard(this);
    wifi_->prepare(true, [guard](bool connected) {
        if (!guard || !guard->busy())
            return;
        if (connected) {
            guard->markReachable();
            guard->hashNext();
        } else
            guard->finish(Outcome::Failed, strings::get("upload.offline"), true);
    });
}

void BookUpload::hashNext()
{
    // One book per turn of the event loop, so the screen stays responsive.
    if (!checking_.isEmpty()) {
        const auto path = checking_.takeFirst();
        QFile file(path);
        const auto digest = file.open(QIODevice::ReadOnly) ? documentDigest(file) : QByteArray();
        if (digest.size() == 32) {
            if (!paths_.contains(digest))
                documents_.append(digest);
            paths_[digest].append(path);
        }
        auto *next = new QTimer(this);
        next->setSingleShot(true);
        connect(next, &QTimer::timeout, this, [this, next] {
            next->deleteLater();
            hashNext();
        });
        next->start(0);
        return;
    }
    const auto report = [this](const QSet<QByteArray> &found, const QString &error) {
        if (!error.isEmpty())
            return finish(Outcome::Failed, error, true);
        QSet<QString> present;
        for (const auto &document : found)
            for (const auto &path : paths_.value(document))
                present.insert(path);
        const auto done = std::move(checked_);
        checked_ = {};
        done_ = {};
        holdNetwork(false);
        if (done)
            done(present, {});
    };
    if (documents_.isEmpty())
        return report({}, {});
    client_.findBooks(documents_, report);
}

void BookUpload::check()
{
    QFile file(book_.path);
    digest_ = file.open(QIODevice::ReadOnly) ? documentDigest(file) : QByteArray();
    if (digest_.size() != 32)
        return finish(Outcome::Failed, strings::get("upload.unreadable"));
    client_.findBook(digest_, book_.title, book_.author,
                     [this](bool found, int bookId, const QString &error) {
                         if (!error.isEmpty())
                             return finish(Outcome::Failed, error, true);
                         if (task_ != Task::Send) {
                             if (!found)
                                 return finish(Outcome::Missing, strings::get("upload.not_there"));
                             bookId_ = bookId;
                             return syncData();
                         }
                         if (found)
                             return finish(Outcome::Present, strings::get("upload.already_there"));
                         chooseTarget();
                     });
}

Client::StoredBook BookUpload::storedBook() const
{
    Client::StoredBook stored;
    stored.paths = book_.paths;
    stored.identity = book_.identity;
    stored.document = digest_;
    stored.progressDocument = client_.filenameMatching() ? filenameDigest(book_.path) : digest_;
    stored.metadata = { book_.name, book_.title, book_.author };
    stored.openedMs = book_.opened;
    stored.native = book_.native;
    return stored;
}

void BookUpload::syncData()
{
    const bool repair = task_ == Task::Repair;
    if (repair && !client_.sendKobaltSessions() && !client_.sendKoboSessions())
        return finish(Outcome::Failed, strings::get("upload.sessions_off"), true);
    auto stored = storedBook();
    // First what was sent before: a server that lost it takes it back as it was.
    stored.resend = repair;
    client_.syncStoredBook(stored, [this, repair](const QString &error) {
        if (!error.isEmpty())
            return finish(Outcome::Failed, error);
        if (!repair)
            return finish(Outcome::Synced, strings::get("upload.synced"));
        // Only an API key may read what the server has now.
        apiKey_ = readBookOrbitKey(bookOrbitKeyPath(accountPath_));
        if (apiKey_.isEmpty())
            return finish(Outcome::Synced,
                          strings::get("upload.repaired_no_key")
                                  .arg(QDir::toNativeSeparators(bookOrbitKeyPath(accountPath_))));
        spans_.clear();
        listSessions(1);
    });
}

void BookUpload::sendData(const QString &sentMessage, int attempt)
{
    // The server imports an upload after answering, so ask a few times.
    constexpr int attempts = 5, pauseMilliseconds = 3000;
    auto *pause = new QTimer(this);
    pause->setSingleShot(true);
    connect(pause, &QTimer::timeout, this, [this, pause, sentMessage, attempt] {
        pause->deleteLater();
        client_.findBook(digest_, book_.title, book_.author,
                         [this, sentMessage, attempt](bool found, int, const QString &error) {
                             const auto with = [sentMessage](const char *key) {
                                 return sentMessage + QStringLiteral(" ") + strings::get(key);
                             };
                             if (!found && error.isEmpty() && attempt < attempts)
                                 return sendData(sentMessage, attempt + 1);
                             Result result;
                             result.outcome = Outcome::Sent;
                             result.dataPending = true;
                             result.message = with("upload.data_later");
                             if (!found)
                                 return finish(result);
                             client_.syncStoredBook(
                                     storedBook(), [this, result, with](const QString &failed) {
                                         auto synced = result;
                                         if (failed.isEmpty()) {
                                             synced.dataPending = false;
                                             synced.message = with("upload.data_sent");
                                         }
                                         finish(synced);
                                     });
                         });
    });
    pause->start(pauseMilliseconds);
}

void BookUpload::listSessions(int page)
{
    auto url = apiUrl(client_.server(), QStringLiteral("/books/%1/sessions").arg(bookId_));
    url = QUrl(url.toString(QUrl::FullyEncoded)
               + QStringLiteral("?page=%1&pageSize=%2").arg(page).arg(sessionPageSize));
    request(url, nullptr, [this, page](int status, const QByteArray &body) {
        if (status == 401 || status == 403)
            return failStatus(status, body);
        const auto object = QJsonDocument::fromJson(body).object();
        if (status != 200 || !object.value("items").isArray())
            return finish(Outcome::Failed, strings::get("upload.server_error").arg(status));
        const auto items = object.value("items").toArray();
        for (const auto &value : items) {
            const auto session = value.toObject();
            outbox::Span span;
            span.start = seconds(session.value("startedAt"));
            span.end = seconds(session.value("endedAt"));
            // A list that cannot be read must not look like an empty one.
            if (!span.start || !span.end)
                return finish(Outcome::Failed, strings::get("upload.unexpected_answer"));
            spans_.append(span);
        }
        if (spans_.size() < object.value("total").toInt() && !items.isEmpty()) {
            if (page >= maxSessionPages)
                return finish(Outcome::Failed, strings::get("upload.unexpected_answer"));
            return listSessions(page + 1);
        }
        restore();
    });
}

void BookUpload::restore()
{
    auto stored = storedBook();
    stored.restore = std::make_shared<QVector<outbox::Span>>(spans_);
    client_.syncStoredBook(stored, [this](const QString &error) {
        if (!error.isEmpty())
            return finish(Outcome::Failed, error);
        const int sent = client_.restorable(), restored = client_.restored();
        Result result;
        result.outcome = Outcome::Synced;
        result.restored = restored;
        result.message = restored ? strings::get("upload.restored").arg(restored).arg(sent)
                : sent            ? strings::get("upload.nothing_missing").arg(sent)
                                  : strings::get("upload.nothing_sent");
        finish(result);
    });
}

void BookUpload::chooseTarget()
{
    const auto keyPath = bookOrbitKeyPath(accountPath_);
    apiKey_ = readBookOrbitKey(keyPath);
    if (apiKey_.isEmpty())
        return finish(Outcome::Failed,
                      strings::get("upload.no_key").arg(QDir::toNativeSeparators(keyPath)), true);
    library_ = readLibraryName(accountPath_);
    if (library_.isEmpty())
        return upload(apiUrl(client_.server(), QStringLiteral("/book-dock/upload")),
                      strings::get("upload.sent"), false);

    request(apiUrl(client_.server(), QStringLiteral("/libraries")), nullptr,
            [this](int status, const QByteArray &body) {
                const auto libraries = QJsonDocument::fromJson(body);
                if (status != 200 || !libraries.isArray())
                    return failStatus(status, body);
                QStringList names;
                for (const auto &value : libraries.array()) {
                    const auto object = value.toObject();
                    const auto name = object.value("name").toString();
                    const int id = object.value("id").toInt();
                    if (id > 0 && name.trimmed().compare(library_, Qt::CaseInsensitive) == 0)
                        return upload(apiUrl(client_.server(),
                                             QStringLiteral("/libraries/%1/upload").arg(id)),
                                      strings::get("upload.sent_to_library").arg(name), true);
                    names << name;
                }
                finish(Outcome::Failed,
                       strings::get("upload.no_library")
                               .arg(library_, names.join(QStringLiteral(", ")).left(300)),
                       true);
            });
}

void BookUpload::upload(const QUrl &url, const QString &sentMessage, bool toLibrary)
{
    auto *parts = new QHttpMultiPart(QHttpMultiPart::FormDataType);
    auto *file = new QFile(book_.path, parts);
    if (!file->open(QIODevice::ReadOnly)) {
        delete parts;
        return finish(Outcome::Failed, strings::get("upload.unreadable"));
    }
    // BookOrbit reads the name as UTF-8 and takes it literally, as browsers send it.
    auto name = book_.name.toUtf8();
    name.replace('"', "'").replace('\r', ' ').replace('\n', ' ').replace('\\', '_');
    QHttpPart part;
    part.setRawHeader("Content-Disposition", "form-data; name=\"file\"; filename=\"" + name + "\"");
    part.setRawHeader("Content-Type", "application/octet-stream");
    part.setBodyDevice(file);
    parts->append(part);

    request(url, parts, [this, sentMessage, toLibrary](int status, const QByteArray &body) {
        if (status == 200 || status == 201) {
            if (!sendData_)
                return finish(Outcome::Sent, sentMessage);
            // A book waiting in Book Dock has nothing to sync with yet.
            if (!toLibrary)
                return finish(Outcome::Sent,
                              sentMessage + QStringLiteral(" ")
                                      + strings::get("upload.data_after_accept"));
            return sendData(sentMessage, 1);
        }
        // The library already has a file of this name.
        if (status == 409)
            return finish(Outcome::Failed, strings::get("upload.name_taken"));
        failStatus(status, body);
    });
}

void BookUpload::request(const QUrl &url, QHttpMultiPart *parts,
                         std::function<void(int, QByteArray)> done)
{
    QNetworkRequest request(url);
    request.setRawHeader("Authorization", "Bearer " + apiKey_);
    request.setRawHeader("Accept", "application/json");
#if QT_VERSION >= QT_VERSION_CHECK(5, 9, 0)
    // The key is for this server only.
    request.setAttribute(QNetworkRequest::RedirectPolicyAttribute,
                         QNetworkRequest::ManualRedirectPolicy);
#endif
    auto *reply = parts ? http_->post(request, parts) : http_->get(request);
    if (parts)
        parts->setParent(reply);
    reply_ = reply;

    auto *stall = new QTimer(reply);
    stall->setSingleShot(true);
    connect(stall, &QTimer::timeout, reply, &QNetworkReply::abort);
    const auto moved = [stall](qint64, qint64) { stall->start(stallMilliseconds); };
    connect(reply, &QNetworkReply::uploadProgress, this, moved);
    connect(reply, &QNetworkReply::downloadProgress, this, moved);
    stall->start(stallMilliseconds);
    connect(reply, &QNetworkReply::finished, this, [this, reply, stall, done] {
        stall->stop();
        reply->deleteLater();
        reply_ = nullptr;
        const int status = reply->attribute(QNetworkRequest::HttpStatusCodeAttribute).toInt();
        // Keep the address, key and book name out of diagnostics.
        diagnostic("bookorbit-request-finished",
                   qt::object({ { "network_error", int(reply->error()) },
                                { "http_status", status } }));
        done(status, reply->read(256 * 1024));
    });
}

void BookUpload::failStatus(int status, const QByteArray &body)
{
    // A refused file is about this book; the rest would meet any book.
    finish(Outcome::Failed, uploadFailure(status, body), status != 400 && status != 413);
}

void BookUpload::finish(Outcome outcome, const QString &message, bool stopsOthers)
{
    Result result;
    result.outcome = outcome;
    result.message = message;
    result.stopsOthers = stopsOthers;
    finish(result);
}

void BookUpload::finish(const Result &result)
{
    apiKey_.clear();
    holdNetwork(false);
    const auto done = std::move(done_);
    done_ = {};
    if (done)
        done(result);
}
} // namespace kobalt::kosync

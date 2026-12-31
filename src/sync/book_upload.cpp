#include "book_upload.h"
#include "kosync_progress.h"
#include "support/diagnostics.h"
#include "support/qt_compat.h"
#include "support/strings.h"
#include <QDir>
#include <QFile>
#include <QFileInfo>
#include <QHttpMultiPart>
#include <QJsonDocument>
#include <QJsonObject>
#include <QNetworkAccessManager>
#include <QNetworkReply>
#include <QTimer>

namespace kobalt::kosync {
namespace {
// Given up after this long without a byte moving either way.
constexpr int stallMilliseconds = 60000;

// Empty when the sync server's address does not lead to BookOrbit's API.
QUrl uploadUrl(const QString &server)
{
    auto url = serverUrl(server);
    auto path = url.path();
    const auto suffix = QStringLiteral("/koreader");
    if (!url.isValid() || !path.endsWith(suffix))
        return {};
    path.chop(suffix.size());
    url.setPath(path + QStringLiteral("/book-dock/upload"));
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

BookUpload::BookUpload(const QString &accountPath, std::unique_ptr<QNetworkAccessManager> http,
                       const SyncNetworkFactory &network, QObject *parent)
    : QObject(parent),
      accountPath_(accountPath),
      http_(http ? std::move(http) : std::make_unique<QNetworkAccessManager>()),
      wifi_(network ? network() : nullptr),
      client_(accountPath, nullptr, http_.get())
{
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

void BookUpload::start(const Book &book, std::function<void(QString)> done)
{
    if (busy())
        return done(strings::get("upload.busy"));
    done_ = std::move(done);
    book_ = book;
    holdNetwork(true);
    if (!client_.signedIn() || !client_.bookOrbit())
        return finish(strings::get("upload.not_signed_in"));
    if (uploadUrl(client_.server()).isEmpty())
        return finish(strings::get("upload.no_book_dock"));
    if (!wifi_ || wifi_->connected())
        return check();
    // The user asked, so Wi-Fi may be turned on and stays on.
    QPointer<BookUpload> guard(this);
    wifi_->prepare(true, [guard](bool connected) {
        if (!guard || !guard->busy())
            return;
        if (connected)
            guard->check();
        else
            guard->finish(strings::get("upload.offline"));
    });
}

void BookUpload::check()
{
    QFile file(book_.path);
    const auto digest = file.open(QIODevice::ReadOnly) ? documentDigest(file) : QByteArray();
    if (digest.size() != 32)
        return finish(strings::get("upload.unreadable"));
    client_.findBook(digest, book_.title, book_.author, [this](bool found, const QString &error) {
        if (!error.isEmpty())
            return finish(error);
        if (found)
            return finish(strings::get("upload.already_there"));
        upload();
    });
}

void BookUpload::upload()
{
    const auto keyPath = bookOrbitKeyPath(accountPath_);
    apiKey_ = readBookOrbitKey(keyPath);
    if (apiKey_.isEmpty())
        return finish(strings::get("upload.no_key").arg(QDir::toNativeSeparators(keyPath)));

    auto *parts = new QHttpMultiPart(QHttpMultiPart::FormDataType);
    auto *file = new QFile(book_.path, parts);
    if (!file->open(QIODevice::ReadOnly)) {
        delete parts;
        return finish(strings::get("upload.unreadable"));
    }
    // BookOrbit reads the name as UTF-8 and takes it literally, as browsers send it.
    auto name = book_.name.toUtf8();
    name.replace('"', "'").replace('\r', ' ').replace('\n', ' ').replace('\\', '_');
    QHttpPart part;
    part.setRawHeader("Content-Disposition", "form-data; name=\"file\"; filename=\"" + name + "\"");
    part.setRawHeader("Content-Type", "application/octet-stream");
    part.setBodyDevice(file);
    parts->append(part);

    QNetworkRequest request(uploadUrl(client_.server()));
    request.setRawHeader("Authorization", "Bearer " + apiKey_);
    request.setRawHeader("Accept", "application/json");
#if QT_VERSION >= QT_VERSION_CHECK(5, 9, 0)
    // The key is for this server only.
    request.setAttribute(QNetworkRequest::RedirectPolicyAttribute,
                         QNetworkRequest::ManualRedirectPolicy);
#endif
    auto *reply = http_->post(request, parts);
    parts->setParent(reply);
    reply_ = reply;

    auto *stall = new QTimer(reply);
    stall->setSingleShot(true);
    connect(stall, &QTimer::timeout, reply, &QNetworkReply::abort);
    const auto moved = [stall](qint64, qint64) { stall->start(stallMilliseconds); };
    connect(reply, &QNetworkReply::uploadProgress, this, moved);
    connect(reply, &QNetworkReply::downloadProgress, this, moved);
    stall->start(stallMilliseconds);
    connect(reply, &QNetworkReply::finished, this, [this, reply, stall] {
        stall->stop();
        reply->deleteLater();
        reply_ = nullptr;
        const int status = reply->attribute(QNetworkRequest::HttpStatusCodeAttribute).toInt();
        // Keep the address, key and book name out of diagnostics.
        diagnostic("bookorbit-upload-finished",
                   qt::object({ { "network_error", int(reply->error()) },
                                { "http_status", status } }));
        if (status == 200 || status == 201)
            return finish(strings::get("upload.sent"));
        finish(uploadFailure(status, reply->read(4096)));
    });
}

void BookUpload::finish(const QString &message)
{
    apiKey_.clear();
    holdNetwork(false);
    const auto done = std::move(done_);
    done_ = {};
    if (done)
        done(message);
}
} // namespace kobalt::kosync

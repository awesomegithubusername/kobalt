#pragma once
#include "kosync.h"
#include "platform/api/sync_network.h"
#include <QPointer>

class QNetworkReply;

namespace kobalt::kosync {
// Where Kobalt looks for the BookOrbit API key, beside the sync account. The
// account's own password is only good for progress, not for uploading.
QString bookOrbitKeyPath(const QString &accountPath);
// Empty when the file holds no key.
QByteArray readBookOrbitKey(const QString &path);

// Sends one book to BookOrbit's Book Dock, unless BookOrbit already has it.
class BookUpload : public QObject
{
public:
    struct Book
    {
        QString path, name, title, author;
    };

    BookUpload(const QString &accountPath, std::unique_ptr<QNetworkAccessManager> http,
               const SyncNetworkFactory &network, QObject *parent = nullptr);
    ~BookUpload() override;

    bool busy() const { return bool(done_); }

    // done gets the text to show. It does not run when this object is destroyed.
    void start(const Book &book, std::function<void(QString message)> done);

private:
    void check();
    void upload();
    void finish(const QString &message);

    const QString accountPath_;
    std::unique_ptr<QNetworkAccessManager> http_;
    std::unique_ptr<SyncNetwork> wifi_;
    Client client_;
    Book book_;
    QByteArray apiKey_;
    QPointer<QNetworkReply> reply_;
    std::function<void(QString)> done_;
};
} // namespace kobalt::kosync

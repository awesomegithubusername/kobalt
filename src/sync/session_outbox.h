#pragma once
#include <QByteArray>
#include <QJsonArray>
#include <QJsonObject>
#include <QString>
#include <QVector>

// What BookOrbit already has of each book's reading sessions, so that a sync
// sends only the rest. The sessions themselves stay with their readers:
// Kobalt's saved history and Kobo's database. GUI thread only.
namespace kobalt::kosync::outbox {
QString path(const QString &accountPath);
// Creates the file, or empties it when the account changed.
bool enable(const QString &file, const QString &account);
// Forgets what one reader has sent, so that all of it is sent again.
void forget(const QString &file, bool kobo);

// Marks what was sent of one book, so that the next sync sends it once more,
// exactly as before. The server ignores what it still has.
void resend(const QString &file, const QByteArray &document);

// One saved session, as its reader has it now.
struct Session
{
    bool kobo = false;
    qint64 startedMs = 0, activeMs = 0, observedMs = 0;
    // Where a Kobalt session began and ended in the book, when known.
    double from = -1, to = -1;
};

// The part of one session in a request.
struct Part
{
    bool kobo = false;
    QString key;
    qint64 sentSeconds = 0, until = 0;
    int page = -1; // where it ended, when known
    QJsonArray events; // everything sent of this session, for sending it again
};

struct Batch
{
    QByteArray document;
    QJsonObject body; // empty when the server has everything
    QVector<Part> parts;
};

// The next sessions of one book with reading the server lacks. `sessions` are
// oldest first.
Batch batch(const QString &file, const QString &deviceId, const QByteArray &document,
            const QVector<Session> &sessions);
// Records an accepted batch. False if nothing was recorded, which includes a
// book the server does not have.
bool acknowledge(const QString &file, const Batch &batch, const QJsonObject &response);
} // namespace kobalt::kosync::outbox

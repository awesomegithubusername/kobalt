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
    int restore = 0; // which restored copy this is
};

struct Batch
{
    QByteArray document;
    QJsonObject body; // empty when the server has everything
    QVector<Part> parts;
};

// A time span in which the server has a session, in seconds since 1970.
struct Span
{
    qint64 start = 0, end = 0;
};

// A session that was sent and that the server no longer has.
struct Missing
{
    Session session;
    // The server remembers a deletion for the device that sent the session,
    // and ignores the same page at the same second from any other. So each
    // restored copy has its own device id and starts this many seconds later.
    int restore = 1;
};

// The sent sessions of one book that no span on the server covers. `sent` gets
// how many sessions were looked at.
QVector<Missing> missing(const QString &file, const QByteArray &document,
                         const QVector<Session> &sessions, const QVector<Span> &have,
                         int *sent = nullptr);

// The next sessions of one book with reading the server lacks. `sessions` are
// oldest first. With `restore`, they are instead all sent again as that copy.
Batch batch(const QString &file, const QString &deviceId, const QByteArray &document,
            const QVector<Session> &sessions, int restore = 0);
// Records an accepted batch. False if nothing was recorded, which includes a
// book the server does not have.
bool acknowledge(const QString &file, const Batch &batch, const QJsonObject &response);
} // namespace kobalt::kosync::outbox

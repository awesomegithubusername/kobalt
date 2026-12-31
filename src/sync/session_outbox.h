#pragma once
#include <QByteArray>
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
// Remembers where in the book a Kobalt session was read, as fractions from 0 to
// 1. Kobalt's history does not record it.
bool note(const QString &file, const QByteArray &document, qint64 sessionStartedMs, double from,
          double to);
// Forgets what one reader has sent, so that all of it is sent again.
void forget(const QString &file, bool kobo);

// One saved session, as its reader has it now.
struct Session
{
    bool kobo = false;
    qint64 startedMs = 0, activeMs = 0, observedMs = 0;
};

// The part of one session in a request.
struct Part
{
    bool kobo = false;
    QString key;
    qint64 sentSeconds = 0, until = 0;
    int page = 0;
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

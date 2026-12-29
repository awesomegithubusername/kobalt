#pragma once
#include <QByteArray>
#include <QJsonObject>
#include <QString>
#include <QStringList>

// Finished reading sessions waiting for BookOrbit. The file exists only after a
// successful sync with a BookOrbit account, so nothing is recorded otherwise.
// GUI thread only.
namespace kobalt::kosync::outbox {
QString path(const QString &accountPath);
// Creates the file, or empties it when the account changed.
bool enable(const QString &file, const QString &account);
void disable(const QString &file);
// Positions are fractions of the book, 0 to 1.
bool add(const QString &file, const QByteArray &document, qint64 startedMs, qint64 activeMs,
         double from, double to);

struct Batch
{
    QJsonObject body; // empty when nothing is waiting
    QStringList ids;
};

Batch batch(const QString &file, const QString &deviceId);
// Removes accepted sessions. Unmatched books stay, behind the others.
bool acknowledge(const QString &file, const QStringList &ids, const QJsonObject &response);
} // namespace kobalt::kosync::outbox

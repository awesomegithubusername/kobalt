#include "session_outbox.h"
#include <QFile>
#include <QFileInfo>
#include <QJsonArray>
#include <QJsonDocument>
#include <QSaveFile>
#include <QUuid>
#include <cmath>

namespace kobalt::kosync::outbox {
namespace {
constexpr int maxSessions = 500, batchSize = 50, scale = 10000;
// A part of a session needs two events. The server rejects longer ones.
constexpr qint64 minSeconds = 2, maxSeconds = 86400;

QJsonObject read(const QString &file)
{
    QFile input(file);
    if (!input.open(QIODevice::ReadOnly))
        return {};
    return QJsonDocument::fromJson(input.readAll()).object();
}

bool write(const QString &file, const QJsonObject &object)
{
    QSaveFile output(file);
    if (!output.open(QIODevice::WriteOnly))
        return false;
    output.write(QJsonDocument(object).toJson(QJsonDocument::Compact));
    return output.commit();
}

int page(double fraction)
{
    return qBound(0, int(std::lround(fraction * scale)), scale);
}

QJsonObject event(int at, qint64 start, qint64 seconds)
{
    QJsonObject object;
    object["page"] = at;
    object["startTime"] = double(start);
    object["durationSeconds"] = double(seconds);
    object["totalPages"] = scale;
    return object;
}
} // namespace

QString path(const QString &accountPath)
{
    return QFileInfo(accountPath).path() + "/bookorbit-sessions.json";
}

bool enable(const QString &file, const QString &account)
{
    if (read(file).value("account").toString() == account)
        return true;
    QJsonObject object;
    object["account"] = account;
    object["sessions"] = QJsonArray();
    return write(file, object);
}

void disable(const QString &file)
{
    QFile::remove(file);
}

bool add(const QString &file, const QByteArray &document, qint64 startedMs, qint64 activeMs,
         double from, double to)
{
    auto object = read(file);
    const qint64 start = startedMs / 1000, seconds = qMin(activeMs / 1000, maxSeconds);
    if (object.isEmpty() || document.size() != 32 || start < 1 || seconds < minSeconds)
        return false;
    QJsonObject session;
    session["id"] = QUuid::createUuid().toString();
    session["hash"] = QString::fromLatin1(document);
    session["start"] = double(start);
    session["seconds"] = double(seconds);
    session["from"] = page(from);
    session["to"] = page(to);
    auto sessions = object.value("sessions").toArray();
    sessions.append(session);
    while (sessions.size() > maxSessions)
        sessions.removeFirst();
    object["sessions"] = sessions;
    return write(file, object);
}

Batch batch(const QString &file, const QString &deviceId)
{
    Batch result;
    QJsonArray books;
    for (const auto &value : read(file).value("sessions").toArray()) {
        if (books.size() == batchSize)
            break;
        const auto session = value.toObject();
        const auto start = qint64(session.value("start").toDouble());
        const auto seconds = qint64(session.value("seconds").toDouble());
        // Two events carry both positions and never leave a gap that the
        // server would split into two sessions.
        QJsonArray events;
        events.append(event(session.value("from").toInt(), start, seconds - 1));
        events.append(event(session.value("to").toInt(), start + seconds - 1, 1));
        QJsonObject book;
        book["hash"] = session.value("hash");
        book["events"] = events;
        books.append(book);
        result.ids.append(session.value("id").toString());
    }
    if (books.isEmpty())
        return result;
    result.body["deviceId"] = QString(deviceId).remove('{').remove('}');
    result.body["deviceModel"] = QString("Kobalt");
    result.body["pluginVersion"] = QString("kobalt");
    result.body["books"] = books;
    return result;
}

bool acknowledge(const QString &file, const QStringList &ids, const QJsonObject &response)
{
    auto object = read(file);
    if (object.isEmpty() || !response.value("results").isArray()
        || !response.value("unmatched").isArray())
        return false;
    QStringList unmatched;
    for (const auto &hash : response.value("unmatched").toArray())
        unmatched.append(hash.toString());
    QJsonArray waiting, retry;
    for (const auto &value : object.value("sessions").toArray()) {
        const auto session = value.toObject();
        if (!ids.contains(session.value("id").toString()))
            waiting.append(session);
        else if (unmatched.contains(session.value("hash").toString()))
            retry.append(session);
    }
    for (const auto &value : retry)
        waiting.append(value);
    object["sessions"] = waiting;
    return write(file, object);
}
} // namespace kobalt::kosync::outbox

#include "session_outbox.h"
#include <QFile>
#include <QFileInfo>
#include <QJsonArray>
#include <QJsonDocument>
#include <QSaveFile>
#include <QStringList>
#include <cmath>

namespace kobalt::kosync::outbox {
namespace {
constexpr int format = 2, batchSize = 200, scale = 10000;
// BookOrbit needs a page. Without a known position, this one reads as no
// progress and is not the opening page, which could start a reread.
constexpr int unknownPage = 2, unknownPages = 1000000;
// A part of a session needs two events. The server rejects longer ones.
constexpr qint64 minSeconds = 2, maxSeconds = 86400;
constexpr int maxEvents = 500; // BookOrbit's limit for one request

QJsonObject read(const QString &file)
{
    QFile input(file);
    if (!input.open(QIODevice::ReadOnly))
        return {};
    const auto object = QJsonDocument::fromJson(input.readAll()).object();
    return object.value("version").toInt() == format ? object : QJsonObject();
}

bool write(const QString &file, const QJsonObject &object)
{
    QSaveFile output(file);
    if (!output.open(QIODevice::WriteOnly))
        return false;
    output.write(QJsonDocument(object).toJson(QJsonDocument::Compact));
    return output.commit();
}

const char *reader(bool kobo)
{
    return kobo ? "kobo" : "kobalt";
}

int page(double fraction)
{
    return qBound(0, int(std::lround(fraction * scale)), scale);
}

QJsonObject event(int at, qint64 start, qint64 seconds, int pages)
{
    QJsonObject object;
    object["page"] = at;
    object["startTime"] = double(start);
    object["durationSeconds"] = double(seconds);
    object["totalPages"] = pages;
    return object;
}

// Changes one session's record.
template <typename Change>
void change(QJsonObject &object, const QString &document, bool kobo, const QString &key,
            Change apply)
{
    auto books = object.value("books").toObject();
    auto book = books.value(document).toObject();
    auto sessions = book.value(reader(kobo)).toObject();
    auto session = sessions.value(key).toObject();
    apply(session);
    sessions[key] = session;
    book[reader(kobo)] = sessions;
    books[document] = book;
    object["books"] = books;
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
    object["version"] = format;
    object["account"] = account;
    object["books"] = QJsonObject();
    return write(file, object);
}

void forget(const QString &file, bool kobo)
{
    auto object = read(file);
    if (object.isEmpty())
        return;
    auto books = object.value("books").toObject();
    for (const auto &document : books.keys()) {
        auto book = books.value(document).toObject();
        book.remove(reader(kobo));
        books[document] = book;
    }
    object["books"] = books;
    write(file, object);
}

void resend(const QString &file, const QByteArray &document)
{
    auto object = read(file);
    if (object.isEmpty())
        return;
    const auto hash = QString::fromLatin1(document);
    const auto records = object.value("books").toObject().value(hash).toObject();
    for (const bool kobo : { false, true })
        for (const auto &key : records.value(reader(kobo)).toObject().keys())
            change(object, hash, kobo, key, [](QJsonObject &session) { session["again"] = true; });
    write(file, object);
}

Batch batch(const QString &file, const QString &deviceId, const QByteArray &document,
            const QVector<Session> &sessions)
{
    Batch result;
    result.document = document;
    const auto object = read(file);
    if (object.isEmpty() || document.size() != 32)
        return result;
    const auto hash = QString::fromLatin1(document);
    const auto records = object.value("books").toObject().value(hash).toObject();
    QJsonArray events;
    for (const auto &session : sessions) {
        if (result.parts.size() == batchSize)
            break;
        const qint64 began = session.startedMs / 1000;
        const auto key = QString::number(began);
        const auto record = records.value(reader(session.kobo)).toObject().value(key).toObject();
        const auto sent = qint64(record.value("sent").toDouble());
        const qint64 total = qMin(session.activeMs / 1000, maxSeconds), seconds = total - sent;
        const bool again = sent && record.value("again").toBool();
        const bool more = seconds >= minSeconds;
        if (began < 1 || (!more && !again))
            continue;

        int from = unknownPage, to = unknownPage, pages = unknownPages;
        auto history = record.value("events").toArray();
        if (again && history.isEmpty()) {
            // Sent before the events were kept, normally as this one part.
            const qint64 start = qint64(record.value("until").toDouble()) - sent;
            if (!session.kobo && session.from >= 0 && record.contains("last")) {
                from = page(session.from);
                to = record.value("last").toInt();
                pages = scale;
            }
            history.append(event(from, start, sent - 1, pages));
            history.append(event(to, start + sent - 1, 1, pages));
        }
        const auto replay = again ? history : QJsonArray();
        if (!events.isEmpty() && events.size() + replay.size() + 2 > maxEvents)
            break;
        for (const auto &value : replay)
            events.append(value);

        Part part;
        part.kobo = session.kobo;
        part.key = key;
        part.sentSeconds = sent;
        part.until = qint64(record.value("until").toDouble());
        if (more) {
            // The first part starts with the session. A later one ends where the
            // session was last seen, after what was already sent.
            const qint64 start =
                    sent ? qMax(part.until, session.observedMs / 1000 - seconds) : began;
            from = to = unknownPage;
            pages = unknownPages;
            if (!session.kobo && session.from >= 0 && session.to >= 0) {
                // A later part starts where the one before it ended.
                from = record.contains("last") ? record.value("last").toInt() : page(session.from);
                to = part.page = page(session.to);
                pages = scale;
            }
            // Two events carry both positions and never leave a gap that the
            // server would split into two sessions.
            for (const auto &object : { event(from, start, seconds - 1, pages),
                                        event(to, start + seconds - 1, 1, pages) }) {
                events.append(object);
                if (!sent || !history.isEmpty())
                    history.append(object);
            }
            part.sentSeconds = total;
            part.until = start + seconds;
        }
        part.events = history;
        result.parts.append(part);
    }
    if (events.isEmpty())
        return result;
    QJsonObject book;
    book["hash"] = hash;
    book["events"] = events;
    result.body["deviceId"] = QString(deviceId).remove('{').remove('}');
    result.body["deviceModel"] = QString("Kobalt");
    result.body["pluginVersion"] = QString("kobalt");
    // Qt 5.2 has no initializer list for arrays.
    QJsonArray books;
    books.append(book);
    result.body["books"] = books;
    return result;
}

bool acknowledge(const QString &file, const Batch &batch, const QJsonObject &response)
{
    auto object = read(file);
    if (object.isEmpty() || !response.value("results").isArray()
        || !response.value("unmatched").isArray()
        || !response.value("unmatched").toArray().isEmpty())
        return false;
    for (const auto &part : batch.parts)
        change(object, QString::fromLatin1(batch.document), part.kobo, part.key,
               [&part](QJsonObject &session) {
                   session["sent"] = double(part.sentSeconds);
                   session["until"] = double(part.until);
                   session.remove("again");
                   if (!part.events.isEmpty())
                       session["events"] = part.events;
                   if (part.page >= 0)
                       session["last"] = part.page;
               });
    return write(file, object);
}
} // namespace kobalt::kosync::outbox

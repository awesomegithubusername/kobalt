#include "nickel_sessions.h"
#include <QDataStream>
#include <QFile>
#include <QSqlDatabase>
#include <QSqlQuery>
#include <QUuid>
#include <QVariant>
#include <algorithm>

namespace kobalt {
namespace {
// The event for closing a book; the query's other type, 1020, opens one.
constexpr int sessionEnd = 1021;
// A longer pair is most likely a missing event or a clock change.
constexpr qint64 longestSeconds = 12 * 3600;
// The two readers do not record a boundary at the same instant.
constexpr qint64 overlapSlack = 60000;

// ExtraData is a QMap<QString, QVariant> written with Qt 4 streams. Keys are
// read one at a time, so a value that fails later keeps the timestamps.
QVector<qint64> timestamps(const QByteArray &blob)
{
    QDataStream stream(blob);
    stream.setVersion(QDataStream::Qt_4_8);
    quint32 count = 0;
    stream >> count;
    for (quint32 i = 0; i < count && stream.status() == QDataStream::Ok; ++i) {
        QString key;
        QVariant value;
        stream >> key >> value;
        if (stream.status() != QDataStream::Ok || key != QLatin1String("eventTimestamps"))
            continue;
        QVector<qint64> result;
        for (const auto &item : value.toList())
            result.append(item.toLongLong());
        return result;
    }
    return {};
}

struct Book
{
    QString title, author;
    int percent = -1;
    QVector<QPair<qint64, int>> events; // seconds, 0 start or 1 end
};

bool readBooks(QSqlDatabase &db, QMap<QString, Book> *books)
{
    QSqlQuery query(db);
    query.setForwardOnly(true);
    if (!query.exec(QStringLiteral("SELECT ContentID,EventType,CAST(ExtraData AS BLOB) FROM Event "
                                   "WHERE EventType IN (1020,1021) AND ContentID IS NOT NULL")))
        return false;
    while (query.next()) {
        const int kind = query.value(1).toInt() == sessionEnd ? 1 : 0;
        auto &book = (*books)[query.value(0).toString()];
        for (const auto time : timestamps(query.value(2).toByteArray()))
            book.events.append(qMakePair(time, kind));
    }
    query.prepare(QStringLiteral("SELECT Title,Attribution,___PercentRead FROM content "
                                 "WHERE ContentID=? AND ContentType='6'"));
    for (auto it = books->begin(); it != books->end(); ++it) {
        query.addBindValue(it.key());
        if (query.exec() && query.next()) {
            it->title = query.value(0).toString();
            it->author = query.value(1).toString();
            it->percent = query.value(2).toInt();
        }
        query.finish();
        if (it->title.isEmpty())
            it->title = it.key().section('/', -1);
    }
    return true;
}
} // namespace

void addNickelSessions(const QString &database, ActivityRecords *records)
{
    if (database.isEmpty() || !QFile::exists(database))
        return;
    QMap<QString, Book> books;
    const auto name = QStringLiteral("kobalt-nickel-") + QUuid::createUuid().toString();
    {
        auto db = QSqlDatabase::addDatabase(QStringLiteral("QSQLITE"), name);
        db.setDatabaseName(database);
        db.setConnectOptions(QStringLiteral("QSQLITE_OPEN_READONLY;QSQLITE_BUSY_TIMEOUT=100"));
        if (!db.open() || !readBooks(db, &books))
            books.clear();
    }
    QSqlDatabase::removeDatabase(name);

    const auto kobalt = records->sessions;
    for (auto it = books.begin(); it != books.end(); ++it) {
        std::sort(it->events.begin(), it->events.end());
        qint64 open = 0;
        for (const auto &event : it->events) {
            if (event.second == 0) {
                open = event.first;
                continue;
            }
            const qint64 start = open;
            open = 0;
            if (start <= 0 || event.first <= start || event.first - start > longestSeconds)
                continue;
            ActivitySession session;
            session.started = start * 1000;
            session.observed = event.first * 1000;
            session.milliseconds = session.observed - session.started;
            const bool ours =
                    std::any_of(kobalt.begin(), kobalt.end(), [&](const ActivitySession &k) {
                        return session.started < k.observed + overlapSlack
                                && k.started - overlapSlack < session.observed;
                    });
            if (ours)
                continue;
            session.book = session.identity = QStringLiteral("nickel:") + it.key();
            session.title = it->title + QStringLiteral(" (Kobo)");
            // A sideloaded book's file, for its cover.
            if (it.key().startsWith(QLatin1String("file:///")))
                session.sourceKey = it.key().mid(7);
            session.author = it->author;
            records->sessions.append(session);
            if (it->percent >= 0)
                records->percent.insert(session.identity, it->percent);
        }
    }
    std::stable_sort(records->sessions.begin(), records->sessions.end(),
                     [](const ActivitySession &a, const ActivitySession &b) {
                         return a.started < b.started;
                     });
}
} // namespace kobalt

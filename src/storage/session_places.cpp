#include "session_places.h"
#include "support/main_thread.h"
#include <QFile>
#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonObject>
#include <QSaveFile>

namespace kobalt::storage::places {
namespace {
QString path(const QString &directory)
{
    return directory + "/session-places.json";
}

QJsonObject read(const QString &directory)
{
    QFile input(path(directory));
    if (!input.open(QIODevice::ReadOnly))
        return {};
    return QJsonDocument::fromJson(input.readAll()).object();
}

bool write(const QString &directory, const QJsonObject &object)
{
    mainthread::BlockingOperation blockingOperation("session-places");
    QSaveFile output(path(directory));
    if (!output.open(QIODevice::WriteOnly))
        return false;
    output.write(QJsonDocument(object).toJson(QJsonDocument::Compact));
    return output.commit();
}

QJsonArray value(const Place &place)
{
    QJsonArray array;
    array.append(place.from);
    array.append(place.to);
    return array;
}
} // namespace

QHash<qint64, Place> load(const QString &directory)
{
    QHash<qint64, Place> places;
    const auto object = read(directory);
    for (auto it = object.constBegin(); it != object.constEnd(); ++it) {
        const auto array = it.value().toArray();
        if (array.size() == 2)
            places.insert(it.key().toLongLong(),
                          { array.at(0).toDouble(), array.at(1).toDouble() });
    }
    return places;
}

bool save(const QString &directory, const QHash<qint64, Place> &places)
{
    auto object = read(directory);
    bool changed = false;
    for (auto it = places.cbegin(); it != places.cend(); ++it) {
        const auto key = QString::number(it.key());
        const auto array = value(it.value());
        if (object.value(key).toArray() != array) {
            object[key] = array;
            changed = true;
        }
    }
    return !changed || write(directory, object);
}

bool note(const QString &directory, qint64 startedMs, double from, double to)
{
    const auto before = read(directory).value(QString::number(startedMs)).toArray();
    QHash<qint64, Place> place;
    place.insert(startedMs, { before.size() == 2 ? before.at(0).toDouble() : from, to });
    return save(directory, place);
}
} // namespace kobalt::storage::places

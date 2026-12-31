#pragma once
#include <QHash>
#include <QString>

// Where in its book each Kobalt session began and ended, as fractions from 0 to
// 1. The history stores positions, which only an open book can place, so what
// one opening found is kept for Activity and sync. Written on the GUI thread.
namespace kobalt::storage::places {
struct Place
{
    double from = -1, to = -1;
};

// By the start of the session, in milliseconds.
QHash<qint64, Place> load(const QString &directory);
bool save(const QString &directory, const QHash<qint64, Place> &places);
// Records an open session: it keeps where it first began.
bool note(const QString &directory, qint64 startedMs, double from, double to);
} // namespace kobalt::storage::places

#pragma once
#include "activity_records.h"

namespace kobalt {
// Adds the stock reader's sessions, read from KoboReader.sqlite without writing
// to it. Sessions that overlap a saved Kobalt session are left out, because
// Kobalt also reports its own reading to Nickel.
void addNickelSessions(const QString &database, ActivityRecords *records);
} // namespace kobalt

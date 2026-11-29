#pragma once

#include <QByteArray>
#include <QJsonObject>

// The plan as an iCalendar feed (RFC 5545) that calendar apps subscribe to:
// `/plan.ics` from `omaplan serve` and `omaplan ics`. Built from the plan.json
// object (docs/export.md) and nothing else -- no clock, no database -- so an
// unchanged plan gives the same bytes. The mapping is documented in
// docs/export.md under "Calendar feed".
namespace Ics {

QByteArray calendar(const QJsonObject &plan);

} // namespace Ics

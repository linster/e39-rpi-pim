// Small helpers shared by the services: gRPC errors from Akonadi, IDs,
// timestamps, colours.
#pragma once

#include "e39pim_api/v1/common.pb.h"

#include <grpcpp/grpcpp.h>

#include <google/protobuf/timestamp.pb.h>

#include <QColor>
#include <QDateTime>
#include <QString>
#include <QTimeZone>

#include <optional>

class KJob;

namespace e39pim {

// OK while Akonadi is running, else UNAVAILABLE (common.proto).
grpc::Status akonadiAvailable();
// OK, or INTERNAL with the job's error text.
grpc::Status jobStatus(KJob *job);
grpc::Status invalidArgument(const QString &message);
grpc::Status notFound(const QString &message);
// FAILED_PRECONDITION for mutation RPCs in global read-only mode.
grpc::Status readOnlyStatus();
// Parses a boolean env var ("1"/"true"/"yes" -> true, "0"/"false"/"no"/"" ->
// false, case-insensitive; anything else -> nullopt).
std::optional<bool> parseBoolEnv(const QString &value);

// Akonadi IDs (item, collection) <-> API IDs.
std::string toApiId(qint64 id);
std::optional<qint64> fromApiId(const std::string &id);

void setTimestamp(google::protobuf::Timestamp *timestamp, const QDateTime &dateTime);
void setDate(v1::Date *out, const QDate &date);
QDateTime fromTimestamp(const google::protobuf::Timestamp &timestamp);

// 0xAARRGGBB.
uint32_t toArgb(const QColor &color);
// A colour for a calendar that has none, stable for its ID.
uint32_t paletteColor(qint64 collectionId);

} // namespace e39pim

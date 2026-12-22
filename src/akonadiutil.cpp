#include "akonadiutil.h"

#include <Akonadi/ServerManager>
#include <KJob>

#include <array>
#include <charconv>
#include <limits>

namespace e39pim {

grpc::Status akonadiAvailable()
{
    if (Akonadi::ServerManager::state() != Akonadi::ServerManager::Running) {
        return grpc::Status(grpc::StatusCode::UNAVAILABLE, "Akonadi isn't running");
    }
    return grpc::Status::OK;
}

grpc::Status jobStatus(KJob *job)
{
    if (!job->error()) {
        return grpc::Status::OK;
    }
    return grpc::Status(grpc::StatusCode::INTERNAL, job->errorString().toStdString());
}

grpc::Status invalidArgument(const QString &message)
{
    return grpc::Status(grpc::StatusCode::INVALID_ARGUMENT, message.toStdString());
}

grpc::Status notFound(const QString &message)
{
    return grpc::Status(grpc::StatusCode::NOT_FOUND, message.toStdString());
}

grpc::Status readOnlyStatus()
{
    return grpc::Status(grpc::StatusCode::FAILED_PRECONDITION, "Bridge is running in read-only mode");
}

std::optional<bool> parseBoolEnv(const QString &value)
{
    const QString v = value.trimmed().toLower();
    if (v.isEmpty() || v == QLatin1StringView("0") || v == QLatin1StringView("false") || v == QLatin1StringView("no")) {
        return false;
    }
    if (v == QLatin1StringView("1") || v == QLatin1StringView("true") || v == QLatin1StringView("yes")) {
        return true;
    }
    return std::nullopt;
}

std::string toApiId(qint64 id)
{
    return std::to_string(id);
}

std::optional<qint64> fromApiId(const std::string &id)
{
    qint64 value = 0;
    const auto *end = id.data() + id.size();
    const auto [ptr, ec] = std::from_chars(id.data(), end, value);
    if (id.empty() || ec != std::errc() || ptr != end || value < 0) {
        return std::nullopt;
    }
    return value;
}

void setTimestamp(google::protobuf::Timestamp *timestamp, const QDateTime &dateTime)
{
    const qint64 ms = dateTime.toMSecsSinceEpoch();
    qint64 seconds = ms / 1000;
    qint64 millis = ms % 1000;
    if (millis < 0) {
        seconds -= 1;
        millis += 1000;
    }
    timestamp->set_seconds(seconds);
    timestamp->set_nanos(static_cast<int32_t>(millis * 1000000));
}

void setDate(v1::Date *out, const QDate &date)
{
    out->set_year(date.year());
    out->set_month(date.month());
    out->set_day(date.day());
}

QDateTime fromTimestamp(const google::protobuf::Timestamp &timestamp)
{
    constexpr qint64 MaxSeconds = std::numeric_limits<qint64>::max() / 1000 - 1;
    constexpr qint64 MinSeconds = std::numeric_limits<qint64>::min() / 1000 + 1;
    const qint64 secs = timestamp.seconds();
    const int32_t nanos = timestamp.nanos();
    if (secs > MaxSeconds || secs < MinSeconds || nanos < 0 || nanos >= 1000000000) {
        return {};
    }
    return QDateTime::fromMSecsSinceEpoch(secs * 1000 + nanos / 1000000, QTimeZone::UTC);
}

uint32_t toArgb(const QColor &color)
{
    return static_cast<uint32_t>(color.rgba());
}

uint32_t paletteColor(qint64 collectionId)
{
    // Distinct, readable on the HMI's dark themes.
    static constexpr std::array<uint32_t, 8> palette = {
        0xFF4FC3F7, // light blue
        0xFFFFB74D, // orange
        0xFF81C784, // green
        0xFFE57373, // red
        0xFFBA68C8, // purple
        0xFFFFF176, // yellow
        0xFF4DB6AC, // teal
        0xFFF06292, // pink
    };
    return palette[static_cast<size_t>(collectionId) % palette.size()];
}

} // namespace e39pim

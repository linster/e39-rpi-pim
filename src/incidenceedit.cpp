#include "incidenceedit.h"

#include "akonadiutil.h"
#include "mailtext.h"

#include <KCalendarCore/Attachment>
#include <KCalendarCore/CalFormat>
#include <KCalendarCore/ICalFormat>
#include <KCalendarCore/Recurrence>
#include <KCalendarCore/RecurrenceRule>

#include <google/protobuf/field_mask.pb.h>

#include <QSet>
#include <QUrl>

namespace e39pim {

namespace {

QDate toQDate(const v1::Date &d)
{
    return QDate(d.year(), d.month(), d.day());
}

std::optional<QTimeZone> zoneFor(const std::string &name, const QTimeZone &defaultZone)
{
    if (name.empty()) {
        return defaultZone;
    }
    QTimeZone zone(QByteArray::fromStdString(name));
    if (!zone.isValid()) {
        return std::nullopt;
    }
    return zone;
}

KCalendarCore::Incidence::Status fromProto(v1::EventStatus status)
{
    switch (status) {
    case v1::EVENT_STATUS_CONFIRMED:
        return KCalendarCore::Incidence::StatusConfirmed;
    case v1::EVENT_STATUS_TENTATIVE:
        return KCalendarCore::Incidence::StatusTentative;
    case v1::EVENT_STATUS_CANCELLED:
        return KCalendarCore::Incidence::StatusCanceled;
    default:
        return KCalendarCore::Incidence::StatusNone;
    }
}

// A date for KCalendarCore's all-day fields (the time is ignored).
QDateTime allDayDateTime(const QDate &date)
{
    return QDateTime(date, QTime(0, 0), QTimeZone::LocalTime);
}

grpc::Status applyTimes(const v1::Event &in, const KCalendarCore::Event::Ptr &event, const QTimeZone &defaultZone)
{
    if (in.all_day()) {
        if (!in.has_start_date() || !in.has_end_date()) {
            return invalidArgument(QStringLiteral("an all-day event needs start_date and end_date"));
        }
        const QDate start = toQDate(in.start_date());
        const QDate end = toQDate(in.end_date());
        if (!start.isValid() || !end.isValid()) {
            return invalidArgument(QStringLiteral("invalid start_date or end_date"));
        }
        if (start >= end) {
            return invalidArgument(QStringLiteral("start_date must be before end_date (end_date is exclusive)"));
        }
        event->setAllDay(true);
        event->setDtStart(allDayDateTime(start));
        event->setDtEnd(allDayDateTime(end.addDays(-1))); // KCalendarCore: inclusive
        return grpc::Status::OK;
    }
    if (!in.has_start() || !in.has_end()) {
        return invalidArgument(QStringLiteral("a timed event needs start and end"));
    }
    const auto zone = zoneFor(in.time_zone(), defaultZone);
    if (!zone) {
        return invalidArgument(QStringLiteral("unknown time zone %1").arg(QString::fromStdString(in.time_zone())));
    }
    const QDateTime start = fromTimestamp(in.start()).toTimeZone(*zone);
    const QDateTime end = fromTimestamp(in.end()).toTimeZone(*zone);
    if (!start.isValid() || !end.isValid()) {
        return invalidArgument(QStringLiteral("invalid start or end timestamp"));
    }
    if (start >= end) {
        return invalidArgument(QStringLiteral("start must be before end"));
    }
    event->setAllDay(false);
    event->setDtStart(start);
    event->setDtEnd(end);
    return grpc::Status::OK;
}

grpc::Status applyRrule(const std::string &rrule, const KCalendarCore::Event::Ptr &event)
{
    event->recurrence()->clear();
    if (rrule.empty()) {
        return grpc::Status::OK;
    }
    auto *rule = new KCalendarCore::RecurrenceRule();
    KCalendarCore::ICalFormat format;
    QString value = QString::fromStdString(rrule).trimmed();
    if (value.startsWith(QLatin1StringView("RRULE:"), Qt::CaseInsensitive)) {
        value = value.mid(6);
    }
    if (!format.fromString(rule, value) || rule->recurrenceType() == KCalendarCore::RecurrenceRule::rNone) {
        delete rule;
        return invalidArgument(QStringLiteral("invalid rrule %1").arg(QString::fromStdString(rrule)));
    }
    rule->setStartDt(event->dtStart());
    rule->setAllDay(event->allDay());
    event->recurrence()->addRRule(rule);
    return grpc::Status::OK;
}

} // namespace

EventFields EventFields::all()
{
    return {true, true, true, true, true, true, true};
}

std::optional<EventFields> eventFields(const google::protobuf::FieldMask &mask, grpc::Status *error)
{
    if (mask.paths_size() == 0) {
        return EventFields::all();
    }
    EventFields fields;
    for (const auto &path : mask.paths()) {
        if (path == "summary") {
            fields.summary = true;
        } else if (path == "location") {
            fields.location = true;
        } else if (path == "description") {
            fields.description = true;
        } else if (path == "all_day" || path == "start" || path == "end" || path == "start_date" || path == "end_date" || path == "time_zone") {
            fields.times = true;
        } else if (path == "rrule") {
            fields.rrule = true;
        } else if (path == "status") {
            fields.status = true;
        } else if (path == "attachments") {
            fields.attachments = true;
        } else {
            *error = invalidArgument(QStringLiteral("%1 isn't an editable event field").arg(QString::fromStdString(path)));
            return std::nullopt;
        }
    }
    return fields;
}

grpc::Status applyEvent(const v1::Event &in, const EventFields &fields, const KCalendarCore::Event::Ptr &event, const QTimeZone &defaultZone)
{
    if (fields.summary) {
        event->setSummary(QString::fromStdString(in.summary()));
    }
    if (fields.location) {
        event->setLocation(QString::fromStdString(in.location()));
    }
    if (fields.description) {
        event->setDescription(QString::fromStdString(in.description()));
    }
    // Times before the RRULE: the rule starts at the event's start.
    if (fields.times) {
        if (auto status = applyTimes(in, event, defaultZone); !status.ok()) {
            return status;
        }
    }
    if (fields.rrule) {
        if (auto status = applyRrule(in.rrule(), event); !status.ok()) {
            return status;
        }
    }
    if (fields.status) {
        event->setStatus(fromProto(in.status()));
    }
    return grpc::Status::OK;
}

std::optional<KCalendarCore::Event::Ptr> newEvent(const v1::Event &in, const QTimeZone &defaultZone, grpc::Status *error)
{
    if (QString::fromStdString(in.summary()).trimmed().isEmpty()) {
        *error = invalidArgument(QStringLiteral("an event needs a summary"));
        return std::nullopt;
    }
    auto event = KCalendarCore::Event::Ptr::create();
    event->setUid(KCalendarCore::CalFormat::createUniqueId());
    if (auto status = applyEvent(in, EventFields::all(), event, defaultZone); !status.ok()) {
        *error = status;
        return std::nullopt;
    }
    return event;
}

TodoFields TodoFields::all()
{
    return {true, true, true, true, true, true};
}

std::optional<TodoFields> todoFields(const google::protobuf::FieldMask &mask, grpc::Status *error)
{
    if (mask.paths_size() == 0) {
        return TodoFields::all();
    }
    TodoFields fields;
    for (const auto &path : mask.paths()) {
        if (path == "summary") {
            fields.summary = true;
        } else if (path == "description") {
            fields.description = true;
        } else if (path == "due" || path == "due_date") {
            fields.due = true;
        } else if (path == "completed") {
            fields.completed = true;
        } else if (path == "priority") {
            fields.priority = true;
        } else if (path == "percent_complete") {
            fields.percentComplete = true;
        } else {
            *error = invalidArgument(QStringLiteral("%1 isn't an editable to-do field").arg(QString::fromStdString(path)));
            return std::nullopt;
        }
    }
    return fields;
}

grpc::Status applyTodo(const v1::Todo &in, const TodoFields &fields, const KCalendarCore::Todo::Ptr &todo, const QTimeZone &defaultZone)
{
    if (fields.priority && (in.priority() < 0 || in.priority() > 9)) {
        return invalidArgument(QStringLiteral("priority must be 0 (none) to 9"));
    }
    if (fields.percentComplete && (in.percent_complete() < 0 || in.percent_complete() > 100)) {
        return invalidArgument(QStringLiteral("percent_complete must be 0 to 100"));
    }
    if (fields.due && in.has_due() && in.has_due_date()) {
        return invalidArgument(QStringLiteral("due or due_date, not both"));
    }
    if (fields.summary) {
        todo->setSummary(QString::fromStdString(in.summary()));
    }
    if (fields.description) {
        todo->setDescription(QString::fromStdString(in.description()));
    }
    if (fields.due) {
        if (in.has_due_date()) {
            const QDate date = toQDate(in.due_date());
            if (!date.isValid()) {
                return invalidArgument(QStringLiteral("invalid due_date"));
            }
            todo->setAllDay(true);
            todo->setDtDue(allDayDateTime(date), true);
        } else if (in.has_due()) {
            const QDateTime due = fromTimestamp(in.due()).toTimeZone(defaultZone);
            if (!due.isValid()) {
                return invalidArgument(QStringLiteral("invalid due timestamp"));
            }
            todo->setAllDay(false);
            todo->setDtDue(due, true);
        } else {
            todo->setDtDue(QDateTime(), true);
        }
    }
    if (fields.priority) {
        todo->setPriority(in.priority());
    }
    // Completion last: it sets the percentage (100 / 0). A percentage given
    // with completed = false still applies.
    if (fields.completed) {
        if (in.completed()) {
            if (!todo->isCompleted()) {
                todo->setCompleted(QDateTime::currentDateTimeUtc());
            }
        } else {
            todo->setCompleted(false);
        }
    }
    if (fields.percentComplete && !(fields.completed && in.completed())) {
        todo->setPercentComplete(in.percent_complete());
    }
    return grpc::Status::OK;
}

std::optional<KCalendarCore::Todo::Ptr> newTodo(const v1::Todo &in, const QTimeZone &defaultZone, grpc::Status *error)
{
    if (QString::fromStdString(in.summary()).trimmed().isEmpty()) {
        *error = invalidArgument(QStringLiteral("a to-do needs a summary"));
        return std::nullopt;
    }
    auto todo = KCalendarCore::Todo::Ptr::create();
    todo->setUid(KCalendarCore::CalFormat::createUniqueId());
    if (auto status = applyTodo(in, TodoFields::all(), todo, defaultZone); !status.ok()) {
        *error = status;
        return std::nullopt;
    }
    return todo;
}

void excludeOccurrence(const KCalendarCore::Event::Ptr &series, const QDateTime &seriesTime)
{
    if (series->allDay()) {
        series->recurrence()->addExDate(seriesTime.date());
    } else {
        series->recurrence()->addExDateTime(seriesTime);
    }
}

namespace {

bool isExposedAttachment(const KCalendarCore::Attachment &att)
{
    if (att.isEmpty()) {
        return false;
    }
    if (att.isBinary()) {
        return true;
    }
    if (att.isUri()) {
        const QUrl url(att.uri().trimmed());
        const QString scheme = url.scheme().toLower();
        return url.isValid() && (scheme == QLatin1StringView("http") || scheme == QLatin1StringView("https"));
    }
    return false;
}

QString attachmentFilename(const KCalendarCore::Attachment &att)
{
    const QString label = att.label().trimmed();
    if (!label.isEmpty()) {
        return label;
    }
    if (att.isUri()) {
        const QUrl url(att.uri().trimmed());
        const QString name = url.fileName();
        return name.isEmpty() ? att.uri().trimmed() : name;
    }
    return QStringLiteral("attachment");
}

QString attachmentMimeType(const KCalendarCore::Attachment &att)
{
    const QString mime = att.mimeType().trimmed();
    return mime.isEmpty() ? QStringLiteral("application/octet-stream") : mime;
}

} // namespace

bool hasExposedAttachments(const KCalendarCore::Event &event)
{
    const auto all = event.attachments();
    for (const auto &att : all) {
        if (isExposedAttachment(att)) {
            return true;
        }
    }
    return false;
}

void fillEventAttachments(const KCalendarCore::Event &event, v1::Event *out)
{
    int index = 0;
    const auto all = event.attachments();
    for (const auto &att : all) {
        if (!isExposedAttachment(att)) {
            continue;
        }
        auto *meta = out->add_attachments();
        meta->set_index(index++);
        meta->set_filename(attachmentFilename(att).toStdString());
        meta->set_mime_type(attachmentMimeType(att).toStdString());
        if (att.isBinary()) {
            meta->set_is_inline(true);
            meta->set_size_bytes(att.decodedData().size());
        } else {
            meta->set_is_inline(false);
            meta->set_size_bytes(0);
            meta->set_uri(att.uri().trimmed().toStdString());
        }
    }
}

bool extractEventAttachment(const KCalendarCore::Event &event, int index, v1::AttachmentData *out, grpc::Status *error)
{
    if (index < 0) {
        *error = notFound(QStringLiteral("No attachment at index %1").arg(index));
        return false;
    }
    int visible = 0;
    const auto all = event.attachments();
    for (const auto &att : all) {
        if (!isExposedAttachment(att)) {
            continue;
        }
        if (visible++ != index) {
            continue;
        }
        if (!att.isBinary()) {
            *error = grpc::Status(grpc::StatusCode::FAILED_PRECONDITION, "Attachment is a URI, not inline binary data");
            return false;
        }
        out->set_filename(attachmentFilename(att).toStdString());
        out->set_mime_type(attachmentMimeType(att).toStdString());
        const QByteArray bytes = att.decodedData();
        out->set_data(bytes.constData(), static_cast<size_t>(bytes.size()));
        return true;
    }
    *error = notFound(QStringLiteral("No attachment at index %1").arg(index));
    return false;
}

grpc::Status applyEventAttachments(const google::protobuf::RepeatedPtrField<v1::AttachmentData> &add,
                                   const google::protobuf::RepeatedField<int32_t> &removeIndices,
                                   const KCalendarCore::Event::Ptr &event)
{
    const auto existing = event->attachments();

    // Count exposed attachments so removeIndices can be validated before mutating.
    int exposedCount = 0;
    for (const auto &att : existing) {
        if (isExposedAttachment(att)) {
            ++exposedCount;
        }
    }
    QSet<int> toRemove;
    for (const int32_t idx : removeIndices) {
        if (idx < 0 || idx >= exposedCount) {
            return invalidArgument(QStringLiteral("No attachment at index %1").arg(idx));
        }
        toRemove.insert(idx);
    }

    // Keep unremoved attachments (and preserve any non-exposed raw attachments untouched).
    KCalendarCore::Attachment::List kept;
    int64_t totalInlineBytes = 0;
    int visible = 0;
    for (const auto &att : existing) {
        if (isExposedAttachment(att)) {
            const int thisIndex = visible++;
            if (toRemove.contains(thisIndex)) {
                continue;
            }
            if (att.isBinary()) {
                totalInlineBytes += static_cast<int64_t>(att.decodedData().size());
            }
        }
        kept.append(att);
    }

    // Validate and build new inline binary attachments.
    KCalendarCore::Attachment::List added;
    for (const auto &in : add) {
        QString filename = QString::fromStdString(in.filename()).trimmed();
        filename.remove(u'\r');
        filename.remove(u'\n');
        if (filename.isEmpty()) {
            return invalidArgument(QStringLiteral("Attachment filename is empty"));
        }
        if (!mailtext::isValidMimeType(in.mime_type())) {
            return invalidArgument(QStringLiteral("Invalid attachment MIME type: %1").arg(QString::fromStdString(in.mime_type())));
        }
        const auto size = static_cast<int64_t>(in.data().size());
        if (size > MaxEventAttachmentBytes) {
            return invalidArgument(QStringLiteral("Attachment %1 exceeds %2 MiB per-attachment limit")
                                       .arg(filename)
                                       .arg(MaxEventAttachmentBytes / (1024 * 1024)));
        }
        totalInlineBytes += size;
        if (totalInlineBytes > MaxTotalEventAttachmentBytes) {
            return invalidArgument(QStringLiteral("Total event attachments exceed %1 MiB limit")
                                       .arg(MaxTotalEventAttachmentBytes / (1024 * 1024)));
        }
        const QString mimeStr = QString::fromStdString(in.mime_type()).trimmed();
        const QString mimeType = mimeStr.isEmpty() ? QStringLiteral("application/octet-stream") : mimeStr;
        KCalendarCore::Attachment att;
        att.setDecodedData(QByteArray(in.data().data(), static_cast<qsizetype>(in.data().size())));
        att.setMimeType(mimeType);
        att.setLabel(filename);
        added.append(att);
    }

    event->clearAttachments();
    for (const auto &att : kept) {
        event->addAttachment(att);
    }
    for (const auto &att : added) {
        event->addAttachment(att);
    }
    return grpc::Status::OK;
}

} // namespace e39pim

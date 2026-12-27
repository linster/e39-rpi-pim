// Applying the API's editable fields (e39pim.v1 Event, Todo) to KCalendarCore
// incidences, for CreateEvent/UpdateEvent and the to-do writes.
//
// Plain KCalendarCore, no Akonadi: unit-tested in tests/incidenceedit_test.cpp.
#pragma once

#include "e39pim_api/v1/calendar.pb.h"
#include "e39pim_api/v1/todo.pb.h"

#include <grpcpp/grpcpp.h>

#include <KCalendarCore/Event>
#include <KCalendarCore/Todo>

#include <QTimeZone>

#include <optional>

namespace google::protobuf {
class FieldMask;
}

namespace e39pim {

// Per-attachment and per-event caps for inline Base64 RFC 5545 ATTACH
// properties (Base64 adds +33% to .ics size and Akonadi/CalDAV load whole
// .ics blobs on sync).
constexpr int64_t MaxEventAttachmentBytes = 5LL * 1024 * 1024;
constexpr int64_t MaxTotalEventAttachmentBytes = 10LL * 1024 * 1024;

// Which editable Event fields a request changes. The times (all_day,
// start, end, start_date, end_date, time_zone) go together: naming any of
// them replaces all of them from the request.
struct EventFields {
    bool summary = false;
    bool location = false;
    bool description = false;
    bool times = false;
    bool rrule = false;
    bool status = false;
    bool attachments = false;

    static EventFields all();
};

// The fields a FieldMask names (empty mask: all); INVALID_ARGUMENT for paths
// that aren't editable.
std::optional<EventFields> eventFields(const google::protobuf::FieldMask &mask, grpc::Status *error);

// Copies `fields` from `in` to `event`. Timed events get `in.time_zone()`
// (empty: `defaultZone`); all-day events take start_date/end_date (end
// exclusive). INVALID_ARGUMENT for missing or inconsistent times, an unknown
// zone or a malformed RRULE; `event` may be partly changed then (callers
// work on a copy).
grpc::Status applyEvent(const v1::Event &in, const EventFields &fields, const KCalendarCore::Event::Ptr &event, const QTimeZone &defaultZone);

// A new event (UID, times, ...) from a CreateEvent request; needs a summary.
std::optional<KCalendarCore::Event::Ptr> newEvent(const v1::Event &in, const QTimeZone &defaultZone, grpc::Status *error);

// Editable Todo fields; due and due_date go together.
struct TodoFields {
    bool summary = false;
    bool description = false;
    bool due = false;
    bool completed = false;
    bool priority = false;
    bool percentComplete = false;

    static TodoFields all();
};

std::optional<TodoFields> todoFields(const google::protobuf::FieldMask &mask, grpc::Status *error);

// Copies `fields` from `in` to `todo`. Due: due (a time, put in
// `defaultZone`), due_date (all day) or neither (no due date). Completing a
// repeating to-do completes this occurrence (KCalendarCore moves it to the
// next one).
grpc::Status applyTodo(const v1::Todo &in, const TodoFields &fields, const KCalendarCore::Todo::Ptr &todo, const QTimeZone &defaultZone);

std::optional<KCalendarCore::Todo::Ptr> newTodo(const v1::Todo &in, const QTimeZone &defaultZone, grpc::Status *error);

// Marks one occurrence of a repeating event as removed (EXDATE). `seriesTime`
// as from seriesTimeFor().
void excludeOccurrence(const KCalendarCore::Event::Ptr &series, const QDateTime &seriesTime);

// Event attachment helpers (RFC 5545 ATTACH / KCalendarCore::Attachment).
// Local file:// and non-http(s) URIs are never exposed across the gRPC
// boundary.
bool hasExposedAttachments(const KCalendarCore::Event &event);
void fillEventAttachments(const KCalendarCore::Event &event, v1::Event *out);
bool extractEventAttachment(const KCalendarCore::Event &event, int index, v1::AttachmentData *out, grpc::Status *error);
grpc::Status applyEventAttachments(const google::protobuf::RepeatedPtrField<v1::AttachmentData> &add,
                                   const google::protobuf::RepeatedField<int32_t> &removeIndices,
                                   const KCalendarCore::Event::Ptr &event);

} // namespace e39pim

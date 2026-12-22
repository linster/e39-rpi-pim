#include "todoservice.h"

#include "akonadiutil.h"
#include "incidenceedit.h"
#include "occurrences.h"

#include <KCalendarCore/Todo>

#include <QLoggingCategory>

#include <algorithm>

Q_LOGGING_CATEGORY(lcTodo, "e39pim.todo")

namespace e39pim {

namespace {

grpc::Status failedPrecondition(const QString &message)
{
    return grpc::Status(grpc::StatusCode::FAILED_PRECONDITION, message.toStdString());
}

void fillTodo(v1::Todo *out, const KCalendarCore::Todo::Ptr &todo, const IncidenceRef &ref, const Akonadi::Collection &calendar, const QTimeZone &zone, bool forceReadOnly)
{
    out->set_todo_id(toApiId(ref.itemId));
    out->set_calendar_id(toApiId(calendar.id()));
    out->set_revision(ref.revision);
    out->set_read_only(forceReadOnly || isReadOnly(calendar));
    out->set_color_argb(incidenceColor(todo, calendarColor(calendar)));
    out->set_recurring(todo->recurs());
    if (todo->completed().isValid()) {
        setTimestamp(out->mutable_completed_at(), todo->completed());
    }
    out->set_summary(todo->summary().toStdString());
    out->set_description(todo->description().toStdString());
    if (todo->hasDueDate()) {
        // For repeating to-dos: the current occurrence's due date.
        const QDateTime due = todo->dtDue();
        if (todo->allDay()) {
            setDate(out->mutable_due_date(), due.date());
        } else {
            setTimestamp(out->mutable_due(), inZone(due, zone));
        }
    }
    out->set_completed(todo->isCompleted());
    out->set_priority(todo->priority());
    out->set_percent_complete(todo->percentComplete());
}

// When a to-do is due, for sorting; invalid if it has no due date.
QDateTime dueInstant(const KCalendarCore::Todo::Ptr &todo, const QTimeZone &zone)
{
    if (!todo->hasDueDate()) {
        return {};
    }
    const QDateTime due = todo->dtDue();
    return todo->allDay() ? QDateTime(due.date(), QTime(0, 0), zone) : inZone(due, zone);
}

KCalendarCore::Todo::Ptr cloneTodo(const KCalendarCore::Incidence::Ptr &incidence)
{
    return KCalendarCore::Todo::Ptr(static_cast<KCalendarCore::Todo *>(incidence->clone()));
}

} // namespace

TodoService::TodoService(CalendarStore &store, bool readOnly, QObject *parent)
    : QObject(parent)
    , m_store(store)
    , m_readOnly(readOnly)
{
}

grpc::ServerUnaryReactor *TodoService::ListTodos(grpc::CallbackServerContext *context, const v1::ListTodosRequest *request, v1::ListTodosResponse *response)
{
    return onQt(context, [this, request, response](UnaryCall call) {
        listTodos(request, response, call);
    });
}

void TodoService::listTodos(const v1::ListTodosRequest *request, v1::ListTodosResponse *response, UnaryCall call)
{
    QSet<qint64> wanted;
    for (const auto &id : request->calendar_ids()) {
        const auto parsed = fromApiId(id);
        if (!parsed) {
            call.finish(notFound(QStringLiteral("no calendar %1").arg(QString::fromStdString(id))));
            return;
        }
        wanted.insert(*parsed);
    }
    const bool includeCompleted = request->include_completed();
    const QTimeZone zone = QTimeZone::systemTimeZone();

    m_store.fetchCalendars([this, response, call, wanted, includeCompleted, zone](grpc::Status status, CalendarStore::Calendars calendars) {
        if (!status.ok()) {
            call.finish(status);
            return;
        }
        QHash<qint64, Akonadi::Collection> selected;
        for (const auto &c : std::as_const(calendars.collections)) {
            if (holdsTodos(c) && (wanted.isEmpty() || wanted.contains(c.id()))) {
                selected.insert(c.id(), c);
            }
        }
        for (const qint64 id : wanted) {
            if (!selected.contains(id)) {
                call.finish(notFound(QStringLiteral("no calendar with to-dos %1").arg(id)));
                return;
            }
        }
        m_store.cache().load(selected.keys(), [this, response, call, selected, includeCompleted, zone](grpc::Status status) {
            if (!status.ok()) {
                call.finish(status);
                return;
            }
            struct Entry {
                KCalendarCore::Todo::Ptr todo;
                IncidenceRef ref;
                qint64 collectionId;
            };
            QList<Entry> all;
            for (auto it = selected.cbegin(); it != selected.cend(); ++it) {
                const auto refs = m_store.cache().incidences(it.key());
                for (const auto &ref : refs) {
                    // Exceptions of repeating to-dos are listed as their series.
                    if (ref.incidence->type() != KCalendarCore::Incidence::TypeTodo || ref.incidence->hasRecurrenceId()) {
                        continue;
                    }
                    auto todo = ref.incidence.staticCast<KCalendarCore::Todo>();
                    if (todo->isCompleted() && !includeCompleted) {
                        continue;
                    }
                    all.append({todo, ref, it.key()});
                }
            }
            // Not completed first, then by due (none last), priority (1
            // highest, 0 = none last), summary.
            std::sort(all.begin(), all.end(), [&zone](const Entry &a, const Entry &b) {
                if (a.todo->isCompleted() != b.todo->isCompleted()) {
                    return !a.todo->isCompleted();
                }
                const QDateTime ad = dueInstant(a.todo, zone), bd = dueInstant(b.todo, zone);
                if (ad.isValid() != bd.isValid()) {
                    return ad.isValid();
                }
                if (ad != bd) {
                    return ad < bd;
                }
                const int ap = a.todo->priority() == 0 ? 10 : a.todo->priority();
                const int bp = b.todo->priority() == 0 ? 10 : b.todo->priority();
                if (ap != bp) {
                    return ap < bp;
                }
                return QString::localeAwareCompare(a.todo->summary(), b.todo->summary()) < 0;
            });
            for (const auto &entry : std::as_const(all)) {
                fillTodo(response->add_todos(), entry.todo, entry.ref, selected.value(entry.collectionId), zone, m_readOnly);
            }
            call.finish();
        });
    });
}

grpc::ServerUnaryReactor *TodoService::CreateTodo(grpc::CallbackServerContext *context, const v1::CreateTodoRequest *request, v1::Todo *response)
{
    return onQt(context, [this, request, response](UnaryCall call) {
        if (m_readOnly) {
            call.finish(readOnlyStatus());
            return;
        }
        createTodo(request, response, call);
    });
}

void TodoService::createTodo(const v1::CreateTodoRequest *request, v1::Todo *response, UnaryCall call)
{
    const auto calendarId = fromApiId(request->calendar_id());
    if (!calendarId) {
        call.finish(notFound(QStringLiteral("no calendar %1").arg(QString::fromStdString(request->calendar_id()))));
        return;
    }
    const QTimeZone zone = QTimeZone::systemTimeZone();
    grpc::Status error;
    const auto todo = newTodo(request->todo(), zone, &error);
    if (!todo) {
        call.finish(error);
        return;
    }
    m_store.fetchCalendars([this, response, call, calendarId = *calendarId, todo = *todo, zone](grpc::Status status, CalendarStore::Calendars calendars) {
        if (!status.ok()) {
            call.finish(status);
            return;
        }
        const auto calendar = calendars.find(calendarId);
        if (!calendar) {
            call.finish(notFound(QStringLiteral("no calendar %1").arg(calendarId)));
            return;
        }
        if (!holdsTodos(*calendar)) {
            call.finish(failedPrecondition(QStringLiteral("calendar %1 holds no to-dos").arg(calendarId)));
            return;
        }
        if (isReadOnly(*calendar)) {
            call.finish(failedPrecondition(QStringLiteral("calendar %1 is read-only").arg(calendarId)));
            return;
        }
        m_store.create(*calendar, todo, [this, response, call, todo, calendar = *calendar, zone](grpc::Status status, IncidenceRef ref) {
            if (status.ok()) {
                fillTodo(response, todo, ref, calendar, zone, m_readOnly);
            }
            call.finish(status);
        });
    });
}

grpc::ServerUnaryReactor *TodoService::UpdateTodo(grpc::CallbackServerContext *context, const v1::UpdateTodoRequest *request, v1::Todo *response)
{
    return onQt(context, [this, request, response](UnaryCall call) {
        if (m_readOnly) {
            call.finish(readOnlyStatus());
            return;
        }
        grpc::Status error;
        const auto fields = todoFields(request->update_mask(), &error);
        if (!fields) {
            call.finish(error);
            return;
        }
        changeTodo(request->todo().todo_id(), request->todo().revision(), request->todo(), *fields, response, call);
    });
}

grpc::ServerUnaryReactor *TodoService::SetTodoCompleted(grpc::CallbackServerContext *context, const v1::SetTodoCompletedRequest *request, v1::Todo *response)
{
    return onQt(context, [this, request, response](UnaryCall call) {
        if (m_readOnly) {
            call.finish(readOnlyStatus());
            return;
        }
        v1::Todo in;
        in.set_completed(request->completed());
        TodoFields fields;
        fields.completed = true;
        changeTodo(request->todo_id(), request->revision(), in, fields, response, call);
    });
}

void TodoService::changeTodo(const std::string &todoId, qint64 revision, const v1::Todo &in, const TodoFields &fields, v1::Todo *response, UnaryCall call)
{
    const auto itemId = fromApiId(todoId);
    if (!itemId) {
        call.finish(notFound(QStringLiteral("no to-do %1").arg(QString::fromStdString(todoId))));
        return;
    }
    const QTimeZone zone = QTimeZone::systemTimeZone();
    m_store.locate(*itemId, QStringLiteral("to-do"), [this, response, call, revision, in, fields, zone](grpc::Status status, CalendarStore::Located located) {
        if (!status.ok()) {
            call.finish(status);
            return;
        }
        if (located.ref.incidence->type() != KCalendarCore::Incidence::TypeTodo) {
            call.finish(notFound(QStringLiteral("no to-do %1").arg(located.ref.itemId)));
            return;
        }
        if (isReadOnly(located.calendar)) {
            call.finish(failedPrecondition(QStringLiteral("calendar %1 is read-only").arg(located.calendar.id())));
            return;
        }
        if (auto status = checkRevision(located.ref, revision); !status.ok()) {
            call.finish(status);
            return;
        }
        auto changed = cloneTodo(located.ref.incidence);
        if (auto status = applyTodo(in, fields, changed, zone); !status.ok()) {
            call.finish(status);
            return;
        }
        m_store.modify(located.calendar.id(), located.ref.itemId, revision, changed,
                       [this, response, call, changed, calendar = located.calendar, zone](grpc::Status status, IncidenceRef ref) {
                           if (status.ok()) {
                               fillTodo(response, changed, ref, calendar, zone, m_readOnly);
                           }
                           call.finish(status);
                       });
    });
}

grpc::ServerUnaryReactor *TodoService::DeleteTodo(grpc::CallbackServerContext *context, const v1::DeleteTodoRequest *request, google::protobuf::Empty * /*response*/)
{
    return onQt(context, [this, request](UnaryCall call) {
        if (m_readOnly) {
            call.finish(readOnlyStatus());
            return;
        }
        deleteTodo(request, call);
    });
}

void TodoService::deleteTodo(const v1::DeleteTodoRequest *request, UnaryCall call)
{
    const auto itemId = fromApiId(request->todo_id());
    if (!itemId) {
        call.finish(notFound(QStringLiteral("no to-do %1").arg(QString::fromStdString(request->todo_id()))));
        return;
    }
    const qint64 revision = request->revision();
    m_store.locate(*itemId, QStringLiteral("to-do"), [this, call, revision](grpc::Status status, CalendarStore::Located located) {
        if (!status.ok()) {
            call.finish(status);
            return;
        }
        if (located.ref.incidence->type() != KCalendarCore::Incidence::TypeTodo) {
            call.finish(notFound(QStringLiteral("no to-do %1").arg(located.ref.itemId)));
            return;
        }
        if (isReadOnly(located.calendar)) {
            call.finish(failedPrecondition(QStringLiteral("calendar %1 is read-only").arg(located.calendar.id())));
            return;
        }
        if (auto status = checkRevision(located.ref, revision); !status.ok()) {
            call.finish(status);
            return;
        }
        // A repeating to-do's exceptions go with it.
        QList<qint64> ids{located.ref.itemId};
        if (!located.ref.incidence->hasRecurrenceId()) {
            for (const auto &other : located.sameUid()) {
                ids.append(other.itemId);
            }
        }
        m_store.remove(located.calendar.id(), ids, [call](grpc::Status status) {
            call.finish(status);
        });
    });
}

} // namespace e39pim

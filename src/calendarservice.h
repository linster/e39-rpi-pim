#pragma once

#include "calendarcache.h"
#include "e39pim_api/v1/calendar.grpc.pb.h"
#include "qtcall.h"

#include <Akonadi/Collection>

#include <QHash>
#include <QObject>
#include <QTimer>

#include <set>

namespace e39pim {

// CalendarService: calendars and events (calendar.proto). Writing events
// comes in phase 4 (until then those RPCs answer UNIMPLEMENTED).
class CalendarService final : public QObject, public v1::CalendarService::CallbackService
{
    Q_OBJECT

public:
    explicit CalendarService(QObject *parent = nullptr);

    grpc::ServerUnaryReactor *ListCalendars(grpc::CallbackServerContext *context,
                                            const v1::ListCalendarsRequest *request,
                                            v1::ListCalendarsResponse *response) override;
    grpc::ServerUnaryReactor *ListEvents(grpc::CallbackServerContext *context,
                                         const v1::ListEventsRequest *request,
                                         v1::ListEventsResponse *response) override;
    grpc::ServerUnaryReactor *GetEvent(grpc::CallbackServerContext *context,
                                       const v1::GetEventRequest *request,
                                       v1::Event *response) override;
    grpc::ServerWriteReactor<v1::ChangeNotice> *WatchChanges(grpc::CallbackServerContext *context,
                                                            const v1::WatchChangesRequest *request) override;

    // How long change notices are collected before they're sent (a sync
    // changes many items at once).
    static constexpr int CoalesceMs = 300;

private:
    // Collections holding events and/or to-dos, with their account names.
    struct Calendars {
        QList<Akonadi::Collection> collections;
        QHash<QString, QString> accountNames; // resource identifier -> name
    };
    using CalendarsDone = std::function<void(grpc::Status, Calendars)>;
    void fetchCalendars(CalendarsDone done);

    void listEvents(const v1::ListEventsRequest *request, v1::ListEventsResponse *response, UnaryCall call);
    void getEvent(const v1::GetEventRequest *request, v1::Event *response, UnaryCall call);

    void queueEventsChanged(qint64 collectionId, const QDateTime &start, const QDateTime &end);
    void flushNotices();

    CalendarCache m_cache;

    std::set<StreamWriter<v1::ChangeNotice> *> m_watchers;
    QTimer m_coalesce;
    bool m_calendarsChanged = false;
    struct Span {
        bool unknown = false;
        QDateTime start, end;
    };
    QHash<qint64, Span> m_eventsChanged;
    QSet<qint64> m_todosChanged;
};

} // namespace e39pim

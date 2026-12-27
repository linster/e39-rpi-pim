#pragma once

#include "calendarstore.h"
#include "e39pim_api/v1/calendar.grpc.pb.h"
#include "qtcall.h"

#include <QHash>
#include <QObject>
#include <QSet>
#include <QTimer>

#include <set>

namespace e39pim {

// CalendarService: calendars and events (calendar.proto).
class CalendarService final : public QObject, public v1::CalendarService::CallbackService
{
    Q_OBJECT

public:
    explicit CalendarService(CalendarStore &store, bool readOnly = false, QObject *parent = nullptr);

    grpc::ServerUnaryReactor *ListCalendars(grpc::CallbackServerContext *context,
                                            const v1::ListCalendarsRequest *request,
                                            v1::ListCalendarsResponse *response) override;
    grpc::ServerUnaryReactor *ListEvents(grpc::CallbackServerContext *context,
                                         const v1::ListEventsRequest *request,
                                         v1::ListEventsResponse *response) override;
    grpc::ServerUnaryReactor *GetEvent(grpc::CallbackServerContext *context,
                                       const v1::GetEventRequest *request,
                                       v1::Event *response) override;
    grpc::ServerUnaryReactor *GetEventAttachment(grpc::CallbackServerContext *context,
                                                 const v1::GetEventAttachmentRequest *request,
                                                 v1::AttachmentData *response) override;
    grpc::ServerUnaryReactor *CreateEvent(grpc::CallbackServerContext *context,
                                          const v1::CreateEventRequest *request,
                                          v1::Event *response) override;
    grpc::ServerUnaryReactor *UpdateEvent(grpc::CallbackServerContext *context,
                                          const v1::UpdateEventRequest *request,
                                          v1::Event *response) override;
    grpc::ServerUnaryReactor *DeleteEvent(grpc::CallbackServerContext *context,
                                          const v1::DeleteEventRequest *request,
                                          google::protobuf::Empty *response) override;
    grpc::ServerWriteReactor<v1::ChangeNotice> *WatchChanges(grpc::CallbackServerContext *context,
                                                            const v1::WatchChangesRequest *request) override;

    // How long change notices are collected before they're sent (a sync
    // changes many items at once).
    static constexpr int CoalesceMs = 300;

private:
    void listEvents(const v1::ListEventsRequest *request, v1::ListEventsResponse *response, UnaryCall call);
    void getEvent(const v1::GetEventRequest *request, v1::Event *response, UnaryCall call);
    void getEventAttachment(const v1::GetEventAttachmentRequest *request, v1::AttachmentData *response, UnaryCall call);
    void createEvent(const v1::CreateEventRequest *request, v1::Event *response, UnaryCall call);
    void updateEvent(const v1::UpdateEventRequest *request, v1::Event *response, UnaryCall call);
    void deleteEvent(const v1::DeleteEventRequest *request, UnaryCall call);

    void queueEventsChanged(qint64 collectionId, const QDateTime &start, const QDateTime &end);
    void queueNotice();
    void flushNotices();

    CalendarStore &m_store;
    bool m_readOnly = false;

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

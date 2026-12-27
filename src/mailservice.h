#pragma once

#include "e39pim_api/v1/mail.grpc.pb.h"
#include "mailstore.h"
#include "qtcall.h"

#include <Akonadi/Item>

#include <KMime/Message>

#include <QHash>
#include <QObject>
#include <QSet>
#include <QTimer>

#include <memory>
#include <set>

namespace e39pim {

// Stands in for KMail's mail filter agent (akonadi_mailfilter_agent), which
// the mail dispatcher asks to filter every message before and after
// sending, failing the send if it isn't there. There are no filters in the
// car, so the bridge answers instead of running KMail's agent (another
// ~30 MB process and the kmail package). README "Mail".
class MailFilterStandIn final : public QObject
{
    Q_OBJECT
    Q_CLASSINFO("D-Bus Interface", "org.freedesktop.Akonadi.MailFilterAgent")

public:
    explicit MailFilterStandIn(QObject *parent = nullptr);

public Q_SLOTS:
    // sendjob.cpp: filterItem(item ID, filter set, resource), no reply value.
    Q_SCRIPTABLE void filterItem(qlonglong item, int filterSet, const QString &resourceId);
};

// MailService (mail.proto).
class MailService final : public QObject, public v1::MailService::CallbackService
{
    Q_OBJECT

public:
    static constexpr int CoalesceMs = 300;
    static constexpr auto DispatcherAgentType = "akonadi_maildispatcher_agent";
    static constexpr int64_t MaxTotalAttachmentBytes = 25LL * 1024 * 1024;

    explicit MailService(MailStore &store, bool readOnly = false, QObject *parent = nullptr);

    grpc::ServerUnaryReactor *ListMailFolders(grpc::CallbackServerContext *context,
                                              const v1::ListMailFoldersRequest *request,
                                              v1::ListMailFoldersResponse *response) override;
    grpc::ServerUnaryReactor *ListMessages(grpc::CallbackServerContext *context,
                                           const v1::ListMessagesRequest *request,
                                           v1::ListMessagesResponse *response) override;
    grpc::ServerUnaryReactor *GetMessage(grpc::CallbackServerContext *context,
                                         const v1::GetMessageRequest *request,
                                         v1::MailMessage *response) override;
    grpc::ServerUnaryReactor *GetMessageHtml(grpc::CallbackServerContext *context,
                                             const v1::GetMessageRequest *request,
                                             v1::MailMessageHtml *response) override;
    grpc::ServerUnaryReactor *GetAttachment(grpc::CallbackServerContext *context,
                                            const v1::GetAttachmentRequest *request,
                                            v1::AttachmentData *response) override;
    grpc::ServerUnaryReactor *SetMessageFlags(grpc::CallbackServerContext *context,
                                              const v1::SetMessageFlagsRequest *request,
                                              google::protobuf::Empty *response) override;
    grpc::ServerUnaryReactor *MoveMessages(grpc::CallbackServerContext *context,
                                           const v1::MoveMessagesRequest *request,
                                           google::protobuf::Empty *response) override;
    grpc::ServerUnaryReactor *TrashMessages(grpc::CallbackServerContext *context,
                                            const v1::TrashMessagesRequest *request,
                                            google::protobuf::Empty *response) override;
    grpc::ServerUnaryReactor *SendMessage(grpc::CallbackServerContext *context,
                                          const v1::SendMessageRequest *request,
                                          v1::SendMessageResponse *response) override;
    grpc::ServerUnaryReactor *SearchMessages(grpc::CallbackServerContext *context,
                                             const v1::SearchMessagesRequest *request,
                                             v1::ListMessagesResponse *response) override;
    grpc::ServerWriteReactor<v1::MailNotice> *WatchMail(grpc::CallbackServerContext *context,
                                                       const v1::WatchMailRequest *request) override;
    grpc::ServerUnaryReactor *SetFolderSync(grpc::CallbackServerContext *context,
                                            const v1::SetFolderSyncRequest *request,
                                            v1::SetFolderSyncResponse *response) override;
    grpc::ServerUnaryReactor *SyncFolder(grpc::CallbackServerContext *context,
                                         const v1::SyncFolderRequest *request,
                                         google::protobuf::Empty *response) override;

private:
    using ItemsDone = std::function<void(grpc::Status, Akonadi::Item::List)>;

    void listMessages(const v1::ListMessagesRequest *request, v1::ListMessagesResponse *response, UnaryCall call);
    void setFolderSync(const v1::SetFolderSyncRequest *request, v1::SetFolderSyncResponse *response, UnaryCall call);
    void syncFolder(const v1::SyncFolderRequest *request, UnaryCall call);
    // GetMessage and GetMessageHtml (html: where the HTML body goes, or
    // null).
    void getMessage(const v1::GetMessageRequest *request, v1::MailMessage *response, std::string *html, UnaryCall call);
    void getAttachment(const v1::GetAttachmentRequest *request, v1::AttachmentData *response, UnaryCall call);
    void setFlags(const v1::SetMessageFlagsRequest *request, UnaryCall call);
    void moveMessages(const v1::MoveMessagesRequest *request, UnaryCall call);
    void trashMessages(const v1::TrashMessagesRequest *request, UnaryCall call);
    void sendMessage(const v1::SendMessageRequest *request, v1::SendMessageResponse *response, UnaryCall call);
    void searchMessages(const v1::SearchMessagesRequest *request, v1::ListMessagesResponse *response, UnaryCall call);

    // The items (flags, parent folder; full message if fullPayload), or
    // NOT_FOUND / INVALID_ARGUMENT for ids that don't name messages.
    void fetchItems(const google::protobuf::RepeatedPtrField<std::string> &ids, bool fullPayload, ItemsDone done);
    // Adds/removes flags on items (no revision check: flags merge).
    void changeFlags(const Akonadi::Item::List &items, const QSet<QByteArray> &add, const QSet<QByteArray> &remove,
                     std::function<void(grpc::Status)> done);
    // Builds and queues the message once the original (reply/forward) is
    // known.
    void queueMessage(const v1::SendMessageRequest *request,
                      const std::shared_ptr<KMime::Message> &original,
                      v1::SendMessageResponse *response,
                      UnaryCall call);
    void ensureDispatcher(std::function<void(grpc::Status)> done);

    void queueNotice();
    void flushNotices();
    void broadcast(const v1::MailNotice &notice);

    MailStore &m_store;
    bool m_readOnly = false;
    MailFilterStandIn *m_filterStandIn;
    QTimer m_coalesce;
    bool m_foldersChanged = false;
    QSet<qint64> m_messagesChanged;
    std::set<StreamWriter<v1::MailNotice> *> m_watchers;
    // Sent messages (Message-ID) -> the message replied to / forwarded, to
    // flag once it went out.
    struct AfterSend {
        qint64 repliedTo = -1;
        qint64 forwarded = -1;
    };
    QHash<QString, AfterSend> m_afterSend;
    bool m_creatingDispatcher = false;
    std::vector<std::function<void(grpc::Status)>> m_dispatcherWaiters;
};

} // namespace e39pim

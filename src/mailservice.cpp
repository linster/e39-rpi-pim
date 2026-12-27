#include "mailservice.h"

#include "akonadiutil.h"
#include "mailaccounts.h"
#include "mailtext.h"
#include "resources.h"

#include <Akonadi/AgentInstanceCreateJob>
#include <Akonadi/AgentManager>
#include <Akonadi/AgentType>
#include <Akonadi/CollectionModifyJob>
#include <Akonadi/ItemDeleteJob>
#include <Akonadi/ItemFetchJob>
#include <Akonadi/ItemFetchScope>
#include <Akonadi/ItemModifyJob>
#include <Akonadi/ItemMoveJob>
#include <Akonadi/MessageFlags>
#include <Akonadi/MessageParts>
#include <Akonadi/MessageQueueJob>

#include <KIdentityManagementCore/Identity>
#include <KIdentityManagementCore/IdentityManager>
#include <KMime/Util>
#include <MailTransport/Transport>
#include <MailTransport/TransportManager>

#include <Akonadi/ServerManager>

#include <QDBusConnection>
#include <QDBusError>
#include <QLoggingCategory>
#include <QUuid>

#include <algorithm>

Q_DECLARE_LOGGING_CATEGORY(lcMail)

namespace e39pim {

namespace {

using MessagePtr = std::shared_ptr<KMime::Message>;

constexpr int DefaultPageSize = 50;
constexpr int MaxPageSize = 500;

int pageSize(int requested)
{
    return requested <= 0 ? DefaultPageSize : std::min(requested, MaxPageSize);
}

grpc::Status failedPrecondition(const QString &message)
{
    return grpc::Status(grpc::StatusCode::FAILED_PRECONDITION, message.toStdString());
}

// The identity (name, address, transport) to send with for an account:
// the one its settings name (IMAP: AccountIdentity), else the default.
const KIdentityManagementCore::Identity &identityFor(const QString &accountId)
{
    auto *manager = KIdentityManagementCore::IdentityManager::self();
    if (!accountId.isEmpty()) {
        // Read the resource's config file directly so a busy/syncing IMAP
        // resource doesn't time out on D-Bus and fall back to the default
        // identity.
        if (const auto uoid = mailaccounts::resourceIdentity(accountId)) {
            return manager->identityForUoidOrDefault(*uoid);
        }
        if (resourceConfigFile(accountId).isEmpty()) {
            const auto instance = Akonadi::AgentManager::self()->instance(accountId);
            if (instance.isValid() && !resourceSetting(instance, QStringLiteral("useDefaultIdentity")).toBool()) {
                const QVariant uoid = resourceSetting(instance, QStringLiteral("accountIdentity"));
                if (uoid.isValid()) {
                    return manager->identityForUoidOrDefault(uoid.toUInt());
                }
            }
        }
    }
    return manager->defaultIdentity();
}

bool addRecipients(const google::protobuf::RepeatedPtrField<v1::MailAddress> &in,
                   KMime::Headers::Generics::AddressList *header,
                   QStringList *plain,
                   QString *bad)
{
    for (const auto &address : in) {
        KMime::Types::Mailbox mailbox;
        if (!mailtext::parseAddress(address, &mailbox)) {
            *bad = QString::fromStdString(address.email());
            return false;
        }
        header->addAddress(mailbox);
        plain->append(QString::fromUtf8(mailbox.address()));
    }
    return true;
}

std::unique_ptr<KMime::Content> textPart(const QString &text)
{
    auto part = std::make_unique<KMime::Content>();
    part->contentType()->setMimeType("text/plain");
    part->contentType()->setCharset("utf-8");
    part->contentTransferEncoding()->setEncoding(KMime::Headers::CEquPr);
    part->setBody(text.toUtf8());
    return part;
}

} // namespace

MailFilterStandIn::MailFilterStandIn(QObject *parent)
    : QObject(parent)
{
    auto bus = QDBusConnection::sessionBus();
    const QString service = Akonadi::ServerManager::agentServiceName(Akonadi::ServerManager::Agent, QStringLiteral("akonadi_mailfilter_agent"));
    if (!bus.registerObject(QStringLiteral("/MailFilterAgent"), this, QDBusConnection::ExportScriptableSlots) || !bus.registerService(service)) {
        qCWarning(lcMail) << "Can't stand in for the mail filter agent; sending will fail:" << bus.lastError().message();
    }
}

void MailFilterStandIn::filterItem(qlonglong item, int filterSet, const QString &resourceId)
{
    Q_UNUSED(resourceId)
    qCDebug(lcMail) << "No filters for" << item << "(set" << filterSet << ")";
}

MailService::MailService(MailStore &store, bool readOnly, QObject *parent)
    : QObject(parent)
    , m_store(store)
    , m_readOnly(readOnly)
    , m_filterStandIn(readOnly ? nullptr : new MailFilterStandIn(this))
{
    m_coalesce.setSingleShot(true);
    m_coalesce.setInterval(CoalesceMs);
    connect(&m_coalesce, &QTimer::timeout, this, &MailService::flushNotices);

    connect(&m_store, &MailStore::foldersChanged, this, [this] {
        m_foldersChanged = true;
        queueNotice();
    });
    connect(&m_store, &MailStore::messagesChanged, this, [this](qint64 folderId) {
        m_messagesChanged.insert(folderId);
        queueNotice();
    });
    connect(&m_store, &MailStore::newMail, this, [this](qint64 folderId, const QString &accountId, int count, const v1::MessageSummary &latest) {
        v1::MailNotice notice;
        auto *newMail = notice.mutable_new_mail();
        newMail->set_folder_id(toApiId(folderId));
        newMail->set_account_id(accountId.toStdString());
        newMail->set_count(count);
        *newMail->mutable_latest() = latest;
        broadcast(notice);
    });
    connect(&m_store, &MailStore::sent, this, [this](const QString &messageId, const QString &subject) {
        // Flag what this replied to / forwarded.
        const AfterSend after = m_afterSend.take(messageId);
        if (!m_readOnly) {
            auto flag = [this](qint64 itemId, const char *f) {
                if (itemId < 0) {
                    return;
                }
                Akonadi::Item item(itemId);
                changeFlags({item}, {QByteArray(f)}, {}, [](grpc::Status) {});
            };
            flag(after.repliedTo, Akonadi::MessageFlags::Answered);
            flag(after.forwarded, Akonadi::MessageFlags::Forwarded);
        }
        v1::MailNotice notice;
        notice.mutable_sent()->set_outbox_message_id(messageId.toStdString());
        notice.mutable_sent()->set_subject(subject.toStdString());
        broadcast(notice);
    });
    connect(&m_store, &MailStore::sendFailed, this, [this](const QString &messageId, const QString &subject, const QString &reason) {
        v1::MailNotice notice;
        auto *failed = notice.mutable_send_failed();
        failed->set_outbox_message_id(messageId.toStdString());
        failed->set_subject(subject.toStdString());
        failed->set_reason(reason.toStdString());
        broadcast(notice);
    });
}

// --- Folders and lists ---------------------------------------------------------

grpc::ServerUnaryReactor *MailService::ListMailFolders(grpc::CallbackServerContext *context,
                                                       const v1::ListMailFoldersRequest *request,
                                                       v1::ListMailFoldersResponse *response)
{
    return onQt(context, [this, request, response](UnaryCall call) {
        if (auto status = akonadiAvailable(); !status.ok()) {
            call.finish(status);
            return;
        }
        m_store.loadFolders([this, request, response, call](grpc::Status status) {
            if (status.ok()) {
                auto *agents = Akonadi::AgentManager::self();
                for (const auto &folder : m_store.folders(QString::fromStdString(request->account_id()))) {
                    auto *out = response->add_folders();
                    *out = folder;
                    if (m_readOnly) {
                        out->set_read_only(true);
                    }
                    const auto agent = agents->instance(QString::fromStdString(folder.account_id()));
                    if (agent.isValid() && agent.status() == Akonadi::AgentInstance::Running) {
                        const QString msg = agent.statusMessage();
                        const QString quoted = QStringLiteral("'%1'").arg(QString::fromStdString(folder.name()));
                        if (msg.contains(quoted, Qt::CaseInsensitive)) {
                            out->set_syncing(true);
                            out->set_sync_progress_percent(std::clamp(agent.progress(), 0, 100));
                        }
                    }
                }
            }
            call.finish(status);
        });
    });
}

grpc::ServerUnaryReactor *MailService::ListMessages(grpc::CallbackServerContext *context,
                                                    const v1::ListMessagesRequest *request,
                                                    v1::ListMessagesResponse *response)
{
    return onQt(context, [this, request, response](UnaryCall call) {
        listMessages(request, response, call);
    });
}

void MailService::listMessages(const v1::ListMessagesRequest *request, v1::ListMessagesResponse *response, UnaryCall call)
{
    if (auto status = akonadiAvailable(); !status.ok()) {
        call.finish(status);
        return;
    }
    const auto folderId = fromApiId(request->folder_id());
    if (!folderId) {
        call.finish(notFound(QStringLiteral("No folder %1").arg(QString::fromStdString(request->folder_id()))));
        return;
    }
    if (request->page_size() < 0) {
        call.finish(invalidArgument(QStringLiteral("page_size can't be negative")));
        return;
    }
    qint64 offset = 0;
    if (!request->page_token().empty()) {
        const auto token = fromApiId(request->page_token());
        if (!token || *token < 0) {
            call.finish(invalidArgument(QStringLiteral("Not a page token from this folder")));
            return;
        }
        offset = *token;
    }
    m_store.loadFolders([this, request, response, call, folderId = *folderId, offset](grpc::Status status) {
        if (!status.ok()) {
            call.finish(status);
            return;
        }
        const auto *folder = m_store.folder(folderId);
        if (!folder) {
            call.finish(notFound(QStringLiteral("No folder %1").arg(folderId)));
            return;
        }
        if (!folder->proto.holds_messages()) {
            call.finish();
            return;
        }
        m_store.loadMessages(folderId, [this, request, response, call, folderId, offset](grpc::Status status) {
            if (!status.ok()) {
                call.finish(status);
                return;
            }
            const auto &all = m_store.messages(folderId);
            const int size = pageSize(request->page_size());
            qint64 matching = 0;
            for (const auto &message : all) {
                if (request->unread_only() && message.seen()) {
                    continue;
                }
                if (matching >= offset && response->messages_size() < size) {
                    *response->add_messages() = message;
                }
                ++matching;
            }
            response->set_total_count(matching);
            if (offset + response->messages_size() < matching) {
                response->set_next_page_token(toApiId(offset + response->messages_size()));
            }
            call.finish();
        });
    });
}

grpc::ServerUnaryReactor *MailService::SearchMessages(grpc::CallbackServerContext *context,
                                                      const v1::SearchMessagesRequest *request,
                                                      v1::ListMessagesResponse *response)
{
    return onQt(context, [this, request, response](UnaryCall call) {
        searchMessages(request, response, call);
    });
}

void MailService::searchMessages(const v1::SearchMessagesRequest *request, v1::ListMessagesResponse *response, UnaryCall call)
{
    if (auto status = akonadiAvailable(); !status.ok()) {
        call.finish(status);
        return;
    }
    const QString text = QString::fromStdString(request->text()).trimmed();
    if (text.isEmpty()) {
        call.finish(invalidArgument(QStringLiteral("Nothing to search for")));
        return;
    }
    if (request->limit() < 0) {
        call.finish(invalidArgument(QStringLiteral("limit can't be negative")));
        return;
    }
    m_store.loadFolders([this, request, response, call, text](grpc::Status status) {
        if (!status.ok()) {
            call.finish(status);
            return;
        }
        QList<qint64> folders;
        if (!request->folder_id().empty()) {
            const auto id = fromApiId(request->folder_id());
            if (!id || !m_store.folder(*id)) {
                call.finish(notFound(QStringLiteral("No folder %1").arg(QString::fromStdString(request->folder_id()))));
                return;
            }
            folders.append(*id);
        } else {
            for (const auto &folder : m_store.folders()) {
                if (folder.holds_messages() && folder.role() != v1::MAIL_FOLDER_ROLE_OUTBOX) {
                    folders.append(*fromApiId(folder.id()));
                }
            }
        }
        // Load every folder searched, then match.
        auto remaining = std::make_shared<int>(folders.size());
        auto firstError = std::make_shared<grpc::Status>();
        auto match = [this, request, response, call, text, folders, firstError] {
            if (!firstError->ok()) {
                call.finish(*firstError);
                return;
            }
            auto contains = [&text](const std::string &s) {
                return QString::fromStdString(s).contains(text, Qt::CaseInsensitive);
            };
            auto matchesAddress = [&contains](const v1::MailAddress &a) {
                return contains(a.name()) || contains(a.email());
            };
            std::vector<v1::MessageSummary> found;
            for (const qint64 folderId : folders) {
                for (const auto &message : m_store.messages(folderId)) {
                    if (contains(message.subject()) || matchesAddress(message.from())
                        || std::any_of(message.to().begin(), message.to().end(), matchesAddress)) {
                        found.push_back(message);
                    }
                }
            }
            std::sort(found.begin(), found.end(), [](const v1::MessageSummary &a, const v1::MessageSummary &b) {
                return a.date().seconds() != b.date().seconds() ? a.date().seconds() > b.date().seconds() : a.id() > b.id();
            });
            response->set_total_count(found.size());
            const int limit = pageSize(request->limit());
            for (size_t i = 0; i < found.size() && i < size_t(limit); ++i) {
                *response->add_messages() = found[i];
            }
            call.finish();
        };
        if (folders.isEmpty()) {
            match();
            return;
        }
        for (const qint64 folderId : std::as_const(folders)) {
            m_store.loadMessages(folderId, [remaining, firstError, match](grpc::Status status) {
                if (!status.ok() && firstError->ok()) {
                    *firstError = status;
                }
                if (--*remaining == 0) {
                    match();
                }
            });
        }
    });
}

// --- Single messages -------------------------------------------------------------

void MailService::fetchItems(const google::protobuf::RepeatedPtrField<std::string> &ids, bool fullPayload, ItemsDone done)
{
    if (ids.empty()) {
        done(invalidArgument(QStringLiteral("No messages given")), {});
        return;
    }
    Akonadi::Item::List items;
    for (const auto &id : ids) {
        const auto itemId = fromApiId(id);
        if (!itemId) {
            done(notFound(QStringLiteral("No message %1").arg(QString::fromStdString(id))), {});
            return;
        }
        items.append(Akonadi::Item(*itemId));
    }
    // First from Akonadi's own data (headers, cache only): whether they
    // exist. Then, for bodies, from the account, which may need the server.
    auto *job = new Akonadi::ItemFetchJob(items, this);
    job->fetchScope().setAncestorRetrieval(Akonadi::ItemFetchScope::Parent);
    job->fetchScope().fetchPayloadPart(Akonadi::MessagePart::Envelope);
    job->fetchScope().setCacheOnly(true);
    connect(job, &KJob::result, this, [this, job, count = items.size(), fullPayload, done = std::move(done)]() mutable {
        const auto found = job->items();
        if (job->error() || found.size() != count) {
            done(notFound(count == 1 ? QStringLiteral("No such message") : QStringLiteral("Some of the messages don't exist")), {});
            return;
        }
        for (const auto &item : found) {
            if (item.mimeType() != QLatin1StringView(MailStore::MailMimeType)) {
                done(notFound(QStringLiteral("%1 isn't a message").arg(item.id())), {});
                return;
            }
        }
        if (!fullPayload) {
            done(grpc::Status::OK, found);
            return;
        }
        auto *full = new Akonadi::ItemFetchJob(found, this);
        full->fetchScope().setAncestorRetrieval(Akonadi::ItemFetchScope::Parent);
        full->fetchScope().fetchFullPayload();
        connect(full, &KJob::result, this, [full, done = std::move(done)] {
            const auto items = full->items();
            if (full->error() || items.isEmpty()) {
                done(grpc::Status(grpc::StatusCode::UNAVAILABLE, QStringLiteral("The message couldn't be downloaded: %1").arg(full->errorString()).toStdString()), {});
                return;
            }
            for (const auto &item : items) {
                if (!item.hasPayload<MessagePtr>()) {
                    done(grpc::Status(grpc::StatusCode::UNAVAILABLE, "The message couldn't be read"), {});
                    return;
                }
            }
            done(grpc::Status::OK, items);
        });
    });
}

void MailService::changeFlags(const Akonadi::Item::List &items, const QSet<QByteArray> &add, const QSet<QByteArray> &remove,
                              std::function<void(grpc::Status)> done)
{
    if (m_readOnly) {
        done(readOnlyStatus());
        return;
    }
    // Fetch the current flags (cached; no payload), then change them.
    auto *fetch = new Akonadi::ItemFetchJob(items, this);
    fetch->fetchScope().setCacheOnly(true);
    fetch->fetchScope().fetchFullPayload(false);
    connect(fetch, &KJob::result, this, [this, fetch, add, remove, done = std::move(done)] {
        if (fetch->error()) {
            done(jobStatus(fetch));
            return;
        }
        auto remaining = std::make_shared<int>(0);
        auto firstError = std::make_shared<grpc::Status>();
        for (const Akonadi::Item &fetched : fetch->items()) {
            auto flags = fetched.flags();
            const auto before = flags;
            flags.unite(add);
            flags.subtract(remove);
            if (flags == before) {
                continue;
            }
            // Only the flags: sending the fetched item back would also send
            // its remote ID, which the resource may have changed meanwhile
            // (maildir renames files when flags change).
            Akonadi::Item item(fetched.id());
            item.setFlags(flags);
            auto *modify = new Akonadi::ItemModifyJob(item, this);
            modify->setIgnorePayload(true);
            modify->disableRevisionCheck();
            ++*remaining;
            connect(modify, &KJob::result, this, [modify, remaining, firstError, done] {
                if (modify->error() && firstError->ok()) {
                    *firstError = jobStatus(modify);
                }
                if (--*remaining == 0) {
                    done(*firstError);
                }
            });
        }
        if (*remaining == 0) {
            done(grpc::Status::OK);
        }
    });
}

grpc::ServerUnaryReactor *MailService::GetMessage(grpc::CallbackServerContext *context,
                                                  const v1::GetMessageRequest *request,
                                                  v1::MailMessage *response)
{
    return onQt(context, [this, request, response](UnaryCall call) {
        getMessage(request, response, nullptr, call);
    });
}

grpc::ServerUnaryReactor *MailService::GetMessageHtml(grpc::CallbackServerContext *context,
                                                      const v1::GetMessageRequest *request,
                                                      v1::MailMessageHtml *response)
{
    return onQt(context, [this, request, response](UnaryCall call) {
        getMessage(request, response->mutable_message(), response->mutable_html(), call);
    });
}

grpc::ServerUnaryReactor *MailService::GetAttachment(grpc::CallbackServerContext *context,
                                                     const v1::GetAttachmentRequest *request,
                                                     v1::AttachmentData *response)
{
    return onQt(context, [this, request, response](UnaryCall call) {
        getAttachment(request, response, call);
    });
}

void MailService::getAttachment(const v1::GetAttachmentRequest *request, v1::AttachmentData *response, UnaryCall call)
{
    if (auto status = akonadiAvailable(); !status.ok()) {
        call.finish(status);
        return;
    }
    if (request->index() < 0) {
        call.finish(notFound(QStringLiteral("No attachment at index %1").arg(request->index())));
        return;
    }
    google::protobuf::RepeatedPtrField<std::string> ids;
    *ids.Add() = request->message_id();
    fetchItems(ids, true, [request, response, call](grpc::Status status, const Akonadi::Item::List &items) {
        if (!status.ok()) {
            call.finish(status);
            return;
        }
        const MessagePtr message = items.first().payload<MessagePtr>();
        if (!mailtext::extractAttachment(*message, request->index(), response)) {
            call.finish(notFound(QStringLiteral("No attachment at index %1").arg(request->index())));
            return;
        }
        call.finish();
    });
}

void MailService::getMessage(const v1::GetMessageRequest *request, v1::MailMessage *response, std::string *html, UnaryCall call)
{
    if (auto status = akonadiAvailable(); !status.ok()) {
        call.finish(status);
        return;
    }
    google::protobuf::RepeatedPtrField<std::string> ids;
    *ids.Add() = request->message_id();
    fetchItems(ids, true, [this, request, response, html, call](grpc::Status status, const Akonadi::Item::List &items) {
        if (!status.ok()) {
            call.finish(status);
            return;
        }
        const Akonadi::Item &item = items.first();
        const MessagePtr message = item.payload<MessagePtr>();
        *response->mutable_summary() = MailStore::summaryOf(item, item.parentCollection().id());
        const KMime::Message &m = *message;
        mailtext::addAddresses(m.cc(), response->mutable_cc());
        mailtext::addAddresses(m.replyTo(), response->mutable_reply_to());
        if (const auto *id = m.messageID()) {
            response->set_message_id(QString::fromLatin1(id->identifier()).toStdString());
        }
        const auto text = mailtext::bodyText(m);
        response->set_text(text.text.toStdString());
        response->set_text_was_html(text.wasHtml);
        mailtext::addAttachments(*message, response);
        response->mutable_summary()->set_has_attachments(response->attachments_size() > 0);
        if (html) {
            *html = mailtext::htmlBody(m).toStdString();
        }
        if (m_readOnly || !request->mark_seen() || item.flags().contains(Akonadi::MessageFlags::Seen)) {
            call.finish();
            return;
        }
        changeFlags({item}, {QByteArray(Akonadi::MessageFlags::Seen)}, {}, [response, call](grpc::Status status) {
            if (status.ok()) {
                response->mutable_summary()->set_seen(true);
            }
            call.finish(status);
        });
    });
}

grpc::ServerUnaryReactor *MailService::SetMessageFlags(grpc::CallbackServerContext *context,
                                                       const v1::SetMessageFlagsRequest *request,
                                                       google::protobuf::Empty * /*response*/)
{
    return onQt(context, [this, request](UnaryCall call) {
        if (m_readOnly) {
            call.finish(readOnlyStatus());
            return;
        }
        setFlags(request, call);
    });
}

void MailService::setFlags(const v1::SetMessageFlagsRequest *request, UnaryCall call)
{
    if (auto status = akonadiAvailable(); !status.ok()) {
        call.finish(status);
        return;
    }
    QSet<QByteArray> add;
    QSet<QByteArray> remove;
    if (request->has_seen()) {
        (request->seen() ? add : remove).insert(Akonadi::MessageFlags::Seen);
    }
    if (request->has_flagged()) {
        (request->flagged() ? add : remove).insert(Akonadi::MessageFlags::Flagged);
    }
    fetchItems(request->message_ids(), false, [this, add, remove, call](grpc::Status status, const Akonadi::Item::List &items) {
        if (!status.ok()) {
            call.finish(status);
            return;
        }
        changeFlags(items, add, remove, [call](grpc::Status status) {
            call.finish(status);
        });
    });
}

grpc::ServerUnaryReactor *MailService::MoveMessages(grpc::CallbackServerContext *context,
                                                    const v1::MoveMessagesRequest *request,
                                                    google::protobuf::Empty * /*response*/)
{
    return onQt(context, [this, request](UnaryCall call) {
        if (m_readOnly) {
            call.finish(readOnlyStatus());
            return;
        }
        moveMessages(request, call);
    });
}

void MailService::moveMessages(const v1::MoveMessagesRequest *request, UnaryCall call)
{
    if (auto status = akonadiAvailable(); !status.ok()) {
        call.finish(status);
        return;
    }
    const auto folderId = fromApiId(request->folder_id());
    m_store.loadFolders([this, request, call, folderId](grpc::Status status) {
        if (!status.ok()) {
            call.finish(status);
            return;
        }
        const auto *destination = folderId ? m_store.folder(*folderId) : nullptr;
        if (!destination) {
            call.finish(notFound(QStringLiteral("No folder %1").arg(QString::fromStdString(request->folder_id()))));
            return;
        }
        if (!destination->proto.holds_messages() || destination->proto.read_only()) {
            call.finish(failedPrecondition(QStringLiteral("%1 can't hold messages").arg(destination->collection.displayName())));
            return;
        }
        const Akonadi::Collection target = destination->collection;
        fetchItems(request->message_ids(), false, [this, call, target](grpc::Status status, Akonadi::Item::List items) {
            if (!status.ok()) {
                call.finish(status);
                return;
            }
            Akonadi::Item::List toMove;
            for (const auto &item : std::as_const(items)) {
                const auto *from = m_store.folder(item.parentCollection().id());
                if (!from || from->collection.resource() != target.resource()) {
                    call.finish(failedPrecondition(QStringLiteral("Messages can only be moved within their account")));
                    return;
                }
                if (item.parentCollection().id() != target.id()) {
                    toMove.append(item);
                }
            }
            if (toMove.isEmpty()) {
                call.finish();
                return;
            }
            auto *job = new Akonadi::ItemMoveJob(toMove, target, this);
            connect(job, &KJob::result, this, [this, job, call, toMove, target] {
                if (!job->error()) {
                    m_store.applyMove(toMove, target.id());
                }
                call.finish(jobStatus(job));
            });
        });
    });
}

grpc::ServerUnaryReactor *MailService::TrashMessages(grpc::CallbackServerContext *context,
                                                     const v1::TrashMessagesRequest *request,
                                                     google::protobuf::Empty * /*response*/)
{
    return onQt(context, [this, request](UnaryCall call) {
        if (m_readOnly) {
            call.finish(readOnlyStatus());
            return;
        }
        trashMessages(request, call);
    });
}

void MailService::trashMessages(const v1::TrashMessagesRequest *request, UnaryCall call)
{
    if (auto status = akonadiAvailable(); !status.ok()) {
        call.finish(status);
        return;
    }
    m_store.loadFolders([this, request, call](grpc::Status status) {
        if (!status.ok()) {
            call.finish(status);
            return;
        }
        fetchItems(request->message_ids(), false, [this, call](grpc::Status status, Akonadi::Item::List items) {
            if (!status.ok()) {
                call.finish(status);
                return;
            }
            // Per trash folder (account): what moves there; what's already
            // in a trash folder is deleted.
            QHash<qint64, Akonadi::Item::List> toTrash;
            Akonadi::Item::List toDelete;
            for (const auto &item : std::as_const(items)) {
                const auto *from = m_store.folder(item.parentCollection().id());
                const QString account = from ? from->collection.resource() : QString();
                const auto *trash = m_store.folderWithRole(account, v1::MAIL_FOLDER_ROLE_TRASH);
                if (!trash) {
                    call.finish(failedPrecondition(QStringLiteral("The account has no trash folder")));
                    return;
                }
                if (trash->collection.id() == item.parentCollection().id()) {
                    toDelete.append(item);
                } else {
                    toTrash[trash->collection.id()].append(item);
                }
            }
            auto remaining = std::make_shared<int>(toTrash.size() + (toDelete.isEmpty() ? 0 : 1));
            auto firstError = std::make_shared<grpc::Status>();
            auto finished = [remaining, firstError, call](KJob *job) {
                if (job->error() && firstError->ok()) {
                    *firstError = jobStatus(job);
                }
                if (--*remaining == 0) {
                    call.finish(*firstError);
                }
            };
            for (auto it = toTrash.cbegin(); it != toTrash.cend(); ++it) {
                auto *job = new Akonadi::ItemMoveJob(it.value(), Akonadi::Collection(it.key()), this);
                connect(job, &KJob::result, this, [this, job, finished, items = it.value(), to = it.key()] {
                    if (!job->error()) {
                        m_store.applyMove(items, to);
                    }
                    finished(job);
                });
            }
            if (!toDelete.isEmpty()) {
                auto *job = new Akonadi::ItemDeleteJob(toDelete, this);
                connect(job, &KJob::result, this, [this, job, finished, toDelete] {
                    if (!job->error()) {
                        m_store.applyRemove(toDelete);
                    }
                    finished(job);
                });
            }
        });
    });
}

// --- Sending ---------------------------------------------------------------------

grpc::ServerUnaryReactor *MailService::SendMessage(grpc::CallbackServerContext *context,
                                                   const v1::SendMessageRequest *request,
                                                   v1::SendMessageResponse *response)
{
    return onQt(context, [this, request, response](UnaryCall call) {
        if (m_readOnly) {
            call.finish(readOnlyStatus());
            return;
        }
        sendMessage(request, response, call);
    });
}

void MailService::sendMessage(const v1::SendMessageRequest *request, v1::SendMessageResponse *response, UnaryCall call)
{
    if (auto status = akonadiAvailable(); !status.ok()) {
        call.finish(status);
        return;
    }
    if (request->to().empty() && request->cc().empty() && request->bcc().empty()) {
        call.finish(invalidArgument(QStringLiteral("No recipients")));
        return;
    }
    if (!request->in_reply_to_id().empty() && !request->forward_of_id().empty()) {
        call.finish(invalidArgument(QStringLiteral("Reply or forward, not both")));
        return;
    }
    int64_t totalAttachmentBytes = 0;
    for (const auto &attachment : request->attachments()) {
        QString filename = QString::fromStdString(attachment.filename()).trimmed();
        filename.remove(u'\r');
        filename.remove(u'\n');
        if (filename.isEmpty()) {
            call.finish(invalidArgument(QStringLiteral("Attachment filename is empty")));
            return;
        }
        if (!mailtext::isValidMimeType(attachment.mime_type())) {
            call.finish(invalidArgument(QStringLiteral("Invalid attachment MIME type: %1").arg(QString::fromStdString(attachment.mime_type()))));
            return;
        }
        totalAttachmentBytes += static_cast<int64_t>(attachment.data().size());
        if (totalAttachmentBytes > MaxTotalAttachmentBytes) {
            call.finish(invalidArgument(QStringLiteral("Total attachment size exceeds %1 MiB limit").arg(MaxTotalAttachmentBytes / (1024 * 1024))));
            return;
        }
    }
    const std::string originalId = request->in_reply_to_id().empty() ? request->forward_of_id() : request->in_reply_to_id();
    if (originalId.empty()) {
        queueMessage(request, nullptr, response, call);
        return;
    }
    google::protobuf::RepeatedPtrField<std::string> ids;
    *ids.Add() = originalId;
    fetchItems(ids, true, [this, request, response, call](grpc::Status status, const Akonadi::Item::List &items) {
        if (!status.ok()) {
            call.finish(status);
            return;
        }
        queueMessage(request, items.first().payload<MessagePtr>(), response, call);
    });
}

void MailService::queueMessage(const v1::SendMessageRequest *request,
                               const std::shared_ptr<KMime::Message> &original,
                               v1::SendMessageResponse *response,
                               UnaryCall call)
{
    const QString accountId = QString::fromStdString(request->account_id());
    if (!accountId.isEmpty() && !Akonadi::AgentManager::self()->instance(accountId).isValid()) {
        call.finish(notFound(QStringLiteral("No account %1").arg(accountId)));
        return;
    }
    const auto &identity = identityFor(accountId);
    if (identity.isNull() || identity.primaryEmailAddress().isEmpty()) {
        call.finish(failedPrecondition(QStringLiteral("No mail account is set up for sending")));
        return;
    }
    auto *transports = MailTransport::TransportManager::self();
    int transportId = identity.transport().isEmpty() ? -1 : identity.transport().toInt();
    if (!transports->transportById(transportId, false)) {
        transportId = transports->defaultTransportId();
    }
    if (!transports->transportById(transportId, false)) {
        call.finish(failedPrecondition(QStringLiteral("No outgoing mail server is set up")));
        return;
    }

    auto message = std::make_shared<KMime::Message>();
    QStringList to;
    QStringList cc;
    QStringList bcc;
    QString bad;
    if (!addRecipients(request->to(), message->to(), &to, &bad) || !addRecipients(request->cc(), message->cc(), &cc, &bad)
        || !addRecipients(request->bcc(), message->bcc(), &bcc, &bad)) {
        call.finish(invalidArgument(QStringLiteral("Not an e-mail address: %1").arg(bad)));
        return;
    }
    if (message->to()->isEmpty()) {
        message->removeHeader<KMime::Headers::To>();
    }
    if (message->cc()->isEmpty()) {
        message->removeHeader<KMime::Headers::Cc>();
    }
    // Bcc recipients only go in the envelope (AddressAttribute).
    message->removeHeader<KMime::Headers::Bcc>();

    const QString from = identity.primaryEmailAddress();
    message->from()->addAddress(from.toUtf8(), identity.fullName());
    message->subject()->fromUnicodeString(QString::fromStdString(request->subject()));
    message->date()->setDateTime(QDateTime::currentDateTime());
    const QString domain = from.section(u'@', 1);
    const QByteArray messageId = QUuid::createUuid().toString(QUuid::WithoutBraces).toLatin1() + "@" + (domain.isEmpty() ? QByteArray("e39pim") : domain.toLatin1());
    message->messageID()->setIdentifier(messageId);
    message->userAgent()->fromUnicodeString(QStringLiteral("e39-rpi"));

    const QString text = QString::fromStdString(request->text());
    AfterSend after;
    if (original && !request->in_reply_to_id().empty()) {
        if (const auto *originalId = std::as_const(*original).messageID()) {
            message->inReplyTo()->appendIdentifier(originalId->identifier());
            if (const auto *refs = std::as_const(*original).references()) {
                for (const auto &ref : refs->identifiers()) {
                    message->references()->appendIdentifier(ref);
                }
            }
            message->references()->appendIdentifier(originalId->identifier());
        }
        after.repliedTo = *fromApiId(request->in_reply_to_id());
    }
    const bool hasForward = original && !request->forward_of_id().empty();
    const bool hasAttachments = !request->attachments().empty();
    if (hasForward || hasAttachments) {
        message->contentType()->setMimeType("multipart/mixed");
        message->contentType()->setBoundary(KMime::multiPartBoundary());
        message->appendContent(textPart(text));
        if (hasForward) {
            auto attached = std::make_unique<KMime::Content>();
            attached->contentType()->setMimeType("message/rfc822");
            attached->contentDisposition()->setDisposition(KMime::Headers::CDattachment);
            QString name = std::as_const(*original).subject() ? std::as_const(*original).subject()->asUnicodeString() : QString();
            attached->contentDisposition()->setFilename((name.isEmpty() ? QStringLiteral("message") : name) + QStringLiteral(".eml"));
            attached->setBody(original->encodedContent());
            message->appendContent(std::move(attached));
            after.forwarded = *fromApiId(request->forward_of_id());
        }
        for (const auto &attachment : request->attachments()) {
            message->appendContent(mailtext::buildAttachmentPart(attachment));
        }
    } else {
        message->contentType()->setMimeType("text/plain");
        message->contentType()->setCharset("utf-8");
        message->contentTransferEncoding()->setEncoding(KMime::Headers::CEquPr);
        message->setBody(text.toUtf8());
    }
    message->assemble();

    // The copy goes to the account's sent folder if it has one.
    m_store.loadFolders([=, this](grpc::Status) {
        ensureDispatcher([=, this](grpc::Status status) {
            if (!status.ok()) {
                call.finish(status);
                return;
            }
            auto *job = new Akonadi::MessageQueueJob(this);
            job->setMessage(message);
            job->transportAttribute().setTransportId(transportId);
            job->addressAttribute().setFrom(from);
            job->addressAttribute().setTo(to);
            job->addressAttribute().setCc(cc);
            job->addressAttribute().setBcc(bcc);
            const auto *sentFolder = accountId.isEmpty() ? nullptr : m_store.folderWithRole(accountId, v1::MAIL_FOLDER_ROLE_SENT);
            if (sentFolder) {
                job->sentBehaviourAttribute().setSentBehaviour(Akonadi::SentBehaviourAttribute::MoveToCollection);
                job->sentBehaviourAttribute().setMoveToCollection(sentFolder->collection);
            } else {
                job->sentBehaviourAttribute().setSentBehaviour(Akonadi::SentBehaviourAttribute::MoveToDefaultSentCollection);
            }
            const QString id = QString::fromLatin1(messageId);
            connect(job, &KJob::result, this, [this, job, id, after, response, call] {
                if (job->error()) {
                    call.finish(jobStatus(job));
                    return;
                }
                qCInfo(lcMail) << "Queued" << id;
                m_afterSend.insert(id, after);
                response->set_outbox_message_id(id.toStdString());
                call.finish();
            });
            job->start();
        });
    });
}

void MailService::ensureDispatcher(std::function<void(grpc::Status)> done)
{
    if (m_creatingDispatcher) {
        m_dispatcherWaiters.push_back(std::move(done));
        return;
    }
    // Sends what's in the outbox. One instance; Akonadi's first-run setup
    // would create it, which the image leaves out.
    whenAgentManagerReady([this, done = std::move(done)](grpc::Status status) mutable {
        if (!status.ok()) {
            done(status);
            return;
        }
        const auto instances = Akonadi::AgentManager::self()->instances();
        for (const auto &instance : instances) {
            if (instance.type().identifier() == QLatin1StringView(DispatcherAgentType)) {
                done(grpc::Status::OK);
                return;
            }
        }
        if (m_creatingDispatcher) {
            m_dispatcherWaiters.push_back(std::move(done));
            return;
        }
        const auto type = Akonadi::AgentManager::self()->type(QLatin1StringView(DispatcherAgentType));
        if (!type.isValid()) {
            done(failedPrecondition(QStringLiteral("The mail dispatcher isn't installed")));
            return;
        }
        m_creatingDispatcher = true;
        m_dispatcherWaiters.push_back(std::move(done));
        auto *job = new Akonadi::AgentInstanceCreateJob(type, this);
        connect(job, &KJob::result, this, [this, job] {
            m_creatingDispatcher = false;
            if (!job->error()) {
                qCInfo(lcMail) << "Created" << job->instance().identifier();
            }
            const auto result = jobStatus(job);
            auto waiters = std::exchange(m_dispatcherWaiters, {});
            for (auto &waiter : waiters) {
                waiter(result);
            }
        });
        job->start();
    });
}

// --- WatchMail --------------------------------------------------------------------

grpc::ServerWriteReactor<v1::MailNotice> *MailService::WatchMail(grpc::CallbackServerContext * /*context*/,
                                                                const v1::WatchMailRequest * /*request*/)
{
    using Writer = StreamWriter<v1::MailNotice>;
    return startStream<v1::MailNotice>(Writer::Mode::QueueAll, [this](Writer *writer) {
        m_watchers.insert(writer);
        writer->onClosed([this, writer] {
            m_watchers.erase(writer);
        });
        v1::MailNotice ready;
        ready.mutable_ready();
        writer->send(ready);
        // Changes are only reported for what the store knows: make sure it
        // has the folder list.
        if (akonadiAvailable().ok()) {
            m_store.loadFolders([](grpc::Status) {});
        }
    });
}

void MailService::queueNotice()
{
    if (!m_watchers.empty() && !m_coalesce.isActive()) {
        m_coalesce.start();
    }
}

void MailService::flushNotices()
{
    if (std::exchange(m_foldersChanged, false)) {
        v1::MailNotice notice;
        notice.mutable_folders_changed();
        broadcast(notice);
    }
    const auto folders = std::exchange(m_messagesChanged, {});
    for (const qint64 folderId : folders) {
        v1::MailNotice notice;
        notice.mutable_messages_changed()->set_folder_id(toApiId(folderId));
        broadcast(notice);
    }
}

grpc::ServerUnaryReactor *MailService::SetFolderSync(grpc::CallbackServerContext *context,
                                                     const v1::SetFolderSyncRequest *request,
                                                     v1::SetFolderSyncResponse *response)
{
    return onQt(context, [this, request, response](UnaryCall call) {
        if (m_readOnly) {
            call.finish(readOnlyStatus());
            return;
        }
        setFolderSync(request, response, call);
    });
}

void MailService::setFolderSync(const v1::SetFolderSyncRequest *request, v1::SetFolderSyncResponse *response, UnaryCall call)
{
    if (auto status = akonadiAvailable(); !status.ok()) {
        call.finish(status);
        return;
    }
    const QString accountId = QString::fromStdString(request->account_id());
    QSet<qint64> requestedIds;
    for (const auto &rawId : request->folder_ids()) {
        const auto id = fromApiId(rawId);
        if (!id) {
            call.finish(invalidArgument(QStringLiteral("Not a folder id: %1").arg(QString::fromStdString(rawId))));
            return;
        }
        requestedIds.insert(*id);
    }
    if (accountId.isEmpty() && requestedIds.isEmpty()) {
        call.finish(invalidArgument(QStringLiteral("Provide account_id or folder_ids")));
        return;
    }

    m_store.loadFolders([this, request, response, call, accountId, requestedIds](grpc::Status status) {
        if (!status.ok()) {
            call.finish(status);
            return;
        }

        // Validate every explicitly requested folder id exists.
        for (const qint64 id : requestedIds) {
            const auto *f = m_store.folder(id);
            if (!f) {
                call.finish(notFound(QStringLiteral("No folder %1").arg(id)));
                return;
            }
            if (!accountId.isEmpty() && f->collection.resource() != accountId) {
                call.finish(invalidArgument(QStringLiteral("Folder %1 does not belong to account %2").arg(id).arg(accountId)));
                return;
            }
        }

        struct Change {
            Akonadi::Collection collection;
            bool desired;
        };
        std::vector<Change> changes;
        Akonadi::Collection::List enabledTargets;
        int enabledCount = 0;
        int disabledCount = 0;

        if (!accountId.isEmpty()) {
            const auto accountFolders = m_store.folders(accountId);
            if (accountFolders.isEmpty() && !Akonadi::AgentManager::self()->instance(accountId).isValid()) {
                call.finish(notFound(QStringLiteral("No account %1").arg(accountId)));
                return;
            }
            for (const auto &pf : accountFolders) {
                if (!pf.holds_messages()) {
                    continue; // Keep structural parent containers (e.g. [Gmail]) intact.
                }
                const auto id = fromApiId(pf.id());
                const auto *f = id ? m_store.folder(*id) : nullptr;
                if (!f) {
                    continue;
                }
                const bool desired = requestedIds.contains(*id);
                if (desired) {
                    ++enabledCount;
                    enabledTargets.append(f->collection);
                } else {
                    ++disabledCount;
                }
                if (f->collection.shouldList(Akonadi::Collection::ListSync) != desired) {
                    changes.push_back({f->collection, desired});
                }
            }
        } else {
            const bool desired = request->enabled();
            for (const qint64 id : requestedIds) {
                const auto *f = m_store.folder(id);
                if (desired) {
                    ++enabledCount;
                    enabledTargets.append(f->collection);
                } else {
                    ++disabledCount;
                }
                if (f->collection.shouldList(Akonadi::Collection::ListSync) != desired) {
                    changes.push_back({f->collection, desired});
                }
            }
        }

        response->set_enabled_count(enabledCount);
        response->set_disabled_count(disabledCount);

        auto finishAndSync = [this, request, call, enabledTargets, accountId, disabledCount](grpc::Status st) {
            m_store.invalidateFolders();
            if (st.ok()) {
                auto *agents = Akonadi::AgentManager::self();
                // If folders were disabled, abort any in-flight sync (e.g. a huge Inbox
                // sync already queued before SetFolderSync) and restart the resource so
                // stale tasks are flushed from Akonadi's agent queue.
                bool restartedAgent = false;
                if (disabledCount > 0) {
                    QSet<QString> affectedAccounts;
                    if (!accountId.isEmpty()) {
                        affectedAccounts.insert(accountId);
                    } else {
                        for (const auto &col : enabledTargets) {
                            affectedAccounts.insert(col.resource());
                        }
                    }
                    for (const QString &acc : affectedAccounts) {
                        const auto inst = agents->instance(acc);
                        if (inst.isValid()) {
                            inst.abortCurrentTask();
                            inst.restart();
                            restartedAgent = true;
                        }
                    }
                }
                if (request->sync_now() && !enabledTargets.isEmpty()) {
                    auto triggerSync = [enabledTargets] {
                        auto *mgr = Akonadi::AgentManager::self();
                        for (const auto &col : enabledTargets) {
                            mgr->synchronizeCollection(col);
                        }
                    };
                    if (restartedAgent) {
                        QTimer::singleShot(1500, this, triggerSync);
                    } else {
                        triggerSync();
                    }
                }
            }
            call.finish(st);
        };

        if (changes.empty()) {
            finishAndSync(grpc::Status::OK);
            return;
        }

        struct Batch {
            int remaining = 0;
            grpc::Status firstError = grpc::Status::OK;
        };
        auto batch = std::make_shared<Batch>();
        batch->remaining = static_cast<int>(changes.size());
        for (auto &ch : changes) {
            ch.collection.setEnabled(ch.desired);
            ch.collection.setLocalListPreference(
                Akonadi::Collection::ListSync,
                ch.desired ? Akonadi::Collection::ListEnabled : Akonadi::Collection::ListDisabled);
            auto *job = new Akonadi::CollectionModifyJob(ch.collection, this);
            connect(job, &KJob::result, this, [batch, job, finishAndSync] {
                const auto st = jobStatus(job);
                if (!st.ok() && batch->firstError.ok()) {
                    batch->firstError = st;
                }
                if (--batch->remaining == 0) {
                    finishAndSync(batch->firstError);
                }
            });
        }
    });
}

grpc::ServerUnaryReactor *MailService::SyncFolder(grpc::CallbackServerContext *context,
                                                  const v1::SyncFolderRequest *request,
                                                  google::protobuf::Empty * /*response*/)
{
    return onQt(context, [this, request](UnaryCall call) {
        syncFolder(request, call);
    });
}

void MailService::syncFolder(const v1::SyncFolderRequest *request, UnaryCall call)
{
    if (auto status = akonadiAvailable(); !status.ok()) {
        call.finish(status);
        return;
    }
    const auto folderId = fromApiId(request->folder_id());
    if (!folderId) {
        call.finish(notFound(QStringLiteral("No folder %1").arg(QString::fromStdString(request->folder_id()))));
        return;
    }
    m_store.loadFolders([this, call, folderId = *folderId](grpc::Status status) {
        if (!status.ok()) {
            call.finish(status);
            return;
        }
        const auto *folder = m_store.folder(folderId);
        if (!folder) {
            call.finish(notFound(QStringLiteral("No folder %1").arg(folderId)));
            return;
        }
        Akonadi::AgentManager::self()->synchronizeCollection(folder->collection);
        call.finish();
    });
}

void MailService::broadcast(const v1::MailNotice &notice)
{
    for (auto *watcher : m_watchers) {
        watcher->send(notice);
    }
}

} // namespace e39pim

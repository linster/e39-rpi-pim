#pragma once

#include "e39pim_api/v1/account.grpc.pb.h"
#include "googlelogin.h"
#include "maildiscovery.h"
#include "qtcall.h"

#include <Akonadi/AgentInstance>

#include <QHash>
#include <QNetworkAccessManager>
#include <QSet>
#include <QObject>
#include <QTimer>

#include <set>

namespace e39pim {

// AccountService (account.proto): accounts are Akonadi resources (agent
// instances). The bridge creates and configures them without their desktop
// setup dialogs (resources.h), and keeps their passwords and tokens in the
// password store (secrets.h).
class AccountService final : public QObject, public v1::AccountService::CallbackService
{
    Q_OBJECT

public:
    static constexpr auto DavAgentType = "akonadi_davgroupware_resource";

    explicit AccountService(GoogleLogins &googleLogins, bool readOnly = false, QObject *parent = nullptr);

    grpc::ServerUnaryReactor *ListAccounts(grpc::CallbackServerContext *context,
                                           const v1::ListAccountsRequest *request,
                                           v1::ListAccountsResponse *response) override;
    grpc::ServerWriteReactor<v1::ListAccountsResponse> *WatchAccounts(grpc::CallbackServerContext *context,
                                                                      const v1::WatchAccountsRequest *request) override;
    grpc::ServerUnaryReactor *AddCalDavAccount(grpc::CallbackServerContext *context,
                                               const v1::AddCalDavAccountRequest *request,
                                               v1::Account *response) override;
    grpc::ServerUnaryReactor *AddGoogleAccount(grpc::CallbackServerContext *context,
                                               const v1::AddGoogleAccountRequest *request,
                                               v1::StartLoginResponse *response) override;
    grpc::ServerUnaryReactor *DiscoverMailSettings(grpc::CallbackServerContext *context,
                                                   const v1::DiscoverMailSettingsRequest *request,
                                                   v1::DiscoverMailSettingsResponse *response) override;
    grpc::ServerUnaryReactor *AddMailAccount(grpc::CallbackServerContext *context,
                                             const v1::AddMailAccountRequest *request,
                                             v1::Account *response) override;
    grpc::ServerUnaryReactor *StartLogin(grpc::CallbackServerContext *context,
                                         const v1::StartLoginRequest *request,
                                         v1::StartLoginResponse *response) override;
    grpc::ServerUnaryReactor *RemoveAccount(grpc::CallbackServerContext *context,
                                            const v1::RemoveAccountRequest *request,
                                            google::protobuf::Empty *response) override;
    grpc::ServerUnaryReactor *SetAccountOnline(grpc::CallbackServerContext *context,
                                               const v1::SetAccountOnlineRequest *request,
                                               v1::Account *response) override;
    grpc::ServerUnaryReactor *SetContactsEnabled(grpc::CallbackServerContext *context,
                                                 const v1::SetContactsEnabledRequest *request,
                                                 v1::Account *response) override;
    grpc::ServerUnaryReactor *SyncNow(grpc::CallbackServerContext *context,
                                      const v1::SyncNowRequest *request,
                                      google::protobuf::Empty *response) override;

    // Qt thread, below.

    // Every account, by name; empty while Akonadi isn't running.
    v1::ListAccountsResponse currentAccounts() const;
    v1::Account toProto(const Akonadi::AgentInstance &instance) const;

private:
    void addCalDavAccount(const v1::AddCalDavAccountRequest *request, v1::Account *response, UnaryCall call);
    // Tries the login with one request (PROPFIND): see AddCalDavAccount.
    void checkCalDavLogin(const QUrl &url, const QString &username, const QString &password, std::function<void(grpc::Status)> done);
    void addMailAccount(const v1::AddMailAccountRequest *request, v1::Account *response, UnaryCall call);
    // With the servers known: checks both logins, then creates everything.
    void createMailAccount(const v1::AddMailAccountRequest *request, v1::MailSettings settings, v1::Account *response, UnaryCall call);
    void startLogin(const Akonadi::AgentInstance &instance, const QString &loginHint, v1::StartLoginResponse *response, UnaryCall call,
                    bool removeOnFailure);
    void removeAccount(const Akonadi::AgentInstance &instance, UnaryCall call);
    // A just-created account as the client should see it: the instance
    // copy predates its name and going online, and errors it reported
    // before it was configured are moot.
    v1::Account newAccount(const Akonadi::AgentInstance &instance, const QString &name);
    // The account `id`, or NOT_FOUND.
    grpc::Status findAccount(const std::string &id, Akonadi::AgentInstance *instance) const;
    void queueBroadcast();
    void broadcast();

    GoogleLogins &m_googleLogins;
    bool m_readOnly = false;
    QNetworkAccessManager *m_network;
    MailDiscovery *m_mailDiscovery;
    // Last error each account reported (AgentManager::instanceError), until
    // a sync (Running -> Idle) goes through without one.
    QHash<QString, QString> m_lastErrors;
    QHash<QString, Akonadi::AgentInstance::Status> m_lastStatus;
    QSet<QString> m_erroredThisRun;
    QTimer m_coalesce;
    std::set<StreamWriter<v1::ListAccountsResponse> *> m_watchers;
};

} // namespace e39pim

// Logging Google accounts in: the Google resource (akonadi_google_resource)
// can only start a login from its desktop setup dialog or a desktop
// notification, so the bridge does it the same way and hands the result to
// the resource (README "Accounts and OAuth").
#pragma once

#include "authservice.h"

#include <grpcpp/grpcpp.h>

#include <Akonadi/AgentInstance>

#include <KGAPI/Types>

#include <QHash>
#include <QObject>
#include <QPointer>
#include <QTimer>

#include <functional>
#include <memory>

namespace KGAPI2 {
class Job;
}

namespace e39pim {

class GoogleLogins final : public QObject
{
    Q_OBJECT

public:
    static constexpr auto AgentType = "akonadi_google_resource";
    // libkgapi's: the resource's OAuth client (kdepim-runtime
    // googlesettings.cpp).
    static constexpr auto ClientId = "554041944266.apps.googleusercontent.com";
    static constexpr auto ClientSecret = "mdT1DjzohxN3npUUzkENT0gO";

    explicit GoogleLogins(AuthService &auth, QObject *parent = nullptr);
    ~GoogleLogins() override;

    // Qt thread, below.

    // Starts a login for the Google resource `instance`: libkgapi's AuthJob
    // opens Google's login page, which becomes an AuthRequest; `started`
    // gets its ID (or an error if the login couldn't start). A login
    // already running for the account is replaced. When the user is done,
    // the account is stored, the resource reloads it, and the request
    // finishes.
    using Started = std::function<void(grpc::Status, QString requestId)>;
    void startLogin(const Akonadi::AgentInstance &instance, const QString &loginHint, Started started);
    // Stops a login (account removed).
    void cancelLogin(const QString &accountId, const QString &message);
    bool isLoggingIn(const QString &accountId) const;

    // What a finished login does, without Google: stores the tokens the
    // way the resource does, subscribes it to `calendars` and `taskLists`
    // (Google IDs; the resource syncs only those) and makes it reload its
    // settings. Public for tests.
    void storeAccount(const Akonadi::AgentInstance &instance,
                      const QString &email,
                      const QString &accessToken,
                      const QString &refreshToken,
                      const QStringList &calendars,
                      const QStringList &taskLists,
                      std::function<void(grpc::Status)> done);

private:
    struct Login {
        Akonadi::AgentInstance instance;
        QPointer<KGAPI2::Job> job;
        int pageHandle = 0;
        QString requestId;
        // Until the page has opened.
        Started started;
        std::unique_ptr<QTimer> timeout;
    };

    void authFinished(const QString &accountId, KGAPI2::Job *job);
    // Lists the account's calendars and task lists, then storeAccount().
    void completeLogin(const QString &accountId, const KGAPI2::AccountPtr &account);
    // Ends the login: the request finishes with `message`.
    void endLogin(const QString &accountId, const grpc::Status &status, const QString &message = {});

    AuthService &m_auth;
    QHash<QString, std::shared_ptr<Login>> m_logins;
};

} // namespace e39pim

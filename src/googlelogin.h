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
    // KDE PIM's public installed-app ("desktop") Google OAuth client, copied
    // verbatim from kdepim-runtime's resources/google-groupware/googlesettings.cpp
    // (GoogleSettings::clientId() / GoogleSettings::clientSecret()).
    //
    // Why this is NOT a private secret and why it MUST match kdepim-runtime:
    // 1. Google OAuth 2.0 treats installed/desktop app client secrets as public
    //    identifiers, not confidential credentials (RFC 8252 / Google's own
    //    "OAuth 2.0 for Mobile & Desktop Apps" docs); KDE ships these exact
    //    strings in plaintext in public kdepim-runtime source releases.
    // 2. The bridge runs the interactive OAuth login (KGAPI2::AuthJob) because
    //    akonadi_google_resource has no headless D-Bus entry point to start one,
    //    then writes the resulting refresh token into QtKeychain where
    //    akonadi_google_resource reads it. Google binds every refresh token to
    //    the OAuth client_id that issued it, so akonadi_google_resource can ONLY
    //    refresh access tokens obtained with the exact same client ID/secret
    //    compiled into the resource binary.
    // 3. Automated secret scanners (including GitHub Secret Scanning) may flag
    //    ClientSecret below; it is KDE's public desktop client credential, not a
    //    personal key or user token.
    // 4. If you rebuild kdepim-runtime with your own Google Cloud OAuth client,
    //    override these at runtime with E39PIM_GOOGLE_CLIENT_ID and
    //    E39PIM_GOOGLE_CLIENT_SECRET.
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

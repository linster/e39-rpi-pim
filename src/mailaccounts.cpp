#include "mailaccounts.h"

#include "resources.h"
#include "secrets.h"

#include <KIMAP/LoginJob>
#include <KIMAP/Session>
#include <KSMTP/LoginJob>
#include <KSMTP/Session>

#include <KIdentityManagementCore/Identity>
#include <KIdentityManagementCore/IdentityManager>
#include <MailTransport/Transport>
#include <MailTransport/TransportManager>

#include <KConfig>
#include <KConfigGroup>

#include <Akonadi/ServerManager>

#include <QCoreApplication>
#include <QDBusConnection>
#include <QDBusInterface>
#include <QDBusMessage>
#include <QLoggingCategory>
#include <QPointer>
#include <QTimer>

#include <memory>

Q_LOGGING_CATEGORY(lcMailAccounts, "e39pim.mailaccounts")

namespace e39pim::mailaccounts {

namespace {

// Seconds; a slow server shouldn't hold the HMI's request forever.
constexpr int LoginTimeoutS = 20;

QString where(const v1::MailServer &server)
{
    return QStringLiteral("%1:%2").arg(QString::fromStdString(server.host())).arg(server.port());
}

grpc::Status unavailable(const v1::MailServer &server, const QString &why)
{
    return grpc::Status(grpc::StatusCode::UNAVAILABLE, QStringLiteral("Can't reach %1: %2").arg(where(server), why).toStdString());
}

grpc::Status refused(const v1::MailServer &server, const QString &why)
{
    return grpc::Status(grpc::StatusCode::UNAUTHENTICATED,
                        QStringLiteral("%1 refused the user name or password (%2)").arg(QString::fromStdString(server.host()), why).toStdString());
}

grpc::Status noPasswordLogin(const v1::MailServer &server, const QString &why)
{
    return grpc::Status(grpc::StatusCode::FAILED_PRECONDITION,
                        QStringLiteral("%1 doesn't take a password login: %2").arg(QString::fromStdString(server.host()), why).toStdString());
}

KIMAP::LoginJob::AuthenticationMode imapMode(AuthType auth)
{
    switch (auth) {
    case AuthType::Plain:
        return KIMAP::LoginJob::Plain;
    case AuthType::CramMd5:
        return KIMAP::LoginJob::CramMD5;
    case AuthType::Login:
        return KIMAP::LoginJob::Login;
    case AuthType::Clear:
    case AuthType::None:
        break;
    }
    return KIMAP::LoginJob::ClearText;
}

AuthType smtpAuthFrom(KSmtp::LoginJob::AuthMode mode, AuthType fallback)
{
    switch (mode) {
    case KSmtp::LoginJob::Plain:
        return AuthType::Plain;
    case KSmtp::LoginJob::Login:
        return AuthType::Login;
    case KSmtp::LoginJob::CramMD5:
        return AuthType::CramMd5;
    default:
        return fallback;
    }
}

void tryImap(const v1::MailServer &server, const QString &password, QList<AuthType> modes, std::function<void(grpc::Status, AuthType)> done)
{
    const AuthType mode = modes.takeFirst();
    auto *session = new KIMAP::Session(QString::fromStdString(server.host()), quint16(server.port()), QCoreApplication::instance());
    session->setTimeout(LoginTimeoutS);
    auto *job = new KIMAP::LoginJob(session);
    job->setUserName(QString::fromStdString(server.username()));
    job->setPassword(password);
    job->setAuthenticationMode(imapMode(mode));
    switch (server.security()) {
    case v1::MAIL_SECURITY_STARTTLS:
        job->setEncryptionMode(KIMAP::LoginJob::STARTTLS);
        break;
    case v1::MAIL_SECURITY_NONE:
        job->setEncryptionMode(KIMAP::LoginJob::Unencrypted);
        break;
    default:
        job->setEncryptionMode(KIMAP::LoginJob::SSLorTLS);
        break;
    }
    QObject::connect(job, &KJob::result, session, [job, session, server, password, modes, mode, done = std::move(done)] {
        const QString why = job->errorString();
        session->close();
        session->deleteLater();
        if (!job->error()) {
            done(grpc::Status::OK, mode);
            return;
        }
        qCInfo(lcMailAccounts) << "IMAP login at" << where(server) << "failed:" << why;
        // The server's answer first: a reply like "NO Account disabled" is a
        // refused login, not an unsupported auth method (KIMAP reports
        // unsupported/disabled mechanisms locally without "server replied").
        const bool serverSaidNo = why.contains(QLatin1StringView("server replied"));
        const bool loginDisabledReply = serverSaidNo && why.contains(QLatin1StringView("LOGINDISABLED"), Qt::CaseInsensitive);
        const bool localUnsupported = !serverSaidNo
            && (why.contains(QLatin1StringView("not supported")) || why.contains(QLatin1StringView("disabled"))
                || why.contains(QLatin1StringView("SASL")));
        if (localUnsupported || loginDisabledReply) {
            if (modes.isEmpty()) {
                done(noPasswordLogin(server, why), mode);
            } else {
                tryImap(server, password, modes, done);
            }
        } else if (serverSaidNo) {
            done(refused(server, why), mode);
        } else if (job->error() == KIMAP::LoginJob::ERR_COULD_NOT_CONNECT || why.contains(QLatin1StringView("SSL"))
                   || why.contains(QLatin1StringView("TLS"))) {
            done(unavailable(server, why), mode);
        } else {
            done(refused(server, why), mode);
        }
    });
    job->start();
}

} // namespace

void checkImapLogin(const v1::MailServer &server, const QString &password, std::function<void(grpc::Status, AuthType)> done)
{
    // KIMAP doesn't fall back by itself: PLAIN, AUTH=LOGIN, then the LOGIN command.
    QList<AuthType> modes = server.auth() == v1::MAIL_AUTH_METHOD_PASSWORD_ENCRYPTED
        ? QList<AuthType>{AuthType::CramMd5}
        : QList<AuthType>{AuthType::Plain, AuthType::Login, AuthType::Clear};
    tryImap(server, password, modes, std::move(done));
}

void checkSmtpLogin(const v1::MailServer &server, const QString &password, std::function<void(grpc::Status, AuthType)> done)
{
    auto *session = new KSmtp::Session(QString::fromStdString(server.host()), quint16(server.port()), QCoreApplication::instance());
    switch (server.security()) {
    case v1::MAIL_SECURITY_STARTTLS:
        session->setEncryptionMode(KSmtp::Session::STARTTLS);
        break;
    case v1::MAIL_SECURITY_NONE:
        session->setEncryptionMode(KSmtp::Session::Unencrypted);
        break;
    default:
        session->setEncryptionMode(KSmtp::Session::TLS);
        break;
    }
    const AuthType preferred = server.auth() == v1::MAIL_AUTH_METHOD_PASSWORD_ENCRYPTED ? AuthType::CramMd5 : AuthType::Plain;

    struct State {
        bool loggingIn = false;
        bool finished = false;
        QString connectionError;
    };
    auto state = std::make_shared<State>();
    auto finish = [state, session, done = std::move(done)](grpc::Status status, AuthType auth) {
        if (state->finished) {
            return;
        }
        state->finished = true;
        QPointer<KSmtp::Session> guard(session);
        // Not from inside the session's own signal.
        QTimer::singleShot(0, session, [guard] {
            if (guard) {
                guard->quit();
                guard->deleteLater();
            }
        });
        done(status, auth);
    };
    auto *timeout = new QTimer(session);
    timeout->setSingleShot(true);
    QObject::connect(timeout, &QTimer::timeout, session, [finish, server] {
        finish(unavailable(server, QStringLiteral("no answer")), AuthType::None);
    });
    timeout->start(LoginTimeoutS * 1000);

    QObject::connect(session, &KSmtp::Session::connectionError, session, [state](const QString &error) {
        state->connectionError = error;
    });
    QObject::connect(session, &KSmtp::Session::stateChanged, session, [session, state, server, password, preferred, finish](KSmtp::Session::State s) {
        qCDebug(lcMailAccounts) << "SMTP session" << where(server) << "state" << s << session->availableAuthModes();
        if (s == KSmtp::Session::NotAuthenticated && !state->loggingIn) {
            state->loggingIn = true;
            if (session->availableAuthModes().isEmpty()) {
                // Sends without a login (local relays).
                finish(grpc::Status::OK, AuthType::None);
                return;
            }
            auto *job = new KSmtp::LoginJob(session);
            job->setUserName(QString::fromStdString(server.username()));
            job->setPassword(password);
            job->setPreferedAuthMode(preferred == AuthType::CramMd5 ? KSmtp::LoginJob::CramMD5 : KSmtp::LoginJob::Plain);
            QObject::connect(job, &KJob::result, session, [job, server, preferred, finish] {
                if (!job->error()) {
                    finish(grpc::Status::OK, smtpAuthFrom(job->usedAuthMode(), preferred));
                    return;
                }
                const QString why = job->errorString();
                qCInfo(lcMailAccounts) << "SMTP login at" << where(server) << "failed:" << why;
                if (why.contains(QLatin1StringView("no matching authentication method")) || why.contains(QLatin1StringView("SASL"))) {
                    finish(noPasswordLogin(server, why), preferred);
                } else if (why.contains(QLatin1StringView("Connection to server lost"))) {
                    finish(unavailable(server, why), preferred);
                } else {
                    finish(refused(server, why), preferred);
                }
            });
            job->start();
        } else if (s == KSmtp::Session::Disconnected && !state->loggingIn) {
            finish(unavailable(server, state->connectionError.isEmpty() ? QStringLiteral("connection failed") : state->connectionError), AuthType::None);
        }
    });
    qCDebug(lcMailAccounts) << "SMTP session" << where(server) << "opening";
    session->open();
}

QVariantMap imapSettings(const v1::MailServer &server, AuthType auth, int checkMinutes, uint identity)
{
    QString safety = QStringLiteral("SSL");
    if (server.security() == v1::MAIL_SECURITY_STARTTLS) {
        safety = QStringLiteral("STARTTLS");
    } else if (server.security() == v1::MAIL_SECURITY_NONE) {
        safety = QStringLiteral("NONE");
    }
    return {
        {QStringLiteral("ImapServer"), QString::fromStdString(server.host())},
        {QStringLiteral("ImapPort"), server.port()},
        {QStringLiteral("UserName"), QString::fromStdString(server.username())},
        {QStringLiteral("Safety"), safety},
        {QStringLiteral("Authentication"), int(auth)},
        // All folders, not just the server's subscribed ones.
        {QStringLiteral("SubscriptionEnabled"), false},
        {QStringLiteral("IntervalCheckEnabled"), true},
        {QStringLiteral("IntervalCheckTime"), checkMinutes},
        // Headers are kept; bodies are downloaded when a message is
        // opened, not all of them (the SD card).
        {QStringLiteral("DisconnectedModeEnabled"), false},
        {QStringLiteral("UseDefaultIdentity"), false},
        {QStringLiteral("AccountIdentity"), int(identity)},
    };
}

grpc::Status handOverImapPassword(const Akonadi::AgentInstance &instance, const QString &password)
{
    const QString service = Akonadi::ServerManager::agentServiceName(Akonadi::ServerManager::Resource, instance.identifier());
    QDBusInterface iface(service, QStringLiteral("/Settings"), QStringLiteral("org.kde.Akonadi.Imap.Wallet"), QDBusConnection::sessionBus());
    const QDBusMessage reply = iface.call(QStringLiteral("setPassword"), password);
    if (reply.type() == QDBusMessage::ErrorMessage) {
        return grpc::Status(grpc::StatusCode::INTERNAL,
                            QStringLiteral("%1.setPassword: %2").arg(instance.identifier(), reply.errorMessage()).toStdString());
    }
    // Reconnect with it. A first attempt may have gone out without it: the
    // resource then took itself offline (login failed), and stays so until
    // set online again.
    Akonadi::AgentInstance resource(instance);
    resource.reconfigure();
    resource.setIsOnline(true);
    return grpc::Status::OK;
}

void createTransportAndIdentity(const QString &email,
                                const QString &senderName,
                                const QString &accountName,
                                const v1::MailServer &smtp,
                                AuthType smtpAuth,
                                const QString &password,
                                std::function<void(grpc::Status, Parts)> done)
{
    auto *transports = MailTransport::TransportManager::self();
    auto *transport = transports->createTransport();
    QString name = accountName + QStringLiteral(" (SMTP)");
    for (int i = 2; transports->transportByName(name, false); ++i) {
        name = QStringLiteral("%1 (SMTP %2)").arg(accountName).arg(i);
    }
    transport->setName(name);
    transport->setIdentifier(QStringLiteral("SMTP"));
    transport->setHost(QString::fromStdString(smtp.host()));
    transport->setPort(smtp.port());
    switch (smtp.security()) {
    case v1::MAIL_SECURITY_STARTTLS:
        transport->setEncryption(MailTransport::Transport::EnumEncryption::TLS);
        break;
    case v1::MAIL_SECURITY_NONE:
        transport->setEncryption(MailTransport::Transport::EnumEncryption::None);
        break;
    default:
        transport->setEncryption(MailTransport::Transport::EnumEncryption::SSL);
        break;
    }
    const bool login = smtpAuth != AuthType::None;
    transport->setRequiresAuthentication(login);
    if (login) {
        transport->setUserName(QString::fromStdString(smtp.username()));
        transport->setAuthenticationType(int(smtpAuth));
        // The password goes into the keychain below (Transport would write
        // it too, but without telling whether that worked).
        transport->setStorePassword(true);
    }
    transports->addTransport(transport);
    transport->save();
    const int transportId = transport->id();

    auto *identities = KIdentityManagementCore::IdentityManager::self();
    const bool defaultUnusable = identities->defaultIdentity().primaryEmailAddress().isEmpty();
    auto &identity = identities->newFromScratch(identities->makeUnique(email));
    identity.setFullName(senderName);
    identity.setPrimaryEmailAddress(email);
    identity.setTransport(QString::number(transportId));
    const uint uoid = identity.uoid();
    identities->commit();
    if (defaultUnusable) {
        // The placeholder identity (no address) can't send: this one sends
        // mail that isn't from an account.
        identities->setAsDefault(uoid);
        identities->commit();
    }
    qCInfo(lcMailAccounts) << "Created SMTP server" << transportId << name << "and identity" << uoid << email;

    const Parts parts{transportId, uoid};
    if (!login) {
        done(grpc::Status::OK, parts);
        return;
    }
    secrets::writeText(TransportSecretService, QString::number(transportId), password, [parts, done = std::move(done)](grpc::Status status) {
        if (!status.ok()) {
            removeIdentityAndTransport(parts.identity);
        }
        done(status, parts);
    });
}

void removeIdentityAndTransport(uint uoid)
{
    auto *identities = KIdentityManagementCore::IdentityManager::self();
    const auto &identity = identities->identityForUoid(uoid);
    if (identity.isNull()) {
        return;
    }
    bool ok = false;
    const int transportId = identity.transport().toInt(&ok);
    const QString name = identity.identityName();
    if (ok && MailTransport::TransportManager::self()->transportById(transportId, false)) {
        // Also deletes its password.
        MailTransport::TransportManager::self()->removeTransport(transportId);
    }
    identities->removeIdentityForced(name);
    identities->commit();
    qCInfo(lcMailAccounts) << "Removed identity" << uoid << name << "and SMTP server" << transportId;
}

std::optional<uint> resourceIdentity(const QString &resourceId)
{
    // kcfg group "cache".
    const QString file = resourceConfigFile(resourceId);
    if (file.isEmpty()) {
        return std::nullopt;
    }
    const KConfig config(file, KConfig::SimpleConfig);
    const KConfigGroup group = config.group(QStringLiteral("cache"));
    if (group.readEntry("UseDefaultIdentity", true) || !group.hasKey("AccountIdentity")) {
        return std::nullopt;
    }
    return group.readEntry("AccountIdentity", 0u);
}

std::pair<QString, QString> identityAddress(uint uoid)
{
    const auto &identity = KIdentityManagementCore::IdentityManager::self()->identityForUoid(uoid);
    if (identity.isNull()) {
        return {};
    }
    return {identity.primaryEmailAddress(), identity.fullName()};
}

} // namespace e39pim::mailaccounts

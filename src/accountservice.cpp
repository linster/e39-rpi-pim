#include "accountservice.h"

#include "akonadiutil.h"
#include "mailaccounts.h"
#include "resources.h"
#include "secrets.h"

#include <Akonadi/AgentManager>
#include <Akonadi/AgentType>
#include <Akonadi/ServerManager>
#include <Akonadi/SpecialMailCollections>

#include <KConfig>
#include <KConfigGroup>

#include <QSettings>
#include <QStandardPaths>

#include <QLoggingCategory>
#include <QNetworkReply>
#include <QUrl>

#include <algorithm>
#include <memory>

Q_LOGGING_CATEGORY(lcAccounts, "e39pim.accounts")

namespace e39pim {

namespace {

// Changes come in bursts (a sync reports progress often).
constexpr int CoalesceMs = 250;
constexpr int DefaultRefreshMinutes = 5;
constexpr int LoginCheckTimeoutMs = 20000;
// Removing an instance is announced by Akonadi a little later.
constexpr int RemoveTimeoutMs = 10000;

// What the Google resource says before it has read its account (it then
// says something else).
const QString GoogleFetchingPassword = QStringLiteral("Fetching password…");

v1::AccountType typeOf(const QString &agentType)
{
    if (agentType == QLatin1StringView(AccountService::DavAgentType)) {
        return v1::ACCOUNT_TYPE_CALDAV;
    }
    if (agentType == QLatin1StringView(GoogleLogins::AgentType)) {
        return v1::ACCOUNT_TYPE_GOOGLE;
    }
    if (agentType == QLatin1StringView("akonadi_ical_resource")) {
        return v1::ACCOUNT_TYPE_ICAL_FILE;
    }
    if (agentType == QLatin1StringView(mailaccounts::ImapAgentType)) {
        return v1::ACCOUNT_TYPE_IMAP;
    }
    return v1::ACCOUNT_TYPE_OTHER;
}

// The local mail folders (outbox, default sent folder): a maildir resource
// Akonadi creates for sending. Not an account to show or remove.
QString localFoldersResource()
{
    auto *special = Akonadi::SpecialMailCollections::self();
    if (special->hasDefaultCollection(Akonadi::SpecialMailCollections::Outbox)) {
        return special->defaultCollection(Akonadi::SpecialMailCollections::Outbox).resource();
    }
    // Not looked up in this process yet: where Akonadi keeps it.
    const QString dir = QStandardPaths::writableLocation(QStandardPaths::GenericConfigLocation);
    for (const QString &name : {Akonadi::ServerManager::addNamespace(QStringLiteral("specialmailcollections")) + QStringLiteral("rc"),
                                QStringLiteral("specialmailcollectionsrc")}) {
        const QString id = QSettings(dir + u'/' + name, QSettings::IniFormat).value(QStringLiteral("SpecialCollections/DefaultResourceId")).toString();
        if (!id.isEmpty()) {
            return id;
        }
    }
    return {};
}

// Resources are accounts; other agents (the migration agent), virtual
// resources (search) and the local mail folders aren't.
bool isAccount(const Akonadi::AgentInstance &instance)
{
    const QStringList capabilities = instance.type().capabilities();
    return capabilities.contains(QLatin1StringView("Resource")) && !capabilities.contains(QLatin1StringView("Virtual"))
        && instance.identifier() != localFoldersResource();
}

bool isGoogle(const Akonadi::AgentInstance &instance)
{
    return instance.type().identifier() == QLatin1StringView(GoogleLogins::AgentType);
}

// kdepim-runtime resources/dav/resource/settings.cpp: "<user>|<protocol>|<url>".
const QString CalDavProtocol = QStringLiteral("CalDav");
const QString CardDavProtocol = QStringLiteral("CardDav");

QString protocolOf(const QString &remoteUrl)
{
    return remoteUrl.section(u'|', 1, 1);
}

// A DAV resource's URLs, from its settings file (kcfg group "General").
QStringList davRemoteUrls(const QString &resourceId)
{
    const QString file = resourceConfigFile(resourceId);
    if (file.isEmpty()) {
        return {};
    }
    return KConfig(file, KConfig::SimpleConfig).group(QStringLiteral("General")).readEntry("remoteUrls", QStringList());
}

// The same URLs with (or without) a CardDAV entry for each CalDAV one.
QStringList withContacts(const QStringList &urls, bool contacts)
{
    QStringList out;
    for (const QString &url : urls) {
        if (protocolOf(url) != CardDavProtocol) {
            out << url;
        }
    }
    if (contacts) {
        for (const QString &url : urls) {
            if (protocolOf(url) == CalDavProtocol) {
                QString card = url;
                card.replace(u'|' + CalDavProtocol + u'|', u'|' + CardDavProtocol + u'|');
                if (!out.contains(card)) {
                    out << card;
                }
            }
        }
    }
    return out;
}

bool sameOrigin(const QUrl &a, const QUrl &b)
{
    auto effectivePort = [](const QUrl &u) {
        return u.port(u.scheme().compare(QLatin1StringView("https"), Qt::CaseInsensitive) == 0 ? 443 : 80);
    };
    return a.scheme().compare(b.scheme(), Qt::CaseInsensitive) == 0
        && a.host().compare(b.host(), Qt::CaseInsensitive) == 0
        && effectivePort(a) == effectivePort(b);
}

QString googleAccountEmail(const Akonadi::AgentInstance &instance)
{
    if (const QString file = resourceConfigFile(instance.identifier()); !file.isEmpty()) {
        const QString email = KConfig(file, KConfig::SimpleConfig).group(QStringLiteral("General")).readEntry("Account", QString());
        if (!email.isEmpty()) {
            return email;
        }
    }
    return resourceSetting(instance, QStringLiteral("account")).toString();
}

} // namespace

AccountService::AccountService(GoogleLogins &googleLogins, bool readOnly, QObject *parent)
    : QObject(parent)
    , m_googleLogins(googleLogins)
    , m_readOnly(readOnly)
    , m_network(new QNetworkAccessManager(this))
    , m_mailDiscovery(new MailDiscovery(this))
{
    m_network->setTransferTimeout(LoginCheckTimeoutMs);
    m_coalesce.setSingleShot(true);
    m_coalesce.setInterval(CoalesceMs);
    connect(&m_coalesce, &QTimer::timeout, this, &AccountService::broadcast);

    auto *manager = Akonadi::AgentManager::self();
    connect(manager, &Akonadi::AgentManager::instanceStatusChanged, this, [this](const Akonadi::AgentInstance &instance) {
        const QString id = instance.identifier();
        const auto previous = m_lastStatus.value(id, Akonadi::AgentInstance::Idle);
        const auto status = instance.status();
        if (status == Akonadi::AgentInstance::Running && previous != Akonadi::AgentInstance::Running) {
            m_erroredThisRun.remove(id);
        } else if (status == Akonadi::AgentInstance::Idle && previous == Akonadi::AgentInstance::Running && !m_erroredThisRun.contains(id)) {
            m_lastErrors.remove(id);
        }
        m_lastStatus.insert(id, status);
        queueBroadcast();
    });
    for (auto signal : {&Akonadi::AgentManager::instanceAdded,
                        &Akonadi::AgentManager::instanceProgressChanged,
                        &Akonadi::AgentManager::instanceNameChanged}) {
        connect(manager, signal, this, &AccountService::queueBroadcast);
    }
    connect(manager, &Akonadi::AgentManager::instanceOnline, this, &AccountService::queueBroadcast);
    connect(manager, &Akonadi::AgentManager::instanceRemoved, this, [this](const Akonadi::AgentInstance &instance) {
        m_lastErrors.remove(instance.identifier());
        m_lastStatus.remove(instance.identifier());
        m_erroredThisRun.remove(instance.identifier());
        queueBroadcast();
    });
    connect(manager, &Akonadi::AgentManager::instanceError, this, [this](const Akonadi::AgentInstance &instance, const QString &message) {
        qCInfo(lcAccounts) << instance.identifier() << "error:" << message;
        m_lastErrors.insert(instance.identifier(), message);
        m_erroredThisRun.insert(instance.identifier());
        queueBroadcast();
    });
    connect(Akonadi::ServerManager::self(), &Akonadi::ServerManager::stateChanged, this, &AccountService::queueBroadcast);
}

v1::Account AccountService::toProto(const Akonadi::AgentInstance &instance) const
{
    v1::Account account;
    const QString id = instance.identifier();
    account.set_id(id.toStdString());
    account.set_type_name(instance.type().identifier().toStdString());
    account.set_type(typeOf(instance.type().identifier()));
    account.set_name(instance.name().toStdString());
    account.set_online(instance.isOnline());

    QString message = instance.statusMessage();
    switch (instance.status()) {
    case Akonadi::AgentInstance::Idle:
        account.set_state(v1::ACCOUNT_STATE_IDLE);
        break;
    case Akonadi::AgentInstance::Running:
        account.set_state(v1::ACCOUNT_STATE_SYNCING);
        account.set_progress_percent(std::clamp(instance.progress(), 0, 100));
        break;
    case Akonadi::AgentInstance::Broken:
        account.set_state(v1::ACCOUNT_STATE_BROKEN);
        if (message.isEmpty()) {
            message = m_lastErrors.value(id);
        }
        break;
    case Akonadi::AgentInstance::NotConfigured:
        account.set_state(v1::ACCOUNT_STATE_NOT_CONFIGURED);
        break;
    }
    // Offline wins: the status of an offline resource is what it last did.
    if (!instance.isOnline()) {
        account.set_state(v1::ACCOUNT_STATE_OFFLINE);
        account.set_progress_percent(0);
    }
    account.set_status_message(message.toStdString());
    account.set_last_error(m_lastErrors.value(id).toStdString());

    if (account.type() == v1::ACCOUNT_TYPE_CALDAV) {
        const auto urls = davRemoteUrls(id);
        account.set_contacts_enabled(std::any_of(urls.cbegin(), urls.cend(), [](const QString &url) {
            return protocolOf(url) == CardDavProtocol;
        }));
    } else if (account.type() == v1::ACCOUNT_TYPE_GOOGLE) {
        account.set_contacts_enabled(true);
    }

    if (account.type() == v1::ACCOUNT_TYPE_IMAP) {
        if (const auto identity = mailaccounts::resourceIdentity(id)) {
            const auto [email, name] = mailaccounts::identityAddress(*identity);
            account.set_email_address(email.toStdString());
            account.set_sender_name(name.toStdString());
        }
    }

    // The Google resource reports a missing, unreadable or logged-out
    // account as Broken (or NotConfigured), never other failures
    // (kdepim-runtime googleresource.cpp).
    if (isGoogle(instance)) {
        const auto status = instance.status();
        account.set_needs_login(status == Akonadi::AgentInstance::Broken
                                || (status == Akonadi::AgentInstance::NotConfigured && instance.statusMessage() != GoogleFetchingPassword));
    }
    return account;
}

v1::ListAccountsResponse AccountService::currentAccounts() const
{
    v1::ListAccountsResponse response;
    if (!Akonadi::ServerManager::isRunning()) {
        return response;
    }
    auto instances = Akonadi::AgentManager::self()->instances();
    instances.removeIf([](const Akonadi::AgentInstance &instance) {
        return !isAccount(instance);
    });
    std::sort(instances.begin(), instances.end(), [](const Akonadi::AgentInstance &a, const Akonadi::AgentInstance &b) {
        const int byName = QString::localeAwareCompare(a.name(), b.name());
        return byName != 0 ? byName < 0 : a.identifier() < b.identifier();
    });
    for (const auto &instance : std::as_const(instances)) {
        *response.add_accounts() = toProto(instance);
    }
    return response;
}

grpc::Status AccountService::findAccount(const std::string &id, Akonadi::AgentInstance *instance) const
{
    if (auto status = akonadiAvailable(); !status.ok()) {
        return status;
    }
    *instance = Akonadi::AgentManager::self()->instance(QString::fromStdString(id));
    if (!instance->isValid() || !isAccount(*instance)) {
        return notFound(QStringLiteral("No account %1").arg(QString::fromStdString(id)));
    }
    return grpc::Status::OK;
}

void AccountService::queueBroadcast()
{
    if (!m_watchers.empty() && !m_coalesce.isActive()) {
        m_coalesce.start();
    }
}

void AccountService::broadcast()
{
    const auto accounts = currentAccounts();
    for (auto *watcher : m_watchers) {
        watcher->send(accounts);
    }
}

grpc::ServerUnaryReactor *AccountService::ListAccounts(grpc::CallbackServerContext *context,
                                                       const v1::ListAccountsRequest * /*request*/,
                                                       v1::ListAccountsResponse *response)
{
    return onQt(context, [this, response](UnaryCall call) {
        if (auto status = akonadiAvailable(); !status.ok()) {
            call.finish(status);
            return;
        }
        whenAgentManagerReady([this, response, call](grpc::Status status) {
            if (status.ok()) {
                *response = currentAccounts();
            }
            call.finish(status);
        });
    });
}

grpc::ServerWriteReactor<v1::ListAccountsResponse> *AccountService::WatchAccounts(grpc::CallbackServerContext * /*context*/,
                                                                                  const v1::WatchAccountsRequest * /*request*/)
{
    using Writer = StreamWriter<v1::ListAccountsResponse>;
    return startStream<v1::ListAccountsResponse>(Writer::Mode::Coalesce, [this](Writer *writer) {
        m_watchers.insert(writer);
        writer->onClosed([this, writer] {
            m_watchers.erase(writer);
        });
        writer->send(currentAccounts());
        // Right after Akonadi started the list may be incomplete; the
        // instances then arrive as instanceAdded, which broadcasts.
    });
}

grpc::ServerUnaryReactor *AccountService::AddCalDavAccount(grpc::CallbackServerContext *context,
                                                           const v1::AddCalDavAccountRequest *request,
                                                           v1::Account *response)
{
    return onQt(context, [this, request, response](UnaryCall call) {
        if (m_readOnly) {
            call.finish(readOnlyStatus());
            return;
        }
        addCalDavAccount(request, response, call);
    });
}

void AccountService::addCalDavAccount(const v1::AddCalDavAccountRequest *request, v1::Account *response, UnaryCall call)
{
    if (auto status = akonadiAvailable(); !status.ok()) {
        call.finish(status);
        return;
    }
    const QUrl url(QString::fromStdString(request->url()).trimmed(), QUrl::StrictMode);
    if (!url.isValid() || (url.scheme() != QLatin1StringView("https") && url.scheme() != QLatin1StringView("http")) || url.host().isEmpty()) {
        call.finish(invalidArgument(QStringLiteral("Not an http(s) URL: %1").arg(QString::fromStdString(request->url()))));
        return;
    }
    const QString username = QString::fromStdString(request->username()).trimmed();
    if (username.isEmpty()) {
        call.finish(invalidArgument(QStringLiteral("A user name is needed")));
        return;
    }
    const QString password = QString::fromStdString(request->password());
    if (password.isEmpty()) {
        call.finish(invalidArgument(QStringLiteral("A password is needed")));
        return;
    }
    if (request->refresh_interval_minutes() < 0) {
        call.finish(invalidArgument(QStringLiteral("The refresh interval can't be negative")));
        return;
    }
    QString name = QString::fromStdString(request->name()).trimmed();
    if (name.isEmpty()) {
        name = url.host();
    }
    const int refresh = request->refresh_interval_minutes() > 0 ? request->refresh_interval_minutes() : DefaultRefreshMinutes;

    // kdepim-runtime resources/dav/resource/settings.cpp: URLs are
    // "<user>|<protocol>|<url>", user "$default$" = defaultUsername (and
    // the password stored under "<resource id>,$default$"). settingsVersion
    // 3 is the current format; a lower one would make the resource
    // "upgrade" the URLs (and set defaultUsername to "$default$").
    const QVariantMap settings = {
        {QStringLiteral("RemoteUrls"), withContacts({QStringLiteral("$default$|CalDav|") + url.toString()}, request->contacts())},
        {QStringLiteral("DefaultUsername"), username},
        {QStringLiteral("RefreshInterval"), refresh},
        {QStringLiteral("DisplayName"), name},
        {QStringLiteral("SettingsVersion"), 3},
    };
    const bool contacts = request->contacts();
    checkCalDavLogin(url, username, password, [this, url, username, password, name, settings, response, call, contacts](grpc::Status status) {
        if (!status.ok()) {
            call.finish(status);
            return;
        }
        // The password first: the resource reads it when it reloads the
        // settings.
        auto storePassword = [password](const Akonadi::AgentInstance &instance, std::function<void(grpc::Status)> done) {
            secrets::writeText(secrets::DavService, secrets::davPasswordKey(instance.identifier()), password, std::move(done));
        };
        auto cleanupPassword = [](const QString &resourceId) {
            secrets::remove(secrets::DavService, secrets::davPasswordKey(resourceId));
        };
        createResource(
            QLatin1StringView(DavAgentType),
            name,
            settings,
            [this, response, call, url, username, name, contacts](grpc::Status status, Akonadi::AgentInstance instance) {
                if (status.ok()) {
                    qCInfo(lcAccounts) << "Added CalDAV account" << instance.identifier() << "for" << username << "at" << url.host();
                    instance.synchronize();
                    *response = newAccount(instance, name);
                    response->set_state(v1::ACCOUNT_STATE_SYNCING);
                    response->set_contacts_enabled(contacts);
                }
                call.finish(status);
            },
            storePassword,
            cleanupPassword);
    });
}

void AccountService::checkCalDavLogin(const QUrl &url, const QString &username, const QString &password, std::function<void(grpc::Status)> done)
{
    QNetworkRequest request(url);
    request.setRawHeader("Depth", "0");
    request.setRawHeader("Authorization", "Basic " + (username + u':' + password).toUtf8().toBase64());
    request.setHeader(QNetworkRequest::ContentTypeHeader, QStringLiteral("application/xml; charset=utf-8"));
    // Follow only same-origin redirects so Basic credentials are never
    // forwarded to a different host, port or downgraded scheme.
    request.setAttribute(QNetworkRequest::RedirectPolicyAttribute, QNetworkRequest::UserVerifiedRedirectPolicy);
    QNetworkReply *reply = m_network->sendCustomRequest(
        request,
        "PROPFIND",
        QByteArrayLiteral(R"(<?xml version="1.0" encoding="utf-8"?><propfind xmlns="DAV:"><prop><current-user-principal/></prop></propfind>)"));
    auto blockedTarget = std::make_shared<QUrl>();
    connect(reply, &QNetworkReply::redirected, this, [reply, url, blockedTarget](const QUrl &target) {
        if (sameOrigin(url, target)) {
            Q_EMIT reply->redirectAllowed();
            return;
        }
        qCWarning(lcAccounts) << "Refusing to forward CalDAV login check from" << url.host() << "to" << target.host();
        *blockedTarget = target;
        reply->abort();
    });
    connect(reply, &QNetworkReply::finished, this, [reply, url, blockedTarget, done = std::move(done)] {
        reply->deleteLater();
        if (blockedTarget->isValid()) {
            done(grpc::Status(grpc::StatusCode::UNAVAILABLE,
                              QStringLiteral("%1 redirected to %2; use that URL directly").arg(url.host(), blockedTarget->toString()).toStdString()));
            return;
        }
        const int code = reply->attribute(QNetworkRequest::HttpStatusCodeAttribute).toInt();
        if (code == 401 || code == 403) {
            done(grpc::Status(grpc::StatusCode::UNAUTHENTICATED, QStringLiteral("%1 refused the user name or password").arg(url.host()).toStdString()));
        } else if (code == 0) {
            done(grpc::Status(grpc::StatusCode::UNAVAILABLE, QStringLiteral("Can't reach %1: %2").arg(url.host(), reply->errorString()).toStdString()));
        } else {
            // Anything else (a 404 for a URL to discover from, ...) is for
            // the resource to sort out.
            done(grpc::Status::OK);
        }
    });
}

grpc::ServerUnaryReactor *AccountService::DiscoverMailSettings(grpc::CallbackServerContext *context,
                                                               const v1::DiscoverMailSettingsRequest *request,
                                                               v1::DiscoverMailSettingsResponse *response)
{
    return onQt(context, [this, request, response](UnaryCall call) {
        m_mailDiscovery->discover(QString::fromStdString(request->email()), [response, call](grpc::Status status, const v1::DiscoverMailSettingsResponse &found) {
            if (status.ok()) {
                *response = found;
            }
            call.finish(status);
        });
    });
}

grpc::ServerUnaryReactor *AccountService::AddMailAccount(grpc::CallbackServerContext *context,
                                                         const v1::AddMailAccountRequest *request,
                                                         v1::Account *response)
{
    return onQt(context, [this, request, response](UnaryCall call) {
        if (m_readOnly) {
            call.finish(readOnlyStatus());
            return;
        }
        addMailAccount(request, response, call);
    });
}

void AccountService::addMailAccount(const v1::AddMailAccountRequest *request, v1::Account *response, UnaryCall call)
{
    if (auto status = akonadiAvailable(); !status.ok()) {
        call.finish(status);
        return;
    }
    const QString email = QString::fromStdString(request->email()).trimmed();
    if (maildiscovery::domainOf(email).isEmpty()) {
        call.finish(invalidArgument(QStringLiteral("Not an e-mail address: %1").arg(email)));
        return;
    }
    if (request->password().empty()) {
        call.finish(invalidArgument(QStringLiteral("A password is needed")));
        return;
    }
    if (request->check_interval_minutes() < 0) {
        call.finish(invalidArgument(QStringLiteral("The check interval can't be negative")));
        return;
    }
    if (request->has_settings()) {
        for (const auto *server : {&request->settings().imap(), &request->settings().smtp()}) {
            if (server->host().empty() || server->port() <= 0 || server->port() > 65535) {
                call.finish(invalidArgument(QStringLiteral("A server needs a host and a port")));
                return;
            }
        }
        createMailAccount(request, request->settings(), response, call);
        return;
    }
    m_mailDiscovery->discover(email, [this, request, response, call](grpc::Status status, const v1::DiscoverMailSettingsResponse &found) {
        if (!status.ok()) {
            call.finish(status);
            return;
        }
        createMailAccount(request, found.settings(), response, call);
    });
}

void AccountService::createMailAccount(const v1::AddMailAccountRequest *request, v1::MailSettings settings, v1::Account *response, UnaryCall call)
{
    const QString email = QString::fromStdString(request->email()).trimmed();
    const QString password = QString::fromStdString(request->password());
    // Servers said to want OAuth2: a password is tried anyway (providers
    // that list only OAuth2 may take app passwords, e.g. Fastmail); if it's
    // refused, that's FAILED_PRECONDITION (browser login not supported).
    bool oauthOnly = false;
    for (auto *server : {settings.mutable_imap(), settings.mutable_smtp()}) {
        if (server->username().empty()) {
            server->set_username(email.toStdString());
        }
        if (server->security() == v1::MAIL_SECURITY_UNSPECIFIED) {
            server->set_security(v1::MAIL_SECURITY_TLS);
        }
        if (server->auth() == v1::MAIL_AUTH_METHOD_OAUTH2) {
            oauthOnly = true;
            server->set_auth(v1::MAIL_AUTH_METHOD_PASSWORD);
        }
    }
    auto loginRefused = [oauthOnly](grpc::Status status) {
        if (oauthOnly && status.error_code() == grpc::StatusCode::UNAUTHENTICATED) {
            return grpc::Status(grpc::StatusCode::FAILED_PRECONDITION,
                                status.error_message()
                                    + "; the server wants a browser login, which mail accounts don't support yet (an app password may work)");
        }
        return status;
    };
    QString name = QString::fromStdString(request->name()).trimmed();
    if (name.isEmpty()) {
        name = email;
    }
    const QString senderName = QString::fromStdString(request->sender_name()).trimmed();
    const int checkMinutes = request->check_interval_minutes() > 0 ? request->check_interval_minutes() : DefaultRefreshMinutes;

    mailaccounts::checkImapLogin(settings.imap(), password, [=, this](grpc::Status status, mailaccounts::AuthType imapAuth) {
        if (!status.ok()) {
            call.finish(loginRefused(status));
            return;
        }
        mailaccounts::checkSmtpLogin(settings.smtp(), password, [=, this](grpc::Status status, mailaccounts::AuthType smtpAuth) {
            if (!status.ok()) {
                call.finish(loginRefused(status));
                return;
            }
            mailaccounts::createTransportAndIdentity(email, senderName, name, settings.smtp(), smtpAuth, password, [=, this](grpc::Status status, mailaccounts::Parts parts) {
                if (!status.ok()) {
                    call.finish(status);
                    return;
                }
                // The password first: the resource reads it when it
                // reloads the settings.
                auto storePassword = [password](const Akonadi::AgentInstance &instance, std::function<void(grpc::Status)> done) {
                    secrets::writeText(mailaccounts::ImapSecretService, instance.identifier(), password, std::move(done));
                };
                auto cleanupPassword = [](const QString &resourceId) {
                    secrets::remove(mailaccounts::ImapSecretService, resourceId);
                };
                createResource(
                    QLatin1StringView(mailaccounts::ImapAgentType),
                    name,
                    mailaccounts::imapSettings(settings.imap(), imapAuth, checkMinutes, parts.identity),
                    [=, this](grpc::Status status, Akonadi::AgentInstance instance) {
                        if (status.ok()) {
                            status = mailaccounts::handOverImapPassword(instance, password);
                            if (!status.ok()) {
                                secrets::remove(mailaccounts::ImapSecretService, instance.identifier());
                                Akonadi::AgentManager::self()->removeInstance(instance);
                            }
                        }
                        if (!status.ok()) {
                            mailaccounts::removeIdentityAndTransport(parts.identity);
                            call.finish(status);
                            return;
                        }
                        qCInfo(lcAccounts) << "Added mail account" << instance.identifier() << email << "at"
                                           << settings.imap().host().c_str() << settings.smtp().host().c_str();
                        instance.synchronize();
                        *response = newAccount(instance, name);
                        response->set_state(v1::ACCOUNT_STATE_SYNCING);
                        response->set_email_address(email.toStdString());
                        response->set_sender_name(senderName.toStdString());
                        call.finish();
                    },
                    storePassword,
                    cleanupPassword);
            });
        });
    });
}

grpc::ServerUnaryReactor *AccountService::AddGoogleAccount(grpc::CallbackServerContext *context,
                                                           const v1::AddGoogleAccountRequest *request,
                                                           v1::StartLoginResponse *response)
{
    return onQt(context, [this, request, response](UnaryCall call) {
        if (m_readOnly) {
            call.finish(readOnlyStatus());
            return;
        }
        if (auto status = akonadiAvailable(); !status.ok()) {
            call.finish(status);
            return;
        }
        QString name = QString::fromStdString(request->name()).trimmed();
        if (name.isEmpty()) {
            name = QStringLiteral("Google");
        }
        const QString loginHint = QString::fromStdString(request->login_hint()).trimmed();
        createResource(QLatin1StringView(GoogleLogins::AgentType), name, {},
                       [this, loginHint, name, response, call](grpc::Status status, const Akonadi::AgentInstance &instance) {
                           if (!status.ok()) {
                               call.finish(status);
                               return;
                           }
                           qCInfo(lcAccounts) << "Added Google account" << instance.identifier();
                           *response->mutable_account() = newAccount(instance, name);
                           startLogin(instance, loginHint, response, call, true);
                       });
    });
}

grpc::ServerUnaryReactor *AccountService::StartLogin(grpc::CallbackServerContext *context,
                                                     const v1::StartLoginRequest *request,
                                                     v1::StartLoginResponse *response)
{
    return onQt(context, [this, request, response](UnaryCall call) {
        if (m_readOnly) {
            call.finish(readOnlyStatus());
            return;
        }
        Akonadi::AgentInstance instance;
        if (auto status = findAccount(request->account_id(), &instance); !status.ok()) {
            call.finish(status);
            return;
        }
        if (!isGoogle(instance)) {
            call.finish(grpc::Status(grpc::StatusCode::FAILED_PRECONDITION,
                                     QStringLiteral("%1 doesn't log in with a browser").arg(instance.identifier()).toStdString()));
            return;
        }
        startLogin(instance, resourceSetting(instance, QStringLiteral("account")).toString(), response, call, false);
    });
}

void AccountService::startLogin(const Akonadi::AgentInstance &instance,
                                const QString &loginHint,
                                v1::StartLoginResponse *response,
                                UnaryCall call,
                                bool removeOnFailure)
{
    m_googleLogins.startLogin(instance, loginHint, [this, instance, response, call, removeOnFailure](grpc::Status status, const QString &requestId) {
        if (!status.ok()) {
            if (removeOnFailure) {
                Akonadi::AgentManager::self()->removeInstance(instance);
            }
            call.finish(status);
            return;
        }
        if (!response->has_account()) {
            *response->mutable_account() = toProto(Akonadi::AgentManager::self()->instance(instance.identifier()));
        }
        response->mutable_account()->set_needs_login(true);
        response->set_auth_request_id(requestId.toStdString());
        call.finish();
    });
}

v1::Account AccountService::newAccount(const Akonadi::AgentInstance &instance, const QString &name)
{
    m_lastErrors.remove(instance.identifier());
    m_erroredThisRun.remove(instance.identifier());
    v1::Account account = toProto(instance);
    account.set_name(name.toStdString());
    account.set_online(true);
    account.clear_last_error();
    if (account.state() == v1::ACCOUNT_STATE_OFFLINE) {
        account.set_state(v1::ACCOUNT_STATE_NOT_CONFIGURED);
    }
    return account;
}

grpc::ServerUnaryReactor *AccountService::RemoveAccount(grpc::CallbackServerContext *context,
                                                        const v1::RemoveAccountRequest *request,
                                                        google::protobuf::Empty * /*response*/)
{
    return onQt(context, [this, request](UnaryCall call) {
        if (m_readOnly) {
            call.finish(readOnlyStatus());
            return;
        }
        Akonadi::AgentInstance instance;
        if (auto status = findAccount(request->account_id(), &instance); !status.ok()) {
            call.finish(status);
            return;
        }
        removeAccount(instance, call);
    });
}

void AccountService::removeAccount(const Akonadi::AgentInstance &instance, UnaryCall call)
{
    const QString id = instance.identifier();
    // Where its secrets are. Resources delete their own when removed
    // (cleanup()), but only if they're running and got that far.
    QString service;
    QString key;
    if (instance.type().identifier() == QLatin1StringView(DavAgentType)) {
        service = secrets::DavService;
        key = secrets::davPasswordKey(id);
    } else if (isGoogle(instance)) {
        m_googleLogins.cancelLogin(id, QStringLiteral("The account was removed"));
        service = secrets::GoogleService;
        key = googleAccountEmail(instance);
    } else if (instance.type().identifier() == QLatin1StringView(mailaccounts::ImapAgentType)) {
        service = mailaccounts::ImapSecretService;
        key = id;
        // Its SMTP server and identity go with it (read before the
        // resource's settings file is gone).
        if (const auto identity = mailaccounts::resourceIdentity(id)) {
            mailaccounts::removeIdentityAndTransport(*identity);
        }
    }
    qCInfo(lcAccounts) << "Removing" << id << instance.name();

    // Done when Akonadi says it's gone (so a ListAccounts after this
    // doesn't show it) and its secrets are.
    struct Removal {
        bool removed = false;
        bool secretsGone = false;
        grpc::Status status;
    };
    auto removal = std::make_shared<Removal>();
    auto *watch = new QObject(this);
    auto check = [removal, call, watch] {
        if (removal->removed && removal->secretsGone) {
            watch->deleteLater();
            call.finish(removal->status);
        }
    };
    connect(Akonadi::AgentManager::self(), &Akonadi::AgentManager::instanceRemoved, watch, [id, removal, check](const Akonadi::AgentInstance &removed) {
        if (removed.identifier() == id) {
            removal->removed = true;
            check();
        }
    });
    QTimer::singleShot(RemoveTimeoutMs, watch, [removal, check] {
        removal->removed = true;
        check();
    });
    // Also removes its calendars and their items from Akonadi.
    Akonadi::AgentManager::self()->removeInstance(instance);
    if (key.isEmpty()) {
        removal->secretsGone = true;
        check();
        return;
    }
    secrets::remove(service, key, [removal, check](grpc::Status status) {
        removal->secretsGone = true;
        removal->status = status;
        check();
    });
}

grpc::ServerUnaryReactor *AccountService::SetAccountOnline(grpc::CallbackServerContext *context,
                                                           const v1::SetAccountOnlineRequest *request,
                                                           v1::Account *response)
{
    return onQt(context, [this, request, response](UnaryCall call) {
        if (m_readOnly) {
            call.finish(readOnlyStatus());
            return;
        }
        Akonadi::AgentInstance instance;
        if (auto status = findAccount(request->account_id(), &instance); !status.ok()) {
            call.finish(status);
            return;
        }
        instance.setIsOnline(request->online());
        *response = toProto(instance);
        // The agent confirms later (instanceOnline); answer with what was
        // asked for.
        response->set_online(request->online());
        if (!request->online()) {
            response->set_state(v1::ACCOUNT_STATE_OFFLINE);
            response->set_progress_percent(0);
        } else if (response->state() == v1::ACCOUNT_STATE_OFFLINE) {
            response->set_state(v1::ACCOUNT_STATE_IDLE);
        }
        call.finish();
    });
}

grpc::ServerUnaryReactor *AccountService::SetContactsEnabled(grpc::CallbackServerContext *context,
                                                             const v1::SetContactsEnabledRequest *request,
                                                             v1::Account *response)
{
    return onQt(context, [this, request, response](UnaryCall call) {
        if (m_readOnly) {
            call.finish(readOnlyStatus());
            return;
        }
        Akonadi::AgentInstance instance;
        if (auto status = findAccount(request->account_id(), &instance); !status.ok()) {
            call.finish(status);
            return;
        }
        if (instance.type().identifier() != QLatin1StringView(DavAgentType)) {
            call.finish(grpc::Status(grpc::StatusCode::FAILED_PRECONDITION,
                                     QStringLiteral("Contacts can be turned on and off for CalDAV accounts only").toStdString()));
            return;
        }
        const QStringList urls = davRemoteUrls(instance.identifier());
        if (urls.isEmpty()) {
            call.finish(grpc::Status(grpc::StatusCode::FAILED_PRECONDITION,
                                     QStringLiteral("%1 has no server set up").arg(instance.identifier()).toStdString()));
            return;
        }
        const QStringList changed = withContacts(urls, request->enabled());
        if (changed == urls) {
            *response = toProto(instance);
            call.finish();
            return;
        }
        // Restarted, not reconfigured: the DAV resource keeps URLs that were
        // removed when it reloads its settings (AKONADI_BUGS.md).
        configureResourceAndRestart(instance, {{QStringLiteral("RemoteUrls"), changed}}, [this, request, response, call](grpc::Status status, Akonadi::AgentInstance instance) {
            if (status.ok()) {
                qCInfo(lcAccounts) << instance.identifier() << "contacts" << (request->enabled() ? "on" : "off");
                instance.synchronize();
                *response = toProto(instance);
                response->set_contacts_enabled(request->enabled());
            }
            call.finish(status);
        });
    });
}

grpc::ServerUnaryReactor *AccountService::SyncNow(grpc::CallbackServerContext *context,
                                                  const v1::SyncNowRequest *request,
                                                  google::protobuf::Empty * /*response*/)
{
    return onQt(context, [this, request](UnaryCall call) {
        if (!request->account_id().empty()) {
            Akonadi::AgentInstance instance;
            if (auto status = findAccount(request->account_id(), &instance); !status.ok()) {
                call.finish(status);
                return;
            }
            instance.synchronize();
            call.finish();
            return;
        }
        if (auto status = akonadiAvailable(); !status.ok()) {
            call.finish(status);
            return;
        }
        auto instances = Akonadi::AgentManager::self()->instances();
        for (auto &instance : instances) {
            if (isAccount(instance) && instance.isOnline()) {
                instance.synchronize();
            }
        }
        call.finish();
    });
}

} // namespace e39pim

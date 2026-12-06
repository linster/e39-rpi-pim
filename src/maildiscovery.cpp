#include "maildiscovery.h"

#include <QDnsLookup>
#include <QLoggingCategory>
#include <QNetworkAccessManager>
#include <QNetworkReply>
#include <QPointer>
#include <QTcpSocket>
#include <QTimer>
#include <QUrlQuery>
#include <QXmlStreamReader>

#include <memory>

Q_LOGGING_CATEGORY(lcDiscovery, "e39pim.discovery")

namespace e39pim {

namespace maildiscovery {

namespace {

struct Server {
    QString type;
    QString host;
    int port = 0;
    QString socketType;
    QString username;
    QStringList auth;
};

v1::MailSecurity securityOf(const QString &socketType)
{
    if (socketType.compare(QLatin1StringView("SSL"), Qt::CaseInsensitive) == 0) {
        return v1::MAIL_SECURITY_TLS;
    }
    if (socketType.compare(QLatin1StringView("STARTTLS"), Qt::CaseInsensitive) == 0) {
        return v1::MAIL_SECURITY_STARTTLS;
    }
    return v1::MAIL_SECURITY_NONE;
}

bool takesPassword(const Server &s)
{
    return s.auth.isEmpty() || s.auth.contains(QLatin1StringView("password-cleartext"), Qt::CaseInsensitive)
        || s.auth.contains(QLatin1StringView("plain"), Qt::CaseInsensitive)
        || s.auth.contains(QLatin1StringView("password-encrypted"), Qt::CaseInsensitive)
        || s.auth.contains(QLatin1StringView("secure"), Qt::CaseInsensitive);
}

bool takesOAuth(const Server &s)
{
    return s.auth.contains(QLatin1StringView("OAuth2"), Qt::CaseInsensitive);
}

v1::MailServer toProto(const Server &s, bool password)
{
    v1::MailServer server;
    server.set_host(s.host.toStdString());
    server.set_port(s.port);
    server.set_security(securityOf(s.socketType));
    server.set_username(s.username.toStdString());
    if (!password) {
        server.set_auth(v1::MAIL_AUTH_METHOD_OAUTH2);
    } else if (s.auth.contains(QLatin1StringView("password-cleartext"), Qt::CaseInsensitive) || s.auth.isEmpty()
               || s.auth.contains(QLatin1StringView("plain"), Qt::CaseInsensitive)) {
        server.set_auth(v1::MAIL_AUTH_METHOD_PASSWORD);
    } else {
        server.set_auth(v1::MAIL_AUTH_METHOD_PASSWORD_ENCRYPTED);
    }
    return server;
}

// The first server that takes a password, else the first with OAuth2.
std::optional<v1::MailServer> pick(const QList<Server> &servers, bool *oauthPreferred)
{
    for (const auto &s : servers) {
        if (takesPassword(s)) {
            // OAuth2 listed first: the provider wants a browser login, and
            // a password usually means an app password.
            if (!s.auth.isEmpty() && s.auth.first().compare(QLatin1StringView("OAuth2"), Qt::CaseInsensitive) == 0) {
                *oauthPreferred = true;
            }
            return toProto(s, true);
        }
    }
    for (const auto &s : servers) {
        if (takesOAuth(s)) {
            // Some providers list only OAuth2 but take app passwords too
            // (Fastmail): worth asking for one.
            *oauthPreferred = true;
            return toProto(s, false);
        }
    }
    return std::nullopt;
}

} // namespace

QString domainOf(const QString &email)
{
    const QString trimmed = email.trimmed();
    const qsizetype at = trimmed.lastIndexOf(u'@');
    if (at <= 0 || at == trimmed.size() - 1 || trimmed.contains(u' ')) {
        return {};
    }
    const QString domain = trimmed.mid(at + 1).toLower();
    if (domain == QLatin1StringView("localhost")) {
        return domain;
    }
    if (!domain.contains(u'.') || domain.startsWith(u'.') || domain.endsWith(u'.') || domain.contains(QLatin1StringView(".."))) {
        return {};
    }
    for (const QChar c : domain) {
        const bool ok = (c >= u'a' && c <= u'z') || (c >= u'0' && c <= u'9') || c == u'-' || c == u'.';
        if (!ok) {
            return {};
        }
    }
    return domain;
}

QString baseDomain(const QString &host)
{
    QStringList labels = host.toLower().split(u'.', Qt::SkipEmptyParts);
    if (labels.size() <= 2) {
        return labels.join(u'.');
    }
    return labels.mid(labels.size() - 2).join(u'.');
}

std::optional<Found> parseAutoconfig(const QByteArray &xml, const QString &email)
{
    const QString address = email.trimmed();
    const QString local = address.section(u'@', 0, 0);
    const QString domain = domainOf(address);
    auto fill = [&](QString s) {
        return s.replace(QLatin1StringView("%EMAILADDRESS%"), address)
            .replace(QLatin1StringView("%EMAILLOCALPART%"), local)
            .replace(QLatin1StringView("%EMAILDOMAIN%"), domain)
            .trimmed();
    };

    QXmlStreamReader reader(xml);
    QList<Server> incoming;
    QList<Server> outgoing;
    QString providerName;
    Server *current = nullptr;
    while (!reader.atEnd()) {
        reader.readNext();
        if (reader.isStartElement()) {
            const auto name = reader.name();
            if (name == QLatin1StringView("incomingServer") || name == QLatin1StringView("outgoingServer")) {
                const QString type = reader.attributes().value(QLatin1StringView("type")).toString().toLower();
                auto &list = name == QLatin1StringView("incomingServer") ? incoming : outgoing;
                list.append(Server{.type = type});
                current = &list.last();
            } else if (current) {
                if (name == QLatin1StringView("hostname")) {
                    current->host = fill(reader.readElementText());
                } else if (name == QLatin1StringView("port")) {
                    current->port = reader.readElementText().trimmed().toInt();
                } else if (name == QLatin1StringView("socketType")) {
                    current->socketType = reader.readElementText().trimmed();
                } else if (name == QLatin1StringView("username")) {
                    current->username = fill(reader.readElementText());
                } else if (name == QLatin1StringView("authentication")) {
                    current->auth.append(reader.readElementText().trimmed());
                }
            } else if (name == QLatin1StringView("displayName") && providerName.isEmpty()) {
                providerName = reader.readElementText().trimmed();
            }
        } else if (reader.isEndElement()
                   && (reader.name() == QLatin1StringView("incomingServer") || reader.name() == QLatin1StringView("outgoingServer"))) {
            current = nullptr;
        }
    }
    if (reader.hasError()) {
        qCInfo(lcDiscovery) << "Bad autoconfig XML:" << reader.errorString();
        return std::nullopt;
    }

    auto valid = [](const Server &s) {
        return !s.host.isEmpty() && s.port > 0 && s.port < 65536;
    };
    QList<Server> imap;
    for (const auto &s : std::as_const(incoming)) {
        if (s.type == QLatin1StringView("imap") && valid(s)) {
            imap.append(s);
        }
    }
    QList<Server> smtp;
    for (const auto &s : std::as_const(outgoing)) {
        if (s.type == QLatin1StringView("smtp") && valid(s)) {
            smtp.append(s);
        }
    }
    Found found;
    found.providerName = providerName;
    auto in = pick(imap, &found.appPasswordNeeded);
    auto out = pick(smtp, &found.appPasswordNeeded);
    if (!in || !out) {
        return std::nullopt;
    }
    for (auto *server : {&*in, &*out}) {
        if (server->username().empty()) {
            server->set_username(address.toStdString());
        }
    }
    *found.settings.mutable_imap() = *in;
    *found.settings.mutable_smtp() = *out;
    return found;
}

} // namespace maildiscovery

namespace {

using maildiscovery::Found;

constexpr int FetchTimeoutMs = 10000;
constexpr int ProbeTimeoutMs = 6000;

// In order of trust.
enum Source { Provider, Ispdb, Mx, Srv, SourceCount };

v1::MailSettingsSource protoSource(Source source)
{
    switch (source) {
    case Provider:
        return v1::MAIL_SETTINGS_SOURCE_PROVIDER;
    case Ispdb:
        return v1::MAIL_SETTINGS_SOURCE_ISPDB;
    case Mx:
        return v1::MAIL_SETTINGS_SOURCE_MX;
    case Srv:
    case SourceCount:
        break;
    }
    return v1::MAIL_SETTINGS_SOURCE_DNS_SRV;
}

// One discovery: everything runs at once; the best result wins once all
// are done.
struct Run {
    QString email;
    QString domain;
    MailDiscovery::Done done;
    int pending = 0;
    std::optional<Found> found[SourceCount];
    // SRV: one lookup per service.
    std::optional<v1::MailServer> srvImap[2];  // imaps, imap
    std::optional<v1::MailServer> srvSmtp[2];  // submissions, submission
    bool finished = false;
};

v1::MailServer server(const QString &host, int port, v1::MailSecurity security, const QString &username)
{
    v1::MailServer s;
    s.set_host(host.toStdString());
    s.set_port(port);
    s.set_security(security);
    s.set_username(username.toStdString());
    s.set_auth(v1::MAIL_AUTH_METHOD_PASSWORD);
    return s;
}

void guess(const std::shared_ptr<Run> &run);

void finishIfDone(const std::shared_ptr<Run> &run)
{
    if (run->finished || --run->pending > 0) {
        return;
    }
    // SRV: both needed.
    const auto &imap = run->srvImap[0] ? run->srvImap[0] : run->srvImap[1];
    const auto &smtp = run->srvSmtp[0] ? run->srvSmtp[0] : run->srvSmtp[1];
    if (imap && smtp) {
        Found srv;
        *srv.settings.mutable_imap() = *imap;
        *srv.settings.mutable_smtp() = *smtp;
        run->found[Srv] = srv;
    }
    for (int source = 0; source < SourceCount; ++source) {
        if (const auto &found = run->found[source]) {
            run->finished = true;
            v1::DiscoverMailSettingsResponse response;
            *response.mutable_settings() = found->settings;
            response.set_source(protoSource(Source(source)));
            response.set_provider_name(found->providerName.toStdString());
            response.set_app_password_needed(found->appPasswordNeeded);
            qCInfo(lcDiscovery) << "Mail settings for" << run->domain << "from source" << source;
            run->done(grpc::Status::OK, response);
            return;
        }
    }
    run->finished = true;
    guess(run);
}

void fetch(QNetworkAccessManager *network, const std::shared_ptr<Run> &run, Source source, const QUrl &url)
{
    ++run->pending;
    QNetworkRequest request(url);
    request.setTransferTimeout(FetchTimeoutMs);
    request.setAttribute(QNetworkRequest::RedirectPolicyAttribute, QNetworkRequest::NoLessSafeRedirectPolicy);
    QNetworkReply *reply = network->get(request);
    QObject::connect(reply, &QNetworkReply::finished, reply, [reply, run, source, url] {
        reply->deleteLater();
        if (reply->error() == QNetworkReply::NoError && !run->found[source]) {
            if (auto found = maildiscovery::parseAutoconfig(reply->readAll(), run->email)) {
                run->found[source] = std::move(*found);
            }
        } else if (reply->error() != QNetworkReply::NoError) {
            qCDebug(lcDiscovery) << url.toString() << reply->errorString();
        }
        finishIfDone(run);
    });
}

void lookupSrv(const std::shared_ptr<Run> &run, const QString &service, v1::MailSecurity security, std::optional<v1::MailServer> *into)
{
    ++run->pending;
    auto *lookup = new QDnsLookup(QDnsLookup::SRV, service + run->domain);
    QObject::connect(lookup, &QDnsLookup::finished, lookup, [lookup, run, security, into] {
        lookup->deleteLater();
        auto records = lookup->serviceRecords();
        std::sort(records.begin(), records.end(), [](const QDnsServiceRecord &a, const QDnsServiceRecord &b) {
            return a.priority() < b.priority();
        });
        // Target "." or port 0 = not offered (RFC 6186).
        if (lookup->error() == QDnsLookup::NoError && !records.isEmpty() && !records.first().target().isEmpty()
            && records.first().target() != QLatin1StringView(".") && records.first().port() > 0) {
            QString host = records.first().target();
            if (host.endsWith(u'.')) {
                host.chop(1);
            }
            *into = server(host, records.first().port(), security, run->email);
        }
        finishIfDone(run);
    });
    lookup->lookup();
}

void lookupMx(QNetworkAccessManager *network, const std::shared_ptr<Run> &run, const QString &ispdbUrl)
{
    ++run->pending;
    auto *lookup = new QDnsLookup(QDnsLookup::MX, run->domain);
    QPointer<QNetworkAccessManager> guard(network);
    QObject::connect(lookup, &QDnsLookup::finished, lookup, [lookup, run, guard, ispdbUrl] {
        lookup->deleteLater();
        auto records = lookup->mailExchangeRecords();
        std::sort(records.begin(), records.end(), [](const QDnsMailExchangeRecord &a, const QDnsMailExchangeRecord &b) {
            return a.preference() < b.preference();
        });
        if (guard && lookup->error() == QDnsLookup::NoError && !records.isEmpty()) {
            const QString base = maildiscovery::baseDomain(records.first().exchange());
            if (!base.isEmpty() && base != run->domain) {
                fetch(guard, run, Mx, QUrl(ispdbUrl + base));
            }
        }
        finishIfDone(run);
    });
    lookup->lookup();
}

// Last resort: the usual host names, if they accept connections.
void guess(const std::shared_ptr<Run> &run)
{
    struct Candidate {
        bool imap;
        QString host;
        int port;
        v1::MailSecurity security;
        bool answered = false;
    };
    struct Probe {
        QList<Candidate> candidates;
        int pending = 0;
    };
    auto probe = std::make_shared<Probe>();
    for (const char *prefix : {"imap.", "mail."}) {
        probe->candidates.append({true, QLatin1StringView(prefix) + run->domain, 993, v1::MAIL_SECURITY_TLS});
    }
    for (const char *prefix : {"imap.", "mail."}) {
        probe->candidates.append({true, QLatin1StringView(prefix) + run->domain, 143, v1::MAIL_SECURITY_STARTTLS});
    }
    for (const char *prefix : {"smtp.", "mail."}) {
        probe->candidates.append({false, QLatin1StringView(prefix) + run->domain, 465, v1::MAIL_SECURITY_TLS});
    }
    for (const char *prefix : {"smtp.", "mail."}) {
        probe->candidates.append({false, QLatin1StringView(prefix) + run->domain, 587, v1::MAIL_SECURITY_STARTTLS});
    }

    auto finish = [run, probe] {
        if (--probe->pending > 0) {
            return;
        }
        const Candidate *imap = nullptr;
        const Candidate *smtp = nullptr;
        for (const auto &c : std::as_const(probe->candidates)) {
            if (c.answered && c.imap && !imap) {
                imap = &c;
            } else if (c.answered && !c.imap && !smtp) {
                smtp = &c;
            }
        }
        if (!imap || !smtp) {
            run->done(grpc::Status(grpc::StatusCode::NOT_FOUND,
                                   QStringLiteral("Couldn't find the mail servers for %1; enter them").arg(run->domain).toStdString()),
                      {});
            return;
        }
        v1::DiscoverMailSettingsResponse response;
        *response.mutable_settings()->mutable_imap() = server(imap->host, imap->port, imap->security, run->email);
        *response.mutable_settings()->mutable_smtp() = server(smtp->host, smtp->port, smtp->security, run->email);
        response.set_source(v1::MAIL_SETTINGS_SOURCE_GUESS);
        qCInfo(lcDiscovery) << "Guessed mail servers for" << run->domain << imap->host << smtp->host;
        run->done(grpc::Status::OK, response);
    };

    probe->pending = probe->candidates.size();
    for (qsizetype i = 0; i < probe->candidates.size(); ++i) {
        auto *socket = new QTcpSocket();
        auto *timer = new QTimer(socket);
        timer->setSingleShot(true);
        auto done = [socket, finish, probe, i](bool answered) {
            if (socket->property("done").toBool()) {
                return;
            }
            socket->setProperty("done", true);
            probe->candidates[i].answered = answered;
            socket->abort();
            socket->deleteLater();
            finish();
        };
        QObject::connect(socket, &QTcpSocket::connected, socket, [done] {
            done(true);
        });
        QObject::connect(socket, &QTcpSocket::errorOccurred, socket, [done] {
            done(false);
        });
        QObject::connect(timer, &QTimer::timeout, socket, [done] {
            done(false);
        });
        timer->start(ProbeTimeoutMs);
        socket->connectToHost(probe->candidates[i].host, probe->candidates[i].port);
    }
}

} // namespace

MailDiscovery::MailDiscovery(QObject *parent)
    : QObject(parent)
    , m_network(new QNetworkAccessManager(this))
    , m_ispdbUrl(qEnvironmentVariable("E39PIM_ISPDB_URL", QStringLiteral("https://autoconfig.thunderbird.net/v1.1/")))
{
    if (!m_ispdbUrl.endsWith(u'/')) {
        m_ispdbUrl += u'/';
    }
}

void MailDiscovery::discover(const QString &email, Done done)
{
    const QString domain = maildiscovery::domainOf(email);
    if (domain.isEmpty()) {
        done(grpc::Status(grpc::StatusCode::INVALID_ARGUMENT, QStringLiteral("Not an e-mail address: %1").arg(email).toStdString()), {});
        return;
    }
    auto run = std::make_shared<Run>();
    run->email = email.trimmed();
    run->domain = domain;
    run->done = std::move(done);
    // Held until everything has started, so nothing finishes the run early.
    run->pending = 1;

    QUrl provider(QStringLiteral("https://autoconfig.%1/mail/config-v1.1.xml").arg(domain));
    QUrlQuery query;
    query.addQueryItem(QStringLiteral("emailaddress"), run->email);
    provider.setQuery(query);
    fetch(m_network, run, Provider, provider);
    fetch(m_network, run, Provider, QUrl(QStringLiteral("https://%1/.well-known/autoconfig/mail/config-v1.1.xml").arg(domain)));
    fetch(m_network, run, Ispdb, QUrl(m_ispdbUrl + domain));
    lookupMx(m_network, run, m_ispdbUrl);
    lookupSrv(run, QStringLiteral("_imaps._tcp."), v1::MAIL_SECURITY_TLS, &run->srvImap[0]);
    lookupSrv(run, QStringLiteral("_imap._tcp."), v1::MAIL_SECURITY_STARTTLS, &run->srvImap[1]);
    lookupSrv(run, QStringLiteral("_submissions._tcp."), v1::MAIL_SECURITY_TLS, &run->srvSmtp[0]);
    lookupSrv(run, QStringLiteral("_submission._tcp."), v1::MAIL_SECURITY_STARTTLS, &run->srvSmtp[1]);
    finishIfDone(run);
}

} // namespace e39pim

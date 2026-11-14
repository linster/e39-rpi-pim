// Finding an e-mail address's IMAP and SMTP servers (AccountService
// DiscoverMailSettings), like mail programs' account wizards. README
// "Mail accounts".
#pragma once

#include "e39pim_api/v1/account.pb.h"

#include <grpcpp/grpcpp.h>

#include <QByteArray>
#include <QObject>
#include <QString>

#include <functional>
#include <optional>

class QNetworkAccessManager;

namespace e39pim {

namespace maildiscovery {

// What an autoconfig file (Thunderbird's format, as in its ISPDB) says.
struct Found {
    v1::MailSettings settings;
    QString providerName;
    bool appPasswordNeeded = false;
};

// Parses a config-v1.1.xml for `email`: the first IMAP and SMTP servers
// that take a password (else ones that take OAuth2), with %EMAILADDRESS%,
// %EMAILLOCALPART% and %EMAILDOMAIN% filled in. Nothing if it has no IMAP
// or no SMTP server.
std::optional<Found> parseAutoconfig(const QByteArray &xml, const QString &email);

// "user@example.com" -> "example.com"; empty if it isn't an address.
QString domainOf(const QString &email);

// The domain whose ISPDB entry may describe a mail server's host
// ("aspmx.l.google.com" -> "google.com"; the last two labels).
QString baseDomain(const QString &host);

} // namespace maildiscovery

class MailDiscovery final : public QObject
{
    Q_OBJECT

public:
    using Done = std::function<void(grpc::Status, v1::DiscoverMailSettingsResponse)>;

    // ISPDB: E39PIM_ISPDB_URL overrides https://autoconfig.thunderbird.net/v1.1/
    // (tests: a file:// directory with one file per domain).
    explicit MailDiscovery(QObject *parent = nullptr);

    // Qt thread. Tries everything at once and takes the best answer:
    // provider file, ISPDB, MX's ISPDB entry, SRV; then guesses.
    void discover(const QString &email, Done done);

private:
    QNetworkAccessManager *m_network;
    QString m_ispdbUrl;
};

} // namespace e39pim

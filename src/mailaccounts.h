// Mail accounts (AccountService AddMailAccount): checking the IMAP and SMTP
// logins, and the SMTP server (MailTransport) and identity
// (KIdentityManagement) that go with an IMAP resource. README "Mail
// accounts".
#pragma once

#include "e39pim_api/v1/account.pb.h"

#include <grpcpp/grpcpp.h>

#include <Akonadi/AgentInstance>

#include <QString>

#include <functional>
#include <optional>

namespace e39pim::mailaccounts {

inline constexpr auto ImapAgentType = "akonadi_imap_resource";
// QtKeychain services: the IMAP resource's password (key = resource ID),
// MailTransport's (key = transport ID).
inline const QString ImapSecretService = QStringLiteral("imap");
inline const QString TransportSecretService = QStringLiteral("mailtransports");

// MailTransport::TransportBase::EnumAuthenticationType (the IMAP resource's
// "Authentication" setting uses it too).
enum class AuthType : int {
    // SMTP servers that send without a login.
    None = -1,
    Login = 0,
    Plain = 1,
    CramMd5 = 2,
    Clear = 7, // IMAP LOGIN command
};

// Logs in (and out) once. done: OK and the method that worked;
// UNAUTHENTICATED (password refused), UNAVAILABLE (can't connect, TLS
// failed), FAILED_PRECONDITION (no password login offered). Qt thread.
void checkImapLogin(const v1::MailServer &server, const QString &password, std::function<void(grpc::Status, AuthType)> done);
void checkSmtpLogin(const v1::MailServer &server, const QString &password, std::function<void(grpc::Status, AuthType)> done);

// The IMAP resource's settings (D-Bus /Settings) for `server`.
QVariantMap imapSettings(const v1::MailServer &server, AuthType auth, int checkMinutes, uint identity);

// Gives a running IMAP resource its password (D-Bus setPassword) and makes
// it reconnect (setting it online: a failed login takes it offline). It reads the keychain only when it starts, which for a new
// resource is before the password is there (AKONADI_BUGS.md).
grpc::Status handOverImapPassword(const Akonadi::AgentInstance &instance, const QString &password);

struct Parts {
    int transportId = -1;
    uint identity = 0;
};

// Creates the SMTP server and the identity sending with it. The transport's
// password goes into the keychain (async): done gets the result.
void createTransportAndIdentity(const QString &email,
                                const QString &senderName,
                                const QString &accountName,
                                const v1::MailServer &smtp,
                                AuthType smtpAuth,
                                const QString &password,
                                std::function<void(grpc::Status, Parts)> done);

// Removes an identity and its SMTP server (and that one's password).
void removeIdentityAndTransport(uint identity);

// The identity an IMAP resource sends with (its "AccountIdentity"), read
// from its config file; nothing if it uses the default one.
std::optional<uint> resourceIdentity(const QString &resourceId);

// The identity's address and name; empty if there's no such identity.
std::pair<QString, QString> identityAddress(uint identity);

} // namespace e39pim::mailaccounts

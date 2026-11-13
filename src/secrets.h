// The password store (QtKeychain), where account plugins (resources) keep
// passwords and tokens. The bridge writes them there in each resource's
// format, since the resources' own setup dialogs that normally do it need a
// desktop (README "Accounts and OAuth", "Password store").
#pragma once

#include <grpcpp/grpcpp.h>

#include <QByteArray>
#include <QList>
#include <QString>
#include <QUrl>

#include <functional>

namespace e39pim::secrets {

using Done = std::function<void(grpc::Status)>;
using ReadDone = std::function<void(grpc::Status, QByteArray)>;

// QtKeychain "services" (folders) and keys the resources use.
// akonadi_davgroupware_resource: text password, key davPasswordKey().
inline const QString DavService = QStringLiteral("Passwords");
// akonadi_google_resource: googleAccountData(), key = the account's e-mail.
inline const QString GoogleService = QStringLiteral("Akonadi Google");

QString davPasswordKey(const QString &resourceId);

// What the Google resource stores (kdepim-runtime
// resources/google-groupware/googlesettings.cpp, storeAccount()): a
// QDataStream of QMap<QString, QString>{accessToken, refreshToken, scopes
// (comma-separated)}.
QByteArray googleAccountData(const QString &accessToken, const QString &refreshToken, const QList<QUrl> &scopes);
// The scopes the Google resource asks for (googlescopes.cpp).
QList<QUrl> googleScopes();

// Qt thread. done gets INTERNAL (with QtKeychain's message) on failure,
// e.g. when there's no password store.
void writeText(const QString &service, const QString &key, const QString &text, Done done);
void writeBinary(const QString &service, const QString &key, const QByteArray &data, Done done);
// NOT_FOUND if there's no such entry.
void read(const QString &service, const QString &key, ReadDone done);
// Missing entries are fine (OK).
void remove(const QString &service, const QString &key, Done done = {});

} // namespace e39pim::secrets

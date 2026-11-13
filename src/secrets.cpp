#include "secrets.h"

#include <KGAPI/Account>

#include <QDataStream>
#include <QIODevice>
#include <QLoggingCategory>
#include <QMap>
#include <QStringList>

#include <qt6keychain/keychain.h>

Q_LOGGING_CATEGORY(lcSecrets, "e39pim.secrets")

namespace e39pim::secrets {

namespace {

grpc::Status statusOf(QKeychain::Job *job)
{
    switch (job->error()) {
    case QKeychain::NoError:
        return grpc::Status::OK;
    case QKeychain::EntryNotFound:
        return grpc::Status(grpc::StatusCode::NOT_FOUND, QStringLiteral("%1/%2 isn't in the password store").arg(job->service(), job->key()).toStdString());
    default:
        return grpc::Status(grpc::StatusCode::INTERNAL, QStringLiteral("Password store: %1").arg(job->errorString()).toStdString());
    }
}

void write(const QString &service, const QString &key, Done done, const std::function<void(QKeychain::WritePasswordJob *)> &setData)
{
    auto *job = new QKeychain::WritePasswordJob(service);
    job->setKey(key);
    setData(job);
    QObject::connect(job, &QKeychain::Job::finished, job, [done = std::move(done)](QKeychain::Job *job) {
        const auto status = statusOf(job);
        if (!status.ok()) {
            qCWarning(lcSecrets) << "Writing" << job->service() << job->key() << "failed:" << job->errorString();
        }
        done(status);
    });
    job->start();
}

} // namespace

QString davPasswordKey(const QString &resourceId)
{
    return resourceId + QStringLiteral(",$default$");
}

QList<QUrl> googleScopes()
{
    return {
        KGAPI2::Account::accountInfoScopeUrl(),
        KGAPI2::Account::calendarScopeUrl(),
        KGAPI2::Account::calendarEventsScopeUrl(),
        KGAPI2::Account::peopleScopeUrl(),
        KGAPI2::Account::tasksScopeUrl(),
    };
}

QByteArray googleAccountData(const QString &accessToken, const QString &refreshToken, const QList<QUrl> &scopes)
{
    QStringList scopeNames;
    for (const QUrl &scope : scopes) {
        scopeNames << scope.toString();
    }
    const QMap<QString, QString> map = {
        {QStringLiteral("accessToken"), accessToken},
        {QStringLiteral("refreshToken"), refreshToken},
        {QStringLiteral("scopes"), scopeNames.join(u',')},
    };
    QByteArray data;
    QDataStream stream(&data, QIODevice::WriteOnly);
    stream << map;
    return data;
}

void writeText(const QString &service, const QString &key, const QString &text, Done done)
{
    write(service, key, std::move(done), [&text](QKeychain::WritePasswordJob *job) {
        job->setTextData(text);
    });
}

void writeBinary(const QString &service, const QString &key, const QByteArray &data, Done done)
{
    write(service, key, std::move(done), [&data](QKeychain::WritePasswordJob *job) {
        job->setBinaryData(data);
    });
}

void read(const QString &service, const QString &key, ReadDone done)
{
    auto *job = new QKeychain::ReadPasswordJob(service);
    job->setKey(key);
    QObject::connect(job, &QKeychain::Job::finished, job, [done = std::move(done)](QKeychain::Job *job) {
        done(statusOf(job), static_cast<QKeychain::ReadPasswordJob *>(job)->binaryData());
    });
    job->start();
}

void remove(const QString &service, const QString &key, Done done)
{
    auto *job = new QKeychain::DeletePasswordJob(service);
    job->setKey(key);
    QObject::connect(job, &QKeychain::Job::finished, job, [service, key, done = std::move(done)](QKeychain::Job *job) {
        auto finish = [done](const grpc::Status &status) {
            if (done) {
                done(status);
            }
        };
        auto status = statusOf(job);
        if (status.ok() || status.error_code() == grpc::StatusCode::NOT_FOUND) {
            finish(grpc::Status::OK);
            return;
        }
        // A resource being removed deletes its own entries too; if it got
        // there first, the store says the entry it found has gone.
        read(service, key, [finish, error = job->errorString(), service, key](grpc::Status readStatus, const QByteArray &) {
            if (readStatus.error_code() == grpc::StatusCode::NOT_FOUND) {
                finish(grpc::Status::OK);
                return;
            }
            qCWarning(lcSecrets) << "Deleting" << service << key << "failed:" << error;
            finish(grpc::Status(grpc::StatusCode::INTERNAL, QStringLiteral("Password store: %1").arg(error).toStdString()));
        });
    });
    job->start();
}

} // namespace e39pim::secrets

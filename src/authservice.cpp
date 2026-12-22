#include "authservice.h"

#include "akonadiutil.h"

#include <QDBusConnection>
#include <QDBusError>
#include <QDesktopServices>
#include <QLoggingCategory>
#include <QUrlQuery>

#include <algorithm>

Q_LOGGING_CATEGORY(lcAuth, "e39pim.auth")

namespace e39pim {

namespace {

// Where the login page sends the browser when it's done: its redirect_uri
// (OAuth), as the browser will show it ("http://127.0.0.1:41234/").
QString redirectPrefix(const QUrl &url)
{
    const QString redirect = QUrlQuery(url).queryItemValue(QStringLiteral("redirect_uri"), QUrl::FullyDecoded);
    if (redirect.isEmpty()) {
        return {};
    }
    QUrl prefix(redirect);
    if (prefix.path().isEmpty()) {
        prefix.setPath(QStringLiteral("/"));
    }
    return prefix.toString();
}

} // namespace

AuthService::AuthService(bool readOnly, bool registerHandlers, QObject *parent)
    : QObject(parent)
    , m_readOnly(readOnly)
    , m_registeredHandlers(registerHandlers)
{
    if (!registerHandlers) {
        return;
    }
    QDesktopServices::setUrlHandler(QStringLiteral("http"), this, "openUrl");
    QDesktopServices::setUrlHandler(QStringLiteral("https"), this, "openUrl");

    auto bus = QDBusConnection::sessionBus();
    auto *dbus = new AuthRequestsDBus(this);
    if (!bus.registerObject(QLatin1StringView(DBusPath), dbus, QDBusConnection::ExportScriptableSlots)
        || !bus.registerService(QLatin1StringView(DBusService))) {
        qCWarning(lcAuth) << "Can't offer OpenUrl on D-Bus (xdg-open in the container won't reach the bridge):" << bus.lastError().message();
    }
}

AuthService::~AuthService()
{
    if (m_registeredHandlers) {
        QDesktopServices::unsetUrlHandler(QStringLiteral("http"));
        QDesktopServices::unsetUrlHandler(QStringLiteral("https"));
    }
}

int AuthService::expectPage(const QString &accountId,
                            const QString &title,
                            std::function<void(QString)> opened,
                            Cancel cancel,
                            const QString &expectedHost)
{
    const int handle = m_nextHandle++;
    m_expected.push_back({handle, accountId, title, expectedHost.toLower(), std::move(opened), std::move(cancel)});
    return handle;
}

void AuthService::forgetPage(int handle)
{
    std::erase_if(m_expected, [handle](const Expected &e) {
        return e.handle == handle;
    });
}

void AuthService::openUrl(const QUrl &url)
{
    showUrl(url, true);
}

void AuthService::openExternalUrl(const QUrl &url)
{
    showUrl(url, false);
}

void AuthService::showUrl(const QUrl &url, bool matchExpected)
{
    if (url.scheme() != QLatin1StringView("http") && url.scheme() != QLatin1StringView("https")) {
        qCWarning(lcAuth) << "Not showing" << url.scheme() << "URL";
        return;
    }
    Open open;
    open.request.set_id(QString::number(m_nextRequestId++).toStdString());
    open.request.set_url(url.toString(QUrl::FullyEncoded).toStdString());
    open.request.set_redirect_prefix(redirectPrefix(url).toStdString());
    std::function<void(QString)> opened;
    if (matchExpected) {
        const QString host = url.host().toLower();
        const auto match = std::find_if(m_expected.begin(), m_expected.end(), [&host](const Expected &e) {
            return e.expectedHost.isEmpty() || e.expectedHost == host;
        });
        if (match != m_expected.end()) {
            Expected expected = std::move(*match);
            m_expected.erase(match);
            open.request.set_account_id(expected.accountId.toStdString());
            open.request.set_title(expected.title.toStdString());
            open.cancel = std::move(expected.cancel);
            opened = std::move(expected.opened);
        }
    }
    if (open.request.title().empty()) {
        open.request.set_title(QStringLiteral("Web page: %1").arg(url.host()).toStdString());
    }
    const QString id = QString::fromStdString(open.request.id());
    qCInfo(lcAuth) << "Page" << id << "for" << (open.request.account_id().empty() ? "no account" : open.request.account_id().c_str()) << "at" << url.host();
    m_open.insert(id, open);
    m_openOrder << id;

    v1::AuthEvent event;
    *event.mutable_opened() = open.request;
    broadcast(event);
    if (opened) {
        opened(id);
    }
}

bool AuthService::isOpen(const QString &requestId) const
{
    return m_open.contains(requestId);
}

void AuthService::finish(const QString &requestId, bool success, const QString &message)
{
    const auto it = m_open.constFind(requestId);
    if (it == m_open.cend()) {
        return;
    }
    v1::AuthEvent event;
    auto *finished = event.mutable_finished();
    finished->set_id(requestId.toStdString());
    finished->set_account_id(it->request.account_id());
    finished->set_success(success);
    finished->set_message(message.toStdString());
    qCInfo(lcAuth) << "Page" << requestId << (success ? "done" : "failed:") << message;
    m_open.erase(it);
    m_openOrder.removeOne(requestId);
    broadcast(event);
}

void AuthService::broadcast(const v1::AuthEvent &event)
{
    for (auto *watcher : m_watchers) {
        watcher->send(event);
    }
}

grpc::ServerWriteReactor<v1::AuthEvent> *AuthService::WatchAuthRequests(grpc::CallbackServerContext * /*context*/,
                                                                       const v1::WatchAuthRequestsRequest * /*request*/)
{
    using Writer = StreamWriter<v1::AuthEvent>;
    return startStream<v1::AuthEvent>(Writer::Mode::QueueAll, [this](Writer *writer) {
        m_watchers.insert(writer);
        writer->onClosed([this, writer] {
            m_watchers.erase(writer);
        });
        for (const QString &id : std::as_const(m_openOrder)) {
            v1::AuthEvent event;
            *event.mutable_opened() = m_open.value(id).request;
            writer->send(event);
        }
    });
}

grpc::ServerUnaryReactor *AuthService::CancelAuth(grpc::CallbackServerContext *context,
                                                  const v1::CancelAuthRequest *request,
                                                  google::protobuf::Empty * /*response*/)
{
    return onQt(context, [this, request](UnaryCall call) {
        if (m_readOnly) {
            call.finish(readOnlyStatus());
            return;
        }
        const QString id = QString::fromStdString(request->id());
        const auto it = m_open.constFind(id);
        if (it == m_open.cend()) {
            call.finish(notFound(QStringLiteral("No login %1 is running").arg(id)));
            return;
        }
        if (const Cancel cancel = it->cancel) {
            cancel();
        }
        // A page without a login behind it (or a login that didn't finish
        // it) ends here.
        finish(id, false, QStringLiteral("Cancelled"));
        call.finish();
    });
}

AuthRequestsDBus::AuthRequestsDBus(AuthService *service)
    : QObject(service)
    , m_service(service)
{
}

void AuthRequestsDBus::OpenUrl(const QString &url)
{
    m_service->openExternalUrl(QUrl(url));
}

} // namespace e39pim

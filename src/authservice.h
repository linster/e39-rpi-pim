#pragma once

#include "e39pim_api/v1/auth.grpc.pb.h"
#include "qtcall.h"

#include <QHash>
#include <QObject>
#include <QString>
#include <QUrl>

#include <deque>
#include <functional>
#include <set>

namespace e39pim {

// AuthService (auth.proto): web pages, mostly OAuth logins, that the bridge
// asks the HMI to show in its browser.
//
// Pages arrive as URLs that something "opens" (there's no browser in the
// container): libkgapi's QDesktopServices::openUrl() in the bridge (caught
// with a URL handler), or anything in the container calling xdg-open (a
// shim that calls OpenUrl on D-Bus). A login that expects a page registers
// first with expectPage(); the next page opened is its AuthRequest. Pages
// nobody expects are shown too, without an account.
class AuthService final : public QObject, public v1::AuthService::CallbackService
{
    Q_OBJECT

public:
    // D-Bus name and object for OpenUrl (container/xdg-open).
    static constexpr auto DBusService = "ca.stefanm.e39pim";
    static constexpr auto DBusPath = "/AuthRequests";

    explicit AuthService(bool readOnly = false, bool registerHandlers = true, QObject *parent = nullptr);
    ~AuthService() override;

    grpc::ServerWriteReactor<v1::AuthEvent> *WatchAuthRequests(grpc::CallbackServerContext *context,
                                                               const v1::WatchAuthRequestsRequest *request) override;
    grpc::ServerUnaryReactor *CancelAuth(grpc::CallbackServerContext *context,
                                         const v1::CancelAuthRequest *request,
                                         google::protobuf::Empty *response) override;

    // Qt thread, below.

    // A login for `accountId` is about to open its page: the next page
    // opened becomes its AuthRequest (titled `title`) and `opened` gets the
    // request's ID. `cancel` runs if the user gives up (CancelAuth); the
    // login must then finish() it. Returns a handle for forgetPage().
    using Cancel = std::function<void()>;
    int expectPage(const QString &accountId,
                   const QString &title,
                   std::function<void(QString requestId)> opened,
                   Cancel cancel,
                   const QString &expectedHost = {});
    // The login ended before its page was opened.
    void forgetPage(int handle);
    // Ends a request: AuthFinished to the watchers.
    void finish(const QString &requestId, bool success, const QString &message = {});
    // Whether a request is open (not finished).
    bool isOpen(const QString &requestId) const;

    // Shows `url` (http/https) opened in-process (QDesktopServices): matched
    // against expectPage().
    Q_INVOKABLE void openUrl(const QUrl &url);
    // Shows `url` (http/https) opened by another process (xdg-open on D-Bus):
    // never paired with an in-process expectPage().
    void openExternalUrl(const QUrl &url);

private:
    struct Expected {
        int handle;
        QString accountId;
        QString title;
        QString expectedHost;
        std::function<void(QString)> opened;
        Cancel cancel;
    };
    struct Open {
        v1::AuthRequest request;
        Cancel cancel;
    };

    void showUrl(const QUrl &url, bool matchExpected);
    void broadcast(const v1::AuthEvent &event);

    bool m_readOnly = false;
    bool m_registeredHandlers = false;
    std::deque<Expected> m_expected;
    QHash<QString, Open> m_open;
    // In the order they were opened, for new watchers.
    QStringList m_openOrder;
    int m_nextHandle = 1;
    int m_nextRequestId = 1;
    std::set<StreamWriter<v1::AuthEvent> *> m_watchers;
};

// The D-Bus object behind container/xdg-open.
class AuthRequestsDBus final : public QObject
{
    Q_OBJECT
    Q_CLASSINFO("D-Bus Interface", "ca.stefanm.e39pim.AuthRequests")

public:
    explicit AuthRequestsDBus(AuthService *service);

public Q_SLOTS:
    Q_SCRIPTABLE void OpenUrl(const QString &url);

private:
    AuthService *m_service;
};

} // namespace e39pim

// e39pim-bridge: serves calendars, events and to-dos from Akonadi over gRPC
// to the e39-rpi HMI. See README.md.

#include "accountservice.h"
#include "akonadiutil.h"
#include "authservice.h"
#include "calendarservice.h"
#include "contactservice.h"
#include "contactstore.h"
#include "googlelogin.h"
#include "mailservice.h"
#include "mailstore.h"
#include "grpcserver.h"
#include "resources.h"
#include "statusservice.h"
#include "todoservice.h"

#include <Akonadi/ServerManager>

#include <QCommandLineParser>
#include <QGuiApplication>
#include <QLoggingCategory>
#include <QSocketNotifier>
#include <QTimer>

#include <csignal>
#include <memory>
#include <sys/socket.h>
#include <unistd.h>

Q_LOGGING_CATEGORY(lcMain, "e39pim.main")

namespace {

constexpr auto DefaultListen = "127.0.0.1:50052";
// Wait before starting Akonadi again after it stopped on its own (crash).
constexpr int AkonadiRestartDelayMs = 5000;

int signalFds[2];

void onSignal(int)
{
    const char c = 1;
    (void)!::write(signalFds[1], &c, 1);
}

// SIGTERM/SIGINT -> handler on the Qt thread (self-pipe; signal handlers
// can't call Qt).
void watchTerminationSignals(QObject *context, std::function<void()> handler)
{
    if (::socketpair(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0, signalFds) != 0) {
        qCWarning(lcMain) << "socketpair failed; signals end the bridge without cleanup";
        return;
    }
    auto *notifier = new QSocketNotifier(signalFds[0], QSocketNotifier::Read, context);
    QObject::connect(notifier, &QSocketNotifier::activated, context, [handler = std::move(handler)] {
        char c;
        (void)!::read(signalFds[0], &c, 1);
        handler();
    });
    struct sigaction sa = {};
    sa.sa_handler = onSignal;
    sigemptyset(&sa.sa_mask);
    sa.sa_flags = SA_RESTART;
    sigaction(SIGTERM, &sa, nullptr);
    sigaction(SIGINT, &sa, nullptr);
}

} // namespace

int main(int argc, char *argv[])
{
    // No display in the container. QGuiApplication (not QCoreApplication)
    // so QDesktopServices URL handlers work, for OAuth logins.
    if (qEnvironmentVariableIsEmpty("QT_QPA_PLATFORM")) {
        qputenv("QT_QPA_PLATFORM", "offscreen");
    }
    if (qEnvironmentVariableIsEmpty("QT_MESSAGE_PATTERN")) {
        qSetMessagePattern(QStringLiteral("%{if-debug}D%{endif}%{if-info}I%{endif}%{if-warning}W%{endif}"
                                          "%{if-critical}C%{endif}%{if-fatal}F%{endif} %{category}: %{message}"));
    }

    // Qt shows debug messages of new categories by default; ours are only
    // wanted on request (QT_LOGGING_RULES='e39pim.*=true').
    if (qEnvironmentVariableIsEmpty("QT_LOGGING_RULES")) {
        QLoggingCategory::setFilterRules(QStringLiteral("e39pim.*.debug=false"));
    }

    QGuiApplication app(argc, argv);
    // KJobs (all Akonadi jobs) hold a QEventLoopLocker while they run; with
    // the quit lock on, the app quits when the last one finishes. A daemon
    // quits only on SIGTERM.
    QCoreApplication::setQuitLockEnabled(false);
    QGuiApplication::setQuitOnLastWindowClosed(false);
    QGuiApplication::setApplicationName(QStringLiteral("e39pim-bridge"));
    QGuiApplication::setApplicationVersion(QStringLiteral(E39PIM_VERSION));

    QCommandLineParser parser;
    parser.setApplicationDescription(QStringLiteral("Akonadi to gRPC bridge for the e39-rpi HMI"));
    parser.addHelpOption();
    parser.addVersionOption();
    QCommandLineOption listenOption(QStringLiteral("listen"),
                                    QStringLiteral("gRPC address to listen on (default %1, or $E39PIM_GRPC_BIND).").arg(QLatin1StringView(DefaultListen)),
                                    QStringLiteral("host:port"));
    QCommandLineOption readOnlyOption(QStringLiteral("read-only"),
                                      QStringLiteral("Run in read-only mode: refuse all mutation RPCs and mark collections read-only (or $E39PIM_READ_ONLY=1/true/yes)."));
    QCommandLineOption listenReadOnlyOption(QStringLiteral("listen-readonly"),
                                            QStringLiteral("Optional second gRPC address that always serves in read-only mode (or $E39PIM_GRPC_BIND_READONLY)."),
                                            QStringLiteral("host:port"));
    QCommandLineOption noStartOption(QStringLiteral("no-start-akonadi"),
                                     QStringLiteral("Don't start Akonadi (or restart it when it stops); only report its state."));
    QCommandLineOption testCalendarOption(QStringLiteral("test-calendar"),
                                          QStringLiteral("Development: add an iCal file as a calendar (\"Test calendar\") once Akonadi runs."),
                                          QStringLiteral("file.ics"));
    parser.addOption(listenOption);
    parser.addOption(readOnlyOption);
    parser.addOption(listenReadOnlyOption);
    parser.addOption(noStartOption);
    parser.addOption(testCalendarOption);
    parser.process(app);

    QString listen = parser.value(listenOption);
    if (listen.isEmpty()) {
        listen = qEnvironmentVariable("E39PIM_GRPC_BIND", QLatin1StringView(DefaultListen));
    }
    const QString readOnlyEnv = qEnvironmentVariable("E39PIM_READ_ONLY").trimmed();
    bool envReadOnly = false;
    if (!readOnlyEnv.isEmpty()) {
        if (const auto parsed = e39pim::parseBoolEnv(readOnlyEnv)) {
            envReadOnly = *parsed;
        } else {
            qCWarning(lcMain) << "Ignoring unrecognized E39PIM_READ_ONLY value:" << readOnlyEnv << "(expected 1/true/yes or 0/false/no)";
        }
    }
    const bool readOnly = parser.isSet(readOnlyOption) || envReadOnly;
    QString listenReadOnly = parser.value(listenReadOnlyOption).trimmed();
    if (listenReadOnly.isEmpty()) {
        listenReadOnly = qEnvironmentVariable("E39PIM_GRPC_BIND_READONLY").trimmed();
    }
    const bool manageAkonadi = !parser.isSet(noStartOption);

    qCInfo(lcMain) << "e39pim-bridge" << E39PIM_VERSION << "starting" << (readOnly ? "(read-only mode)" : "");
    if (readOnly) {
        qCInfo(lcMain) << "Read-only mode active: all mutation RPCs will be refused with FAILED_PRECONDITION";
    }

    std::atomic<bool> compactingAkonadi{false};
    e39pim::StatusService statusService(readOnly, &compactingAkonadi);
    e39pim::CalendarStore calendarStore;
    e39pim::CalendarService calendarService(calendarStore, readOnly);
    e39pim::TodoService todoService(calendarStore, readOnly);
    e39pim::AuthService authService(readOnly);
    e39pim::GoogleLogins googleLogins(authService);
    e39pim::AccountService accountService(googleLogins, readOnly);
    e39pim::MailStore mailStore;
    e39pim::MailService mailService(mailStore, readOnly);
    e39pim::ContactStore contactStore;
    e39pim::ContactService contactService(contactStore, readOnly);
    e39pim::GrpcServer server;
    server.addService(&statusService);
    server.addService(&calendarService);
    server.addService(&todoService);
    server.addService(&accountService);
    server.addService(&authService);
    server.addService(&mailService);
    server.addService(&contactService);
    if (!server.start(listen)) {
        return 1;
    }

    // Optional second gRPC listener that always serves in read-only mode,
    // sharing the Akonadi stores with the primary listener.
    struct ReadOnlyEndpoint {
        e39pim::StatusService statusService;
        e39pim::CalendarService calendarService;
        e39pim::TodoService todoService;
        e39pim::AuthService authService;
        e39pim::AccountService accountService;
        e39pim::MailService mailService;
        e39pim::ContactService contactService;
        e39pim::GrpcServer server;

        ReadOnlyEndpoint(e39pim::CalendarStore &calendarStore,
                         e39pim::GoogleLogins &googleLogins,
                         e39pim::MailStore &mailStore,
                         e39pim::ContactStore &contactStore,
                         std::atomic<bool> *compactingFlag)
            : statusService(true, compactingFlag)
            , calendarService(calendarStore, true)
            , todoService(calendarStore, true)
            , authService(true, false)
            , accountService(googleLogins, true)
            , mailService(mailStore, true)
            , contactService(contactStore, true)
        {
            server.addService(&statusService);
            server.addService(&calendarService);
            server.addService(&todoService);
            server.addService(&accountService);
            server.addService(&authService);
            server.addService(&mailService);
            server.addService(&contactService);
        }
    };
    std::unique_ptr<ReadOnlyEndpoint> readOnlyEndpoint;
    if (!listenReadOnly.isEmpty()) {
        readOnlyEndpoint = std::make_unique<ReadOnlyEndpoint>(calendarStore, googleLogins, mailStore, contactStore, &compactingAkonadi);
        if (!readOnlyEndpoint->server.start(listenReadOnly)) {
            return 1;
        }
        qCInfo(lcMain) << "Read-only listener active on" << listenReadOnly
                       << "(all mutation RPCs on this listener will be refused with FAILED_PRECONDITION)";
    }

    if (const QString testCalendar = parser.value(testCalendarOption); !testCalendar.isEmpty()) {
        auto setUp = [testCalendar] {
            e39pim::ensureIcalResource(QStringLiteral("Test calendar"), testCalendar, [testCalendar](grpc::Status status, const Akonadi::AgentInstance &instance) {
                if (status.ok()) {
                    qCInfo(lcMain) << "Test calendar" << testCalendar << "is" << instance.identifier();
                } else {
                    qCWarning(lcMain) << "Test calendar" << testCalendar << "failed:" << status.error_message().c_str();
                }
            });
        };
        if (Akonadi::ServerManager::isRunning()) {
            setUp();
        } else {
            // Once (the connection is gone after the first start).
            auto *once = new QObject(&app);
            QObject::connect(Akonadi::ServerManager::self(), &Akonadi::ServerManager::started, once, [once, setUp] {
                setUp();
                once->deleteLater();
            });
        }
    }

    bool shuttingDown = false;
    if (manageAkonadi) {
        auto startAkonadi = [&shuttingDown, &compactingAkonadi] {
            if (!shuttingDown && !compactingAkonadi.load() && Akonadi::ServerManager::state() == Akonadi::ServerManager::NotRunning) {
                qCInfo(lcMain) << "Starting Akonadi";
                Akonadi::ServerManager::start();
            }
        };
        QObject::connect(Akonadi::ServerManager::self(), &Akonadi::ServerManager::stateChanged, &app,
                         [startAkonadi](Akonadi::ServerManager::State state) {
                             if (state == Akonadi::ServerManager::NotRunning) {
                                 QTimer::singleShot(AkonadiRestartDelayMs, startAkonadi);
                             }
                         });
        startAkonadi();
    }

    // Akonadi itself is stopped by the container's entrypoint after the
    // bridge exits (akonadictl stop), not here: the bridge may be restarted
    // on its own during development.
    int runningServers = readOnlyEndpoint ? 2 : 1;
    auto onServerStopped = [&runningServers, &app] {
        if (--runningServers == 0) {
            app.quit();
        }
    };
    QObject::connect(&server, &e39pim::GrpcServer::stopped, &app, onServerStopped);
    if (readOnlyEndpoint) {
        QObject::connect(&readOnlyEndpoint->server, &e39pim::GrpcServer::stopped, &app, onServerStopped);
    }
    watchTerminationSignals(&app, [&] {
        if (shuttingDown) {
            return;
        }
        shuttingDown = true;
        server.shutdown();
        if (readOnlyEndpoint) {
            readOnlyEndpoint->server.shutdown();
        }
    });

    return app.exec();
}

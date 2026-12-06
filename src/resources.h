// Creating and configuring Akonadi resources (accounts) without their
// desktop setup dialogs: every resource exports its settings (generated
// from its .kcfg) on D-Bus at /Settings, with a setter per setting
// (setPath, setDisplayName, ...) and save(). README "Accounts and OAuth".
#pragma once

#include <grpcpp/grpcpp.h>

#include <Akonadi/AgentInstance>

#include <QString>
#include <QVariantMap>

#include <functional>

namespace e39pim {

using ResourceDone = std::function<void(grpc::Status, Akonadi::AgentInstance)>;
// Runs between creating an instance and configuring it (e.g. storing its
// password, which needs the instance's ID); calls the function it's given
// when done.
using ResourcePrepare = std::function<void(const Akonadi::AgentInstance &, std::function<void(grpc::Status)>)>;
// Runs if configuring fails after `prepare` succeeded (e.g. removing the
// password that `prepare` wrote so it isn't orphaned in the keyring).
using ResourceCleanup = std::function<void(const QString &resourceId)>;

// Creates an instance of agent type `type` (e.g. "akonadi_ical_resource")
// named `name`, runs `prepare` if given, applies `settings` (setting name ->
// value, e.g. {"Path", "/data/x.ics"}), then calls done. On failure after
// the instance was created, it's removed again (and `cleanup` runs if
// `prepare` ran).
void createResource(const QString &type,
                    const QString &name,
                    const QVariantMap &settings,
                    ResourceDone done,
                    ResourcePrepare prepare = {},
                    ResourceCleanup cleanup = {});

// Applies settings to an existing resource, saves them and makes it reload
// them.
void configureResource(const Akonadi::AgentInstance &instance, const QVariantMap &settings, ResourceDone done);

// Applies settings and saves them, then restarts the resource instead of
// asking it to reload them: for settings a resource can't take back while
// running (the DAV resource keeps removed URLs, AKONADI_BUGS.md).
void configureResourceAndRestart(const Akonadi::AgentInstance &instance, const QVariantMap &settings, ResourceDone done);

// Restarts a resource (e.g. so it reads a new password or account), and
// calls done once the new process is on D-Bus. akonadi_control ignores
// restarts while a resource is busy, so this waits until it isn't, and
// aborts what it's doing if that takes too long.
void restartResource(const Akonadi::AgentInstance &instance, std::function<void(grpc::Status)> done);

// Reads one setting (e.g. "account" for the getter account()) of a running
// resource over D-Bus; invalid if it isn't running or has no such setting.
// Blocks for up to a few seconds.
QVariant resourceSetting(const Akonadi::AgentInstance &instance, const QString &getter);

// A resource's settings file (its kcfg settings), named after the agent's
// process (with Akonadi's instance namespace, if any); empty if it has none
// yet. For reading settings without asking the (maybe busy) resource.
QString resourceConfigFile(const QString &resourceId);

// Calls f once Akonadi::AgentManager knows every agent instance Akonadi has
// (right after Akonadi has started it may not yet), or with UNAVAILABLE
// after a while.
void whenAgentManagerReady(std::function<void(grpc::Status)> f);

// Development/tests: makes sure an iCal file resource named `name` for
// `path` exists (creating it if needed) and syncs it.
void ensureIcalResource(const QString &name, const QString &path, ResourceDone done);

} // namespace e39pim

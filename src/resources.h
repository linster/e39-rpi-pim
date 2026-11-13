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

// Creates an instance of agent type `type` (e.g. "akonadi_ical_resource")
// named `name`, applies `settings` (setting name -> value, e.g.
// {"Path", "/data/x.ics"}), then calls done. On failure after the instance
// was created, it's removed again.
void createResource(const QString &type, const QString &name, const QVariantMap &settings, ResourceDone done);

// Applies settings to an existing resource, saves them and makes it reload
// them.
void configureResource(const Akonadi::AgentInstance &instance, const QVariantMap &settings, ResourceDone done);

// Development/tests: makes sure an iCal file resource named `name` for
// `path` exists (creating it if needed) and syncs it.
void ensureIcalResource(const QString &name, const QString &path, ResourceDone done);

} // namespace e39pim

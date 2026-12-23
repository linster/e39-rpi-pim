#pragma once

#include "e39pim_api/v1/status.pb.h"

#include <QSet>
#include <QString>

namespace e39pim {

struct CompactLocalCacheOptions {
    QSet<qint64> evictItemIds;
    QSet<qint64> keepItemIds;
    bool evictDisabledFolders = true;
    bool tightenCachePolicy = true;
    bool runVacuum = true;
    bool evictAllUnprotected = false;
};

struct CompactLocalCacheOutcome {
    bool ok = false;
    QString errorMessage;
    v1::StorageStats before;
    v1::StorageStats after;
    qint64 bytesReclaimed = 0;
    qint64 partsEvicted = 0;
    qint64 filesRemoved = 0;
    bool vacuumRan = false;
    QString summary;
};

// Resolves Akonadi's local data directory (usually $XDG_DATA_HOME/akonadi).
QString resolveAkonadiDataDir();

// Measures local disk usage of akonadi.db, WAL/SHM, and file_db_data/.
v1::StorageStats measureAkonadiStorage(const QString &akonadiDir);

// Compacts Akonadi's local SQLite cache & file_db_data/ while Akonadi is stopped:
// evicts only PLD:HEAD & PLD:RFC822 parts (never PimItemTable or PLD:ENVELOPE,
// and never touching upstream IMAP/CalDAV/CardDAV servers).
CompactLocalCacheOutcome compactAkonadiStorage(const QString &akonadiDir,
                                               const CompactLocalCacheOptions &options);

} // namespace e39pim

#include "localstorage.h"

#include <QDir>
#include <QDirIterator>
#include <QFile>
#include <QFileInfo>
#include <QHash>
#include <QSqlDatabase>
#include <QSqlError>
#include <QSqlQuery>
#include <QStandardPaths>
#include <QUuid>

#include <algorithm>

namespace e39pim {

namespace {

qint64 fileSizeOrZero(const QString &path)
{
    QFileInfo fi(path);
    return fi.exists() && fi.isFile() ? fi.size() : 0;
}

QString formatMb(qint64 bytes)
{
    return QString::number(static_cast<double>(bytes) / (1024.0 * 1024.0), 'f', 1) + QStringLiteral(" MB");
}

} // namespace

QString resolveAkonadiDataDir()
{
    const QByteArray xdgData = qgetenv("XDG_DATA_HOME");
    if (!xdgData.isEmpty()) {
        return QDir(QString::fromLocal8Bit(xdgData)).filePath(QStringLiteral("akonadi"));
    }
    const QString base = QStandardPaths::writableLocation(QStandardPaths::GenericDataLocation);
    return QDir(base).filePath(QStringLiteral("akonadi"));
}

v1::StorageStats measureAkonadiStorage(const QString &akonadiDir)
{
    v1::StorageStats stats;
    stats.set_akonadi_data_dir(akonadiDir.toStdString());

    const QDir dir(akonadiDir);
    const qint64 dbBytes = fileSizeOrZero(dir.filePath(QStringLiteral("akonadi.db")));
    const qint64 walBytes = fileSizeOrZero(dir.filePath(QStringLiteral("akonadi.db-wal")))
        + fileSizeOrZero(dir.filePath(QStringLiteral("akonadi.db-shm")));

    qint64 fileDbBytes = 0;
    qint64 fileDbFiles = 0;
    const QString fileDbPath = dir.filePath(QStringLiteral("file_db_data"));
    if (QFileInfo::exists(fileDbPath)) {
        QDirIterator it(fileDbPath, QDir::Files, QDirIterator::Subdirectories);
        while (it.hasNext()) {
            it.next();
            fileDbBytes += it.fileInfo().size();
            ++fileDbFiles;
        }
    }

    stats.set_akonadi_db_bytes(dbBytes);
    stats.set_akonadi_wal_bytes(walBytes);
    stats.set_file_db_data_bytes(fileDbBytes);
    stats.set_file_db_data_files(fileDbFiles);
    stats.set_total_bytes(dbBytes + walBytes + fileDbBytes);
    return stats;
}

CompactLocalCacheOutcome compactAkonadiStorage(const QString &akonadiDir,
                                               const CompactLocalCacheOptions &options)
{
    CompactLocalCacheOutcome out;
    out.before = measureAkonadiStorage(akonadiDir);

    const QString dbPath = QDir(akonadiDir).filePath(QStringLiteral("akonadi.db"));
    if (!QFileInfo::exists(dbPath)) {
        out.errorMessage = QStringLiteral("Akonadi SQLite database not found at %1").arg(dbPath);
        out.after = out.before;
        return out;
    }

    const QString connName = QStringLiteral("e39pim_compact_%1").arg(QUuid::createUuid().toString(QUuid::WithoutBraces));
    QSet<QString> externalFilesToDelete;
    qint64 partsEvicted = 0;
    bool vacuumRan = false;

    {
        QSqlDatabase db = QSqlDatabase::addDatabase(QStringLiteral("QSQLITE"), connName);
        db.setDatabaseName(dbPath);
        db.setConnectOptions(QStringLiteral("QSQLITE_BUSY_TIMEOUT=30000"));
        if (!db.open()) {
            out.errorMessage = QStringLiteral("Failed to open Akonadi DB: %1").arg(db.lastError().text());
            QSqlDatabase::removeDatabase(connName);
            out.after = out.before;
            return out;
        }

        // 1. Identify PartTypeTable IDs for PLD:HEAD and PLD:RFC822 (NEVER PLD:ENVELOPE).
        QList<qint64> evictTypeIds;
        {
            QSqlQuery q(db);
            if (!q.exec(QStringLiteral("SELECT id FROM PartTypeTable WHERE ns = 'PLD' AND name IN ('HEAD', 'RFC822')"))) {
                out.errorMessage = QStringLiteral("Failed to query PartTypeTable: %1").arg(q.lastError().text());
                db.close();
            } else {
                while (q.next()) {
                    evictTypeIds.append(q.value(0).toLongLong());
                }
            }
        }

        if (out.errorMessage.isEmpty()) {
            // 2. Determine disabled collections if requested (enabled = 0 OR syncPref = 0).
            QSet<qint64> disabledCollections;
            if (options.evictDisabledFolders) {
                QSqlQuery q(db);
                if (q.exec(QStringLiteral("SELECT id FROM CollectionTable WHERE enabled = 0 OR syncPref = 0"))) {
                    while (q.next()) {
                        disabledCollections.insert(q.value(0).toLongLong());
                    }
                }
            }

            // 3. Collect PartTable IDs + external file names to evict (strictly skipping keepItemIds).
            QList<qint64> partIdsToDelete;
            if (!evictTypeIds.isEmpty()) {
                QStringList typeIn;
                for (qint64 tid : evictTypeIds) {
                    typeIn.append(QString::number(tid));
                }
                const QString sql = QStringLiteral(
                    "SELECT p.id, p.pimItemId, i.collectionId, p.storage, p.data "
                    "FROM PartTable p "
                    "JOIN PimItemTable i ON i.id = p.pimItemId "
                    "WHERE p.partTypeId IN (%1)").arg(typeIn.join(QLatin1Char(',')));

                QSqlQuery q(db);
                if (!q.exec(sql)) {
                    out.errorMessage = QStringLiteral("Failed to scan PartTable: %1").arg(q.lastError().text());
                } else {
                    while (q.next()) {
                        const qint64 partId = q.value(0).toLongLong();
                        const qint64 itemId = q.value(1).toLongLong();
                        const qint64 colId = q.value(2).toLongLong();
                        const int storage = q.value(3).toInt();

                        if (options.keepItemIds.contains(itemId)) {
                            continue;
                        }
                        const bool shouldEvict = options.evictAllUnprotected
                            || options.evictItemIds.contains(itemId)
                            || (options.evictDisabledFolders && disabledCollections.contains(colId));
                        if (!shouldEvict) {
                            continue;
                        }

                        partIdsToDelete.append(partId);
                        if (storage == 1) {
                            const QString fname = QString::fromUtf8(q.value(4).toByteArray()).trimmed();
                            if (!fname.isEmpty() && !fname.contains(QLatin1Char('/')) && !fname.contains(QLatin1Char('\\'))) {
                                externalFilesToDelete.insert(fname);
                            }
                        }
                    }
                }
            }

            // 4. Delete evicted PartTable rows in batches inside a single transaction.
            if (out.errorMessage.isEmpty()) {
                if (!db.transaction()) {
                    out.errorMessage = QStringLiteral("Failed to begin SQLite transaction: %1").arg(db.lastError().text());
                } else {
                    constexpr int kBatch = 500;
                    for (int i = 0; i < partIdsToDelete.size() && out.errorMessage.isEmpty(); i += kBatch) {
                        const int end = std::min<int>(i + kBatch, partIdsToDelete.size());
                        QStringList ids;
                        ids.reserve(end - i);
                        for (int j = i; j < end; ++j) {
                            ids.append(QString::number(partIdsToDelete[j]));
                        }
                        QSqlQuery del(db);
                        if (!del.exec(QStringLiteral("DELETE FROM PartTable WHERE id IN (%1)").arg(ids.join(QLatin1Char(','))))) {
                            out.errorMessage = QStringLiteral("Failed to delete PartTable rows: %1").arg(del.lastError().text());
                        } else {
                            partsEvicted += del.numRowsAffected();
                        }
                    }

                    if (out.errorMessage.isEmpty() && options.tightenCachePolicy) {
                        QSqlQuery cp(db);
                        cp.exec(QStringLiteral(
                            "UPDATE CollectionTable "
                            "SET cachePolicyLocalParts = 'ENVELOPE', cachePolicyCacheTimeout = 15 "
                            "WHERE cachePolicyLocalParts LIKE '%HEAD%'"));
                    }

                    if (out.errorMessage.isEmpty()) {
                        if (!db.commit()) {
                            out.errorMessage = QStringLiteral("Failed to commit compaction transaction: %1").arg(db.lastError().text());
                        }
                    } else {
                        db.rollback();
                    }
                }
            }

            // 5. Run SQLite VACUUM + WAL checkpoint outside the transaction.
            if (out.errorMessage.isEmpty() && options.runVacuum) {
                QSqlQuery vac(db);
                if (vac.exec(QStringLiteral("VACUUM"))) {
                    vacuumRan = true;
                    QSqlQuery ck(db);
                    ck.exec(QStringLiteral("PRAGMA wal_checkpoint(TRUNCATE)"));
                } else {
                    out.errorMessage = QStringLiteral("SQLite VACUUM failed: %1").arg(vac.lastError().text());
                }
            }
        }

        db.close();
    }
    QSqlDatabase::removeDatabase(connName);

    if (!out.errorMessage.isEmpty()) {
        out.after = measureAkonadiStorage(akonadiDir);
        return out;
    }

    // 6. Remove evicted external files from file_db_data/ (supports sharded file_db_data/<NN>/<name> layout).
    qint64 filesRemoved = 0;
    const QString fileDbPath = QDir(akonadiDir).filePath(QStringLiteral("file_db_data"));
    if (!externalFilesToDelete.isEmpty() && QFileInfo::exists(fileDbPath)) {
        QDirIterator it(fileDbPath, QDir::Files, QDirIterator::Subdirectories);
        while (it.hasNext()) {
            it.next();
            if (externalFilesToDelete.contains(it.fileName())) {
                if (QFile::remove(it.filePath())) {
                    ++filesRemoved;
                }
            }
        }
    }

    out.after = measureAkonadiStorage(akonadiDir);
    out.bytesReclaimed = std::max<qint64>(0, out.before.total_bytes() - out.after.total_bytes());
    out.partsEvicted = partsEvicted;
    out.filesRemoved = filesRemoved;
    out.vacuumRan = vacuumRan;
    out.ok = true;
    out.summary = QStringLiteral("Compacted Akonadi local cache: %1 -> %2 (reclaimed %3; %4 parts evicted, %5 files removed%6)")
                      .arg(formatMb(out.before.total_bytes()),
                           formatMb(out.after.total_bytes()),
                           formatMb(out.bytesReclaimed))
                      .arg(partsEvicted)
                      .arg(filesRemoved)
                      .arg(vacuumRan ? QStringLiteral(", VACUUM ok") : QString());
    return out;
}

} // namespace e39pim

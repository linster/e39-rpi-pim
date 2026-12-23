#include "localstorage.h"

#include <QDir>
#include <QFile>
#include <QSqlDatabase>
#include <QSqlQuery>
#include <QTemporaryDir>
#include <QTest>

class LocalStorageTest : public QObject
{
    Q_OBJECT

private Q_SLOTS:
    void compactsHeadAndRfc822WhilePreservingEnvelopesAndProtectedItems()
    {
        QTemporaryDir tmp;
        QVERIFY(tmp.isValid());

        const QString akonadiDir = tmp.filePath(QStringLiteral("akonadi"));
        QVERIFY(QDir().mkpath(akonadiDir + QStringLiteral("/file_db_data/42")));
        const QString dbPath = akonadiDir + QStringLiteral("/akonadi.db");

        // Create external payload files simulating Akonadi's sharded file_db_data/
        auto writePayloadFile = [&](const QString &name, int sizeBytes) {
            QFile f(akonadiDir + QStringLiteral("/file_db_data/42/") + name);
            QVERIFY(f.open(QIODevice::WriteOnly));
            f.write(QByteArray(sizeBytes, 'X'));
            f.close();
        };
        writePayloadFile(QStringLiteral("101_r0"), 64 * 1024); // eligible ingested item HEAD
        writePayloadFile(QStringLiteral("102_r0"), 64 * 1024); // protected dead-letter item HEAD
        writePayloadFile(QStringLiteral("201_r0"), 96 * 1024); // disabled folder item HEAD

        const QString connName = QStringLiteral("test_akonadi_setup");
        {
            QSqlDatabase db = QSqlDatabase::addDatabase(QStringLiteral("QSQLITE"), connName);
            db.setDatabaseName(dbPath);
            QVERIFY(db.open());

            QSqlQuery q(db);
            QVERIFY(q.exec(QStringLiteral(
                "CREATE TABLE CollectionTable ("
                "  id INTEGER PRIMARY KEY,"
                "  name TEXT,"
                "  enabled INTEGER,"
                "  syncPref INTEGER,"
                "  cachePolicyCacheTimeout INTEGER,"
                "  cachePolicyLocalParts TEXT"
                ")")));
            QVERIFY(q.exec(QStringLiteral(
                "CREATE TABLE PimItemTable ("
                "  id INTEGER PRIMARY KEY,"
                "  collectionId INTEGER"
                ")")));
            QVERIFY(q.exec(QStringLiteral(
                "CREATE TABLE PartTypeTable ("
                "  id INTEGER PRIMARY KEY,"
                "  ns TEXT,"
                "  name TEXT"
                ")")));
            QVERIFY(q.exec(QStringLiteral(
                "CREATE TABLE PartTable ("
                "  id INTEGER PRIMARY KEY,"
                "  pimItemId INTEGER,"
                "  partTypeId INTEGER,"
                "  data BLOB,"
                "  datasize INTEGER,"
                "  storage INTEGER"
                ")")));

            QVERIFY(q.exec(QStringLiteral("INSERT INTO CollectionTable VALUES (54, 'IMAP Account', 1, 2, 60, 'ENVELOPE HEAD')")));
            QVERIFY(q.exec(QStringLiteral("INSERT INTO CollectionTable VALUES (63, 'Redfin', 1, 2, -1, NULL)")));
            QVERIFY(q.exec(QStringLiteral("INSERT INTO CollectionTable VALUES (82, 'INBOX', 0, 0, -1, NULL)")));

            QVERIFY(q.exec(QStringLiteral("INSERT INTO PartTypeTable VALUES (1, 'PLD', 'ENVELOPE')")));
            QVERIFY(q.exec(QStringLiteral("INSERT INTO PartTypeTable VALUES (2, 'PLD', 'RFC822')")));
            QVERIFY(q.exec(QStringLiteral("INSERT INTO PartTypeTable VALUES (5, 'PLD', 'HEAD')")));

            QVERIFY(q.exec(QStringLiteral("INSERT INTO PimItemTable VALUES (101, 63)"))); // ingested Redfin
            QVERIFY(q.exec(QStringLiteral("INSERT INTO PimItemTable VALUES (102, 63)"))); // PARSE_ERROR Redfin
            QVERIFY(q.exec(QStringLiteral("INSERT INTO PimItemTable VALUES (201, 82)"))); // disabled INBOX

            // Inline envelopes (must ALL survive!)
            QVERIFY(q.exec(QStringLiteral("INSERT INTO PartTable VALUES (1, 101, 1, 'env-101', 7, 0)")));
            QVERIFY(q.exec(QStringLiteral("INSERT INTO PartTable VALUES (2, 102, 1, 'env-102', 7, 0)")));
            QVERIFY(q.exec(QStringLiteral("INSERT INTO PartTable VALUES (3, 201, 1, 'env-201', 7, 0)")));

            // External HEAD files
            QVERIFY(q.exec(QStringLiteral("INSERT INTO PartTable VALUES (4, 101, 5, '101_r0', 65536, 1)")));
            QVERIFY(q.exec(QStringLiteral("INSERT INTO PartTable VALUES (5, 102, 5, '102_r0', 65536, 1)")));
            QVERIFY(q.exec(QStringLiteral("INSERT INTO PartTable VALUES (6, 201, 5, '201_r0', 98304, 1)")));

            // Large inline RFC822 bodies (101 should be evicted, 102 must be kept!)
            const QByteArray bigBody(128 * 1024, 'H');
            q.prepare(QStringLiteral("INSERT INTO PartTable VALUES (?, ?, 2, ?, ?, 0)"));
            q.addBindValue(7);
            q.addBindValue(101);
            q.addBindValue(bigBody);
            q.addBindValue(bigBody.size());
            QVERIFY(q.exec());

            q.prepare(QStringLiteral("INSERT INTO PartTable VALUES (?, ?, 2, ?, ?, 0)"));
            q.addBindValue(8);
            q.addBindValue(102);
            q.addBindValue(bigBody);
            q.addBindValue(bigBody.size());
            QVERIFY(q.exec());

            db.close();
        }
        QSqlDatabase::removeDatabase(connName);

        const auto before = e39pim::measureAkonadiStorage(akonadiDir);
        QCOMPARE(before.file_db_data_files(), 3);
        QVERIFY(before.file_db_data_bytes() == (64 + 64 + 96) * 1024);

        e39pim::CompactLocalCacheOptions opts;
        opts.evictItemIds = {101, 102}; // Even if caller accidentally included 102, keepItemIds MUST win!
        opts.keepItemIds = {102};
        opts.evictDisabledFolders = true;
        opts.tightenCachePolicy = true;
        opts.runVacuum = true;

        const auto outcome = e39pim::compactAkonadiStorage(akonadiDir, opts);
        QVERIFY2(outcome.ok, qPrintable(outcome.errorMessage));
        QCOMPARE(outcome.partsEvicted, 3); // 101 HEAD, 101 RFC822, 201 HEAD
        QCOMPARE(outcome.filesRemoved, 2); // 101_r0, 201_r0
        QVERIFY(outcome.vacuumRan);
        QVERIFY(outcome.bytesReclaimed > 200 * 1024);
        QCOMPARE(outcome.after.file_db_data_files(), 1);
        QVERIFY(!QFile::exists(akonadiDir + QStringLiteral("/file_db_data/42/101_r0")));
        QVERIFY(QFile::exists(akonadiDir + QStringLiteral("/file_db_data/42/102_r0")));
        QVERIFY(!QFile::exists(akonadiDir + QStringLiteral("/file_db_data/42/201_r0")));

        // Verify PimItemTable, ALL PLD:ENVELOPE parts, 102's RFC822, and tightened CachePolicy!
        const QString checkConn = QStringLiteral("test_akonadi_verify");
        {
            QSqlDatabase db = QSqlDatabase::addDatabase(QStringLiteral("QSQLITE"), checkConn);
            db.setDatabaseName(dbPath);
            QVERIFY(db.open());

            QSqlQuery q(db);
            QVERIFY(q.exec(QStringLiteral("SELECT COUNT(*) FROM PimItemTable")));
            QVERIFY(q.next());
            QCOMPARE(q.value(0).toInt(), 3);

            QVERIFY(q.exec(QStringLiteral("SELECT COUNT(*) FROM PartTable WHERE partTypeId = 1")));
            QVERIFY(q.next());
            QCOMPARE(q.value(0).toInt(), 3);

            QVERIFY(q.exec(QStringLiteral("SELECT COUNT(*) FROM PartTable WHERE pimItemId = 102 AND partTypeId IN (2, 5)")));
            QVERIFY(q.next());
            QCOMPARE(q.value(0).toInt(), 2);

            QVERIFY(q.exec(QStringLiteral("SELECT cachePolicyLocalParts, cachePolicyCacheTimeout FROM CollectionTable WHERE id = 54")));
            QVERIFY(q.next());
            QCOMPARE(q.value(0).toString(), QStringLiteral("ENVELOPE"));
            QCOMPARE(q.value(1).toInt(), 15);

            db.close();
        }
        QSqlDatabase::removeDatabase(checkConn);
    }
};

QTEST_MAIN(LocalStorageTest)
#include "localstorage_test.moc"

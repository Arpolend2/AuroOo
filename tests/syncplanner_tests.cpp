#include "syncplanner.h"
#include "sharedsnapshot.h"
#include "sharedstate.h"

#include <QDir>
#include <QBuffer>
#include <QCryptographicHash>
#include <QFile>
#include <QMimeDatabase>
#include <QTemporaryDir>
#include <QtTest>

#ifdef Q_OS_UNIX
#include <fcntl.h>
#include <sys/stat.h>
#include <unistd.h>
#endif

using namespace SyncPlanner;

class SyncPlannerTests : public QObject
{
    Q_OBJECT

private slots:
    void classification_data()
    {
        QTest::addColumn<bool>("hadBase");
        QTest::addColumn<bool>("materialized");
        QTest::addColumn<bool>("remotePresent");
        QTest::addColumn<QByteArray>("remoteEtag");
        QTest::addColumn<int>("localKind");
        QTest::addColumn<QByteArray>("localHash");
        QTest::addColumn<int>("expected");

        QTest::newRow("remote addition") << false << false << true << QByteArray("\"a\"")
            << int(Missing) << QByteArray() << int(CreatePlaceholder);
        QTest::newRow("existing placeholder") << false << false << true << QByteArray("\"a\"")
            << int(Placeholder) << QByteArray("x") << int(AdoptPlaceholder);
        QTest::newRow("new remote without etag") << false << false << true << QByteArray()
            << int(Missing) << QByteArray() << int(Conflict);
        QTest::newRow("new remote with weak etag") << false << false << true
            << QByteArray("W/\"a\"") << int(Missing) << QByteArray() << int(Conflict);
        QTest::newRow("new remote with malformed etag") << false << false << true
            << QByteArray("a") << int(Missing) << QByteArray() << int(Conflict);
        QTest::newRow("local addition") << false << false << false << QByteArray()
            << int(File) << QByteArray("x") << int(Upload);
        QTest::newRow("independent additions") << false << false << true << QByteArray("\"a\"")
            << int(File) << QByteArray("x") << int(PreserveBothAfterConflict);
        QTest::newRow("unchanged file") << true << true << true << QByteArray("\"a\"")
            << int(File) << QByteArray("x") << -1;
        QTest::newRow("remote modification") << true << true << true << QByteArray("\"b\"")
            << int(File) << QByteArray("x") << int(Download);
        QTest::newRow("local modification") << true << true << true << QByteArray("\"a\"")
            << int(File) << QByteArray("y") << int(Upload);
        QTest::newRow("both modified") << true << true << true << QByteArray("\"b\"")
            << int(File) << QByteArray("y") << int(PreserveBothAfterConflict);
        QTest::newRow("placeholder replaced by file and remote modified")
            << true << false << true << QByteArray("\"b\"")
            << int(File) << QByteArray("y") << int(PreserveBothAfterConflict);
        QTest::newRow("remote deletion") << true << true << false << QByteArray()
            << int(File) << QByteArray("x") << int(DeleteLocal);
        QTest::newRow("local deletion") << true << true << true << QByteArray("\"a\"")
            << int(Missing) << QByteArray() << int(DeleteRemote);
        QTest::newRow("deletion and modification") << true << true << false << QByteArray()
            << int(File) << QByteArray("y") << int(RestoreLocalAfterConflict);
        QTest::newRow("local deletion and remote modification") << true << true << true
            << QByteArray("\"b\"") << int(Missing) << QByteArray() << int(RestoreRemoteAfterConflict);
        QTest::newRow("both deleted") << true << true << false << QByteArray()
            << int(Missing) << QByteArray() << int(RemoveMissingRecord);
        QTest::newRow("remote changed placeholder") << true << false << true << QByteArray("\"b\"")
            << int(Placeholder) << QByteArray("x") << int(UpdatePlaceholder);
        QTest::newRow("modified placeholder") << true << false << true << QByteArray("\"a\"")
            << int(Placeholder) << QByteArray("y") << int(Conflict);
        QTest::newRow("placeholder deleted") << true << false << true << QByteArray("\"a\"")
            << int(Missing) << QByteArray() << int(DeleteRemote);
        QTest::newRow("unverifiable remote") << true << true << true << QByteArray()
            << int(File) << QByteArray("x") << int(Conflict);
        QTest::newRow("weak remote etag") << true << true << true << QByteArray("W/\"a\"")
            << int(File) << QByteArray("x") << int(Conflict);
        QTest::newRow("unreadable local file") << true << true << true << QByteArray("\"a\"")
            << int(File) << QByteArray() << int(Conflict);
    }

    void classification()
    {
        QFETCH(bool, hadBase);
        QFETCH(bool, materialized);
        QFETCH(bool, remotePresent);
        QFETCH(QByteArray, remoteEtag);
        QFETCH(int, localKind);
        QFETCH(QByteArray, localHash);
        QFETCH(int, expected);

        const QString path = QStringLiteral("folder/file.txt");
        QMap<QString, Baseline> baseline;
        QMap<QString, Remote> remote;
        QMap<QString, Local> local;
        if (hadBase) {
            Baseline value;
            value.materialized = materialized;
            value.etag = "\"a\"";
            value.hash = "x";
            baseline.insert(path, value);
        }
        if (remotePresent)
            remote.insert(path, Remote{remoteEtag});
        if (localKind != Missing) {
            Local value;
            value.kind = static_cast<LocalKind>(localKind);
            value.hash = localHash;
            local.insert(path, value);
        }
        const QVector<Change> changes = compare(baseline, remote, local);
        if (expected < 0) {
            QVERIFY(changes.isEmpty());
        } else {
            QCOMPARE(changes.size(), 1);
            QCOMPARE(changes.first().path, path);
            QCOMPARE(int(changes.first().action), expected);
        }
    }

    void scansFilesAndPlaceholders()
    {
        QTemporaryDir root;
        QVERIFY(root.isValid());
        QVERIFY(QDir(root.path()).mkdir(QStringLiteral("folder")));
        QFile file(QDir(root.path()).filePath(QStringLiteral("folder/local.txt")));
        QVERIFY(file.open(QIODevice::WriteOnly));
        QCOMPARE(file.write("local"), qint64(5));
        file.close();
        QFile placeholder(QDir(root.path()).filePath(QStringLiteral("folder/remote.txt.aurooo")));
        QVERIFY(placeholder.open(QIODevice::WriteOnly));
        const QByteArray body = QByteArray("\0AUROOO\1", 8)
            + R"({"format":"aurooo-placeholder-v1","account":"acct","path":"folder/remote.txt"})";
        QCOMPARE(QMimeDatabase().mimeTypeForData(body).name(),
                 QStringLiteral("application/octet-stream"));
        QCOMPARE(placeholder.write(body), qint64(body.size()));
        placeholder.close();
        QMap<QString, Local> files;
        QSet<QString> dirs;
        QString error;
        QVERIFY2(SharedSnapshot::scan(root.path(), QStringLiteral("acct"),
                                      &files, &dirs, &error), qPrintable(error));
        QVERIFY(dirs.contains(QStringLiteral("folder")));
        QCOMPARE(files.value(QStringLiteral("folder/local.txt")).kind, File);
        QCOMPARE(files.value(QStringLiteral("folder/remote.txt")).kind, Placeholder);
        QVERIFY(!files.value(QStringLiteral("folder/local.txt")).hash.isEmpty());
    }

    void selectsOnlySafeSmallNeighbors()
    {
        QMap<QString, Baseline> baseline;
        QMap<QString, Remote> remote;
        QMap<QString, Local> local;
        const QStringList paths = {
            QStringLiteral("dir/selected"), QStringLiteral("dir/exact"),
            QStringLiteral("dir/too-large"), QStringLiteral("dir/unknown"),
            QStringLiteral("dir/changed"), QStringLiteral("dir/sub/nested"),
            QStringLiteral("another")
        };
        for (const QString &path : paths) {
            Baseline base;
            base.etag = "\"v1\"";
            base.hash = "hash";
            baseline.insert(path, base);
            Remote item("\"v1\"");
            item.sizeKnown = true;
            item.size = 10;
            remote.insert(path, item);
            Local device;
            device.kind = Placeholder;
            device.hash = "hash";
            local.insert(path, device);
        }
        remote[QStringLiteral("dir/selected")].size = 10ULL * 1024 * 1024;
        remote[QStringLiteral("dir/exact")].size = 5ULL * 1024 * 1024;
        remote[QStringLiteral("dir/too-large")].size = 5ULL * 1024 * 1024 + 1;
        remote[QStringLiteral("dir/unknown")].sizeKnown = false;
        remote[QStringLiteral("dir/changed")].etag = "\"v2\"";
        const QStringList expected{QStringLiteral("dir/selected"), QStringLiteral("dir/exact")};
        QCOMPARE(placeholderDownloads(QStringLiteral("dir/selected"), baseline, remote, local),
                 expected);
        local[QStringLiteral("dir/selected")].hash = "edited";
        QVERIFY(placeholderDownloads(QStringLiteral("dir/selected"), baseline, remote, local)
                    .isEmpty());
    }

    void rejectsTamperedPlaceholderAndPreservesPreviousSnapshot()
    {
        QTemporaryDir root;
        QVERIFY(root.isValid());
        QFile file(QDir(root.path()).filePath(QStringLiteral("remote.aurooo")));
        QVERIFY(file.open(QIODevice::WriteOnly));
        file.write(QByteArray("\0AUROOO\1", 8)
                   + R"({"format":"aurooo-placeholder-v1","account":"other","path":"remote"})");
        file.close();
        QMap<QString, Local> files;
        files.insert(QStringLiteral("previous"), Local());
        QSet<QString> dirs;
        dirs.insert(QStringLiteral("previous"));
        QString error;
        QVERIFY(!SharedSnapshot::scan(root.path(), QStringLiteral("acct"),
                                      &files, &dirs, &error));
        QVERIFY(!error.isEmpty());
        QVERIFY(files.contains(QStringLiteral("previous")));
        QVERIFY(dirs.contains(QStringLiteral("previous")));
    }

    void rejectsCollidingNames()
    {
        QTemporaryDir root;
        QVERIFY(root.isValid());
        QFile file(QDir(root.path()).filePath(QStringLiteral("remote")));
        QVERIFY(file.open(QIODevice::WriteOnly));
        file.close();
        QFile placeholder(QDir(root.path()).filePath(QStringLiteral("remote.aurooo")));
        QVERIFY(placeholder.open(QIODevice::WriteOnly));
        placeholder.write(QByteArray("\0AUROOO\1", 8)
                          + R"({"format":"aurooo-placeholder-v1","account":"acct","path":"remote"})");
        placeholder.close();
        QMap<QString, Local> files;
        QSet<QString> dirs;
        QString error;
        QVERIFY(!SharedSnapshot::scan(root.path(), QStringLiteral("acct"),
                                      &files, &dirs, &error));
        QVERIFY(!error.isEmpty());
    }

    void rejectsPlaceholderWithoutBinaryMarker()
    {
        QTemporaryDir root;
        QVERIFY(root.isValid());
        QFile file(QDir(root.path()).filePath(QStringLiteral("remote.aurooo")));
        QVERIFY(file.open(QIODevice::WriteOnly));
        file.write(R"({"format":"aurooo-placeholder-v1","account":"acct","path":"remote"})");
        file.close();
        QMap<QString, Local> files;
        QSet<QString> dirs;
        QString error;
        QVERIFY(!SharedSnapshot::scan(root.path(), QStringLiteral("acct"),
                                      &files, &dirs, &error));
        QVERIFY(!error.isEmpty());
    }

#ifdef Q_OS_UNIX
    void createsDirectoriesWithoutFollowingLinks()
    {
        QTemporaryDir root;
        QTemporaryDir outside;
        QVERIFY(root.isValid());
        QVERIFY(outside.isValid());
        QString error;
        QVERIFY2(SharedSnapshot::createDirectory(root.path(), QStringLiteral("folder"), &error),
                 qPrintable(error));
        QVERIFY2(SharedSnapshot::createDirectory(root.path(), QStringLiteral("folder/child"), &error),
                 qPrintable(error));
        QVERIFY(!SharedSnapshot::createDirectory(root.path(), QStringLiteral("folder"), &error));
        QVERIFY(QFile::link(outside.path(), QDir(root.path()).filePath(QStringLiteral("link"))));
        QVERIFY(!SharedSnapshot::createDirectory(root.path(), QStringLiteral("link/child"), &error));
        QVERIFY(!QFileInfo::exists(QDir(outside.path()).filePath(QStringLiteral("child"))));
    }

    void createsBinaryPlaceholderWithoutOverwriting()
    {
        QTemporaryDir root;
        QVERIFY(root.isValid());
        QVERIFY(QDir(root.path()).mkdir(QStringLiteral("folder")));
        QByteArray hash;
        QString error;
        QVERIFY2(SharedSnapshot::createPlaceholder(root.path(), QStringLiteral("acct"),
                    QStringLiteral("folder/file.txt"), root.path(), &hash, &error), qPrintable(error));
        QCOMPARE(hash.size(), 64);
        QMap<QString, Local> files;
        QSet<QString> dirs;
        QVERIFY2(SharedSnapshot::scan(root.path(), QStringLiteral("acct"),
                                      &files, &dirs, &error), qPrintable(error));
        QCOMPARE(files.value(QStringLiteral("folder/file.txt")).kind, Placeholder);
        QCOMPARE(files.value(QStringLiteral("folder/file.txt")).hash, hash);
        QVERIFY(!SharedSnapshot::createPlaceholder(root.path(), QStringLiteral("acct"),
                    QStringLiteral("folder/file.txt"), root.path(), &hash, &error));
        QVERIFY(!error.isEmpty());
        QVERIFY(!SharedSnapshot::createPlaceholder(root.path(), QStringLiteral("acct"),
                    QStringLiteral("../escape"), root.path(), &hash, &error));
    }

    void rejectsPlaceholderThroughSymlinkedFolder()
    {
        QTemporaryDir root;
        QTemporaryDir outside;
        QVERIFY(root.isValid());
        QVERIFY(outside.isValid());
        QVERIFY(QFile::link(outside.path(), QDir(root.path()).filePath(QStringLiteral("link"))));
        QByteArray hash;
        QString error;
        QVERIFY(!SharedSnapshot::createPlaceholder(root.path(), QStringLiteral("acct"),
                    QStringLiteral("link/file"), root.path(), &hash, &error));
        QVERIFY(!QFileInfo::exists(QDir(outside.path()).filePath(QStringLiteral("file.aurooo"))));
    }

    void resolvesOnlyAccountOwnedPlaceholdersInsideSharedRoot()
    {
        QTemporaryDir root;
        QTemporaryDir outside;
        QVERIFY(root.isValid());
        QVERIFY(outside.isValid());
        QVERIFY(QDir(root.path()).mkdir(QStringLiteral("folder")));
        QByteArray expectedHash;
        QString error;
        QVERIFY(SharedSnapshot::createPlaceholder(root.path(), QStringLiteral("acct"),
                    QStringLiteral("folder/file.txt"), root.path(), &expectedHash, &error));
        const QString marker = QDir(root.path()).filePath(QStringLiteral("folder/file.txt.aurooo"));
        QString path;
        QByteArray hash;
        QVERIFY2(SharedSnapshot::resolvePlaceholder(root.path(), QStringLiteral("acct"),
                    marker, &path, &hash, &error), qPrintable(error));
        QCOMPARE(path, QStringLiteral("folder/file.txt"));
        QCOMPARE(hash, expectedHash);
        QVERIFY(!SharedSnapshot::resolvePlaceholder(root.path(), QStringLiteral("other"),
                     marker, &path, &hash, &error));
        QVERIFY(!SharedSnapshot::resolvePlaceholder(root.path(), QStringLiteral("acct"),
                     QDir(outside.path()).filePath(QStringLiteral("file.aurooo")),
                     &path, &hash, &error));
        QVERIFY(QFile::link(QDir(root.path()).filePath(QStringLiteral("folder")),
                            QDir(root.path()).filePath(QStringLiteral("link"))));
        QVERIFY(!SharedSnapshot::resolvePlaceholder(root.path(), QStringLiteral("acct"),
                     QDir(root.path()).filePath(QStringLiteral("link/file.txt.aurooo")),
                     &path, &hash, &error));
        const QString copied = QDir(root.path()).filePath(QStringLiteral("folder/other.aurooo"));
        QVERIFY(QFile::copy(marker, copied));
        QVERIFY(!SharedSnapshot::resolvePlaceholder(root.path(), QStringLiteral("acct"),
                     copied, &path, &hash, &error));
    }

    void rejectsNamesNotRepresentableInSyncState()
    {
        QTemporaryDir root;
        QVERIFY(root.isValid());
        QFile file(QDir(root.path()).filePath(QStringLiteral("name\\part")));
        QVERIFY(file.open(QIODevice::WriteOnly));
        file.close();
        QMap<QString, Local> files;
        QSet<QString> dirs;
        QString error;
        QVERIFY(!SharedSnapshot::scan(root.path(), QStringLiteral("acct"),
                                      &files, &dirs, &error));
        QVERIFY(!error.isEmpty());
    }

    void rejectsNonregularItemsAndUndecodableNames()
    {
        QTemporaryDir root;
        QVERIFY(root.isValid());
        const QByteArray fifo = QFile::encodeName(QDir(root.path()).filePath(QStringLiteral("pipe")));
        QCOMPARE(::mkfifo(fifo.constData(), 0600), 0);
        QMap<QString, Local> files;
        QSet<QString> dirs;
        QString error;
        QVERIFY(!SharedSnapshot::scan(root.path(), QStringLiteral("acct"),
                                      &files, &dirs, &error));
        QVERIFY(!error.isEmpty());
        QCOMPARE(::unlink(fifo.constData()), 0);
        const QByteArray name = QFile::encodeName(root.path()) + QByteArray("/\xff", 2);
        const int fd = ::open(name.constData(), O_WRONLY | O_CREAT | O_EXCL, 0600);
        QVERIFY(fd >= 0);
        ::close(fd);
        QVERIFY(!SharedSnapshot::scan(root.path(), QStringLiteral("acct"),
                                      &files, &dirs, &error));
        QVERIFY(!error.isEmpty());
        QCOMPARE(::unlink(name.constData()), 0);
    }

    void copiesOnlyTheReviewedLocalFile()
    {
        QTemporaryDir root;
        QTemporaryDir outside;
        QVERIFY(root.isValid());
        QVERIFY(outside.isValid());
        QVERIFY(QDir(root.path()).mkdir(QStringLiteral("folder")));
        QFile source(QDir(root.path()).filePath(QStringLiteral("folder/file.txt")));
        QVERIFY(source.open(QIODevice::WriteOnly));
        QCOMPARE(source.write("contents"), qint64(8));
        source.close();
        const QByteArray hash = QCryptographicHash::hash("contents",
            QCryptographicHash::Sha256).toHex();
        QByteArray data;
        QBuffer output(&data);
        QVERIFY(output.open(QIODevice::WriteOnly));
        QString error;
        QVERIFY2(SharedSnapshot::copyVerifiedFile(root.path(), QStringLiteral("folder/file.txt"),
                                                  hash, &output, &error), qPrintable(error));
        QCOMPARE(data, QByteArray("contents"));
        QVERIFY(!SharedSnapshot::copyVerifiedFile(root.path(), QStringLiteral("folder/file.txt"),
                                                   QByteArray("wrong"), &output, &error));
        QVERIFY(QFile::link(outside.path(), QDir(root.path()).filePath(QStringLiteral("link"))));
        QVERIFY(!SharedSnapshot::copyVerifiedFile(root.path(), QStringLiteral("link/file.txt"),
                                                   hash, &output, &error));
    }

    void quarantinesWithoutOverwritingOrDiscardingChanges()
    {
        QTemporaryDir root;
        QTemporaryDir backup;
        QVERIFY(root.isValid());
        QVERIFY(backup.isValid());
        const QString path = QDir(root.path()).filePath(QStringLiteral("file.txt"));
        QFile source(path);
        QVERIFY(source.open(QIODevice::WriteOnly));
        QCOMPARE(source.write("contents"), qint64(8));
        source.close();
        const QByteArray hash = QCryptographicHash::hash("contents",
            QCryptographicHash::Sha256).toHex();
        QString error;
        QVERIFY(!SharedSnapshot::quarantineFile(root.path(), QStringLiteral("file.txt"),
                                                QByteArray("wrong"), backup.path(),
                                                QStringLiteral("saved"), &error));
        QVERIFY(QFileInfo::exists(path));
        QFile existing(QDir(backup.path()).filePath(QStringLiteral("saved")));
        QVERIFY(existing.open(QIODevice::WriteOnly));
        QCOMPARE(existing.write("existing"), qint64(8));
        existing.close();
        QVERIFY(!SharedSnapshot::quarantineFile(root.path(), QStringLiteral("file.txt"),
                                                hash, backup.path(), QStringLiteral("saved"), &error));
        QVERIFY(QFileInfo::exists(path));
        QVERIFY(existing.open(QIODevice::ReadOnly));
        QCOMPARE(existing.readAll(), QByteArray("existing"));
        existing.close();
        QVERIFY2(SharedSnapshot::quarantineFile(root.path(), QStringLiteral("file.txt"),
                                                 hash, backup.path(), QStringLiteral("other"), &error),
                 qPrintable(error));
        QVERIFY(!QFileInfo::exists(path));
        QFile moved(QDir(backup.path()).filePath(QStringLiteral("other")));
        QVERIFY(moved.open(QIODevice::ReadOnly));
        QCOMPARE(moved.readAll(), QByteArray("contents"));
    }

#endif

    void rejectsSymlinks()
    {
        QTemporaryDir root;
        QTemporaryDir outside;
        QVERIFY(root.isValid());
        QVERIFY(outside.isValid());
        QFile external(QDir(outside.path()).filePath(QStringLiteral("external.txt")));
        QVERIFY(external.open(QIODevice::WriteOnly));
        external.write("outside");
        external.close();
        const QString link = QDir(root.path()).filePath(QStringLiteral("link"));
        QVERIFY(QFile::link(external.fileName(), link));
        QMap<QString, Local> files;
        QSet<QString> dirs;
        QString error;
        QVERIFY(!SharedSnapshot::scan(root.path(), QStringLiteral("acct"),
                                      &files, &dirs, &error));
        QVERIFY(!error.isEmpty());
    }

    void syncStateRoundTrip()
    {
        QTemporaryDir root;
        QVERIFY(root.isValid());
        const QString path = QDir(root.path()).filePath(QStringLiteral("state.json"));
        SharedState::State input;
        Baseline item;
        item.materialized = true;
        item.etag = "\"v1\"";
        item.hash = QByteArray(64, 'a');
        input.files.insert(QStringLiteral("folder/file.txt"), item);
        input.directories.insert(QStringLiteral("folder"));
        QString error;
        QVERIFY2(SharedState::save(path, QStringLiteral("acct"), input, &error),
                 qPrintable(error));
        SharedState::State output;
        QCOMPARE(SharedState::load(path, QStringLiteral("acct"), &output, &error),
                 SharedState::Loaded);
        QCOMPARE(output.files.value(QStringLiteral("folder/file.txt")).etag, item.etag);
        QCOMPARE(output.files.value(QStringLiteral("folder/file.txt")).hash, item.hash);
        QVERIFY(output.directories.contains(QStringLiteral("folder")));
        QCOMPARE(SharedState::load(path, QStringLiteral("other"), &output, &error),
                 SharedState::Invalid);
        QVERIFY(!error.isEmpty());
    }

    void linkedPublicationNeverOverwritesExistingFile()
    {
        QTemporaryDir root;
        const QString recovery = QDir(root.path()).filePath(QStringLiteral("private"));
        const QString shared = QDir(root.path()).filePath(QStringLiteral("shared"));
        QVERIFY(QDir().mkpath(recovery));
        QVERIFY(QDir().mkpath(shared));
        QFile staged(QDir(recovery).filePath(QStringLiteral("stage")));
        QVERIFY(staged.open(QIODevice::WriteOnly));
        QCOMPARE(staged.write("new"), qint64(3));
        staged.close();
        const QByteArray hash = QCryptographicHash::hash("new", QCryptographicHash::Sha256).toHex();
        QFile existing(QDir(shared).filePath(QStringLiteral("file")));
        QVERIFY(existing.open(QIODevice::WriteOnly));
        QCOMPARE(existing.write("old"), qint64(3));
        existing.close();
        QString error;
        QVERIFY(!SharedSnapshot::linkVerifiedFile(recovery, QStringLiteral("stage"), shared,
                                                   QStringLiteral("other"), QByteArray("wrong"), &error));
        QVERIFY(!QFileInfo::exists(QDir(shared).filePath(QStringLiteral("other"))));
        QVERIFY(!SharedSnapshot::linkVerifiedFile(recovery, QStringLiteral("stage"), shared,
                                                   QStringLiteral("file"), hash, &error));
        QVERIFY(existing.open(QIODevice::ReadOnly));
        QCOMPARE(existing.readAll(), QByteArray("old"));
        existing.close();
        QVERIFY(existing.remove());
        QVERIFY2(SharedSnapshot::linkVerifiedFile(recovery, QStringLiteral("stage"), shared,
                                                    QStringLiteral("file"), hash, &error),
                 qPrintable(error));
        QVERIFY(existing.open(QIODevice::ReadOnly));
        QCOMPARE(existing.readAll(), QByteArray("new"));
    }

    void rejectsUnsafeSyncState()
    {
        QTemporaryDir root;
        QVERIFY(root.isValid());
        const QString path = QDir(root.path()).filePath(QStringLiteral("state.json"));
        SharedState::State state;
        Baseline item;
        item.etag = "\"v1\"";
        item.hash = QByteArray(64, 'a');
        state.files.insert(QStringLiteral("../outside"), item);
        QString error;
        QVERIFY(!SharedState::save(path, QStringLiteral("acct"), state, &error));
        QVERIFY(!error.isEmpty());
        QVERIFY(!QFile::exists(path));
        state.files.clear();
        state.files.insert(QStringLiteral("missing/file.txt"), item);
        QVERIFY(!SharedState::save(path, QStringLiteral("acct"), state, &error));
        QVERIFY(!error.isEmpty());
    }

    void removalJournalRejectsWrongAccountAndUnsafePaths()
    {
        QTemporaryDir root;
        const QString path = QDir(root.path()).filePath(QStringLiteral("removal.json"));
        SharedState::PendingRemoval pending;
        pending.path = QStringLiteral("folder/file.txt");
        pending.backupName = QStringLiteral("backup");
        pending.baseline.materialized = true;
        pending.baseline.etag = "\"v1\"";
        pending.baseline.hash = QByteArray(64, 'a');
        QString error;
        QVERIFY2(SharedState::savePendingRemoval(path, QStringLiteral("acct"), pending, &error),
                 qPrintable(error));
        SharedState::PendingRemoval loaded;
        QCOMPARE(SharedState::loadPendingRemoval(path, QStringLiteral("acct"), &loaded, &error),
                 SharedState::Loaded);
        QCOMPARE(loaded.path, pending.path);
        QCOMPARE(loaded.backupName, pending.backupName);
        QCOMPARE(loaded.baseline.hash, pending.baseline.hash);
        QCOMPARE(SharedState::loadPendingRemoval(path, QStringLiteral("other"), &loaded, &error),
                 SharedState::Invalid);
        pending.path = QStringLiteral("../outside");
        QVERIFY(!SharedState::savePendingRemoval(path, QStringLiteral("acct"), pending, &error));
        pending.path = QStringLiteral("safe");
        pending.backupName = QStringLiteral("../outside");
        QVERIFY(!SharedState::savePendingRemoval(path, QStringLiteral("acct"), pending, &error));
    }

    void directoryDeletionProtectsChangedChildren()
    {
        QSet<QString> baseline;
        baseline.insert(QStringLiteral("folder"));
        QMap<QString, Remote> remote;
        remote.insert(QStringLiteral("folder"), Remote{"\"etag\""});
        QSet<QString> local;
        QVector<Change> files;
        files.append(Change{QStringLiteral("folder/changed.txt"), Conflict,
                            "\"new\"", QByteArray()});
        QVector<Change> changes = compareDirectories(baseline, remote, local, files);
        QCOMPARE(changes.size(), 1);
        QCOMPARE(changes.first().action, Conflict);
        files[0].action = DeleteRemote;
        changes = compareDirectories(baseline, remote, local, files);
        QCOMPARE(changes.first().action, DeleteRemoteDirectory);
        remote[QStringLiteral("folder")].etag.clear();
        changes = compareDirectories(baseline, remote, local, files);
        QCOMPARE(changes.first().action, DeleteRemoteDirectory);
    }

    void directoryDeletionProtectsNewSubdirectories()
    {
        QSet<QString> baseline;
        baseline.insert(QStringLiteral("folder"));
        QMap<QString, Remote> remote;
        remote.insert(QStringLiteral("folder"), Remote{"\"etag\""});
        remote.insert(QStringLiteral("folder/new"), Remote{"\"etag2\""});
        const QVector<Change> changes = compareDirectories(
            baseline, remote, QSet<QString>(), QVector<Change>());
        QCOMPARE(changes.size(), 2);
        QCOMPARE(changes[0].action, Conflict);
        QCOMPARE(changes[1].action, CreateLocalDirectory);
    }

    void missingFolderRecordsAreRetiredWithoutInventingDeletions()
    {
        QSet<QString> baseline;
        baseline.insert(QStringLiteral("folder"));
        baseline.insert(QStringLiteral("folder/child"));
        QVector<Change> files;
        files.append(Change{QStringLiteral("folder/child/file"), RemoveMissingRecord, {}, {}});
        const QVector<Change> changes = compareDirectories(
            baseline, QMap<QString, Remote>(), QSet<QString>(), files);
        QCOMPARE(changes.size(), 2);
        QCOMPARE(changes[0].action, RemoveMissingDirectoryRecord);
        QCOMPARE(changes[1].action, RemoveMissingDirectoryRecord);
    }

    void matchingNewFoldersRequireRecording()
    {
        QMap<QString, Remote> remote;
        remote.insert(QStringLiteral("folder"), Remote());
        QSet<QString> local;
        local.insert(QStringLiteral("folder"));
        const QVector<Change> changes = compareDirectories(QSet<QString>(), remote, local,
                                                            QVector<Change>());
        QCOMPARE(changes.size(), 1);
        QCOMPARE(changes.first().action, AdoptDirectory);
    }
};

QTEST_APPLESS_MAIN(SyncPlannerTests)
#include "syncplanner_tests.moc"
